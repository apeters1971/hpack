#pragma once

#include <cstdint>
#include <optional>
#include <regex>
#include <string>

// Shared helpers that decide whether a regular file's payload is stored in the
// ZIP archive (and therefore left as a sparse placeholder in SquashFS) or
// inlined directly into SquashFS. The same rules are used by the directory,
// package/RPM/tar and S3 object backup paths so that --zip-pattern behaves
// identically everywhere.

// Returns true when a regular file's payload belongs in the ZIP store. When
// `pattern` is set (--zip-pattern), the relative path drives the decision and the
// size threshold is ignored; otherwise `min_size_bytes` selects (a value of 0
// keeps the historic "everything to ZIP" behavior).
inline bool zip_payload_selected(const std::optional<std::regex>& pattern,
                                 uint64_t min_size_bytes, const std::string& relative,
                                 uint64_t size) {
    if (pattern) {
        return std::regex_search(relative, *pattern);
    }
    return min_size_bytes == 0 || size >= min_size_bytes;
}

// sqfs_ng_sparse_policy_fn-compatible trampoline. `user` must point to a live
// std::regex (the active --zip-pattern). Returns 1 when the path matches, meaning
// the payload lives in the ZIP store and SquashFS keeps only a sparse placeholder.
extern "C" inline int zip_pattern_sqfs_policy(const char* relative_path, uint64_t size,
                                              void* user) {
    (void)size;
    if (user == nullptr) {
        return 0;
    }
    const auto* pattern = static_cast<const std::regex*>(user);
    return std::regex_search(relative_path ? std::string(relative_path) : std::string(), *pattern)
               ? 1
               : 0;
}
