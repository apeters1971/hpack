package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

type PathConfig struct {
	Source              string  `json:"source"`
	Enabled             *bool   `json:"enabled,omitempty"`
	ArchiveTarget       string  `json:"archive_target,omitempty"`
	ArchivePrefix       string  `json:"archive_prefix,omitempty"`
	ZipPrefix           string  `json:"zip_prefix,omitempty"`
	StorageBackend      string  `json:"storage_backend,omitempty"`
	Remote              *bool   `json:"remote,omitempty"`
	FullBackupInterval  string  `json:"full_backup_interval,omitempty"`
	IncrementalInterval string  `json:"incremental_interval,omitempty"`
	VolumeSize          string  `json:"volume_size,omitempty"`
	MinSize             *uint64 `json:"min_size,omitempty"`
	ZstdLevel           *int    `json:"zstd_level,omitempty"`
}

type Config struct {
	Enabled             *bool        `json:"enabled,omitempty"`
	LogFile             string       `json:"log_file,omitempty"`
	Parallelism         int          `json:"parallelism,omitempty"`
	HpackPath           string       `json:"hpack_path,omitempty"`
	ArchiveTarget       string       `json:"archive_target,omitempty"`
	FullBackupInterval  string       `json:"full_backup_interval,omitempty"`
	IncrementalInterval string       `json:"incremental_interval,omitempty"`
	Remote              *bool        `json:"remote,omitempty"`
	ArchivePrefix       string       `json:"archive_prefix,omitempty"`
	ZipPrefix           string       `json:"zip_prefix,omitempty"`
	StorageBackend      string       `json:"storage_backend,omitempty"`
	Paths               []PathConfig `json:"paths"`
}

func defaultConfig() Config {
	enabled := true
	return Config{
		Enabled:             &enabled,
		LogFile:             "/var/log/hpackd.log",
		Parallelism:         2,
		HpackPath:           "/usr/bin/hpack",
		ArchiveTarget:       "/backup",
		FullBackupInterval:  "7d",
		IncrementalInterval: "1d",
		Paths:               []PathConfig{},
	}
}

func loadConfig(path string) (Config, error) {
	cfg := defaultConfig()
	data, err := os.ReadFile(path)
	if err != nil {
		if os.IsNotExist(err) {
			return cfg, nil
		}
		return cfg, err
	}
	if len(bytes.TrimSpace(data)) == 0 {
		return cfg, nil
	}
	if err := json.Unmarshal(data, &cfg); err != nil {
		return cfg, fmt.Errorf("parse %s: %w", path, err)
	}
	if cfg.Parallelism <= 0 {
		cfg.Parallelism = 2
	}
	if cfg.ArchiveTarget == "" {
		cfg.ArchiveTarget = "/backup"
	}
	if cfg.FullBackupInterval == "" {
		cfg.FullBackupInterval = "7d"
	}
	if cfg.IncrementalInterval == "" {
		cfg.IncrementalInterval = "1d"
	}
	if cfg.HpackPath == "" {
		cfg.HpackPath = "/usr/bin/hpack"
	}
	if cfg.LogFile == "" {
		cfg.LogFile = "/var/log/hpackd.log"
	}
	if cfg.Paths == nil {
		cfg.Paths = []PathConfig{}
	}
	return cfg, nil
}

func saveConfig(path string, cfg Config) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil && !os.IsExist(err) {
		return err
	}
	data, err := json.MarshalIndent(cfg, "", "  ")
	if err != nil {
		return err
	}
	data = append(data, '\n')
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, data, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

func configEnabled(cfg Config) bool {
	return cfg.Enabled == nil || *cfg.Enabled
}

func pathEnabled(p PathConfig) bool {
	return p.Enabled == nil || *p.Enabled
}

func boolPtr(v bool) *bool { return &v }

func parseDurationSeconds(text string) (time.Duration, error) {
	text = strings.TrimSpace(text)
	if text == "" {
		return 0, fmt.Errorf("empty duration")
	}
	i := 0
	for i < len(text) && text[i] >= '0' && text[i] <= '9' {
		i++
	}
	if i == 0 {
		return 0, fmt.Errorf("invalid duration %q", text)
	}
	n, err := strconv.ParseUint(text[:i], 10, 64)
	if err != nil {
		return 0, err
	}
	unit := ""
	if i < len(text) {
		unit = text[i:]
	}
	switch unit {
	case "", "s":
		return time.Duration(n) * time.Second, nil
	case "m":
		return time.Duration(n) * time.Minute, nil
	case "h":
		return time.Duration(n) * time.Hour, nil
	case "d":
		return time.Duration(n) * 24 * time.Hour, nil
	case "w":
		return time.Duration(n) * 7 * 24 * time.Hour, nil
	default:
		return 0, fmt.Errorf("invalid duration unit %q", unit)
	}
}

func pathFullInterval(cfg Config, p PathConfig) time.Duration {
	text := p.FullBackupInterval
	if text == "" {
		text = cfg.FullBackupInterval
	}
	d, err := parseDurationSeconds(text)
	if err != nil {
		return 7 * 24 * time.Hour
	}
	return d
}

func pathIncrInterval(cfg Config, p PathConfig) time.Duration {
	text := p.IncrementalInterval
	if text == "" {
		text = cfg.IncrementalInterval
	}
	d, err := parseDurationSeconds(text)
	if err != nil {
		return 24 * time.Hour
	}
	return d
}

func pathArchiveTarget(cfg Config, p PathConfig) string {
	if p.ArchiveTarget != "" {
		return strings.TrimRight(p.ArchiveTarget, "/")
	}
	return strings.TrimRight(cfg.ArchiveTarget, "/")
}
