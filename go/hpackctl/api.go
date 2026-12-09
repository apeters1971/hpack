package main

import (
	"encoding/json"
	"net/http"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"sync"
	"time"
)

type Controller struct {
	configPath string
	listen     string
	jobs       *JobManager

	mu          sync.Mutex
	hub         map[chan []byte]struct{}
	cacheMu     sync.Mutex
	archiveAt   time.Time
	archives    []ArchiveInfo
}

func newController(configPath, listen, hpackd string) *Controller {
	c := &Controller{
		configPath: configPath,
		listen:     listen,
		jobs:       newJobManager(hpackd),
		hub:        map[chan []byte]struct{}{},
	}
	c.jobs.notify = c.broadcastStatus
	return c
}

func (c *Controller) load() (Config, error) {
	return loadConfig(c.configPath)
}

func (c *Controller) write(cfg Config) error {
	return saveConfig(c.configPath, cfg)
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func writeError(w http.ResponseWriter, status int, msg string) {
	writeJSON(w, status, map[string]string{"error": msg})
}

func (c *Controller) handleStatus(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	cfg, err := c.load()
	if err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	sources := collectSources(cfg)
	archives := c.cachedArchives(cfg.ArchiveTarget)
	var lastRun, nextDue string
	dueCount := 0
	enabledCount := 0
	for _, src := range sources {
		if src.Enabled {
			enabledCount++
		}
		if src.Overdue {
			dueCount++
		}
		if src.LastRunTime > lastRun {
			lastRun = src.LastRunTime
		}
		if nextDue == "" || (src.NextDue != "" && src.NextDue < nextDue && src.Enabled) {
			nextDue = src.NextDue
		}
	}
	var totalBytes uint64
	for _, a := range archives {
		totalBytes += a.OnDiskBytes
	}
	writeJSON(w, http.StatusOK, map[string]any{
		"enabled":         configEnabled(cfg),
		"busy":            c.jobs.busy(),
		"config_path":     c.configPath,
		"listen":          c.listen,
		"hpackd":          c.jobs.hpackd,
		"archive_target":  cfg.ArchiveTarget,
		"log_file":        cfg.LogFile,
		"parallelism":     cfg.Parallelism,
		"full_interval":   cfg.FullBackupInterval,
		"incr_interval":   cfg.IncrementalInterval,
		"source_count":    len(sources),
		"enabled_sources": enabledCount,
		"due_count":       dueCount,
		"archive_count":   len(archives),
		"backup_bytes":    totalBytes,
		"last_run":        lastRun,
		"next_due":        nextDue,
		"disk":            diskUsage(cfg.ArchiveTarget),
		"jobs":            c.jobs.active(),
		"timer":           systemdTimerState(),
	})
}

func (c *Controller) handleConfig(w http.ResponseWriter, r *http.Request) {
	switch r.Method {
	case http.MethodGet:
		cfg, err := c.load()
		if err != nil {
			writeError(w, http.StatusInternalServerError, err.Error())
			return
		}
		writeJSON(w, http.StatusOK, cfg)
	case http.MethodPut:
		var cfg Config
		if err := json.NewDecoder(r.Body).Decode(&cfg); err != nil {
			writeError(w, http.StatusBadRequest, err.Error())
			return
		}
		if cfg.Paths == nil {
			cfg.Paths = []PathConfig{}
		}
		if err := c.write(cfg); err != nil {
			writeError(w, http.StatusInternalServerError, err.Error())
			return
		}
		c.invalidateArchives()
		c.broadcastStatus()
		writeJSON(w, http.StatusOK, cfg)
	default:
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
	}
}

func (c *Controller) handleEnable(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	enable := strings.TrimPrefix(r.URL.Path, "/api/") == "enable"
	cfg, err := c.load()
	if err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	cfg.Enabled = boolPtr(enable)
	if err := c.write(cfg); err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	_ = setSystemdTimer(enable)
	c.broadcastStatus()
	writeJSON(w, http.StatusOK, map[string]any{
		"enabled": enable,
		"timer":   systemdTimerState(),
	})
}

type backupRequest struct {
	Source string `json:"source"`
}

func (c *Controller) handleBackup(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	var req backupRequest
	if r.Body != nil && r.ContentLength != 0 {
		_ = json.NewDecoder(r.Body).Decode(&req)
	}
	job, err := c.jobs.start(c.configPath, req.Source)
	if err != nil {
		writeError(w, http.StatusConflict, err.Error())
		return
	}
	c.broadcastStatus()
	writeJSON(w, http.StatusAccepted, job)
}

func (c *Controller) handleSources(w http.ResponseWriter, r *http.Request) {
	cfg, err := c.load()
	if err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	rest := strings.TrimPrefix(r.URL.Path, "/api/sources")
	rest = strings.Trim(rest, "/")

	if rest == "" {
		switch r.Method {
		case http.MethodGet:
			writeJSON(w, http.StatusOK, collectSources(cfg))
		case http.MethodPost:
			var p PathConfig
			if err := json.NewDecoder(r.Body).Decode(&p); err != nil {
				writeError(w, http.StatusBadRequest, err.Error())
				return
			}
			p.Source = strings.TrimSpace(p.Source)
			if p.Source == "" {
				writeError(w, http.StatusBadRequest, "source is required")
				return
			}
			cfg.Paths = append(cfg.Paths, p)
			if err := c.write(cfg); err != nil {
				writeError(w, http.StatusInternalServerError, err.Error())
				return
			}
			c.broadcastStatus()
			writeJSON(w, http.StatusCreated, collectSources(cfg))
		default:
			writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		}
		return
	}

	parts := strings.Split(rest, "/")
	idx, err := strconv.Atoi(parts[0])
	if err != nil || idx < 0 || idx >= len(cfg.Paths) {
		writeError(w, http.StatusNotFound, "unknown source")
		return
	}

	if len(parts) == 2 {
		switch parts[1] {
		case "enable", "disable":
			if r.Method != http.MethodPost {
				writeError(w, http.StatusMethodNotAllowed, "method not allowed")
				return
			}
			cfg.Paths[idx].Enabled = boolPtr(parts[1] == "enable")
			if err := c.write(cfg); err != nil {
				writeError(w, http.StatusInternalServerError, err.Error())
				return
			}
			c.broadcastStatus()
			writeJSON(w, http.StatusOK, collectSources(cfg))
			return
		case "backup":
			if r.Method != http.MethodPost {
				writeError(w, http.StatusMethodNotAllowed, "method not allowed")
				return
			}
			job, err := c.jobs.start(c.configPath, cfg.Paths[idx].Source)
			if err != nil {
				writeError(w, http.StatusConflict, err.Error())
				return
			}
			c.broadcastStatus()
			writeJSON(w, http.StatusAccepted, job)
			return
		}
	}

	switch r.Method {
	case http.MethodPut:
		var p PathConfig
		if err := json.NewDecoder(r.Body).Decode(&p); err != nil {
			writeError(w, http.StatusBadRequest, err.Error())
			return
		}
		if strings.TrimSpace(p.Source) == "" {
			writeError(w, http.StatusBadRequest, "source is required")
			return
		}
		merged := cfg.Paths[idx]
		merged.Source = strings.TrimSpace(p.Source)
		merged.FullBackupInterval = p.FullBackupInterval
		merged.IncrementalInterval = p.IncrementalInterval
		merged.ArchiveTarget = p.ArchiveTarget
		if p.Enabled != nil {
			merged.Enabled = p.Enabled
		}
		cfg.Paths[idx] = merged
		if err := c.write(cfg); err != nil {
			writeError(w, http.StatusInternalServerError, err.Error())
			return
		}
		c.broadcastStatus()
		writeJSON(w, http.StatusOK, collectSources(cfg))
	case http.MethodDelete:
		cfg.Paths = append(cfg.Paths[:idx], cfg.Paths[idx+1:]...)
		if err := c.write(cfg); err != nil {
			writeError(w, http.StatusInternalServerError, err.Error())
			return
		}
		c.broadcastStatus()
		writeJSON(w, http.StatusOK, collectSources(cfg))
	default:
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
	}
}

func (c *Controller) handleJobs(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	rest := strings.Trim(strings.TrimPrefix(r.URL.Path, "/api/jobs"), "/")
	if rest == "" {
		writeJSON(w, http.StatusOK, c.jobs.snapshot())
		return
	}
	job, ok := c.jobs.get(rest)
	if !ok {
		writeError(w, http.StatusNotFound, "unknown job")
		return
	}
	writeJSON(w, http.StatusOK, job)
}

func (c *Controller) handleArchives(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	cfg, err := c.load()
	if err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	archives := c.cachedArchives(cfg.ArchiveTarget)
	writeJSON(w, http.StatusOK, map[string]any{
		"archives":  archives,
		"histogram": buildHistogram(archives, 24),
		"disk":      diskUsage(cfg.ArchiveTarget),
	})
}

func (c *Controller) handleLogs(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		writeError(w, http.StatusMethodNotAllowed, "method not allowed")
		return
	}
	cfg, err := c.load()
	if err != nil {
		writeError(w, http.StatusInternalServerError, err.Error())
		return
	}
	data, err := tailFile(cfg.LogFile, 120)
	if err != nil {
		writeJSON(w, http.StatusOK, map[string]any{"path": cfg.LogFile, "lines": []string{}, "error": err.Error()})
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"path": cfg.LogFile, "lines": data})
}

