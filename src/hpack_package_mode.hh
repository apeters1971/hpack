#pragma once

#include "archive_paths.hh"
#include "package_source.hh"
#include "scan_exclusions.hh"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <regex>
#include <string>

namespace fs = std::filesystem;

struct HpackPackageOptions {
    std::string source_uri;
    PackageSourceKind kind = PackageSourceKind::None;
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
    // When set (--zip-pattern), payloads of regular files whose relative path
    // matches go to the ZIP store; all other files are inlined into SquashFS.
    // This disables the min_size_bytes threshold for store selection.
    std::optional<std::regex> zip_pattern;
    std::string zip_pattern_str;
    bool capsule_format = false;
};

int hpack_package_mode(const HpackPackageOptions& opts);
