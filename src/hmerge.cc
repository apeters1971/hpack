/************************************************************************
 * HPACK - CERN  Filesystem Backup Tool                                   *
 * Copyright (C) 2025 CERN/Switzerland                                  *
 ************************************************************************/

/**
 * hmerge - Merge a full backup and an incremental backup into a new full backup.
 *
 * Efficient merge strategy:
 * 1. SquashFS: extract base image, overlay incremental delta, apply deletions
 * 2. ZIP: copy compressed members from base/incr without recompression (incr wins)
 * 3. SQLite: overlay incremental rctime values onto base metadata
 *
 * Usage:
 *   hmerge <base_prefix> <base_name> <incr_prefix> <incr_name> <output_prefix> <output_name> [-f]
 */

#include <iostream>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <vector>
#include <string>
#include <chrono>
#include <optional>
#include <sqlite3.h>
#include "zip_merger.hh"
#include "zip_volumes.hh"
#include "archive_paths.hh"
#include "sqfs_classic_compat.h"
#include "storage_io.hh"
#include "storage_sync.hh"
#include "xrdcl_prepare.hh"

namespace fs = std::filesystem;

static std::string format_duration(std::chrono::steady_clock::duration duration) {
    auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    auto minutes = seconds / 60;
    seconds %= 60;
    if (minutes > 0) {
        return std::to_string(minutes) + "m " + std::to_string(seconds) + "s";
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count() % 1000;
    if (seconds > 0) {
        return std::to_string(seconds) + "." + std::to_string(ms / 100) + "s";
    }
    return std::to_string(ms) + "ms";
}

static void print_usage(const char* prog) {
    std::cerr << "Usage: " << prog
              << " <base_prefix> <base_name> <incr_prefix> <incr_name> <output_prefix> <output_name> [-f]\n"
              << "\n"
              << "Merge a full backup and an incremental backup into a new standalone full backup.\n"
              << "SquashFS and ZIP data are combined without recompressing file contents.\n"
              << "\n"
              << "Example:\n"
              << "  " << prog << " /backup/ full /backup/ incr /backup/ merged -f\n"
              << "\n"
              << "Options:\n"
              << "  -f, --force   Overwrite an existing output archive directory\n"
              << "  --remote      Stage SquashFS/metadata locally and sync with remote storage\n"
              << "  --zip-prefix=URI  ZIP volume prefix for base/incr/output (or archive.json)\n"
              << "  --authz=TOKEN     Append ?authz=TOKEN to each root:// or xrd:// ZIP open\n"
              << "  -h, --help    Show this help message\n";
}

static bool validate_archive_dir(const ArchiveLocation& location,
                                 const char* label,
                                 const ArchiveLocation* zip_loc = nullptr) {
    if (!archive_storage_exists(location, zip_loc)) {
        std::cerr << "Error: " << label << " archive is missing required files in "
                  << location.dir_path() << "\n";
        return false;
    }
    return true;
}

static fs::path fetch_sqsh_local(const ArchiveLocation& location, const fs::path& cache_dir) {
    if (location.backend == StorageBackend::Posix) {
        return capsule::namespace_sqsh_path(fs::path(location.dir_path()));
    }
    const fs::path local = cache_dir / (location.name + ".sqsh");
    if (!capsule::fetch_namespace_sqsh_file(location, local)) {
        throw std::runtime_error("failed to fetch SquashFS image from remote storage");
    }
    return local;
}

static fs::path fetch_local_artifact(const ArchiveLocation& location,
                                     const std::string& name,
                                     const fs::path& cache_dir) {
    if (location.backend == StorageBackend::Posix) {
        return fs::path(location.file_path(name));
    }
    const fs::path local = cache_dir / (location.name + "." + name);
    if (!storage_exists(location.file_path(name), location.backend)) {
        return local;
    }
    if (!storage_fetch_file(location, name, local)) {
        throw std::runtime_error("failed to fetch " + name + " from remote storage");
    }
    return local;
}

static std::optional<fs::path> read_reference_archive(const fs::path& archive_dir) {
    fs::path json_path = capsule::metadata_json_path(archive_dir);
    if (!fs::exists(json_path)) {
        return std::nullopt;
    }

    std::ifstream json_file(json_path);
    if (!json_file) {
        return std::nullopt;
    }

    std::string content((std::istreambuf_iterator<char>(json_file)),
                        std::istreambuf_iterator<char>());

    const std::string key = "\"reference_archive\": \"";
    auto pos = content.find(key);
    if (pos == std::string::npos) {
        return std::nullopt;
    }

    pos += key.size();
    auto end = content.find('"', pos);
    if (end == std::string::npos) {
        return std::nullopt;
    }

    return fs::path(content.substr(pos, end - pos));
}

static std::vector<std::string> load_deleted_paths(const fs::path& deleted_file) {
    std::vector<std::string> paths;
    if (!fs::exists(deleted_file)) {
        return paths;
    }

    std::ifstream in(deleted_file);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) {
            paths.push_back(line);
        }
    }
    return paths;
}

