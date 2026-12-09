package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestParseDurationSeconds(t *testing.T) {
	cases := map[string]time.Duration{
		"90":  90 * time.Second,
		"30s": 30 * time.Second,
		"12h": 12 * time.Hour,
		"7d":  7 * 24 * time.Hour,
		"2w":  14 * 24 * time.Hour,
	}
	for in, want := range cases {
		got, err := parseDurationSeconds(in)
		if err != nil {
			t.Fatalf("%s: %v", in, err)
		}
		if got != want {
			t.Fatalf("%s: got %v want %v", in, got, want)
		}
	}
}

func TestSaveConfigUsesSpacedJSON(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "hpackd.conf")
	enabled := true
	cfg := Config{
		Enabled:             &enabled,
		ArchiveTarget:       "/backup",
		FullBackupInterval:  "7d",
		IncrementalInterval: "1d",
		Paths:               []PathConfig{{Source: "/data"}},
	}
	if err := saveConfig(path, cfg); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	text := string(raw)
	if !strings.Contains(text, `"archive_target": "/backup"`) {
		t.Fatalf("hpackd parser needs a space after colon:\n%s", text)
	}
	loaded, err := loadConfig(path)
	if err != nil {
		t.Fatal(err)
	}
	if !configEnabled(loaded) || loaded.ArchiveTarget != "/backup" || loaded.Paths[0].Source != "/data" {
		t.Fatalf("round trip failed: %+v", loaded)
	}
}

func TestNextBackup(t *testing.T) {
	now := time.Date(2026, 9, 9, 12, 0, 0, 0, time.UTC)
	kind, due := nextBackup(SourceState{}, 7*24*time.Hour, 24*time.Hour, now)
	if kind != "full" || !due.Equal(now) {
		t.Fatalf("empty state: %s %v", kind, due)
	}

	state := SourceState{
		LastFullTime: "2026-09-08T12:00:00Z",
		LastRunTime:  "2026-09-08T12:00:00Z",
	}
	kind, due = nextBackup(state, 7*24*time.Hour, 24*time.Hour, now)
	if kind != "incremental" {
		t.Fatalf("expected incremental, got %s", kind)
	}
	if due.After(now) {
		t.Fatalf("incremental should be due, got %v", due)
	}

	state.LastRunTime = "2026-09-09T11:00:00Z"
	kind, due = nextBackup(state, 7*24*time.Hour, 24*time.Hour, now)
	if kind != "incremental" || !due.After(now) {
		t.Fatalf("not due yet: %s %v", kind, due)
	}
}

func TestParseProgressLine(t *testing.T) {
	upd, ok := parseProgressLine("Compression: [====] 45.2% 120/266 files  1.20 GiB / 2.80 GiB")
	if !ok {
		t.Fatal("expected progress match")
	}
	if upd.Phase != "Compression" || upd.Percent < 45 || upd.FilesDone != 120 || upd.FilesTotal != 266 {
		t.Fatalf("%+v", upd)
	}
	if upd.BytesTotal == 0 || upd.BytesDone == 0 {
		t.Fatalf("bytes not parsed: %+v", upd)
	}
}