func (c *Controller) handleEvents(w http.ResponseWriter, r *http.Request) {
	flusher, ok := w.(http.Flusher)
	if !ok {
		writeError(w, http.StatusInternalServerError, "streaming unsupported")
		return
	}
	w.Header().Set("Content-Type", "text/event-stream")
	w.Header().Set("Cache-Control", "no-cache")
	w.Header().Set("Connection", "keep-alive")
	ch := make(chan []byte, 8)
	c.mu.Lock()
	c.hub[ch] = struct{}{}
	c.mu.Unlock()
	defer func() {
		c.mu.Lock()
		delete(c.hub, ch)
		c.mu.Unlock()
	}()

	c.sendStatusEvent(w, flusher)
	ticker := time.NewTicker(2 * time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-r.Context().Done():
			return
		case <-ticker.C:
			c.sendStatusEvent(w, flusher)
		case payload := <-ch:
			_, _ = w.Write([]byte("event: update\ndata: "))
			_, _ = w.Write(payload)
			_, _ = w.Write([]byte("\n\n"))
			flusher.Flush()
		}
	}
}

func (c *Controller) sendStatusEvent(w http.ResponseWriter, flusher http.Flusher) {
	payload, _ := json.Marshal(map[string]any{
		"jobs":  c.jobs.snapshot(),
		"busy":  c.jobs.busy(),
		"timer": time.Now().UTC().Format(time.RFC3339),
	})
	_, _ = w.Write([]byte("event: update\ndata: "))
	_, _ = w.Write(payload)
	_, _ = w.Write([]byte("\n\n"))
	flusher.Flush()
}

