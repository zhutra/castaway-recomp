#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <utility>

namespace ps2::fp {

#if (defined(__x86_64__) || defined(_M_X64)) && defined(__clang__) && !defined(PS2_VU4_NEAREST) && !defined(PS2_VU4_CHECK_KNOWN)
#define PS2_GUEST_CUTS 1
inline constexpr unsigned kGuestFloats = 0xE040u;
struct GuestFloats {
    unsigned was = __builtin_ia32_stmxcsr();
    GuestFloats() {
        if ((was & kGuestFloats) != kGuestFloats) __builtin_ia32_ldmxcsr(was | kGuestFloats);
    }
    ~GuestFloats() {
        if ((was & kGuestFloats) != kGuestFloats) __builtin_ia32_ldmxcsr(was);
    }
    GuestFloats(const GuestFloats &) = delete;
    GuestFloats &operator=(const GuestFloats &) = delete;
};
struct HostFloats {
    unsigned was = __builtin_ia32_stmxcsr();
    HostFloats() {
        if (was & kGuestFloats) __builtin_ia32_ldmxcsr(was & ~kGuestFloats);
    }
    ~HostFloats() {
        if (was & kGuestFloats) __builtin_ia32_ldmxcsr(was);
    }
    HostFloats(const HostFloats &) = delete;
    HostFloats &operator=(const HostFloats &) = delete;
};
#else
#define PS2_GUEST_CUTS 0
struct GuestFloats {
    GuestFloats() {}
    ~GuestFloats() {}
};
struct HostFloats {
    HostFloats() {}
    ~HostFloats() {}
};
#endif

inline constexpr std::uint32_t kSign = 0x80000000u;
inline constexpr std::uint32_t kAbs = 0x7FFFFFFFu;
inline constexpr std::uint32_t kOne = 0x3F800000u;

inline std::uint32_t exponent(std::uint32_t x) { return (x >> 23) & 0xFFu; }
inline std::uint32_t flush(std::uint32_t x) { return exponent(x) ? x : (x & kSign); }
inline std::uint32_t mantissa(std::uint32_t x) { return (x & 0x7FFFFFu) | 0x800000u; }

inline std::uint32_t pack(std::uint32_t sign, int e, std::uint32_t m) {
    if (e > 255) return sign | kAbs;
    if (e <= 0) return sign;
    return sign | (static_cast<std::uint32_t>(e) << 23) | (m & 0x7FFFFFu);
}

inline std::uint32_t add(std::uint32_t a, std::uint32_t b) {
    a = flush(a);
    b = flush(b);
    std::uint32_t aa = a & kAbs, ba = b & kAbs;
    if (!ba) return aa ? a : (a & b);
    if (!aa) return b;
    if (ba > aa) {
        std::swap(a, b);
        std::swap(aa, ba);
    }
    int e = static_cast<int>(aa >> 23);
    const int diff = e - static_cast<int>(ba >> 23);
    std::uint32_t ma = mantissa(aa) << 1;
    const std::uint32_t mb = diff > 25 ? 0u : (mantissa(ba) << 1) >> diff;
    if ((a ^ b) & kSign) {
        ma -= mb;
        if (!ma) return 0;
        const int shift = std::countl_zero(ma) - 7;
        ma <<= shift;
        e -= shift;
    } else {
        ma += mb;
        if (ma & 0x2000000u) {
            ma >>= 1;
            ++e;
        }
    }
    return pack(a & kSign, e, ma >> 1);
}

inline std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return add(a, b ^ kSign); }

inline std::uint32_t mul(std::uint32_t a, std::uint32_t b) {
    const std::uint32_t sign = (a ^ b) & kSign;
    const int ea = static_cast<int>(exponent(a)), eb = static_cast<int>(exponent(b));
    if (!ea || !eb) return sign;
    std::uint64_t m = static_cast<std::uint64_t>(mantissa(a)) * mantissa(b);
    int e = ea + eb - 127;
    if (m >> 47) {
        m >>= 24;
        ++e;
    } else {
        m >>= 23;
    }
    return pack(sign, e, static_cast<std::uint32_t>(m));
}

inline double to_double(std::uint32_t x) {
    if (!exponent(x)) return (x & kSign) ? -0.0 : 0.0;
    const std::uint64_t bits = (static_cast<std::uint64_t>(x & kSign) << 32) |
                               (static_cast<std::uint64_t>(exponent(x) + 1023 - 127) << 52) |
                               (static_cast<std::uint64_t>(x & 0x7FFFFFu) << 29);
    return std::bit_cast<double>(bits);
}

