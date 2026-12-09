#pragma once

#include "archive_paths.hh"
#include "scan_exclusions.hh"
#include "storage_backend.hh"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <regex>
#include <string>

namespace fs = std::filesystem;

inline bool is_xroot_source_uri(const std::string& uri) {
    const std::string normalized = normalize_storage_uri(uri);
    return normalized.rfind("root://", 0) == 0 || normalized.rfind("xrd://", 0) == 0;
}

struct HpackXrootOptions {
    std::string source_uri;
    ArchiveLocation archive_loc;
    ArchiveLocation zip_loc;
    ArchiveLocation metadata_publish_loc;
    fs::path work_dir;
    uint64_t volume_size_bytes = 0;
    uint64_t min_size_bytes = 0;
    int zstd_level = 3;
    bool silent_mode = false;
    bool debug_mode = false;
    bool json_mode = false;
    bool use_remote = false;
    ScanExclusions exclusions;
    std::optional<std::regex> zip_pattern;
    std::string zip_pattern_str;
    bool capsule_format = false;
};

// Backup an XRootD directory tree (root:// or xrd://) into an HPACK archive.
int hpack_xroot_source_mode(const HpackXrootOptions& opts);
