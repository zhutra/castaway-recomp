#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace ps2::hitch {

inline double threshold_ms() {
    static const double value = [] {
        const char *text = std::getenv("PS2_HITCH_LOG");
        if (!text || !*text) return 0.0;
        const double ms = std::atof(text);
        return ms <= 1.0 ? 30.0 : ms;
    }();
    return value;
}

inline bool on() {
    static const bool value = threshold_ms() > 0.0;
    return value;
}

using Clock = std::chrono::steady_clock;

inline double ms_since(Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); }

struct PictureTimes {
    double flush = 0, acquire = 0, submit = 0, present = 0;
};
inline PictureTimes &picture_times() {
    static PictureTimes times;
    return times;
}

struct PresentStage {
    std::atomic<const char *> name{nullptr};
    std::atomic<std::int64_t> since_ns{0};
};
inline PresentStage &present_stage() {
    static PresentStage stage;
    return stage;
}
inline std::int64_t now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
inline void enter_present_stage(const char *name) {
    PresentStage &s = present_stage();
    s.since_ns.store(name ? now_ns() : 0, std::memory_order_relaxed);
    s.name.store(name, std::memory_order_release);
}

double thread_cpu_ms();

}
