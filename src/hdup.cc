/************************************************************************
 * HPACK - CERN Filesystem Backup Tool
 * Copyright (C) 2025 CERN/Switzerland
 ************************************************************************/

/**
 * hdup - Measure deduplication potential within an hpack archive.
 *
 * Scans ZIP and SquashFS payload, fingerprints content with XXHash64, and
 * reports duplicate paths and how many bytes could be reclaimed. Pass --apply to
 * rewrite the archive with hardlinks and without duplicate ZIP entries.
 */

#include "archive_paths.hh"
#include "content_hash.hh"
#include "hdup_apply.hh"
#include "hdup_common.hh"
#include "hdup_progress.hh"
#include "hdup_sqfs.h"
#include "storage_io.hh"
#include "storage_sync.hh"
#include "xrdcl_prepare.hh"
#include "zip_volumes.hh"

#include <atomic>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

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

static std::string format_byte_size(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int unit = 0;
    double size = static_cast<double>(bytes);
    while (size >= 1024.0 && unit < 4) {
        size /= 1024.0;
        ++unit;
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2) << size << " " << units[unit];
    if (unit > 0) {
        oss << " (" << bytes << " B)";
    }
    return oss.str();
}

static void print_usage(const char* prog) {
    std::cerr
        << "Usage: " << prog << " <archive_prefix> <archive_name> [options]\n"
        << "\n"
        << "Measure how much content in an hpack archive could be deduplicated.\n"
        << "The archive is read only; nothing is rewritten unless --apply is used.\n"
        << "\n"
        << "Arguments:\n"
        << "  archive_prefix   Directory where archives are stored (e.g. /backup/)\n"
        << "  archive_name     Archive name (e.g. myarchive)\n"
        << "\n"
        << "Options:\n"
        << "  --min-size=N     Override min_size for measure/analysis (default: archive.json)\n"
        << "  -j, --jobs=N     Parallel workers for ZIP hashing (default: hardware concurrency)\n"
        << "  -v, --verbose    List duplicate ZIP and SquashFS paths\n"
        << "  --apply          Rewrite archive: SquashFS hardlinks + drop duplicate ZIP entries\n"
        << "  --remote         Fetch SquashFS locally for remote archive prefixes\n"
        << "  --authz=TOKEN    Append ?authz=TOKEN to each root:// or xrd:// ZIP open\n"
        << "  -h, --help       Show this help message\n"
        << "\n"
        << "Exit status: 0 if reclaimable volume is below 10%, 1 if deduplication is recommended\n"
        << "             (>=10% of scanned payload) or on error.\n"
        << "\n"
        << "Example:\n"
        << "  " << prog << " /backup/ myarchive --min-size=4096\n";
}

static const char* store_name(ContentStore store) {
    return store == ContentStore::Zip ? "zip" : "squashfs";
}

static size_t hash_zip_members(const ZipVolumeSet& zip, DedupCatalog& catalog, unsigned jobs,
                               HdupProgress* progress) {
    std::atomic<size_t> duplicates{0};

    const size_t hashed = zip.hash_all_entries_parallel(
        [&](const std::string& path, ContentKey key) -> bool {
            if (progress != nullptr) {
                progress->note(key.size, path);
            }
            if (catalog.note(key, path, ContentStore::Zip).has_value()) {
                duplicates.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        },
        jobs);

    if (hashed != zip.entry_count()) {
        std::cerr << "Warning: hashed " << hashed << " ZIP entries, expected "
                  << zip.entry_count() << "\n";
    }

    return duplicates.load();
}

struct SqfsHashContext {
    DedupCatalog* catalog = nullptr;
    std::atomic<size_t>* duplicates = nullptr;
    std::atomic<size_t>* hashed_files = nullptr;
    HdupProgress* progress = nullptr;
};

static int sqfs_hash_callback(void* user, const char* path, uint64_t size, uint64_t xxh64) {
    auto* ctx = static_cast<SqfsHashContext*>(user);
    ctx->hashed_files->fetch_add(1, std::memory_order_relaxed);
    if (ctx->progress != nullptr) {
        ctx->progress->note(size, path);
    }
    ContentKey key{xxh64, size};
    if (ctx->catalog->note(key, path, ContentStore::Squashfs).has_value()) {
        ctx->duplicates->fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}

static size_t count_aliases(const std::vector<DedupAlias>& aliases,
                            std::optional<ContentStore> store = std::nullopt) {
    size_t count = 0;
    for (const auto& alias : aliases) {
        if (store && alias.store != *store) {
            continue;
        }
        ++count;
    }
    return count;
}

struct StoreDuplicateStats {
    size_t duplicate_files = 0;
    uint64_t duplicate_bytes = 0;
};

static StoreDuplicateStats store_duplicate_stats(const std::vector<DedupAlias>& aliases,
                                                 ContentStore store) {
    StoreDuplicateStats stats;

    for (const auto& alias : aliases) {
        if (alias.store != store) {
            continue;
        }
        stats.duplicate_files++;
        stats.duplicate_bytes += alias.key.size;
    }

    return stats;
}

static std::string format_count(size_t value) {
    const std::string digits = std::to_string(value);
    std::string out;
    out.reserve(digits.size() + digits.size() / 3);

    const size_t first_group = digits.size() % 3;
    size_t i = 0;
    if (first_group > 0) {
        out.append(digits, 0, first_group);
        i = first_group;
        if (i < digits.size()) {
            out += ',';
        }
    }
    while (i < digits.size()) {
        out.append(digits, i, 3);
        i += 3;
        if (i < digits.size()) {
            out += ',';
        }
    }
    return out;
}

struct StoreScanTotals {
    size_t zip_files_scanned = 0;
    uint64_t zip_bytes_scanned = 0;
    size_t sqfs_files_scanned = 0;
    uint64_t sqfs_bytes_scanned = 0;
};

static constexpr double kDeduplicationRecommendThresholdPct = 10.0;

static double reclaim_volume_percent(uint64_t reclaimable, uint64_t scanned) {
    if (scanned == 0) {
        return 0.0;
    }
    return 100.0 * static_cast<double>(reclaimable) / static_cast<double>(scanned);
}

static std::string format_reclaim_percent_value(double pct) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1) << pct << "%";
    return oss.str();
}

