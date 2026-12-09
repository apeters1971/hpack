#pragma once

#include "archive_paths.hh"
#include "storage_backend.hh"

#include <filesystem>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

using ZipRewriteProgressFn =
    std::function<void(size_t done, size_t total, const std::string& path, uint64_t bytes)>;

class ZipMerger {
public:
    static bool merge_archives(const std::string& base_zip,
                               const std::string& incr_zip,
                               const std::string& output_zip,
                               const std::vector<std::string>& deleted_paths,
                               StorageBackend backend = StorageBackend::Posix);

    static bool merge_archive_dirs(const ArchiveLocation& base,
                                   const ArchiveLocation& incr,
                                   const ArchiveLocation& output,
                                   const std::vector<std::string>& deleted_paths);

    // Copy ZIP entries without recompression, omitting paths in skip_paths.
    static bool deduplicate_volumes(const ArchiveLocation& zip_loc,
                                    const std::unordered_set<std::string>& skip_paths,
                                    const std::string& output_zip,
                                    StorageBackend output_backend = StorageBackend::Posix,
                                    const ZipRewriteProgressFn& progress = {});

    // Rewrite archive ZIP volumes in place, collapsing to archive.zip when needed.
    static bool deduplicate_archive(const ArchiveLocation& zip_loc,
                                    const std::unordered_set<std::string>& skip_paths,
                                    const std::filesystem::path& local_output_zip,
                                    const ZipRewriteProgressFn& progress = {});
};
