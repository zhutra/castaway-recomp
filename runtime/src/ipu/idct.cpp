#include "idct.hpp"

#include <algorithm>
#include <cmath>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace ps2::ipu {

namespace {

struct Cosines {
    alignas(32) double cosines[8][8];
    alignas(32) double cosines_t[8][8];
    alignas(32) float single_t[8][8];
    std::int16_t flat[4096];

    Cosines() {
        for (int x = 0; x < 8; ++x)
            for (int u = 0; u < 8; ++u) {
                cosines[x][u] = (u ? 0.5 : 0.5 / std::sqrt(2.0)) * std::cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0);
                cosines_t[u][x] = cosines[x][u];
                single_t[u][x] = static_cast<float>(cosines[x][u]);
            }
        for (int dc = -2048; dc < 2048; ++dc) {
            double row = 0.0, sum = 0.0;
            row += cosines_t[0][0] * dc;
            sum += cosines[0][0] * row;
            flat[dc + 2048] = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::floor(sum + 0.5)), -256, 255));
        }
    }
};

const Cosines &tables() {
    static const Cosines t;
    return t;
}

}

void idct_plain(const int *in, std::int16_t *out) {
    const Cosines &t = tables();
    alignas(32) double rows[8][8];
    int live[8], live_rows = 0;
    for (int v = 0; v < 8; ++v) {
        const int *row = in + v * 8;
        int at[8], count = 0;
        for (int u = 0; u < 8; ++u)
            if (row[u]) at[count++] = u;
        if (!count) continue;
        live[live_rows++] = v;
        double acc[8] = {};
        for (int k = 0; k < count; ++k) {
            const double w = row[at[k]];
            const double *ct = t.cosines_t[at[k]];
            for (int x = 0; x < 8; ++x) acc[x] += ct[x] * w;
        }
        for (int x = 0; x < 8; ++x) rows[v][x] = acc[x];
    }
    for (int y = 0; y < 8; ++y) {
        double acc[8] = {};
        for (int k = 0; k < live_rows; ++k) {
            const double cy = t.cosines[y][live[k]];
            const double *r = rows[live[k]];
            for (int x = 0; x < 8; ++x) acc[x] += cy * r[x];
        }
        for (int x = 0; x < 8; ++x) out[y * 8 + x] = static_cast<std::int16_t>(std::clamp(static_cast<int>(std::floor(acc[x] + 0.5)), -256, 255));
    }
}

#if defined(__AVX2__)

static __attribute__((noinline)) void idct_double(const int *in, std::int16_t *out) {
    const Cosines &t = tables();
    alignas(32) double rows[8][8];
    int live[8], live_rows = 0;
    const __m256i zero = _mm256_setzero_si256();
    for (int v = 0; v < 8; ++v) {
        const int *row = in + v * 8;
        const __m256i r = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(row));
        unsigned mask = ~static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(r, zero)))) & 0xFFu;
        if (!mask) continue;
        live[live_rows++] = v;
        __m256d lo = _mm256_setzero_pd(), hi = _mm256_setzero_pd();
        do {
            const int u = __builtin_ctz(mask);
            mask &= mask - 1;
            const __m256d w = _mm256_set1_pd(static_cast<double>(row[u]));
            lo = _mm256_add_pd(lo, _mm256_mul_pd(_mm256_load_pd(t.cosines_t[u]), w));
            hi = _mm256_add_pd(hi, _mm256_mul_pd(_mm256_load_pd(t.cosines_t[u] + 4), w));
        } while (mask);
        _mm256_store_pd(rows[v], lo);
        _mm256_store_pd(rows[v] + 4, hi);
    }
    if (!live_rows) {
        std::fill(out, out + 64, std::int16_t{0});
        return;
    }
    const __m256d half = _mm256_set1_pd(0.5), low = _mm256_set1_pd(-256.0), high = _mm256_set1_pd(255.0);
    const auto finish = [&](__m256d a, __m256d b, std::int16_t *dst) {
        a = _mm256_min_pd(_mm256_max_pd(_mm256_floor_pd(_mm256_add_pd(a, half)), low), high);
        b = _mm256_min_pd(_mm256_max_pd(_mm256_floor_pd(_mm256_add_pd(b, half)), low), high);
        const __m128i packed = _mm_packs_epi32(_mm256_cvttpd_epi32(a), _mm256_cvttpd_epi32(b));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst), packed);
    };
    for (int y = 0; y < 8; y += 2) {
        __m256d lo0 = _mm256_setzero_pd(), hi0 = _mm256_setzero_pd(), lo1 = _mm256_setzero_pd(), hi1 = _mm256_setzero_pd();
        for (int k = 0; k < live_rows; ++k) {
            const int v = live[k];
            const __m256d rlo = _mm256_load_pd(rows[v]), rhi = _mm256_load_pd(rows[v] + 4);
            const __m256d c0 = _mm256_set1_pd(t.cosines[y][v]), c1 = _mm256_set1_pd(t.cosines[y + 1][v]);
            lo0 = _mm256_add_pd(lo0, _mm256_mul_pd(c0, rlo));
            hi0 = _mm256_add_pd(hi0, _mm256_mul_pd(c0, rhi));
            lo1 = _mm256_add_pd(lo1, _mm256_mul_pd(c1, rlo));
            hi1 = _mm256_add_pd(hi1, _mm256_mul_pd(c1, rhi));
        }
        finish(lo0, hi0, out + y * 8);
        finish(lo1, hi1, out + y * 8 + 8);
    }
}

