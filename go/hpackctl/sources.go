package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
)

type SourceState struct {
	LastFullTime         string `json:"last_full_time"`
	LastRunTime          string `json:"last_run_time"`
	LastArchivePrefix    string `json:"last_archive_prefix"`
	LastArchiveName      string `json:"last_archive_name"`
	LastFullArchiveName  string `json:"last_full_archive_name"`
}

type SourceStatus struct {
	Index               int    `json:"index"`
	Pattern             string `json:"pattern"`
	Source              string `json:"source"`
	Exists              bool   `json:"exists"`
	Enabled             bool   `json:"enabled"`
	ArchiveTarget       string `json:"archive_target"`
	ArchivePrefix       string `json:"archive_prefix"`
	FullBackupInterval  string `json:"full_backup_interval"`
	IncrementalInterval string `json:"incremental_interval"`
	LastFullTime        string `json:"last_full_time"`
	LastRunTime         string `json:"last_run_time"`
	LastArchiveName     string `json:"last_archive_name"`
	NextKind            string `json:"next_kind"`
	NextDue             string `json:"next_due"`
	Overdue             bool   `json:"overdue"`
	Status              string `json:"status"`
}

func loadSourceState(sourceDir string) SourceState {
	var state SourceState
	data, err := os.ReadFile(filepath.Join(sourceDir, ".hpackd.json"))
	if err != nil {
		return state
	}
	_ = json.Unmarshal(data, &state)
	return state
}

func expandPathPattern(pattern string) ([]string, error) {
	pattern = strings.TrimSpace(pattern)
	if pattern == "" {
		return nil, nil
	}
	if strings.ContainsAny(pattern, "*?[") {
		matches, err := filepath.Glob(pattern)
		if err != nil {
			return nil, err
		}
		var dirs []string
		for _, match := range matches {
			info, err := os.Stat(match)
			if err == nil && info.IsDir() {
				dirs = append(dirs, match)
			}
		}
		sort.Strings(dirs)
		return dirs, nil
	}
	if strings.HasSuffix(pattern, "/") {
		entries, err := os.ReadDir(pattern)
		if err != nil {
			return []string{strings.TrimRight(pattern, "/")}, nil
		}
		var dirs []string
		for _, entry := range entries {
			if entry.IsDir() {
				dirs = append(dirs, filepath.Join(pattern, entry.Name()))
			}
		}
		sort.Strings(dirs)
		return dirs, nil
	}
	return []string{pattern}, nil
}

func parseISOTime(text string) time.Time {
	text = strings.TrimSpace(text)
	if text == "" {
		return time.Time{}
	}
	if t, err := time.Parse(time.RFC3339, text); err == nil {
		return t
	}
	if t, err := time.Parse("2006-01-02T15:04:05Z", text); err == nil {
		return t
	}
	if t, err := time.ParseInLocation("2006-01-02T15:04:05", strings.TrimSuffix(text, "Z"), time.UTC); err == nil {
		return t
	}
	return time.Time{}
}

func nextBackup(state SourceState, fullInterval, incrInterval time.Duration, now time.Time) (kind string, due time.Time) {
	lastFull := parseISOTime(state.LastFullTime)
	lastRun := parseISOTime(state.LastRunTime)
	if lastFull.IsZero() {
		return "full", now
	}
	fullDue := lastFull.Add(fullInterval)
	if !now.Before(fullDue) {
		return "full", fullDue
	}
	if lastRun.IsZero() {
		return "incremental", now
	}
	incrDue := lastRun.Add(incrInterval)
	if incrDue.After(fullDue) {
		return "full", fullDue
	}
	return "incremental", incrDue
}

func mirrorArchivePrefix(archiveTarget, source string) string {
	rel := strings.TrimPrefix(source, "/")
	return strings.TrimRight(filepath.Join(archiveTarget, rel), "/") + "/"
}

func resolveArchivePrefix(cfg Config, p PathConfig, source string) string {
	if p.ArchivePrefix != "" {
		if !strings.HasSuffix(p.ArchivePrefix, "/") {
			return p.ArchivePrefix + "/"
		}
		return p.ArchivePrefix
	}
	if strings.Contains(cfg.ArchivePrefix, "://") {
		rel := strings.TrimPrefix(source, "/")
		return strings.TrimRight(cfg.ArchivePrefix, "/") + "/" + rel + "/"
	}
	return mirrorArchivePrefix(pathArchiveTarget(cfg, p), source)
}

func collectSources(cfg Config) []SourceStatus {
	now := time.Now()
	var out []SourceStatus
	for i, p := range cfg.Paths {
		matches, err := expandPathPattern(p.Source)
		if err != nil || len(matches) == 0 {
			matches = []string{strings.TrimRight(p.Source, "/")}
		}
		fullText := p.FullBackupInterval
		if fullText == "" {
			fullText = cfg.FullBackupInterval
		}
		incrText := p.IncrementalInterval
		if incrText == "" {
			incrText = cfg.IncrementalInterval
		}
		for _, source := range matches {
			info, err := os.Stat(source)
			exists := err == nil && info.IsDir()
			state := loadSourceState(source)
			kind, due := nextBackup(state, pathFullInterval(cfg, p), pathIncrInterval(cfg, p), now)
			status := "idle"
			overdue := !due.After(now)
			if !pathEnabled(p) || !configEnabled(cfg) {
				status = "disabled"
			} else if !exists {
				status = "missing"
			} else if overdue {
				status = "due"
			}
			out = append(out, SourceStatus{
				Index:               i,
				Pattern:             p.Source,
				Source:              source,
				Exists:              exists,
				Enabled:             pathEnabled(p) && configEnabled(cfg),
				ArchiveTarget:       pathArchiveTarget(cfg, p),
				ArchivePrefix:       resolveArchivePrefix(cfg, p, source),
				FullBackupInterval:  fullText,
				IncrementalInterval: incrText,
				LastFullTime:        state.LastFullTime,
				LastRunTime:         state.LastRunTime,
				LastArchiveName:     state.LastArchiveName,
				NextKind:            kind,
				NextDue:             due.UTC().Format(time.RFC3339),
				Overdue:             overdue && pathEnabled(p) && configEnabled(cfg),
				Status:              status,
			})
		}
	}
	return out
}
