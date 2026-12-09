#pragma once

#include "content_hash.hh"

#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

enum class ContentStore {
    Zip,
    Squashfs,
};

struct CanonicalEntry {
    std::string path;
    ContentStore store = ContentStore::Zip;
};

struct DedupAlias {
    std::string path;
    std::string canonical_path;
    ContentStore store = ContentStore::Zip;
    ContentKey key{};
};

class DedupCatalog {
public:
    // Returns canonical path when path is a duplicate; nullopt when path is canonical.
    std::optional<std::string> note(ContentKey key, const std::string& path, ContentStore store) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = canonical_.find(key);
        if (it == canonical_.end()) {
            canonical_.emplace(key, CanonicalEntry{path, store});
            return std::nullopt;
        }

        aliases_.push_back(DedupAlias{path, it->second.path, store, key});
        return it->second.path;
    }

    size_t canonical_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return canonical_.size();
    }

    std::vector<DedupAlias> aliases() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return aliases_;
    }

private:
    mutable std::mutex mutex_;
    std::unordered_map<ContentKey, CanonicalEntry, ContentKeyHash> canonical_;
    std::vector<DedupAlias> aliases_;
};
