#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace ps2::card_wait {

inline std::atomic<std::uint64_t> &total_ns() {
    static std::atomic<std::uint64_t> ns{0};
    return ns;
}

inline double total_seconds() { return static_cast<double>(total_ns().load(std::memory_order_relaxed)) / 1e9; }

struct Scope {
    std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
    Scope() = default;
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
    ~Scope() {
        total_ns().fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()),
                             std::memory_order_relaxed);
    }
};

}