static bool extract_squashfs(const fs::path& sqsh_file, const fs::path& target_dir) {
    sqfs_patch_superblock_for_classic_unsquashfs(sqsh_file.c_str());
    // Leave unsquashfs output intact. A non-zero status with the message
    // discarded is what hid "File exists" when the destination was pre-created.
    std::string cmd = "unsquashfs -d '" + target_dir.string() + "' '" + sqsh_file.string() + "'";
    return std::system(cmd.c_str()) == 0;
}

static bool overlay_directory(const fs::path& src_dir, const fs::path& target_dir) {
    std::string cmd = "cp -a '" + src_dir.string() + "/.' '" + target_dir.string() + "/' > /dev/null 2>&1";
    return std::system(cmd.c_str()) == 0;
}

static void apply_deletions(const fs::path& target_dir, const std::vector<std::string>& deleted_paths) {
    size_t deleted_count = 0;
    for (const auto& line : deleted_paths) {
        fs::path delete_path = target_dir / line;
        const bool is_dir = !line.empty() && line.back() == '/';

        std::error_code ec;
        if (is_dir) {
            if (fs::remove_all(delete_path, ec) > 0) {
                ++deleted_count;
            }
        } else if (fs::remove(delete_path, ec)) {
            ++deleted_count;
        }
    }

    if (deleted_count > 0) {
        std::cout << "Removed " << deleted_count << " deleted items from merged tree.\n";
    }
}

static bool create_squashfs(const fs::path& source_dir, const fs::path& output_sqsh) {
    std::string cmd = "mksquashfs '" + source_dir.string() + "' '" + output_sqsh.string()
                    + "' -no-progress -noappend > /dev/null 2>&1";
    return std::system(cmd.c_str()) == 0;
}