inline std::uint32_t from_double(double d) {
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(d);
    const std::uint32_t sign = static_cast<std::uint32_t>(bits >> 32) & kSign;
    const int e = static_cast<int>((bits >> 52) & 0x7FFu);
    if (!e) return sign;
    return pack(sign, e - 1023 + 127, static_cast<std::uint32_t>(bits >> 29));
}

struct Result {
    std::uint32_t value;
    bool invalid;
};

inline Result div(std::uint32_t a, std::uint32_t b) {
    a = flush(a);
    b = flush(b);
    const std::uint32_t sign = (a ^ b) & kSign;
    if (!(b & kAbs)) return {sign | kAbs, true};
    if (!(a & kAbs)) return {sign, false};
    return {from_double(to_double(a) / to_double(b)), false};
}

inline std::uint32_t sqrt(std::uint32_t a) {
    a = flush(a) & kAbs;
    if (!a) return 0;
    return from_double(std::sqrt(to_double(a)));
}

inline Result rsqrt(std::uint32_t a, std::uint32_t b) {
    a = flush(a);
    b = flush(b) & kAbs;
    if (!b) return {(a & kSign) | kAbs, true};
    if (!(a & kAbs)) return {a & kSign, false};
    double q = to_double(a) / std::sqrt(to_double(b));
#if PS2_GUEST_CUTS
    if (((std::bit_cast<std::uint64_t>(q) + 8u) & 0x1FFFFFFFu) < 16u) [[unlikely]] {
        const HostFloats host;
        __asm__ volatile("" : "+x"(q));
        double x = to_double(a), y = to_double(b);
        __asm__ volatile("" : "+x"(x), "+x"(y));
        y = __builtin_sqrt(y);
        __asm__ volatile("" : "+x"(y));
        q = x / y;
        __asm__ volatile("" : "+x"(q));
    }
#endif
    return {from_double(q), false};
}

inline std::int32_t key(std::uint32_t x) {
    x = flush(x);
    const auto magnitude = static_cast<std::int32_t>(x & kAbs);
    return (x & kSign) ? -magnitude : magnitude;
}

inline std::uint32_t max(std::uint32_t a, std::uint32_t b) {
    const auto x = static_cast<std::int32_t>(a), y = static_cast<std::int32_t>(b);
    return (x < 0 && y < 0) ? (x < y ? a : b) : (x > y ? a : b);
}

inline std::uint32_t min(std::uint32_t a, std::uint32_t b) {
    const auto x = static_cast<std::int32_t>(a), y = static_cast<std::int32_t>(b);
    return (x < 0 && y < 0) ? (x > y ? a : b) : (x < y ? a : b);
}

inline std::uint32_t to_fixed(std::uint32_t x, int fraction) {
    const int e = static_cast<int>(exponent(x)) + fraction;
    if (e <= 126 || !exponent(x)) return 0;
    const bool negative = x & kSign;
    if (e >= 158) return negative ? 0x80000000u : 0x7FFFFFFFu;
    const int shift = e - 150;
    const std::uint32_t m = mantissa(x);
    const std::uint32_t v = shift >= 0 ? m << shift : m >> -shift;
    return negative ? 0u - v : v;
}

inline std::uint32_t from_fixed(std::int32_t v, int fraction) {
    return from_double(static_cast<double>(v) / static_cast<double>(1u << fraction));
}

inline std::uint32_t cvt_w_s(std::uint32_t x) { return to_fixed(x, 0); }
inline std::uint32_t cvt_s_w(std::uint32_t v) { return from_fixed(static_cast<std::int32_t>(v), 0); }

