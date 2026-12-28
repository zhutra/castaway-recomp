#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace ps2sound {

inline float volume_gain(int percent) {
    if (percent <= 0) return 0.0f;
    if (percent >= 100) return 1.0f;
    return static_cast<float>(std::pow(percent / 100.0, 5.0 / 3.0));
}

inline int volume_step(int percent, int step) {
    return std::clamp(step > 0 ? (percent / 5 + 1) * 5 : (percent + 4) / 5 * 5 - 5, 0, 100);
}

class Gain {
public:
    static constexpr int kRampFrames = 480;
    static constexpr float kStep = 1.0f / kRampFrames;

    void start(float gain) {
        set(gain);
        now_ = target_.load(std::memory_order_relaxed);
    }
    void set(float gain) { target_.store(std::clamp(gain, 0.0f, 1.0f), std::memory_order_relaxed); }

    void apply(std::int16_t *lr, std::size_t frames) {
        const float target = target_.load(std::memory_order_relaxed);
        std::size_t i = 0;
        for (; i < frames && now_ != target; ++i) {
            const float left = target - now_;
            now_ = std::fabs(left) <= kStep ? target : now_ + (left > 0.0f ? kStep : -kStep);
            scale(lr + i * 2);
        }
        if (now_ == 1.0f || i == frames) return;
        if (now_ == 0.0f) {
            std::memset(lr + i * 2, 0, (frames - i) * 4);
            return;
        }
        for (; i < frames; ++i) scale(lr + i * 2);
    }

private:
    void scale(std::int16_t *lr) const {
        for (int ch = 0; ch < 2; ++ch) lr[ch] = static_cast<std::int16_t>(std::lrintf(static_cast<float>(lr[ch]) * now_));
    }
    std::atomic<float> target_{1.0f};
    float now_ = 1.0f;
};

inline std::string device_line(std::string name) {
    for (char &c : name)
        if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    while (!name.empty() && name.back() == ' ') name.pop_back();
    name.erase(0, std::min(name.find_first_not_of(' '), name.size()));
    return name;
}

inline int find_device(const std::vector<std::string> &devices, const std::string &wanted) {
    if (!wanted.empty())
        for (std::size_t i = 0; i < devices.size(); ++i)
            if (device_line(devices[i]) == wanted) return static_cast<int>(i);
    return -1;
}

inline std::string next_device(const std::vector<std::string> &devices, const std::string &wanted, int step) {
    const int n = static_cast<int>(devices.size()) + 1;
    const int at = (find_device(devices, wanted) + 1 + step % n + n) % n;
    return at == 0 ? std::string() : device_line(devices[static_cast<std::size_t>(at - 1)]);
}

inline std::string shown_device(const std::string &name, int number) {
    static constexpr const char *kLatin[64] = {
        "A", "A", "A", "A", "Ae", "A", "AE", "C", "E", "E", "E", "E", "I", "I", "I", "I", "D", "N", "O", "O", "O", "O", "Oe", "x", "O", "U", "U", "U", "Ue", "Y", "Th", "ss",
        "a", "a", "a", "a", "ae", "a", "ae", "c", "e", "e", "e", "e", "i", "i", "i", "i", "d", "n", "o", "o", "o", "o", "oe", "/", "o", "u", "u", "u", "ue", "y", "th", "y"};
    std::string out;
    bool letters = false;
    for (std::size_t i = 0; i < name.size();) {
        const unsigned char c = static_cast<unsigned char>(name[i++]);
        if (c < 128) {
            out += c >= 32 && c < 127 ? static_cast<char>(c) : ' ';
            letters = letters || std::string_view("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz").find(static_cast<char>(c)) != std::string_view::npos;
            continue;
        }
        const std::size_t first = i;
        while (i < name.size() && (static_cast<unsigned char>(name[i]) & 0xC0) == 0x80) ++i;
        const int low = i > first ? static_cast<unsigned char>(name[first]) & 0x3F : 0;
        if (c == 0xC3 && i == first + 1) {
            out += kLatin[low];
            letters = true;
        } else if (c == 0xC2 && low == 0x2E) {
            out += "(R)";
        } else if (out.empty() || out.back() != '?') {
            out += '?';
        }
    }
    return letters ? out : "Device " + std::to_string(number);
}

}