static bool merge_rctime_db(const fs::path& base_db,
                            const fs::path& incr_db,
                            const fs::path& output_db) {
    std::error_code ec;
    if (fs::exists(base_db)) {
        fs::copy_file(base_db, output_db, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            std::cerr << "Failed to copy base SQLite database: " << ec.message() << "\n";
            return false;
        }
    } else if (fs::exists(incr_db)) {
        fs::copy_file(incr_db, output_db, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            std::cerr << "Failed to copy incremental SQLite database: " << ec.message() << "\n";
            return false;
        }
        return true;
    } else {
        return true;
    }

    if (!fs::exists(incr_db)) {
        return true;
    }

    sqlite3* db = nullptr;
    if (sqlite3_open(output_db.c_str(), &db) != SQLITE_OK || db == nullptr) {
        std::cerr << "Failed to open merged SQLite database: " << output_db << "\n";
        return false;
    }

    std::string escaped_path;
    escaped_path.reserve(incr_db.string().size() + 8);
    for (char c : incr_db.string()) {
        if (c == '\'') {
            escaped_path += "''";
        } else {
            escaped_path.push_back(c);
        }
    }
    const std::string attach_sql = "ATTACH '" + escaped_path + "' AS incr_db";
    char* err_msg = nullptr;
    if (sqlite3_exec(db, attach_sql.c_str(), nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to attach incremental SQLite database: "
                  << (err_msg ? err_msg : "unknown error") << "\n";
        sqlite3_free(err_msg);
        sqlite3_close(db);
        return false;
    }

    if (sqlite3_exec(db,
                     "INSERT OR REPLACE INTO main.rctime SELECT path, value FROM incr_db.rctime",
                     nullptr, nullptr, &err_msg) != SQLITE_OK) {
        std::cerr << "Failed to merge rctime metadata: "
                  << (err_msg ? err_msg : "unknown error") << "\n";
        sqlite3_free(err_msg);
        sqlite3_exec(db, "DETACH incr_db", nullptr, nullptr, nullptr);
        sqlite3_close(db);
        return false;
    }

    sqlite3_exec(db, "DETACH incr_db", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    return true;
}

static void write_archive_json(const fs::path& output_dir,
                               const fs::path& base_dir,
                               const fs::path& incr_dir,
                               const std::optional<std::string>& zip_prefix = std::nullopt) {
    const bool capsule_out = capsule::detect_layout_kind(incr_dir) == capsule::Layout::Capsule;
    const fs::path json_path =
        output_dir / (capsule_out ? fs::path(capsule::kManifestJson) : fs::path("archive.json"));
    std::ofstream json(json_path);
    if (!json) {
        std::cerr << "Warning: failed to write metadata file\n";
        return;
    }

    const auto now = std::chrono::system_clock::now();
    const std::time_t now_c = std::chrono::system_clock::to_time_t(now);
    std::tm local_tm{};
    localtime_r(&now_c, &local_tm);
    char timestamp[64];
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%S%z", &local_tm);

    json << "{\n";
    if (capsule_out) {
        json << "  \"format\": \"" << capsule::kFormatId << "\",\n"
             << "  \"namespace\": \"" << capsule::kNamespaceSqsh << "\",\n"
             << "  \"payloads\": [{\"id\": \"payload-0001\", \"path\": \""
             << capsule::kPrimaryPayload << "\"}],\n";
    }
    json << "  \"merged\": true,\n"
         << "  \"base_archive\": \"" << base_dir.string() << "\",\n"
         << "  \"incremental_archive\": \"" << incr_dir.string() << "\",\n"
         << "  \"timestamp\": \"" << timestamp << "\"";
    if (zip_prefix && !zip_prefix->empty()) {
        json << ",\n"
             << "  \"zip_prefix\": \"" << *zip_prefix << "\"";
    }
    json << "\n}\n";
}

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    bool force_mode = false;
    bool remote_mode = false;
    std::optional<std::string> zip_prefix_override;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-f" || arg == "--force") {
            force_mode = true;
        } else {
            bool authz_parse_error = false;
            bool remote_parse_error = false;
            if (parse_authz_cli_arg(arg, &authz_parse_error)) {
                if (authz_parse_error) {
                    return 1;
                }
            } else if (parse_remote_cli_arg(arg, &remote_mode, &zip_prefix_override, &remote_parse_error)) {
                if (remote_parse_error) {
                    return 1;
                }
            } else if (arg.rfind("--zip-prefix=", 0) == 0) {
            const std::string value = normalize_storage_uri(arg.substr(13));
            if (value.empty()) {
                std::cerr << "Invalid value for --zip-prefix\n";
                return 1;
            }
            if (zip_prefix_override) {
                std::cerr << "Error: remote ZIP prefix specified more than once "
                             "(use only one of --remote=URI and --zip-prefix=URI).\n";
                return 1;
            }
            zip_prefix_override = value;
        } else if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg[0] == '-') {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 1;
        } else {
            args.push_back(arg);
        }
        }
    }

    if (args.size() != 6) {
        print_usage(argv[0]);
        return 1;
    }

    if (!validate_archive_name(args[1], "Base archive name") ||
        !validate_archive_name(args[3], "Incremental archive name") ||
        !validate_archive_name(args[5], "Output archive name")) {
        return 1;
    }

    const ArchiveLocation base_loc = resolve_archive(args[0], args[1]);
    const ArchiveLocation incr_loc = resolve_archive(args[2], args[3]);
    const ArchiveLocation output_loc = resolve_archive(args[4], args[5]);
    const ArchiveLocation base_zip_loc =
        resolve_zip_location(base_loc, zip_prefix_override);
    const ArchiveLocation incr_zip_loc =
        resolve_zip_location(incr_loc, zip_prefix_override);
    const ArchiveLocation output_zip_loc =
        resolve_zip_location(output_loc, zip_prefix_override);

    if (!validate_storage_backend(base_loc.backend) ||
        !validate_storage_backend(incr_loc.backend) ||
        !validate_storage_backend(output_loc.backend) ||
        !validate_storage_backend(base_zip_loc.backend) ||
        !validate_storage_backend(incr_zip_loc.backend) ||
        !validate_storage_backend(output_zip_loc.backend)) {
        return 1;
    }

    if (!validate_remote_cli_option(base_loc, remote_mode, &base_zip_loc) ||
        !validate_remote_cli_option(incr_loc, remote_mode, &incr_zip_loc) ||
        !validate_remote_cli_option(output_loc, remote_mode, &output_zip_loc)) {
        return 1;
    }

    const bool output_remote = archive_remote_sync(output_loc, remote_mode);

    if (!validate_archive_dir(base_loc, "base", &base_zip_loc) ||
        !validate_archive_dir(incr_loc, "incremental", &incr_zip_loc)) {
        return 1;
    }

    if (archive_storage_exists(output_loc, &output_zip_loc)) {
        if (!force_mode) {
            std::cerr << "Error: Output archive already exists: " << output_loc.dir_path() << "\n";
            return 1;
        }
    }

    const auto start = std::chrono::steady_clock::now();
    const fs::path temp_root = fs::temp_directory_path() /
        ("hmerge_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path merged_sparse = temp_root / "sparse";
    const fs::path incr_overlay = temp_root / "overlay";
    const fs::path remote_cache = temp_root / "remote";

    fs::path output_work = output_remote ? temp_root / "output" : fs::path(output_loc.dir_path());

    std::error_code ec;
    fs::remove_all(temp_root, ec);
    // unsquashfs -d mkdir's its destination and exits 1 if that path already
    // exists ("File exists"). Create the parent only; sparse and overlay are
    // created by unsquashfs.
    fs::create_directories(temp_root);
    fs::create_directories(remote_cache);
    if (output_remote) {
        fs::create_directories(output_work);
    } else if (!fs::exists(output_work) && !fs::create_directories(output_work)) {
        std::cerr << "Error: Failed to create output directory: " << output_work << "\n";
        return 1;
    }

    if (auto ref = read_reference_archive(fs::path(incr_loc.dir_path()))) {
        const fs::path normalized_base = fs::path(base_loc.dir_path());
        const fs::path normalized_ref = *ref;
        if (normalized_base != normalized_ref) {
            std::cerr << "Warning: incremental archive.json references " << *ref
                      << " but base argument is " << base_loc.dir_path() << "\n";
        }
    }

    try {
        std::cout << "Extracting base squashfs image...\n";
        auto step_start = std::chrono::steady_clock::now();
        if (!extract_squashfs(fetch_sqsh_local(base_loc, remote_cache), merged_sparse)) {
            throw std::runtime_error("unsquashfs failed for base archive");
        }
        std::cout << "Done (" << format_duration(std::chrono::steady_clock::now() - step_start) << ")\n";

        std::cout << "Extracting incremental squashfs overlay...\n";
        step_start = std::chrono::steady_clock::now();
        if (!extract_squashfs(fetch_sqsh_local(incr_loc, remote_cache), incr_overlay)) {
            throw std::runtime_error("unsquashfs failed for incremental archive");
        }
        std::cout << "Done (" << format_duration(std::chrono::steady_clock::now() - step_start) << ")\n";

        std::cout << "Applying incremental overlay...\n";
        step_start = std::chrono::steady_clock::now();
        if (!overlay_directory(incr_overlay, merged_sparse)) {
            throw std::runtime_error("failed to overlay incremental sparse tree");
        }
        std::cout << "Done (" << format_duration(std::chrono::steady_clock::now() - step_start) << ")\n";

        const auto deleted_paths =
            load_deleted_paths(fetch_local_artifact(incr_loc, "archive.deleted", remote_cache));
        if (!deleted_paths.empty()) {
            std::cout << "Applying " << deleted_paths.size() << " deletions...\n";
            apply_deletions(merged_sparse, deleted_paths);
        }

        std::cout << "Creating merged squashfs image...\n";
        step_start = std::chrono::steady_clock::now();
        const bool capsule_out =
            capsule::detect_layout_kind(fs::path(incr_loc.dir_path())) == capsule::Layout::Capsule;
        const fs::path out_sqsh = output_work / (capsule_out ? fs::path(capsule::kNamespaceSqsh)
                                                               : fs::path("archive.sqsh"));
        if (!create_squashfs(merged_sparse, out_sqsh)) {
            throw std::runtime_error("mksquashfs failed for merged archive");
        }
        std::cout << "Done (" << format_duration(std::chrono::steady_clock::now() - step_start) << ")\n";

        std::cout << "Merging ZIP archives...\n";
        step_start = std::chrono::steady_clock::now();
        if (!ZipMerger::merge_archive_dirs(base_zip_loc, incr_zip_loc, output_zip_loc,
                                           deleted_paths)) {
            throw std::runtime_error("ZIP merge failed");
        }
        std::cout << "Done (" << format_duration(std::chrono::steady_clock::now() - step_start) << ")\n";

        std::cout << "Merging rctime metadata...\n";
        if (!merge_rctime_db(fetch_local_artifact(base_loc, "archive.sqlt", remote_cache),
                             fetch_local_artifact(incr_loc, "archive.sqlt", remote_cache),
                             output_work / "archive.sqlt")) {
            throw std::runtime_error("SQLite merge failed");
        }

        const std::optional<std::string> output_zip_prefix =
            (output_zip_loc.prefix != output_loc.prefix) ? std::optional(output_zip_loc.prefix)
                                                         : std::nullopt;
        write_archive_json(output_work,
                           fs::path(base_loc.dir_path()),
                           fs::path(incr_loc.dir_path()),
                           output_zip_prefix);

        if (output_remote) {
            if (!storage_publish_files(
                    output_loc, output_work,
                    archive_staged_artifact_names(
                        capsule::detect_layout_kind(fs::path(incr_loc.dir_path())) ==
                        capsule::Layout::Capsule))) {
                throw std::runtime_error("failed to upload merged archive to remote storage");
            }
        }

        fs::remove_all(temp_root, ec);
        const auto total = std::chrono::steady_clock::now() - start;
        std::cout << "Merge completed successfully (" << format_duration(total) << ")\n";
        std::cout << "Output: " << output_loc.dir_path() << "\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        fs::remove_all(temp_root, ec);
        return 1;
    }
}