static std::string format_reclaim_percent(uint64_t reclaimable, uint64_t scanned) {
    if (scanned == 0) {
        return "n/a";
    }
    return format_reclaim_percent_value(reclaim_volume_percent(reclaimable, scanned));
}

static bool print_deduplication_summary(const std::vector<DedupAlias>& aliases,
                                        const StoreScanTotals& scanned) {
    const StoreDuplicateStats zip_stats = store_duplicate_stats(aliases, ContentStore::Zip);
    const StoreDuplicateStats sqfs_stats = store_duplicate_stats(aliases, ContentStore::Squashfs);
    const uint64_t total_dup_bytes = zip_stats.duplicate_bytes + sqfs_stats.duplicate_bytes;
    const size_t total_dup_files = zip_stats.duplicate_files + sqfs_stats.duplicate_files;
    const size_t total_files_scanned =
        scanned.zip_files_scanned + scanned.sqfs_files_scanned;
    const uint64_t total_bytes_scanned =
        scanned.zip_bytes_scanned + scanned.sqfs_bytes_scanned;

    std::cout << "\nDeduplication estimate (measure-only; archive unchanged)\n\n";

    if (aliases.empty()) {
        std::cout << "  No duplicate content found.\n";
        return false;
    }

    constexpr int k_store_width = 12;
    constexpr int k_files_width = 12;
    constexpr int k_pct_width = 9;
    constexpr int k_size_width = 12;

    const auto print_row = [&](const char* store, size_t dup_files, size_t file_denominator,
                               uint64_t dup_bytes, uint64_t byte_denominator, bool total) {
        const std::string file_pct = format_reclaim_percent(dup_files, file_denominator);
        const std::string volume_pct = format_reclaim_percent(dup_bytes, byte_denominator);
        std::cout << "  " << std::left << std::setw(k_store_width) << store << "  "
                  << std::right << std::setw(k_files_width) << format_count(dup_files) << "  "
                  << std::setw(k_pct_width) << file_pct << "  "
                  << std::setw(k_size_width) << hdup_format_byte_size_compact(dup_bytes) << "  "
                  << std::setw(k_pct_width) << volume_pct;
        if (total) {
            std::cout << "  (" << dup_bytes << " B of " << byte_denominator << " B)";
        }
        std::cout << "\n";
    };

    std::cout << "  " << std::left << std::setw(k_store_width) << "Store" << "  "
              << std::right << std::setw(k_files_width) << "Duplicates" << "  "
              << std::setw(k_pct_width) << "% files" << "  "
              << std::setw(k_size_width) << "Reclaimable" << "  "
              << std::setw(k_pct_width) << "% volume" << "\n";
    std::cout << "  " << std::string(k_store_width, '-') << "  "
              << std::string(k_files_width, '-') << "  "
              << std::string(k_pct_width, '-') << "  "
              << std::string(k_size_width, '-') << "  "
              << std::string(k_pct_width, '-') << "\n";

    print_row("ZIP", zip_stats.duplicate_files, scanned.zip_files_scanned,
              zip_stats.duplicate_bytes, scanned.zip_bytes_scanned, false);
    if (scanned.sqfs_files_scanned > 0 || sqfs_stats.duplicate_files > 0) {
        print_row("SquashFS", sqfs_stats.duplicate_files, scanned.sqfs_files_scanned,
                  sqfs_stats.duplicate_bytes, scanned.sqfs_bytes_scanned, false);
    }

    std::cout << "  " << std::string(k_store_width, '-') << "  "
              << std::string(k_files_width, '-') << "  "
              << std::string(k_pct_width, '-') << "  "
              << std::string(k_size_width, '-') << "  "
              << std::string(k_pct_width, '-') << "\n";
    const double total_volume_pct =
        reclaim_volume_percent(total_dup_bytes, total_bytes_scanned);
    print_row("Total", total_dup_files, total_files_scanned, total_dup_bytes,
              total_bytes_scanned, true);

    const bool recommend = total_volume_pct >= kDeduplicationRecommendThresholdPct;
    if (recommend) {
        std::cout << "\nRecommendation: deduplicate — reclaimable payload is " << std::fixed
                  << std::setprecision(1) << total_volume_pct << "% of scanned archive volume ("
                  << format_byte_size(total_dup_bytes) << " of "
                  << format_byte_size(total_bytes_scanned) << ").\n";
    }
    return recommend;
}

