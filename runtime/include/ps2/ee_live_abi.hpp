#pragma once

#include "cpu.hpp"
#include "memory.hpp"

#include <cstdint>

namespace ps2 {

#define PS2_EE_LIVE_FUNCTIONS(X)                                                                                                \
    X(void, call, (Cpu &c, std::uint32_t target, std::uint32_t depth), (c, target, depth))                                     \
    X(void, bad_entry, (Cpu &c, std::uint32_t unit_base), (c, unit_base))                                                      \
    X(bool, preempt, (Cpu &c), (c))                                                                                            \
    X(void, syscall, (Cpu &c, std::uint32_t pc), (c, pc))                                                                      \
    X(void, breakpoint, (Cpu &c, std::uint32_t pc), (c, pc))                                                                   \
    X(void, trap, (Cpu &c, std::uint32_t pc), (c, pc))                                                                         \
    X(void, stop, (Cpu &c, std::uint32_t pc, const char *what), (c, pc, what))                                                 \
    X(void, probe, (Cpu &c, std::uint32_t pc), (c, pc))                                                                        \
    X(std::uint32_t, mfc0, (Cpu &c, std::uint32_t reg, std::uint32_t sel), (c, reg, sel))                                      \
    X(void, mtc0, (Cpu &c, std::uint32_t reg, std::uint32_t value), (c, reg, value))                                           \
    X(void, set_interrupts, (Cpu &c, bool enabled), (c, enabled))                                                              \
    X(std::uint32_t, eret, (Cpu &c), (c))                                                                                      \
    X(bool, cpcond0, (Cpu &c), (c))                                                                                            \
    X(std::uint32_t, cfc1, (Cpu &c, std::uint32_t reg), (c, reg))                                                              \
    X(void, ctc1, (Cpu &c, std::uint32_t reg, std::uint32_t value), (c, reg, value))                                           \
    X(std::uint32_t, cfc2, (Cpu &c, std::uint32_t reg), (c, reg))                                                              \
    X(void, ctc2, (Cpu &c, std::uint32_t reg, std::uint32_t value), (c, reg, value))                                           \
    X(void, vcallms, (Cpu &c, std::uint32_t address), (c, address))                                                            \
    X(bool, vu0_busy, (Cpu &c), (c))                                                                                           \
    X(void, vu0_wait, (Cpu &c), (c))                                                                                           \
    X(std::uint8_t *, vu0_data, (), ())                                                                                        \
    X(std::uint32_t, mfperf, (Cpu &c, std::uint32_t spec), (c, spec))                                                          \
    X(void, mtperf, (Cpu &c, std::uint32_t spec, std::uint32_t value), (c, spec, value))                                       \
    X(std::uint8_t, slow_ld8, (std::uint32_t a), (a))                                                                          \
    X(std::uint16_t, slow_ld16, (std::uint32_t a), (a))                                                                        \
    X(std::uint32_t, slow_ld32, (std::uint32_t a), (a))                                                                        \
    X(std::uint64_t, slow_ld64, (std::uint32_t a), (a))                                                                        \
    X(void, slow_ld128, (std::uint32_t a, Reg128 &out), (a, out))                                                              \
    X(void, slow_st8, (std::uint32_t a, std::uint8_t v), (a, v))                                                               \
    X(void, slow_st16, (std::uint32_t a, std::uint16_t v), (a, v))                                                             \
    X(void, slow_st32, (std::uint32_t a, std::uint32_t v), (a, v))                                                             \
    X(void, slow_st64, (std::uint32_t a, std::uint64_t v), (a, v))                                                             \
    X(void, slow_st128, (std::uint32_t a, const Reg128 &v), (a, v))                                                            \
    X(void, watch_hit, (std::uint32_t a, std::uint32_t v, const char *via), (a, v, via))                                       \
    X(void, watch_span, (std::uint32_t a, std::uint32_t n, const char *via), (a, n, via))                                      \
    X(bool, view_in_place, (std::uint32_t pc, void (*unit)(Cpu &, std::uint32_t, std::uint32_t)), (pc, unit))

struct EeLiveHost {
    std::uint64_t layout;
    std::uint8_t *ram;
    std::uint8_t *spr;
    const std::uint64_t *soft_epoch;
    bool watch_on;
    std::uint32_t watch_base, watch_end;
    void (*dispatch)(Cpu &c, std::uint32_t entry, std::uint32_t depth);
#define X(R, name, params, args) R(*name) params;
    PS2_EE_LIVE_FUNCTIONS(X)
#undef X
};

}

#ifdef PS2_LIVE_EE_DEFINE
namespace ps2 {
const EeLiveHost *g_ee_host = nullptr;
std::uint8_t *g_live_ram = nullptr;
std::uint8_t *g_live_spr = nullptr;
const std::uint64_t *g_live_soft_epoch = nullptr;
bool g_watch_on = false;
std::uint32_t g_watch_base = 0, g_watch_end = 0;
void dispatch(Cpu &c, std::uint32_t entry, std::uint32_t depth) { [[clang::musttail]] return g_ee_host->dispatch(c, entry, depth); }
#define X(R, name, params, args) \
    R name params { return g_ee_host->name args; }
PS2_EE_LIVE_FUNCTIONS(X)
#undef X
}
#endif
