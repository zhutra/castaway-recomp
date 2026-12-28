#include "gs/queue.hpp"
#include "dmac.hpp"
#include "hw.hpp"
#include "vif.hpp"
#include "vu_micro.hpp"
#include "ps2/generated.hpp"
#include "ps2/system.hpp"
#include "ps2/vu_ops.hpp"

#include <cstdio>

namespace ps2 {

constexpr std::uint32_t kFcr31Fixed = 0x01000001u;
constexpr std::uint32_t kFcr31Writable = 0x0083C078u;

std::uint32_t cfc1(Cpu &c, std::uint32_t reg) {
    return reg < 16 ? 0x2E30u : (c.fcr31 | kFcr31Fixed);
}

void ctc1(Cpu &c, std::uint32_t reg, std::uint32_t value) {
    if (reg == 31) c.fcr31 = value & kFcr31Writable;
}

constexpr std::uint32_t kPccrWritable = 0x800FFBFEu;

namespace {

bool perf_running(const Cpu &c, std::uint32_t n) {
    const std::uint32_t pccr = c.cop0[25], status = c.cop0[12], modes = (pccr >> (n * 10)) & 0x1Eu, event = (pccr >> (5 + n * 10)) & 31u;
    const std::uint32_t mode = status & 2u ? 2u : status & 4u ? 4u : 4u << ((status >> 3) & 3u);
    return (modes & mode) && (event == 1 || event == 12 || event == 13);
}

void perf_update(Cpu &c) {
    const std::uint64_t at = now();
    const std::uint32_t cycles = static_cast<std::uint32_t>(at - c.pcr_at);
    c.pcr_at = at;
    if (!(c.cop0[25] >> 31)) return;
    for (std::uint32_t n = 0; n < 2; ++n)
        if (perf_running(c, n)) c.pcr[n] += cycles;
}

}

std::uint32_t mfperf(Cpu &c, std::uint32_t spec) {
    if (!(spec & 1u)) return c.cop0[25];
    perf_update(c);
    return c.pcr[(spec >> 1) & 1u];
}

void mtperf(Cpu &c, std::uint32_t spec, std::uint32_t value) {
    perf_update(c);
    if (spec & 1u) c.pcr[(spec >> 1) & 1u] = value;
    else if (!(spec >> 1)) c.cop0[25] = value & kPccrWritable;
}

namespace {

std::uint32_t g_vi24 = 0;

void start_vu1(std::uint32_t address) {
    const fp::HostFloats host;
    if (gs::queue::vu_active()) {
        alignas(16) const std::uint32_t mscal[4] = {(0x14u << 24) | address, 0, 0, 0};
        vif::transfer(1, reinterpret_cast<const std::uint8_t *>(mscal), 1);
        return;
    }
    vu::code_changed(1);
    bool ends = false;
    for (const std::uint32_t pc : vu::reachable(g_vu1_code, 16383u, address * 8u))
        if (g_vu1_code[pc + 7] & 0x40u) {
            ends = true;
            break;
        }
    if (!ends) {
        std::fprintf(stderr, "[vu1] program at 0x%04X never ends, not started\n", (address * 8u) & 16383u);
        return;
    }
    vu::run(1, address * 8u);
}

}

std::uint32_t cfc2(Cpu &c, std::uint32_t reg) {
    Vu0Regs &v = c.vu0;
    switch (reg) {
    case 16: return v.status;
    case 17: return v.mac;
    case 18: return v.clip;
    case 19: return 0x2E30u;
    case 20: return v.r;
    case 21: return v.i;
    case 22: return v.q;
    case 24: return g_vi24;
    case 26: return v.tpc >> 3;
    case 27: return v.cmsar0;
    case 29: return vu::vu0_polling() ? 1u : 0u;
    case 31:
        drain_vu_thread();
        return vu::regs(1).cmsar0;
    default: return 0;
    }
}

void ctc2(Cpu &c, std::uint32_t reg, std::uint32_t value) {
    Vu0Regs &v = c.vu0;
    if (reg < 16) {
        if (reg) {
            v.vi[reg] = static_cast<std::uint16_t>(value);
            vu::vu0_vi_written(reg);
        }
        return;
    }
    switch (reg) {
    case 28:
        if (value & 3u) vu::cancel_vu0_poll();
        break;
    case 16: v.status = (v.status & 0x3Fu) | (value & 0xFC0u); break;
    case 18: v.clip = value & 0xFFFFFFu; break;
    case 20: v.r = value & 0x7FFFFFu; break;
    case 21: v.i = value; break;
    case 22: v.q = value; break;
    case 24: g_vi24 = value & 0x0C0Cu; break;
    case 27: v.cmsar0 = value & 0xFFFFu; break;
    case 31:
        vu::regs(1).cmsar0 = value & 0xFFFFu;
        start_vu1(value & 0xFFFFu);
        break;
    default: break;
    }
}

bool vu0_busy(Cpu &) { return vu::vu0_polling(); }
void vu0_wait(Cpu &) {}
std::uint8_t *vu0_data() { return g_vu0_mem; }

bool cpcond0(Cpu &) { return dmac::cpcond0(); }

}