static void print_aliases(const std::vector<DedupAlias>& aliases, ContentStore store) {
    const size_t count = count_aliases(aliases, store);
    if (count == 0) {
        return;
    }

    std::cout << "Duplicate " << store_name(store) << " paths (" << count << "):\n";
    for (const auto& alias : aliases) {
        if (alias.store != store) {
            continue;
        }
        std::cout << "  " << alias.path << " -> " << alias.canonical_path << " ("
                  << format_byte_size(alias.key.size) << ")\n";
    }
}

static void print_verbose_aliases(const std::vector<DedupAlias>& aliases) {
    print_aliases(aliases, ContentStore::Zip);
    print_aliases(aliases, ContentStore::Squashfs);
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    std::string archive_prefix;
    std::string archive_name;
    std::optional<uint64_t> min_size_override;
    unsigned jobs = std::max(1u, std::thread::hardware_concurrency());
    bool apply = false;
    bool remote_mode = false;
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "-v" || arg == "--verbose") {
            verbose = true;
            continue;
        }
        if (arg == "--apply") {
            apply = true;
            continue;
        }
        bool authz_parse_error = false;
        if (parse_authz_cli_arg(arg, &authz_parse_error)) {
            if (authz_parse_error) {
                return 1;
            }
            continue;
        }
        if (arg == "--remote") {
            remote_mode = true;
        } else if (arg.rfind("--remote=", 0) == 0) {
            bool remote_parse_error = false;
            if (parse_remote_cli_arg(arg, &remote_mode, nullptr, &remote_parse_error)) {
                if (remote_parse_error) {
                    return 1;
                }
            }
        } else if (arg.rfind("--min-size=", 0) == 0) {
            uint64_t parsed = 0;
            if (!parse_byte_size(arg.substr(11), parsed)) {
                std::cerr << "Invalid --min-size value: " << arg << "\n";
                return 1;
            }
            min_size_override = parsed;
            continue;
        }
        if (arg.rfind("-j=", 0) == 0 || arg.rfind("--jobs=", 0) == 0) {
            const size_t eq = arg.find('=');
            try {
                jobs = static_cast<unsigned>(std::stoul(arg.substr(eq + 1)));
            } catch (...) {
                std::cerr << "Invalid jobs value: " << arg << "\n";
                return 1;
            }
            continue;
        }
        if (archive_prefix.empty()) {
            archive_prefix = arg;
        } else if (archive_name.empty()) {
            archive_name = arg;
        } else {
            std::cerr << "Unexpected argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    if (archive_prefix.empty() || archive_name.empty()) {
        std::cerr << "Error: archive_prefix and archive_name are required.\n";
        print_usage(argv[0]);
        return 1;
    }

    if (!validate_archive_name(archive_name)) {
        return 1;
    }

    const ArchiveLocation archive_loc = resolve_archive(archive_prefix, archive_name);
    const ArchiveLocation zip_loc = resolve_zip_location(archive_loc);
    if (!validate_storage_backend(archive_loc.backend)) {
        return 1;
    }
    if (!validate_remote_cli_option(archive_loc, remote_mode)) {
        return 1;
    }
    if (!archive_storage_exists(archive_loc, &zip_loc)) {
        std::cerr << "Error: archive is missing required files in " << archive_loc.dir_path()
                  << "\n";
        return 1;
    }

    uint64_t measure_min_size_bytes = 0;
    if (min_size_override) {
        measure_min_size_bytes = *min_size_override;
    } else if (auto from_json =
                   read_archive_json_uint64(fs::path(archive_loc.dir_path()), "min_size_bytes")) {
        measure_min_size_bytes = *from_json;
    }

    uint64_t archive_min_size_bytes = 0;
    if (auto from_json =
            read_archive_json_uint64(fs::path(archive_loc.dir_path()), "min_size_bytes")) {
        archive_min_size_bytes = *from_json;
    }

    DedupCatalog catalog;
    StoreScanTotals scanned;

    std::cout << "Measuring deduplication potential for " << archive_loc.dir_path()
              << " (min_size=" << measure_min_size_bytes << ", jobs=" << jobs << ")\n";
    if (apply) {
        std::cout << "Apply mode: archive will be rewritten after analysis.\n";
        if (min_size_override && *min_size_override != archive_min_size_bytes) {
            std::cout << "Note: --min-size applies to measure only; apply uses archive.json "
                         "min_size_bytes="
                      << archive_min_size_bytes << ".\n";
        }
    } else {
        std::cout << "Measure-only mode; pass --apply to rewrite the archive.\n";
    }

    size_t zip_duplicates = 0;
    try {
        const auto zip_start = std::chrono::steady_clock::now();
        ZipVolumeSet zip(zip_loc);
        const size_t zip_entry_count = zip.entry_count();
        HdupProgress zip_progress("ZIP", zip_entry_count, "scanned");
        zip_progress.start();
        zip_duplicates = hash_zip_members(zip, catalog, jobs, &zip_progress);
        zip_progress.stop();
        scanned.zip_files_scanned = zip_progress.files_done();
        scanned.zip_bytes_scanned = zip_progress.bytes_done();
        const auto zip_duration = std::chrono::steady_clock::now() - zip_start;
        std::cout << "ZIP: hashed " << zip_entry_count << " entries, found "
                  << zip_duplicates << " duplicate(s) (" << format_duration(zip_duration) << ")\n";
    } catch (const std::exception& e) {
        std::cerr << "Error reading ZIP archive: " << e.what() << "\n";
        return 1;
    }

