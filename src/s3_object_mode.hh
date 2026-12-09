#pragma once

#include "storage_backend.hh"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <regex>
#include <string>

namespace fs = std::filesystem;

inline bool is_s3_uri(const std::string& uri) {
    return uri.rfind("s3://", 0) == 0;
}

struct HpackS3Options {
    std::string source_uri;
    ArchiveLocation archive_loc;
    ArchiveLocation zip_loc;
    fs::path work_dir;
    uint64_t volume_size_bytes = 0;
    int zstd_level = 3;
    bool silent_mode = false;
    bool json_mode = false;
    bool use_remote = false;
    ArchiveLocation metadata_publish_loc;
    // When set (--zip-pattern), objects whose key matches go to the ZIP store and
    // are sparse placeholders in SquashFS; all other objects are inlined into
    // SquashFS (full content) and restored from there instead of the ZIP store.
    std::optional<std::regex> zip_pattern;
    std::string zip_pattern_str;
    bool capsule_format = false;
};
int hpack_s3_object_mode(const HpackS3Options& opts);

// Restore HPACK archive members to an S3 prefix (object mode). ZIP members are
// uploaded directly; objects inlined into SquashFS (--zip-pattern archives) are
// extracted from `sqsh_file` and uploaded as well. `sqsh_file` may be empty when
// the SquashFS image is not available, in which case only ZIP members restore.
int hunpack_s3_object_mode(const ArchiveLocation& archive_loc,
                           const ArchiveLocation& zip_loc,
                           const fs::path& sqsh_file,
                           const std::string& dest_uri,
                           bool use_remote,
                           bool silent_mode);
