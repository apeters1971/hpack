#pragma once

#include "capsule_format.hh"
#include "storage_backend.hh"

#include <filesystem>
#include <iostream>
#include <optional>
#include <vector>

namespace fs = std::filesystem;

// SquashFS, metadata, and logs staged locally then synced with --remote.
// ZIP volumes use the remote backend directly and are not listed here.
inline std::vector<std::string> archive_staged_artifact_names(bool capsule_mode = false) {
    return capsule::staged_metadata_names(capsule_mode);
}

// Parse --remote or --remote=URI. When URI is given it sets *zip_prefix_out and
// staged SquashFS/metadata are uploaded to that remote prefix after the backup.
// Returns true if arg was a --remote option; sets *error on malformed values.
inline bool parse_remote_cli_arg(const std::string& arg,
                                 bool* remote_mode,
                                 std::optional<std::string>* zip_prefix_out,
                                 bool* error) {
    if (arg == "--remote") {
        *remote_mode = true;
        return true;
    }
    if (arg.rfind("--remote=", 0) != 0) {
        return false;
    }

    *remote_mode = true;
    std::string value = normalize_storage_uri(arg.substr(9));
    if (value.empty()) {
        std::cerr << "Error: invalid value for --remote (expected URI like root://... or s3://...).\n";
        *error = true;
        return true;
    }
    if (zip_prefix_out == nullptr) {
        std::cerr << "Error: --remote=URI is not supported by this command; use --remote with a "
                     "remote archive_prefix, or use hpack/hunpack with --zip-prefix=URI.\n";
        *error = true;
        return true;
    }
    if (zip_prefix_out->has_value()) {
        std::cerr << "Error: remote ZIP prefix specified more than once "
                     "(use only one of --remote=URI and --zip-prefix=URI).\n";
        *error = true;
        return true;
    }
    *zip_prefix_out = value;
    return true;
}

// True when --remote is set and archive_prefix is a remote URI.
inline bool archive_remote_sync(const ArchiveLocation& loc, bool remote_flag) {
    return remote_flag && loc.backend != StorageBackend::Posix;
}

// Stage SquashFS/metadata locally during the backup, then upload at the end.
// Applies to a remote archive_prefix with --remote, or --remote / --remote=URI
// with a remote zip prefix and a local archive_prefix.
inline bool archive_metadata_staging(const ArchiveLocation& metadata_loc,
                                     bool remote_flag,
                                     const ArchiveLocation& zip_loc) {
    if (archive_remote_sync(metadata_loc, remote_flag)) {
        return true;
    }
    return remote_flag && metadata_loc.backend == StorageBackend::Posix &&
           zip_loc.backend != StorageBackend::Posix;
}

// Destination for staged metadata artifacts after a successful backup.
inline ArchiveLocation archive_metadata_publish_target(const ArchiveLocation& metadata_loc,
                                                       bool remote_flag,
                                                       const ArchiveLocation& zip_loc) {
    if (archive_remote_sync(metadata_loc, remote_flag)) {
        return metadata_loc;
    }
    if (remote_flag && metadata_loc.backend == StorageBackend::Posix &&
        zip_loc.backend != StorageBackend::Posix) {
        return zip_loc;
    }
    return metadata_loc;
}

// Remote location of staged metadata artifacts (fetch source for hunpack etc.).
inline ArchiveLocation archive_metadata_remote_loc(const ArchiveLocation& metadata_loc,
                                                   bool remote_flag,
                                                   const ArchiveLocation& zip_loc) {
    return archive_metadata_publish_target(metadata_loc, remote_flag, zip_loc);
}

inline bool validate_remote_cli_option(const ArchiveLocation& loc,
                                       bool remote_flag,
                                       const ArchiveLocation* zip_loc = nullptr,
                                       const std::optional<std::string>& pending_zip_prefix =
                                           std::nullopt) {
    const bool remote_metadata = loc.backend != StorageBackend::Posix;
    bool remote_zip = zip_loc && zip_loc->backend != StorageBackend::Posix;
    if (!remote_zip && pending_zip_prefix && !pending_zip_prefix->empty()) {
        remote_zip = detect_storage_backend(*pending_zip_prefix) != StorageBackend::Posix;
    }

    if (remote_flag && !remote_metadata && !remote_zip) {
        std::cerr << "Error: --remote requires a remote URI; use a root:// or s3:// archive_prefix, "
                     "or --remote=URI / --zip-prefix=URI for remote ZIP storage.\n";
        return false;
    }
    if (remote_metadata && !remote_flag) {
        std::cerr << "Error: remote archive_prefix requires --remote "
                     "(to stage SquashFS/metadata locally and sync with remote storage)\n";
        return false;
    }
    return true;
}

// Upload selected archive artifacts from a local staging directory to remote storage.
bool storage_publish_files(const ArchiveLocation& remote,
                             const fs::path& local_dir,
                             const std::vector<std::string>& filenames);

// Download a remote archive artifact to a local path (for unsquashfs etc.).
bool storage_fetch_file(const ArchiveLocation& remote,
                        const std::string& filename,
                        const fs::path& local_path);

// Fetch all staged artifacts that exist on remote into local_dir.
bool storage_fetch_staged_artifacts(const ArchiveLocation& remote, const fs::path& local_dir);

// True if any archive artifact exists at the metadata and/or ZIP locations.
bool archive_storage_exists(const ArchiveLocation& metadata_loc,
                            const ArchiveLocation* zip_loc = nullptr);
