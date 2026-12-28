#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace stick_map {

inline void to_bytes(int vx, int vy, std::uint8_t &x, std::uint8_t &y) {
    const int m = std::max(std::abs(vx), std::abs(vy));
    const double scale = m ? std::min(std::hypot(static_cast<double>(vx), static_cast<double>(vy)), 32768.0) / m : 1.0;
    const auto byte = [scale](int v) {
        const long s = std::clamp(std::lround(v * scale), -32768L, 32767L);
        return static_cast<std::uint8_t>((s + 32768) >> 8);
    };
    x = byte(vx);
    y = byte(vy);
}

}
