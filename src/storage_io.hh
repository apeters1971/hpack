#pragma once

#include "storage_backend.hh"

#include <string>
#include <vector>

// For XRootD paths, issue prepare and wait when Stat reports Offline (tape).
// No-op for other backends. Call before read access to remote archive files.
bool storage_ensure_online(const std::string& path, StorageBackend backend);

bool storage_exists(const std::string& path, StorageBackend backend);
bool storage_remove(const std::string& path, StorageBackend backend);
bool storage_read_text(const std::string& path, StorageBackend backend, std::string& out);
bool storage_write_text(const std::string& path, StorageBackend backend, const std::string& content);

// List immediate child names under a storage directory prefix (may include duplicates removed).
bool storage_list_children(const std::string& dir_path, StorageBackend backend,
                           std::vector<std::string>& names);
