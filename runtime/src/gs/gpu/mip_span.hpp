#pragma once

#include "../lod.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ps2::gs::gpu {

inline void mip_span(const std::uint32_t *mip, const std::uint32_t *rec, std::uint32_t scale_factor, std::uint32_t &lo, std::uint32_t &hi) {
    lo = 0;
    hi = 0;
    if (!mip || !mip[0]) return;
    const std::uint32_t mxl = (mip[0] >> 1) & 7u, mmin = (mip[0] >> 5) & 7u;
    if (mxl == 0 || mmin < 2) return;
    const int k16 = static_cast<std::int32_t>(((mip[0] >> 16) & 0xFFFu) << 20) >> 20;
    int lod_lo = k16, lod_hi = k16;
    if (!(mip[0] & 1u)) {
        const auto at = [&](int word) { return std::bit_cast<float>(rec[word]); };
        const std::uint32_t kind = rec[1] & 3u;
        const int first = kind == 1u ? 20 : 17, corners = kind == 0u ? 3 : kind == 2u ? 2 : 1;
        float q_lo = 1e30f, q_hi = 0.0f;
        int positive = 0, negative = 0;
        bool sure = true;
        for (int i = 0; i < corners; ++i) {
            const float q = at(first + i * 3), size = std::fabs(q);
            sure = sure && (size == 0.0f || (size >= 1e-30f && size <= 1e30f));
            positive += q > 0.0f;
            negative += q < 0.0f;
            q_lo = std::min(q_lo, size);
            q_hi = std::max(q_hi, size);
        }
        if (positive == 0 && negative == 0) q_lo = q_hi = 1.0f;
        else if (positive != corners && negative != corners) sure = false;
        const bool varies = q_lo != q_hi;
        if (kind == 0u || kind == 2u) {
            q_lo *= 1.0f - 0x1p-20f;
            q_hi *= 1.0f + 0x1p-20f;
        }
        if (sure && kind == 0u) {
            const float x0 = at(4), y0 = at(5), x1 = at(6), y1 = at(7), x2 = at(8), y2 = at(9);
            if (varies && scale_factor > 1u && (y0 == y1 || y1 == y2 || y2 == y0) && (x0 == x1 || x1 == x2 || x2 == x0) && at(25) == 0.0f && at(26) == 0.0f) sure = false;
            const float length = std::max({x0, x1, x2}) - std::min({x0, x1, x2}) + std::max({y0, y1, y2}) - std::min({y0, y1, y2}) + 2.0f;
            const float spare = length * length * std::fabs(at(10)) * 0x1p-18f * (q_hi - q_lo);
            q_lo -= spare;
            q_hi += spare;
            sure = sure && q_lo >= 1e-30f;
        }
        if (!sure) {
            hi = mxl;
            return;
        }
        const unsigned l = (mip[0] >> 8) & 3u;
        const auto first_bin = lod_bin(q_lo), last_bin = lod_bin(q_hi);
        lod_lo = lod16(last_bin, l, k16);
        lod_hi = lod16(first_bin, l, k16);
        if (l < 2 && first_bin != last_bin) {
            constexpr unsigned rise = 115;
            if ((last_bin & 127u) == rise) --lod_lo;
            const auto peak = (first_bin & ~127u) + rise;
            if (first_bin < peak && peak <= last_bin) lod_hi = std::max(lod_hi, lod16(peak, l, k16));
        }
    }
    const bool blend = mmin & 1u;
    const int top = static_cast<int>(mxl) * 16;
    lo = static_cast<std::uint32_t>(std::clamp(lod_lo + (blend ? 0 : 8), 0, top)) >> 4;
    hi = static_cast<std::uint32_t>(std::clamp(lod_hi + (blend ? 15 : 8), 0, top)) >> 4;
}

}
