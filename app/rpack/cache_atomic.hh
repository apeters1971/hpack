#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace fs = std::filesystem;

// Advisory flock lock file; safe across processes and NFS hosts.
class CacheFileLock {
public:
    explicit CacheFileLock(const fs::path& lock_path, bool block = true);
    ~CacheFileLock();

    CacheFileLock(const CacheFileLock&) = delete;
    CacheFileLock& operator=(const CacheFileLock&) = delete;

    explicit operator bool() const { return locked_; }

private:
    int fd_ = -1;
    bool locked_ = false;
};

// Temp file in the same directory as final_path (required for atomic rename).
fs::path unique_temp_path(const fs::path& final_path);

// rename(temp, final); if final already exists, drop temp and succeed.
bool atomic_publish_file(const fs::path& temp_path, const fs::path& final_path);

bool atomic_write_text(const fs::path& final_path, const std::string& content);

void fsync_parent_path(const fs::path& file_path);
