#pragma once

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

// Cache root: RPACK_SERVER_CACHE, else $HPACK_TMPDIR/rpack-server, else defaults.
fs::path server_cache_root();

// Max cache size from RPACK_SERVER_CACHE_MAX (default 10G). 0 means unlimited.
uint64_t server_cache_max_bytes();
void server_cache_set_max_bytes(uint64_t bytes);

bool server_cache_parse_byte_size(const std::string& value, uint64_t& out);

struct VersionCacheFingerprint {
    uint64_t zip_size = 0;
    uint64_t zip_mtime_ns = 0;
};

fs::path cache_entry_lock_path(const fs::path& cache_file_path);
fs::path cache_lru_lock_path();
fs::path cache_version_lock_path(const fs::path& cache_version_dir);

bool read_version_cache_fingerprint(const fs::path& cache_version_dir,
                                    VersionCacheFingerprint& out);

// Validate cached extracts against archive.zip; invalidate entire version on mismatch.
bool ensure_version_cache_valid(const fs::path& version_dir,
                                const fs::path& cache_version_dir,
                                const std::string& cache_version_key,
                                VersionCacheFingerprint* fingerprint_out = nullptr);

// Register a newly extracted file and evict LRU entries until under quota.
void cache_on_file_created(const fs::path& cache_rel_path, uint64_t size);

// Update LRU access time for a cached file.
void cache_on_file_accessed(const fs::path& cache_rel_path);

int cache_clean_all();
int cache_clean_prefix(const fs::path& prefix_rel);
void cache_print_status(std::ostream& out);