#ifndef HAVE_SQUASHFS_NG
    std::cerr << "Warning: built without squashfs-tools-ng; skipping SquashFS analysis.\n";
#else
    fs::path sqsh_path = capsule::namespace_sqsh_path(fs::path(archive_loc.dir_path()));
    fs::path remote_cache;
    if (archive_remote_sync(archive_loc, remote_mode)) {
        char tmpl[] = "/tmp/hdup_sqsh_XXXXXX";
        char* cache = mkdtemp(tmpl);
        if (cache == nullptr) {
            std::cerr << "Failed to create temp cache for remote SquashFS\n";
            return 1;
        }
        remote_cache = fs::path(cache);
        sqsh_path = remote_cache / "namespace.sqsh";
        if (!capsule::fetch_namespace_sqsh_file(archive_loc, sqsh_path)) {
            std::cerr << "Failed to fetch SquashFS image\n";
            fs::remove_all(remote_cache);
            return 1;
        }
    }

    SqfsHashContext ctx{&catalog};
    std::atomic<size_t> sqfs_duplicates{0};
    std::atomic<size_t> sqfs_hashed_files{0};
    ctx.duplicates = &sqfs_duplicates;
    ctx.hashed_files = &sqfs_hashed_files;

    HdupProgress sqfs_progress("SquashFS", 0, "scanned");
    sqfs_progress.start();
    ctx.progress = &sqfs_progress;

    const auto sqfs_start = std::chrono::steady_clock::now();
    const int sqfs_ret =
        hdup_sqfs_hash_files(sqsh_path.c_str(), measure_min_size_bytes, sqfs_hash_callback, &ctx);
    sqfs_progress.stop();
    scanned.sqfs_files_scanned = sqfs_progress.files_done();
    scanned.sqfs_bytes_scanned = sqfs_progress.bytes_done();
    const auto sqfs_duration = std::chrono::steady_clock::now() - sqfs_start;

    if (!remote_cache.empty()) {
        fs::remove_all(remote_cache);
    }

    if (sqfs_ret != 0) {
        std::cerr << "Error hashing SquashFS image (code " << sqfs_ret << ")\n";
        return 1;
    }

    std::cout << "SquashFS: hashed " << sqfs_hashed_files.load() << " payload file(s), found "
              << sqfs_duplicates.load() << " duplicate(s) (" << format_duration(sqfs_duration)
              << ")\n";
    std::cout << "Note: SquashFS entries with size >= min_size are sparse placeholders and are "
                 "skipped.\n";
#endif

    const auto aliases = catalog.aliases();
    if (verbose) {
        print_verbose_aliases(aliases);
    }
    const bool recommend_deduplication = print_deduplication_summary(aliases, scanned);

    if (apply) {
        if (!hdup_apply_deduplication(archive_loc, zip_loc, aliases, archive_min_size_bytes,
                                      remote_mode)) {
            return 1;
        }
        return 0;
    }

    return recommend_deduplication ? 1 : 0;
}
