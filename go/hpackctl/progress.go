package main

import (
	"regexp"
	"strconv"
	"strings"
	"unicode"
)

var (
	ansiRE     = regexp.MustCompile(`\x1b\[[0-9;]*[A-Za-z]`)
	progressRE = regexp.MustCompile(`(?i)([A-Za-z][A-Za-z ]*):.*?([\d.]+)%\s+(\d+)/(\d+)\s+files(?:\s+([0-9.]+)\s*([KMGT]?i?B)\s*/\s*([0-9.]+)\s*([KMGT]?i?B))?`)
	scanRE     = regexp.MustCompile(`(?i)Scanning.*?(\d+)\s+files`)
)

type ProgressUpdate struct {
	Phase      string
	Percent    float64
	FilesDone  int
	FilesTotal int
	BytesDone  uint64
	BytesTotal uint64
	Line       string
}

func stripANSI(s string) string {
	s = strings.ReplaceAll(s, "\x1b[2K", "")
	return strings.TrimSpace(ansiRE.ReplaceAllString(s, ""))
}

func parseByteSize(value, unit string) uint64 {
	n, err := strconv.ParseFloat(value, 64)
	if err != nil {
		return 0
	}
	mult := float64(1)
	switch strings.ToUpper(unit) {
	case "KB", "KIB":
		mult = 1024
	case "MB", "MIB":
		mult = 1024 * 1024
	case "GB", "GIB":
		mult = 1024 * 1024 * 1024
	case "TB", "TIB":
		mult = 1024 * 1024 * 1024 * 1024
	}
	if n < 0 {
		return 0
	}
	return uint64(n * mult)
}

func parseProgressLine(raw string) (ProgressUpdate, bool) {
	line := stripANSI(raw)
	if line == "" {
		return ProgressUpdate{}, false
	}
	line = strings.TrimRightFunc(line, unicode.IsSpace)
	if m := progressRE.FindStringSubmatch(line); m != nil {
		pct, _ := strconv.ParseFloat(m[2], 64)
		done, _ := strconv.Atoi(m[3])
		total, _ := strconv.Atoi(m[4])
		upd := ProgressUpdate{
			Phase:      strings.TrimSpace(m[1]),
			Percent:    pct,
			FilesDone:  done,
			FilesTotal: total,
			Line:       line,
		}
		if m[5] != "" {
			upd.BytesDone = parseByteSize(m[5], m[6])
			upd.BytesTotal = parseByteSize(m[7], m[8])
		}
		return upd, true
	}
	if m := scanRE.FindStringSubmatch(line); m != nil {
		done, _ := strconv.Atoi(m[1])
		return ProgressUpdate{Phase: "Scanning", FilesDone: done, Line: line}, true
	}
	if strings.Contains(strings.ToLower(line), "scanning") {
		return ProgressUpdate{Phase: "Scanning", Line: line}, true
	}
	return ProgressUpdate{Line: line}, false
}

func splitProcessOutput(chunk string) []string {
	chunk = strings.ReplaceAll(chunk, "\r\n", "\n")
	chunk = strings.ReplaceAll(chunk, "\r", "\n")
	parts := strings.Split(chunk, "\n")
	var lines []string
	for _, part := range parts {
		part = stripANSI(part)
		if part != "" {
			lines = append(lines, part)
		}
	}
	return lines
}
