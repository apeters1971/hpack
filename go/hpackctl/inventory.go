package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"time"
)

type DiskUsage struct {
	Path      string `json:"path"`
	Total     uint64 `json:"total"`
	Free      uint64 `json:"free"`
	Used      uint64 `json:"used"`
	Available bool   `json:"available"`
}

type ArchiveInfo struct {
	Name             string `json:"name"`
	Path             string `json:"path"`
	Source           string `json:"source"`
	Kind             string `json:"kind"`
	CreatedAt        string `json:"created_at"`
	OnDiskBytes      uint64 `json:"on_disk_bytes"`
	UncompressedBytes uint64 `json:"uncompressed_bytes"`
	CompressedBytes  uint64 `json:"compressed_bytes"`
	Files            int    `json:"files"`
	Ratio            float64 `json:"ratio"`
}

type HistogramBucket struct {
	Label string `json:"label"`
	Kind  string `json:"kind"`
	Bytes uint64 `json:"bytes"`
	Name  string `json:"name"`
	Path  string `json:"path"`
}

type archiveJSON struct {
	Sizes struct {
		UncompressedBytes uint64  `json:"uncompressed_bytes"`
		CompressedBytes   uint64  `json:"compressed_bytes"`
		CompressionRatio  float64 `json:"compression_ratio"`
	} `json:"sizes"`
	Files struct {
		TotalRegular int `json:"total_regular"`
	} `json:"files"`
	Paths struct {
		Source            string `json:"source"`
		Archive           string `json:"archive"`
		ArchiveName       string `json:"archive_name"`
		ReferenceArchive  string `json:"reference_archive"`
	} `json:"paths"`
	Timestamp string `json:"timestamp"`
}

func diskUsage(path string) DiskUsage {
	usage := DiskUsage{Path: path}
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return usage
	}
	usage.Available = true
	usage.Total = uint64(st.Blocks) * uint64(st.Bsize)
	usage.Free = uint64(st.Bavail) * uint64(st.Bsize)
	if usage.Total > usage.Free {
		usage.Used = usage.Total - usage.Free
	}
	return usage
}

func dirSize(path string) uint64 {
	var total uint64
	_ = filepath.Walk(path, func(_ string, info os.FileInfo, err error) error {
		if err != nil || info == nil || info.IsDir() {
			return nil
		}
		total += uint64(info.Size())
		return nil
	})
	return total
}

func isArchiveDir(path string) bool {
	for _, name := range []string{"archive.json", "manifest.json", "archive.sqsh", "namespace.sqsh"} {
		if _, err := os.Stat(filepath.Join(path, name)); err == nil {
			return true
		}
	}
	return false
}

func loadArchiveJSON(dir string) archiveJSON {
	var meta archiveJSON
	for _, name := range []string{"archive.json", "manifest.json"} {
		data, err := os.ReadFile(filepath.Join(dir, name))
		if err != nil {
			continue
		}
		if json.Unmarshal(data, &meta) == nil {
			return meta
		}
	}
	return meta
}

func scanArchives(root string, limit int) []ArchiveInfo {
	if root == "" || strings.Contains(root, "://") {
		return nil
	}
	info, err := os.Stat(root)
	if err != nil || !info.IsDir() {
		return nil
	}
	var found []ArchiveInfo
	_ = filepath.Walk(root, func(path string, fi os.FileInfo, err error) error {
		if err != nil || fi == nil || !fi.IsDir() || path == root {
			return nil
		}
		if !isArchiveDir(path) {
			return nil
		}
		meta := loadArchiveJSON(path)
		name := filepath.Base(path)
		if meta.Paths.ArchiveName != "" {
			name = meta.Paths.ArchiveName
		}
		kind := "full"
		if meta.Paths.ReferenceArchive != "" {
			kind = "incremental"
		}
		created := fi.ModTime().UTC().Format(time.RFC3339)
		if meta.Timestamp != "" {
			created = meta.Timestamp
		} else if t, err := time.ParseInLocation("2006-01-02_15-04-05", name, time.Local); err == nil {
			created = t.UTC().Format(time.RFC3339)
		}
		found = append(found, ArchiveInfo{
			Name:              name,
			Path:              path,
			Source:            meta.Paths.Source,
			Kind:              kind,
			CreatedAt:         created,
			OnDiskBytes:       dirSize(path),
			UncompressedBytes: meta.Sizes.UncompressedBytes,
			CompressedBytes:   meta.Sizes.CompressedBytes,
			Files:             meta.Files.TotalRegular,
			Ratio:             meta.Sizes.CompressionRatio,
		})
		return filepath.SkipDir
	})
	sort.Slice(found, func(i, j int) bool {
		return found[i].CreatedAt > found[j].CreatedAt
	})
	if limit > 0 && len(found) > limit {
		found = found[:limit]
	}
	return found
}

func buildHistogram(archives []ArchiveInfo, maxBars int) []HistogramBucket {
	if maxBars <= 0 {
		maxBars = 24
	}
	if len(archives) > maxBars {
		archives = archives[:maxBars]
	}
	// chronological for the chart
	rev := append([]ArchiveInfo(nil), archives...)
	sort.Slice(rev, func(i, j int) bool {
		return rev[i].CreatedAt < rev[j].CreatedAt
	})
	out := make([]HistogramBucket, 0, len(rev))
	for _, a := range rev {
		label := a.Name
		if t, err := time.Parse(time.RFC3339, a.CreatedAt); err == nil {
			label = t.Local().Format("01-02 15:04")
		}
		bytes := a.OnDiskBytes
		if bytes == 0 {
			bytes = a.CompressedBytes
		}
		out = append(out, HistogramBucket{
			Label: label,
			Kind:  a.Kind,
			Bytes: bytes,
			Name:  a.Name,
			Path:  a.Path,
		})
	}
	return out
}
