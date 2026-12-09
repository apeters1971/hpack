#pragma once

#include <atomic>
#include <csignal>

namespace hpack_interrupt {

inline std::atomic<bool> requested{false};
inline std::atomic<int> signal_number{0};

inline void request(int signum) {
    signal_number.store(signum, std::memory_order_relaxed);
    requested.store(true, std::memory_order_release);
}

inline bool is_requested() {
    return requested.load(std::memory_order_acquire);
}

inline void clear() {
    requested.store(false, std::memory_order_release);
    signal_number.store(0, std::memory_order_relaxed);
}

inline int exit_code() {
    const int signum = signal_number.load(std::memory_order_relaxed);
    if (signum <= 0) {
        return 130;
    }
    return 128 + signum;
}

}  // namespace hpack_interrupt
