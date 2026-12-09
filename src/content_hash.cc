#include "content_hash.hh"

#include <cstring>

namespace {

constexpr uint64_t kPrime64_1 = 11400714785074694791ULL;
constexpr uint64_t kPrime64_2 = 14029467366897019727ULL;
constexpr uint64_t kPrime64_3 = 1609587929392839161ULL;
constexpr uint64_t kPrime64_4 = 9650029242287828579ULL;
constexpr uint64_t kPrime64_5 = 2870177450012600261ULL;

inline uint64_t rotl64(uint64_t x, int r) {
    return (x << r) | (x >> (64 - r));
}

inline uint64_t read_le64(const void* ptr) {
    uint64_t value = 0;
    std::memcpy(&value, ptr, sizeof(value));
    return value;
}

uint64_t xxh64_round(uint64_t acc, uint64_t input) {
    acc += input * kPrime64_2;
    acc = rotl64(acc, 31);
    acc *= kPrime64_1;
    return acc;
}

uint64_t xxh64_merge_rounds(uint64_t h64, uint64_t v1, uint64_t v2, uint64_t v3, uint64_t v4) {
    h64 = rotl64(h64, 1) + rotl64(v1, 7) + rotl64(v2, 12) + rotl64(v3, 18) + rotl64(v4, 23);
    return h64;
}

uint64_t xxh64_finalize(uint64_t h64, const uint8_t* p, size_t len, uint64_t total_len) {
    h64 += total_len;

    while (len >= 8) {
        h64 ^= xxh64_round(0, read_le64(p)) * kPrime64_1;
        h64 = rotl64(h64, 27) * kPrime64_1 + kPrime64_4;
        p += 8;
        len -= 8;
    }

    if (len >= 4) {
        h64 ^= static_cast<uint64_t>(read_le64(p)) * kPrime64_1;
        h64 = rotl64(h64, 23) * kPrime64_2 + kPrime64_3;
        p += 4;
        len -= 4;
    }

    while (len > 0) {
        h64 ^= static_cast<uint64_t>(*p) * kPrime64_5;
        h64 = rotl64(h64, 11) * kPrime64_1;
        ++p;
        --len;
    }

    h64 ^= h64 >> 33;
    h64 *= kPrime64_2;
    h64 ^= h64 >> 29;
    h64 *= kPrime64_3;
    h64 ^= h64 >> 32;
    return h64;
}

void xxh64_reset(content_hash_detail::XXH64State* state, uint64_t seed) {
    state->total_len = 0;
    state->memsize = 0;
    state->v1 = seed + kPrime64_1 + kPrime64_2;
    state->v2 = seed + kPrime64_2;
    state->v3 = seed;
    state->v4 = seed - kPrime64_1;
}

void xxh64_update(content_hash_detail::XXH64State* state, const void* input, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(input);
    state->total_len += len;

    if (state->memsize + len < 32) {
        std::memcpy(state->mem + state->memsize, p, len);
        state->memsize += len;
        return;
    }

    if (state->memsize > 0) {
        std::memcpy(state->mem + state->memsize, p, 32 - state->memsize);
        state->v1 = xxh64_round(state->v1, read_le64(state->mem));
        state->v2 = xxh64_round(state->v2, read_le64(state->mem + 8));
        state->v3 = xxh64_round(state->v3, read_le64(state->mem + 16));
        state->v4 = xxh64_round(state->v4, read_le64(state->mem + 24));
        p += 32 - state->memsize;
        len -= 32 - state->memsize;
        state->memsize = 0;
    }

    while (len >= 32) {
        state->v1 = xxh64_round(state->v1, read_le64(p));
        state->v2 = xxh64_round(state->v2, read_le64(p + 8));
        state->v3 = xxh64_round(state->v3, read_le64(p + 16));
        state->v4 = xxh64_round(state->v4, read_le64(p + 24));
        p += 32;
        len -= 32;
    }

    if (len > 0) {
        std::memcpy(state->mem, p, len);
        state->memsize = len;
    }
}

uint64_t xxh64_digest(const content_hash_detail::XXH64State* state) {
    if (state->total_len >= 32) {
        const uint64_t h64 = xxh64_merge_rounds(0, state->v1, state->v2, state->v3, state->v4);
        return xxh64_finalize(h64, state->mem, state->memsize, state->total_len);
    }

    const uint64_t h64 = state->v4 + kPrime64_5;
    return xxh64_finalize(h64, state->mem, state->memsize, state->total_len);
}

}  // namespace

ContentHasher::ContentHasher() {
    reset();
}

void ContentHasher::reset() {
    xxh64_reset(&state_, 0);
}

void ContentHasher::update(const void* data, size_t len) {
    xxh64_update(&state_, data, len);
}

ContentKey ContentHasher::digest() const {
    ContentKey key;
    key.size = state_.total_len;
    key.xxh64 = xxh64_digest(&state_);
    return key;
}
