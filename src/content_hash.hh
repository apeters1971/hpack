#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

struct ContentKey {
    uint64_t xxh64 = 0;
    uint64_t size = 0;

    bool operator==(const ContentKey& other) const {
        return xxh64 == other.xxh64 && size == other.size;
    }
};

struct ContentKeyHash {
    size_t operator()(const ContentKey& key) const {
        return static_cast<size_t>(key.xxh64 ^ (key.size * 0x9E3779B97F4A7C15ULL));
    }
};

using ZipEntryHashCallback = std::function<bool(const std::string& path, ContentKey key)>;

namespace content_hash_detail {

struct XXH64State {
    uint64_t total_len = 0;
    uint64_t v1 = 0;
    uint64_t v2 = 0;
    uint64_t v3 = 0;
    uint64_t v4 = 0;
    uint8_t mem[32]{};
    size_t memsize = 0;
};

}  // namespace content_hash_detail

class ContentHasher {
public:
    ContentHasher();
    void reset();
    void update(const void* data, size_t len);
    ContentKey digest() const;

private:
    content_hash_detail::XXH64State state_{};
};
