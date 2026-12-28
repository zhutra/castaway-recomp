#pragma once

#include <cstdint>
#include <string>

namespace slowhint {

constexpr double kFullSpeed = 0.95;
constexpr double kCardShare = 0.25;
constexpr double kStallSeconds = 3.0;
constexpr int kSlowSeconds = 5;
constexpr int kSettleSeconds = 3;
constexpr double kScreenMargin = 1.5;

struct Sample {
    double seconds = 1.0;
    double frames = 0;
    double full_rate = 59.94;
    double card_wait = 0;
    double screen_hz = 0;
    int scale = 1;
    bool classic = true;
    bool may_show = true;
};

inline bool slow(const Sample &s) {
    if (s.seconds <= 0 || s.frames <= 0) return false;
    const double rate = s.frames / s.seconds;
    if (rate >= s.full_rate * kFullSpeed) return false;
    return !(s.screen_hz > 0 && rate >= s.screen_hz - kScreenMargin && rate <= s.screen_hz + kScreenMargin);
}

class Watch {
public:
    void reset() {
        settle_ = kSettleSeconds;
        slow_ = 0;
    }
    bool second(const Sample &s) {
        if (s.scale != scale_ || s.classic != classic_) {
            scale_ = s.scale;
            classic_ = s.classic;
            reset();
        }
        if (!s.classic || s.scale < 2 || s.scale > 31 || (told_ >> s.scale & 1u)) return false;
        if (!s.may_show || s.seconds >= kStallSeconds) {
            reset();
            return false;
        }
        if (settle_ > 0) {
            --settle_;
            return false;
        }
        if (!slow(s)) {
            slow_ = 0;
            return false;
        }
        last_[slow_++ % kSlowSeconds] = s;
        if (slow_ < kSlowSeconds) return false;
        double wait = 0, time = 0;
        for (const Sample &l : last_) wait += l.card_wait, time += l.seconds;
        if (wait < time * kCardShare) return false;
        told_ |= 1u << s.scale;
        slow_ = 0;
        return true;
    }

private:
    int settle_ = kSettleSeconds, slow_ = 0, scale_ = 0;
    Sample last_[kSlowSeconds];
    bool classic_ = false;
    std::uint32_t told_ = 0;
};

inline std::string text(int scale, bool new_renderer) {
    return "The classic renderer is slow at " + std::to_string(scale) + "x.\nPress F1 and pick " +
           (scale == 2 ? new_renderer ? "1x" : "1x." : new_renderer ? "1x, 2x" : "1x or 2x.") + (new_renderer ? " or the new renderer." : "");
}

}