void idct(const int *in, std::int16_t *out) {
    const Cosines &t = tables();
    __m256i r[8];
    unsigned masks[8], live = 0;
    __m256i size = _mm256_setzero_si256();
    for (int v = 0; v < 8; ++v) {
        r[v] = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(in + v * 8));
        size = _mm256_add_epi32(size, _mm256_abs_epi32(r[v]));
        masks[v] = ~static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(r[v], _mm256_setzero_si256())))) & 0xFFu;
        live |= masks[v] ? 1u << v : 0u;
    }
    if (live <= 1u && masks[0] <= 1u && in[0] >= -2048 && in[0] < 2048) {
        std::fill(out, out + 64, t.flat[in[0] + 2048]);
        return;
    }
    __m256 even[4], odd[4];
    for (int y = 0; y < 4; ++y) even[y] = odd[y] = _mm256_setzero_ps();
    while (live) {
        const int v = __builtin_ctz(live);
        live &= live - 1;
        __m256 row = _mm256_setzero_ps();
        unsigned mask = masks[v];
        do {
            const int u = __builtin_ctz(mask);
            mask &= mask - 1;
            row = _mm256_add_ps(row, _mm256_mul_ps(_mm256_load_ps(t.single_t[u]), _mm256_set1_ps(static_cast<float>(in[v * 8 + u]))));
        } while (mask);
        __m256 *half = v & 1 ? odd : even;
        for (int y = 0; y < 4; ++y) half[y] = _mm256_add_ps(half[y], _mm256_mul_ps(_mm256_broadcast_ss(&t.single_t[v][y]), row));
    }
    const __m128i pairs = _mm_add_epi32(_mm256_castsi256_si128(size), _mm256_extracti128_si256(size, 1));
    const __m128i fours = _mm_add_epi32(pairs, _mm_shuffle_epi32(pairs, 0x4E));
    const float sum = static_cast<float>(_mm_cvtsi128_si32(_mm_add_epi32(fours, _mm_shuffle_epi32(fours, 0xB1))));
    const float off = sum * 5.5e-7f + 1e-6f;
    const __m256 half = _mm256_set1_ps(0.5f), low = _mm256_set1_ps(off), high = _mm256_set1_ps(1.0f - off), out_of_range = _mm256_set1_ps(258.0f + off);
    const __m256 magnitude = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
    __m256 unsure = _mm256_setzero_ps();
    __m256i whole[8];
    const auto round = [&](__m256 s, int y) {
        s = _mm256_add_ps(s, half);
        const __m256 below = _mm256_floor_ps(s), rest = _mm256_sub_ps(s, below);
        const __m256 near = _mm256_or_ps(_mm256_cmp_ps(rest, low, _CMP_LT_OQ), _mm256_cmp_ps(rest, high, _CMP_GT_OQ));
        unsure = _mm256_or_ps(unsure, _mm256_and_ps(near, _mm256_cmp_ps(_mm256_and_ps(s, magnitude), out_of_range, _CMP_LT_OQ)));
        whole[y] = _mm256_cvttps_epi32(below);
    };
    for (int y = 0; y < 4; ++y) {
        round(_mm256_add_ps(even[y], odd[y]), y);
        round(_mm256_sub_ps(even[y], odd[y]), 7 - y);
    }
    if (_mm256_movemask_ps(unsure)) [[unlikely]] return idct_double(in, out);
    const __m256i least = _mm256_set1_epi16(-256), most = _mm256_set1_epi16(255);
    for (int y = 0; y < 8; y += 2) {
        const __m256i two = _mm256_permute4x64_epi64(_mm256_packs_epi32(whole[y], whole[y + 1]), 0xD8);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(out + y * 8), _mm256_min_epi16(_mm256_max_epi16(two, least), most));
    }
}

#else

void idct(const int *in, std::int16_t *out) { idct_plain(in, out); }

#endif

}