namespace ee {

inline constexpr std::uint32_t kFlagInvalid = 0x20040u;
inline constexpr std::uint32_t kFlagDivide = 0x10020u;
inline constexpr std::uint32_t kFlagOverflow = 0x8010u;
inline constexpr std::uint32_t kFlagUnderflow = 0x4008u;
inline constexpr std::uint32_t kStickyUnderflow = 0x8u;
inline constexpr std::uint32_t kCauseArithmetic = 0xC000u;
inline constexpr std::uint32_t kCauseDivider = 0x30000u;

struct Value {
    std::uint32_t sign;
    int e;
    std::uint32_t m;
};

inline Value unpack(std::uint32_t x) {
    const std::uint32_t e = exponent(x);
    if (!e) return {x & kSign, 0, 0};
    return {x & kSign, static_cast<int>(e), mantissa(x)};
}

inline __attribute__((noinline)) std::uint32_t pack_flags(std::uint32_t &fcr, std::uint32_t sign, int e, std::uint32_t m) {
    fcr &= ~kCauseArithmetic;
    if (!m) return sign;
    fcr |= e > 255 ? kFlagOverflow : e <= 0 ? kFlagUnderflow : 0u;
    return fp::pack(sign, e, m);
}
inline std::uint32_t pack(std::uint32_t &fcr, const Value &v) {
    if (!(fcr & kCauseArithmetic)) [[likely]] {
        if (static_cast<std::uint32_t>(v.e - 1) < 255u) [[likely]] return v.sign + (static_cast<std::uint32_t>(v.e - 1) << 23) + v.m;
        if (!v.m) return v.sign;
    }
    return pack_flags(fcr, v.sign, v.e, v.m);
}

inline Value add_value(Value a, Value b) {
    if (!b.m) return a.m ? a : Value{a.sign & b.sign, 0, 0};
    if (!a.m) return b;
    if ((static_cast<std::uint32_t>(b.e) << 24 | b.m) > (static_cast<std::uint32_t>(a.e) << 24 | a.m)) std::swap(a, b);
    int e = a.e;
    const int diff = a.e - b.e;
    std::uint32_t ma = a.m << 1;
    const std::uint32_t mb = diff > 25 ? 0u : (b.m << 1) >> diff;
    if (a.sign != b.sign) {
        ma -= mb;
        if (!ma) return {0, 0, 0};
        const int shift = std::countl_zero(ma) - 7;
        ma <<= shift;
        e -= shift;
    } else {
        ma += mb;
        if (ma & 0x2000000u) {
            ma >>= 1;
            ++e;
        }
    }
    return {a.sign, e, ma >> 1};
}

inline Value mul_value(std::uint32_t a, std::uint32_t b) {
    const Value x = unpack(a), y = unpack(b);
    const std::uint32_t sign = x.sign ^ y.sign;
    if (!x.m || !y.m) return {sign, 0, 0};
    std::uint64_t p = static_cast<std::uint64_t>(x.m) * y.m;
    p -= (y.m >> 1) & 1u;
    int e = x.e + y.e - 127;
    if (p >> 47) {
        p >>= 24;
        ++e;
    } else {
        p >>= 23;
    }
    return {sign, e, static_cast<std::uint32_t>(p)};
}

#if PS2_GUEST_CUTS && defined(__AVX2__)
inline bool ordinary(std::uint32_t r) { return (r & kAbs) - 0x00800000u < 0x7EFFFFFFu; }

inline __attribute__((noinline)) std::uint32_t add_long(std::uint32_t &fcr, std::uint32_t a, std::uint32_t b) { return pack(fcr, add_value(unpack(a), unpack(b))); }
inline __attribute__((always_inline)) std::uint32_t add(std::uint32_t &fcr, std::uint32_t a, std::uint32_t b) {
    using u32x4 = std::uint32_t __attribute__((vector_size(16)));
    using s32x4 = std::int32_t __attribute__((vector_size(16)));
    using u16x8 = std::uint16_t __attribute__((vector_size(16)));
    using f32x4 = float __attribute__((vector_size(16)));
    u32x4 x{a}, y{b};
    const u16x8 ex = (u16x8)((x >> 23) & 0xFFu), ey = (u16x8)((y >> 23) & 0xFFu);
    const s32x4 ones{-128, -128, -128, -128};
    x &= (u32x4)((s32x4)__builtin_ia32_psllv4si(ones, (s32x4)__builtin_elementwise_sub_sat(ey, ex)) >> 8);
    y &= (u32x4)((s32x4)__builtin_ia32_psllv4si(ones, (s32x4)__builtin_elementwise_sub_sat(ex, ey)) >> 8);
    __asm__("" : "+x"(x), "+x"(y));
    const std::uint32_t r = std::bit_cast<std::uint32_t>(((f32x4)x)[0] + ((f32x4)y)[0]);
    if (!(fcr & kCauseArithmetic)) [[likely]] {
        if (ordinary(r)) [[likely]] return r;
        if (!(r << 1) && !((a ^ b) << 1)) return r;
    }
    return add_long(fcr, a, b);
}

#else
inline std::uint32_t add(std::uint32_t &fcr, std::uint32_t a, std::uint32_t b) { return pack(fcr, add_value(unpack(a), unpack(b))); }
#endif
inline std::uint32_t sub(std::uint32_t &fcr, std::uint32_t a, std::uint32_t b) { return add(fcr, a, b ^ kSign); }
inline std::uint32_t mul(std::uint32_t &fcr, std::uint32_t a, std::uint32_t b) { return pack(fcr, mul_value(a, b)); }
inline __attribute__((noinline)) std::uint32_t madd_flags(std::uint32_t &fcr, std::uint32_t acc, std::uint32_t a, std::uint32_t b) {
    const Value product = mul_value(a, b);
    if (product.e > 255) return pack_flags(fcr, product.sign, product.e, product.m);
    if (product.m) fcr |= kStickyUnderflow;
    return pack(fcr, add_value(unpack(acc), {product.sign, 0, 0}));
}
inline std::uint32_t madd(std::uint32_t &fcr, std::uint32_t acc, std::uint32_t a, std::uint32_t b) {
    const Value product = mul_value(a, b);
    if (!product.m && !(fcr & kCauseArithmetic)) return exponent(acc) ? acc : acc & product.sign;
    if (static_cast<std::uint32_t>(product.e - 1) >= 255u) [[unlikely]] return madd_flags(fcr, acc, a, b);
#if PS2_GUEST_CUTS && defined(__AVX2__)
    return add(fcr, acc, product.sign + (static_cast<std::uint32_t>(product.e - 1) << 23) + product.m);
#else
    return pack(fcr, add_value(unpack(acc), product));
#endif
}
inline std::uint32_t msub(std::uint32_t &fcr, std::uint32_t acc, std::uint32_t a, std::uint32_t b) { return madd(fcr, acc, a ^ kSign, b); }

inline std::uint32_t divide(std::uint32_t a, std::uint32_t b) {
    const std::uint32_t den = mantissa(b);
    const std::uint64_t num = static_cast<std::uint64_t>(mantissa(a)) << 25;
    std::uint64_t q = num / den;
    bool sticky = num % den != 0;
    int e = static_cast<int>(exponent(a)) - static_cast<int>(exponent(b)) + 127;
    int drop = 2;
    if (!(q >> 25)) {
        drop = 1;
        --e;
    }
    sticky = sticky || (q & ((1u << (drop - 1)) - 1)) != 0;
    const bool half = (q >> (drop - 1)) & 1u;
    q >>= drop;
    if (half && (sticky || (q & 1u))) ++q;
    if (q >> 24) {
        q >>= 1;
        ++e;
    }
    return fp::pack((a ^ b) & kSign, e, static_cast<std::uint32_t>(q));
}

inline void clear_divider(std::uint32_t &fcr) {
    if (fcr & kCauseDivider) [[unlikely]] fcr &= ~kCauseDivider;
}

inline std::uint32_t div(std::uint32_t &fcr, std::uint32_t a, std::uint32_t b) {
    a = flush(a);
    b = flush(b);
    const std::uint32_t sign = (a ^ b) & kSign;
    clear_divider(fcr);
    if (!(b & kAbs)) {
        fcr |= (a & kAbs) ? kFlagDivide : kFlagInvalid;
        return sign | kAbs;
    }
    if (!(a & kAbs)) return sign;
    return divide(a, b);
}

inline std::uint32_t sqrt(std::uint32_t &fcr, std::uint32_t x) {
    clear_divider(fcr);
    if ((x & kSign) && exponent(x)) fcr |= kFlagInvalid;
    x = flush(x) & kAbs;
    if (!x) return 0;
    const int e = static_cast<int>(exponent(x)) - 127;
    const std::uint64_t n = static_cast<std::uint64_t>(mantissa(x)) << ((e & 1) ? 24 : 23);
    int re = e >> 1;
    std::uint64_t r = static_cast<std::uint64_t>(std::sqrt(static_cast<double>(n)));
    while (r * r > n) --r;
    while ((r + 1) * (r + 1) <= n) ++r;
    if (n - r * r > r) ++r;
    if (r >> 24) {
        r >>= 1;
        ++re;
    }
    return (static_cast<std::uint32_t>(re + 127) << 23) | (static_cast<std::uint32_t>(r) & 0x7FFFFFu);
}

inline std::uint32_t rsqrt(std::uint32_t &fcr, std::uint32_t a, std::uint32_t b) {
    a = flush(a);
    b = flush(b);
    if (!(b & kAbs)) {
        clear_divider(fcr);
        fcr |= (a & kAbs) ? kFlagDivide : kFlagInvalid;
        return (a & kSign) | kAbs;
    }
    const std::uint32_t root = sqrt(fcr, b);
    if (!(a & kAbs)) return a & kSign;
    const std::uint32_t inverse = divide(kOne, root);
    const std::uint64_t p = static_cast<std::uint64_t>(mantissa(a)) * mantissa(inverse);
    const int high = static_cast<int>(p >> 47);
    return fp::pack(a & kSign, static_cast<int>(exponent(a) + exponent(inverse)) - 127 + high, static_cast<std::uint32_t>(p >> (23 + high)));
}

}

}
