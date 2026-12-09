#include "hpurge_apply.hh"

#include "capsule_format.hh"
#include "hdup_sqfs.h"
#include "storage_io.hh"
#include "storage_sync.hh"
#include "zip_merger.hh"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <sqlite3.h>
#include <thread>

namespace fs = std::filesystem;

namespace {

static fs::path fetch_sqsh_local(const ArchiveLocation& location, const fs::path& cache_dir) {
    if (location.backend == StorageBackend::Posix) {
        const fs::path sqsh = capsule::namespace_sqsh_path(fs::path(location.dir_path()));
        if (!fs::exists(sqsh)) {
            throw std::runtime_error("SquashFS image not found: " + sqsh.string());
        }
        return sqsh;
    }
    const fs::path local = cache_dir / capsule::kNamespaceSqsh;
    if (!capsule::fetch_namespace_sqsh_file(location, local)) {
        throw std::runtime_error("failed to fetch SquashFS image from remote storage");
    }
    return local;
}

static bool install_sqsh(const ArchiveLocation& archive_loc, const fs::path& new_sqsh,
                         bool remote_mode) {
    const capsule::ResolvedLayout layout =
        capsule::detect_layout(fs::path(archive_loc.dir_path()));
    const std::string& sqsh_name = layout.namespace_relpath;
    const fs::path dest = fs::path(archive_loc.file_path(sqsh_name));
    if (archive_remote_sync(archive_loc, remote_mode)) {
        return storage_publish_files(archive_loc, new_sqsh.parent_path(), {sqsh_name});
    }

    std::error_code ec;
    const fs::path backup = dest.string() + ".hpurge-bak";
    fs::remove(backup, ec);
    fs::rename(dest, backup, ec);
    fs::copy_file(new_sqsh, dest, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::cerr << "Error: failed to install purged SquashFS image: " << ec.message() << "\n";
        fs::rename(backup, dest, ec);
        return false;
    }
    fs::remove(backup, ec);
    return true;
}

static void purge_rctime_paths(const fs::path& db_path,
                               const std::unordered_set<std::string>& purge_paths) {
    if (!fs::exists(db_path)) {
        return;
    }

    sqlite3* db = nullptr;
    if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
        throw std::runtime_error("failed to open archive.sqlt");
    }

    const char* sql = "DELETE FROM rctime WHERE path = ? OR path LIKE ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        throw std::runtime_error("failed to prepare rctime purge statement");
    }

    for (const auto& path : purge_paths) {
        const std::string like_prefix = path + "/%";
        sqlite3_bind_text(stmt, 1, path.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, like_prefix.c_str(), -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);
}

}  // namespace

bool hpurge_apply(const ArchiveLocation& archive_loc,
                  const ArchiveLocation& zip_loc,
                  const std::unordered_set<std::string>& purge_paths,
                  uint64_t min_size_bytes,
                  bool remote_mode) {
    if (purge_paths.empty()) {
        std::cout << "Nothing to purge.\n";
        return true;
    }

    if (!validate_remote_cli_option(archive_loc, remote_mode)) {
        return false;
    }

    const fs::path temp_root =
        fs::temp_directory_path() /
        ("hpurge_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path remote_cache = temp_root / "remote";
    const fs::path work = temp_root / "work";

    std::error_code ec;
    fs::remove_all(temp_root, ec);
    fs::create_directories(remote_cache);
    fs::create_directories(work);

    try {
#ifndef HAVE_SQUASHFS_NG
        std::cerr << "Error: SquashFS purge requires a build with squashfs-tools-ng.\n";
        return false;
#else
        std::cout << "Rewriting SquashFS without purged path(s)...\n";
        const fs::path sqsh_source = fetch_sqsh_local(archive_loc, remote_cache);
        const fs::path new_sqsh = work / "archive.sqsh";

        std::vector<const char*> omit_cstrs;
        omit_cstrs.reserve(purge_paths.size());
        for (const auto& path : purge_paths) {
            omit_cstrs.push_back(path.c_str());
        }

        unsigned int threads = std::thread::hardware_concurrency();
        if (threads == 0) {
            threads = 4;
        }

        size_t sqsh_removed = 0;
        const int sqfs_ret = hdup_sqfs_omit_paths(
            sqsh_source.c_str(), new_sqsh.c_str(), min_size_bytes, omit_cstrs.data(),
            omit_cstrs.size(), threads, 3, nullptr, nullptr, &sqsh_removed);
        if (sqfs_ret != 0) {
            throw std::runtime_error("SquashFS rewrite failed");
        }
        std::cout << "Removed " << sqsh_removed << " SquashFS path(s).\n";

        if (!install_sqsh(archive_loc, new_sqsh, remote_mode)) {
            return false;
        }
#endif

        std::cout << "Rewriting ZIP without " << purge_paths.size() << " path(s)...\n";
        const fs::path new_zip = work / "archive.zip";
        if (!ZipMerger::deduplicate_archive(zip_loc, purge_paths, new_zip)) {
            throw std::runtime_error("ZIP rewrite failed");
        }

        purge_rctime_paths(fs::path(archive_loc.file_path("archive.sqlt")), purge_paths);
        fs::remove_all(temp_root, ec);
        std::cout << "Purge complete.\n";
        return true;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        fs::remove_all(temp_root, ec);
        return false;
    }
}
