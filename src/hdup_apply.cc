#include "hdup_apply.hh"
#include "hdup_common.hh"
#include "hdup_progress.hh"

#include "capsule_format.hh"
#include "storage_io.hh"
#include "storage_sync.hh"
#include "zip_merger.hh"

#ifdef HAVE_SQUASHFS_NG
#include "hdup_sqfs.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace {

static std::string format_duration(std::chrono::steady_clock::duration duration) {
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    const auto minutes = seconds / 60;
    if (minutes > 0) {
        return std::to_string(minutes) + "m " + std::to_string(seconds % 60) + "s";
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
    if (seconds > 0) {
        return std::to_string(seconds) + "s";
    }
    return std::to_string(ms) + "ms";
}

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

static bool install_sqsh(const ArchiveLocation& archive_loc,
                         const fs::path& new_sqsh,
                         bool remote_mode) {
    const capsule::ResolvedLayout layout =
        capsule::detect_layout(fs::path(archive_loc.dir_path()));
    const std::string& sqsh_name = layout.namespace_relpath;
    const fs::path dest = fs::path(archive_loc.file_path(sqsh_name));
    if (archive_remote_sync(archive_loc, remote_mode)) {
        return storage_publish_files(archive_loc, new_sqsh.parent_path(), {sqsh_name});
    }

    std::error_code ec;
    const fs::path backup = dest.string() + ".hdup-bak";
    fs::remove(backup, ec);
    fs::rename(dest, backup, ec);
    fs::copy_file(new_sqsh, dest, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::cerr << "Error: failed to install deduplicated SquashFS image: " << ec.message()
                  << "\n";
        fs::rename(backup, dest, ec);
        return false;
    }
    fs::remove(backup, ec);
    return true;
}

static size_t count_sqfs_hardlink_candidates(const std::vector<DedupAlias>& aliases) {
    size_t count = 0;
    for (const auto& alias : aliases) {
        if (alias.store == ContentStore::Squashfs && alias.path != alias.canonical_path) {
            ++count;
        }
    }
    return count;
}

static std::unordered_set<std::string> zip_alias_paths(const std::vector<DedupAlias>& aliases) {
    std::unordered_set<std::string> paths;
    for (const auto& alias : aliases) {
        if (alias.store == ContentStore::Zip && alias.path != alias.canonical_path) {
            paths.insert(alias.path);
        }
    }
    return paths;
}

}  // namespace

