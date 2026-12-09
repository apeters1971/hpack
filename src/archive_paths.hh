#pragma once

#include "capsule_format.hh"

#include "storage_backend.hh"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>

namespace fs = std::filesystem;

inline bool validate_archive_name(const std::string& name, const char* label = "Archive name") {
    if (name.empty() || name.find('/') != std::string::npos) {
        std::cerr << label << " must be non-empty and must not contain '/'.\n";
        return false;
    }
    return true;
}

inline std::string resolve_archive_dir(const std::string& prefix, const std::string& name) {
    return join_storage_path(prefix, name);
}

inline ArchiveLocation resolve_archive(const std::string& prefix,
                                       const std::string& name,
                                       std::optional<StorageBackend> forced_backend = std::nullopt) {
    return resolve_archive_location(prefix, name, forced_backend);
}

// Read a string value from a simple JSON object field: "field": "value"
inline std::optional<std::string> read_json_string_field(const std::string& json,
                                                         const char* field) {
    const std::string key = std::string("\"") + field + "\": \"";
    auto pos = json.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    pos += key.size();
    auto end = json.find('"', pos);
    if (end == std::string::npos) {
        return std::nullopt;
    }
    return json.substr(pos, end - pos);
}

inline std::optional<std::string> read_archive_json_field(const fs::path& archive_dir,
                                                          const char* field) {
    return capsule::read_metadata_string_field(archive_dir, field);
}

// Read a numeric JSON field: "field": 12345
inline std::optional<uint64_t> read_json_uint64_field(const std::string& json,
                                                      const char* field) {
    const std::string key = std::string("\"") + field + "\": ";
    auto pos = json.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    pos += key.size();
    size_t end = pos;
    while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end]))) {
        ++end;
    }
    if (end == pos) {
        return std::nullopt;
    }
    try {
        return std::stoull(json.substr(pos, end - pos));
    } catch (...) {
        return std::nullopt;
    }
}

inline std::optional<uint64_t> read_archive_json_uint64(const fs::path& archive_dir,
                                                       const char* field) {
    return capsule::read_metadata_uint64_field(archive_dir, field);
}

// Resolve where ZIP volumes live. Uses --zip-prefix when set, else archive.json, else metadata prefix.
inline ArchiveLocation resolve_zip_location(
    const ArchiveLocation& metadata_loc,
    const std::optional<std::string>& zip_prefix_override = std::nullopt,
    const std::optional<fs::path>& metadata_dir_for_json = std::nullopt,
    std::optional<StorageBackend> forced_backend = std::nullopt) {
    if (zip_prefix_override && !zip_prefix_override->empty()) {
        return resolve_archive(*zip_prefix_override, metadata_loc.name, forced_backend);
    }

    const fs::path json_dir = metadata_dir_for_json.value_or(fs::path(metadata_loc.dir_path()));
    if (auto zip_prefix = read_archive_json_field(json_dir, "zip_prefix")) {
        if (*zip_prefix != metadata_loc.prefix) {
            return resolve_archive(*zip_prefix, metadata_loc.name, forced_backend);
        }
    }

    return metadata_loc;
}

// Validate that the selected backend is available at runtime.
inline bool validate_storage_backend(StorageBackend backend) {
    if (!storage_backend_available(backend)) {
        std::cerr << "Storage backend '" << storage_backend_name(backend)
                  << "' is not available in this build.\n";
        return false;
    }
    return true;
}

// Parse --storage-backend=NAME from CLI (posix, xrdcl, s3, auto).
inline std::optional<StorageBackend> parse_storage_backend_option(const std::string& value) {
    return parse_storage_backend_name(value);
}