func (c *Controller) broadcastStatus() {
	payload, _ := json.Marshal(map[string]any{
		"jobs": c.jobs.snapshot(),
		"busy": c.jobs.busy(),
	})
	c.mu.Lock()
	defer c.mu.Unlock()
	for ch := range c.hub {
		select {
		case ch <- payload:
		default:
		}
	}
}

func (c *Controller) cachedArchives(root string) []ArchiveInfo {
	c.cacheMu.Lock()
	defer c.cacheMu.Unlock()
	if time.Since(c.archiveAt) < 8*time.Second && c.archives != nil {
		return c.archives
	}
	c.archives = scanArchives(root, 80)
	c.archiveAt = time.Now()
	return c.archives
}

func (c *Controller) invalidateArchives() {
	c.cacheMu.Lock()
	c.archiveAt = time.Time{}
	c.cacheMu.Unlock()
}

func tailFile(path string, maxLines int) ([]string, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	lines := strings.Split(strings.ReplaceAll(string(data), "\r\n", "\n"), "\n")
	if len(lines) > maxLines {
		lines = lines[len(lines)-maxLines:]
	}
	for len(lines) > 0 && lines[len(lines)-1] == "" {
		lines = lines[:len(lines)-1]
	}
	return lines, nil
}

func systemdTimerState() map[string]any {
	out := map[string]any{"available": false, "enabled": false, "active": false}
	if _, err := exec.LookPath("systemctl"); err != nil {
		return out
	}
	out["available"] = true
	if err := exec.Command("systemctl", "is-enabled", "hpackd.timer").Run(); err == nil {
		out["enabled"] = true
	}
	if err := exec.Command("systemctl", "is-active", "hpackd.timer").Run(); err == nil {
		out["active"] = true
	}
	return out
}

func setSystemdTimer(enable bool) error {
	if _, err := exec.LookPath("systemctl"); err != nil {
		return nil
	}
	args := []string{"disable", "--now", "hpackd.timer"}
	if enable {
		args = []string{"enable", "--now", "hpackd.timer"}
	}
	cmd := exec.Command("systemctl", args...)
	_ = cmd.Run()
	return nil
}
