#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace ps2sound {

constexpr int kRate = 48000;

class Stretcher {
public:
    static constexpr int kHop = 512;
    static constexpr int kSeek = 640;

    Stretcher();

    std::size_t push(const std::int16_t *lr, std::size_t frames);
    std::uint64_t head() const { return head_.load(std::memory_order_acquire); }

    std::size_t pull(std::int16_t *out, std::size_t frames, double tempo);
    void flush();
    double position() const { return stretching_ ? nom_ : static_cast<double>(read_); }
    double waiting() const { return static_cast<double>(head()) - position(); }
    bool stretching() const { return stretching_; }
    static constexpr int lookahead() { return kSeek + 2 * kHop; }

private:
    bool step(double tempo);
    void publish_keep();
    std::int16_t at(std::int64_t frame, int channel) const { return ring_[static_cast<std::size_t>(frame & kMask) * 2 + channel]; }

    static constexpr std::int64_t kCapacity = 1 << 17;
    static constexpr std::int64_t kMask = kCapacity - 1;
    std::vector<std::int16_t> ring_;
    std::atomic<std::uint64_t> head_{0}, keep_{0};
    std::int64_t read_ = 0;
    bool stretching_ = false;
    double nom_ = 0.0;
    std::int64_t cont_ = 0;
    std::int16_t pend_[kHop * 2];
    int pend_pos_ = 0, pend_len_ = 0;
    std::vector<float> mono_, ref_, coarse_ref_, coarse_cand_, fade_in_;
};

struct PipeConfig {
    bool stretch = true;
    double max_ratio = 5.0;
    double target_ms = 60.0;
    double pace_ms = 80.0;
    double pace_stretch_ms = 120.0;
    double restart_ms = 50.0;
};

struct PipeStats {
    std::uint64_t pushed = 0, dropped = 0;
    std::uint64_t played = 0;
    std::uint64_t silence = 0;
    std::uint64_t dry = 0;
    std::uint64_t stretched = 0;
    std::uint64_t at_cap = 0;
    double consumed = 0;
    double slowest = 1.0;
    double first = -1.0, last = -1.0;
};

class Tap {
public:
    void add(const std::int16_t *lr, std::size_t frames);
    void take(std::vector<std::int16_t> &out);
    bool on = false;

private:
    std::mutex mutex_;
    std::vector<std::int16_t> data_;
};

class SoundPipe {
public:
    explicit SoundPipe(const PipeConfig &config = {});

    void push(const std::int16_t *lr, std::size_t frames, double now);
    void frame(double now);
    void note_wait(double seconds) { wait_since_ += seconds; }
    double queued_ms() const { return (static_cast<double>(stretcher_.head()) - position_.load(std::memory_order_relaxed)) / (kRate / 1000.0); }
    bool full() const { return queued_ms() > pace_limit_ms_; }
    double tempo() const { return tempo_.load(std::memory_order_relaxed); }
    void set_stretch(bool on) { stretch_.store(on, std::memory_order_relaxed); }
    bool stretch() const { return stretch_.load(std::memory_order_relaxed); }
    void flush() { flush_.store(true, std::memory_order_relaxed); }

    void render(std::int16_t *out, std::size_t frames, double now, void (*overlay)(std::int16_t *, std::size_t) = nullptr);

    PipeStats stats() const;
    const PipeConfig &config() const { return config_; }
    Tap device_tap, heard_tap;

private:
    double choose_tempo(double now, double waiting_ms);
    void fade(std::int16_t *lr, std::size_t frames, bool in);

    static constexpr double kStall = 0.25;
    static constexpr double kHeld = 0.4;
    static constexpr double kWindow = 0.5;
    static constexpr double kGapWindow = 0.6;

    PipeConfig config_;
    Stretcher stretcher_;
    std::atomic<bool> flush_{false};
    std::atomic<bool> stretch_{true};
    std::atomic<double> position_{0.0}, tempo_{1.0}, last_push_{-1.0};
    std::atomic<double> device_block_ms_{0.0};
    std::atomic<double> rate_{1.0}, frame_gap_{0.0};

    struct Mark {
        double alive;
        std::uint64_t pushed;
    };
    std::vector<Mark> marks_;
    std::size_t marks_next_ = 0, marks_count_ = 0;
    double alive_ = 0.0, last_push_t_ = -1.0, wait_since_ = 0.0;
    double pace_limit_ms_, pace_frame_time_ = -1.0;
    std::uint64_t pushed_ = 0, dropped_ = 0;

    double level_ms_ = -1.0, last_render_ = -1.0;
    bool stretch_was_ = true;
    bool starved_ = true, playing_ = false, fade_in_ = false, prev_complete_ = false, last_live_ = false;
    std::int16_t last_[2] = {0, 0};
    double first_ = -1.0;

    mutable std::mutex stats_mutex_;
    PipeStats stats_;
    std::vector<std::int16_t> silence_;
};

}