bool hdup_apply_deduplication(const ArchiveLocation& archive_loc,
                              const ArchiveLocation& zip_loc,
                              const std::vector<DedupAlias>& aliases,
                              uint64_t min_size_bytes,
                              bool remote_mode) {
    if (aliases.empty()) {
        std::cout << "No duplicate content to apply.\n";
        return true;
    }

    if (!validate_remote_cli_option(archive_loc, remote_mode)) {
        return false;
    }

    const auto start = std::chrono::steady_clock::now();
    const fs::path temp_root =
        fs::temp_directory_path() /
        ("hdup_apply_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path remote_cache = temp_root / "remote";
    const fs::path work = temp_root / "work";

    std::error_code ec;
    fs::remove_all(temp_root, ec);
    fs::create_directories(temp_root);
    fs::create_directories(remote_cache);
    fs::create_directories(work);

    try {
#ifndef HAVE_SQUASHFS_NG
        const size_t sqfs_alias_count =
            std::count_if(aliases.begin(), aliases.end(), [](const DedupAlias& alias) {
                return alias.store == ContentStore::Squashfs;
            });
        if (sqfs_alias_count > 0) {
            std::cerr << "Error: SquashFS deduplication requires a build with squashfs-tools-ng.\n";
            return false;
        }
#else
        const size_t sqfs_hardlinks = count_sqfs_hardlink_candidates(aliases);
        if (sqfs_hardlinks > 0) {
            std::cout << "Rewriting SquashFS with " << sqfs_hardlinks
                      << " hardlink(s) to canonical paths...\n";
            auto step_start = std::chrono::steady_clock::now();

            const fs::path sqsh_source = fetch_sqsh_local(archive_loc, remote_cache);
            const fs::path new_sqsh = work / "archive.sqsh";

            struct OwnedHardlinkSpec {
                std::string alias_path;
                std::string canonical_path;
            };
            std::vector<OwnedHardlinkSpec> resolve_owned;
            std::vector<OwnedHardlinkSpec> link_owned;
            resolve_owned.reserve(aliases.size());
            link_owned.reserve(sqfs_hardlinks);
            for (const auto& alias : aliases) {
                if (alias.store != ContentStore::Squashfs) {
                    continue;
                }
                resolve_owned.push_back({alias.path, alias.canonical_path});
                if (alias.path != alias.canonical_path) {
                    link_owned.push_back({alias.path, alias.canonical_path});
                }
            }

            std::vector<hdup_sqfs_hardlink_spec> resolve_specs;
            resolve_specs.reserve(resolve_owned.size());
            for (const auto& entry : resolve_owned) {
                resolve_specs.push_back(
                    hdup_sqfs_hardlink_spec{entry.alias_path.c_str(), entry.canonical_path.c_str()});
            }

            std::vector<hdup_sqfs_hardlink_spec> link_specs;
            link_specs.reserve(link_owned.size());
            for (const auto& entry : link_owned) {
                link_specs.push_back(
                    hdup_sqfs_hardlink_spec{entry.alias_path.c_str(), entry.canonical_path.c_str()});
            }

            unsigned int threads = std::thread::hardware_concurrency();
            if (threads == 0) {
                threads = 4;
            }
            const int zstd_level = 3;

            HdupProgress sqfs_progress("SquashFS rewrite", 0, "packed");
            sqfs_progress.start();
            struct SqfsRewriteProgressCtx {
                HdupProgress* progress = nullptr;
            } progress_ctx{&sqfs_progress};
            const auto sqfs_pack_progress = +[](size_t done, size_t total, void* user) {
                auto* ctx = static_cast<SqfsRewriteProgressCtx*>(user);
                if (ctx->progress != nullptr) {
                    ctx->progress->update(done, total);
                }
            };

            size_t linked_files = 0;
            const int rewrite_ret = hdup_sqfs_rewrite(
                sqsh_source.c_str(), new_sqsh.c_str(), min_size_bytes, link_specs.data(),
                link_specs.size(), resolve_specs.data(), resolve_specs.size(), threads,
                zstd_level, sqfs_pack_progress, &progress_ctx, &linked_files);
            sqfs_progress.stop();
            if (rewrite_ret != 0) {
                throw std::runtime_error("SquashFS rewrite failed");
            }

            if (!install_sqsh(archive_loc, new_sqsh, remote_mode)) {
                throw std::runtime_error("failed to install deduplicated SquashFS image");
            }

            std::cout << "SquashFS rewrite done (" << linked_files << " hardlink(s), "
                      << format_duration(std::chrono::steady_clock::now() - step_start) << ")\n";
        } else {
            const size_t same_path_sqfs_aliases =
                std::count_if(aliases.begin(), aliases.end(), [](const DedupAlias& alias) {
                    return alias.store == ContentStore::Squashfs;
                });
            if (same_path_sqfs_aliases > 0) {
                std::cout << "Skipping SquashFS rewrite: " << same_path_sqfs_aliases
                          << " duplicate(s) use the same path as their canonical ZIP entry.\n";
            }
        }
#endif

        const auto zip_skip = zip_alias_paths(aliases);
        if (!zip_skip.empty()) {
            std::cout << "Rewriting ZIP without " << zip_skip.size()
                      << " duplicate entr" << (zip_skip.size() == 1 ? "y" : "ies") << "...\n";
            auto step_start = std::chrono::steady_clock::now();
            const fs::path local_zip = work / "archive.zip";

            HdupProgress zip_progress("ZIP rewrite", 0, "copied");
            zip_progress.start();
            const ZipRewriteProgressFn zip_rewrite_progress =
                [&zip_progress](size_t done, size_t total, const std::string& path, uint64_t bytes) {
                    zip_progress.update(done, total, path, bytes);
                };
            if (!ZipMerger::deduplicate_archive(zip_loc, zip_skip, local_zip, zip_rewrite_progress)) {
                zip_progress.stop();
                throw std::runtime_error("ZIP deduplication failed");
            }
            zip_progress.stop();
            std::cout << "ZIP rewrite done ("
                      << format_duration(std::chrono::steady_clock::now() - step_start) << ")\n";
        } else {
            std::cout << "No duplicate ZIP entries to remove.\n";
        }

        fs::remove_all(temp_root, ec);
        std::cout << "Deduplication applied successfully ("
                  << format_duration(std::chrono::steady_clock::now() - start) << ")\n";
        return true;
    } catch (const std::exception& e) {
        std::cerr << "Error applying deduplication: " << e.what() << "\n";
        fs::remove_all(temp_root, ec);
        return false;
    }
}
