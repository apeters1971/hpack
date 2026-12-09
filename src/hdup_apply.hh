#pragma once

#include "archive_paths.hh"
#include "hdup_common.hh"

#include <cstdint>
#include <vector>

// min_size_bytes is the archive's min_size_bytes from archive.json.
bool hdup_apply_deduplication(const ArchiveLocation& archive_loc,
                              const ArchiveLocation& zip_loc,
                              const std::vector<DedupAlias>& aliases,
                              uint64_t min_size_bytes,
                              bool remote_mode);
