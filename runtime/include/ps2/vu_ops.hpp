#pragma once

#include "cpu.hpp"
#include "fpu.hpp"
#include "vu.hpp"

#if defined(__SSE4_1__)
#include <smmintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cfenv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <vector>

#define PS2_VU_INLINE inline __attribute__((always_inline))

namespace ps2 {
extern std::uint8_t g_vu1_code[16384];
}

namespace ps2::vuops {
struct FlagPipe;
}

namespace ps2::vu {

constexpr std::uint32_t kVu1Qwords = 1024;
constexpr std::uint32_t kStartCycle = 16;

struct Kick {
    static constexpr std::uint32_t kCycles = 2;
    static constexpr std::uint32_t kInactive = 0x80000000u;
    std::uint32_t address = 0, cycle = kInactive, pc = 0;
    std::uint32_t sent = 0, end = 0;
    bool eop = false;

    bool active() const { return static_cast<std::int32_t>(cycle) > 0; }
    void clear() { cycle = kInactive; }

    std::uint32_t progress(std::uint32_t now) const { return (now - cycle) / kCycles; }

    std::uint32_t before_store(std::uint32_t index, std::uint32_t now) const {
        if (!active()) return 0;
        const std::uint32_t offset = (index - address) & (kVu1Qwords - 1);
        const std::uint32_t p = progress(now);
        return offset >= sent && offset < p ? p : 0;
    }
};

constexpr unsigned kPipeVi = 128, kPipeQ = 144, kPipeP = 145, kPipeSize = 146;
using PipeState = std::array<std::uint8_t, kPipeSize>;

struct Entry {
    std::uint32_t pc = 0, cycle = kStartCycle;
    Kick packet;
    std::uint8_t q_wait = 0, p_wait = 0;
    alignas(8) const std::uint8_t *pending = nullptr;
    const std::uint8_t *code = g_vu1_code;
};
inline std::uint32_t loi(const std::uint8_t *code, std::uint32_t pc) {
    std::uint32_t v;
    std::memcpy(&v, code + pc, 4);
    return v;
}
static_assert(offsetof(Entry, pc) == 0);
static_assert(offsetof(Entry, cycle) == 4);
static_assert(offsetof(Entry, packet) == 8);
static_assert(offsetof(Entry, q_wait) == 32);
static_assert(offsetof(Entry, p_wait) == 33);
static_assert(offsetof(Entry, pending) == 40);
static_assert(offsetof(Entry, code) == 40 + sizeof(void *));

struct StoreNote {
    std::int16_t offset;
    std::uint8_t cycles, lanes;
};
constexpr unsigned kStoreGroup = 16;

void kick(Kick &packet, std::uint32_t limit = kVu1Qwords);
void kick(int unit, std::uint32_t address);
void late_stores(Kick &packet, std::uint32_t index, const StoreNote *notes, std::uint32_t now);
inline void abort_kick(Kick &packet) {
    if (!packet.active()) return;
    kick(packet, 0);
}
std::uint32_t top();
std::uint32_t itop();
std::uint32_t itop(int unit);
extern Entry *g_entry;
inline Entry &entry() { return *g_entry; }
void interpret(int unit, std::uint32_t pc);
void interpret_pipe(int unit, std::uint32_t pc, const vuops::FlagPipe *pipe);
bool stopped();
extern const std::atomic<bool> *g_stop;
inline void give_up(int unit, std::uint32_t address, std::uint32_t count) {
    if (count >= 1000000u) std::fprintf(stderr, "[vu%d] program at 0x%04X did not end\n", unit, address);
}
std::uint64_t vu0_key(std::uint32_t entry);
void vu0_restart(std::uint32_t entry);
void vu0_yield(std::uint32_t mask);

using ProgramFn = void (*)(Vu0Regs &r, std::uint8_t *mem);

struct Program {
    std::uint64_t key;
    ProgramFn function;
    int unit = 1;
};

void register_programs(const Program *programs, std::uint32_t count);

struct LiveHost {
    void (*interpret)(int unit, std::uint32_t pc);
    void (*interpret_pipe)(int unit, std::uint32_t pc, const vuops::FlagPipe *pipe);
    void (*kick)(Kick &packet, std::uint32_t limit);
    void (*late_stores)(Kick &packet, std::uint32_t index, const StoreNote *notes, std::uint32_t now);
    std::uint32_t (*top)();
    std::uint32_t (*itop)();
    std::uint32_t (*itop_unit)(int unit);
    Entry *entry;
    const std::atomic<bool> *stop;
    bool (*stopped)();
    std::uint64_t (*vu0_key)(std::uint32_t entry);
    void (*vu0_restart)(std::uint32_t entry);
    void (*vu0_yield)(std::uint32_t mask);
};

inline std::uint32_t lower_major(std::uint32_t lo) { return lo >> 25; }
inline bool branch_delay_exempt(std::uint32_t lo) {
    const std::uint32_t op = lower_major(lo);
    if (op == 0x40 && (lo & 0x3Cu) == 0x3Cu) {
        const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
        return index == 0x3E || index == 0x68 || index == 0x69;
    }
    switch (op) {
    case 0x04:
    case 0x10: case 0x12: case 0x13: case 0x14: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: case 0x1C: case 0x21: case 0x25: return true;
    default: return false;
    }
}
inline unsigned vi_written_reg(std::uint32_t lo, std::uint32_t hi) {
    if (hi & 0x80000000u) return 0;
    const unsigned dest = (lo >> 21) & 15u, it = (lo >> 16) & 15u, is = (lo >> 11) & 15u, id = (lo >> 6) & 15u;
    if ((lo >> 25) == 0x40u) {
        const unsigned funct = lo & 63u;
        if (funct < 0x3C) return funct == 0x32 ? it : (funct == 0x30 || funct == 0x31 || funct == 0x34 || funct == 0x35) ? id : 0;
        switch (((lo >> 6) & 31u) * 4u + (funct & 3u)) {
        case 0x34: case 0x36: return is;
        case 0x35: case 0x37: case 0x3C: case 0x68: case 0x69: return it;
        case 0x3E: return dest ? it : 0;
        default: return 0;
        }
    }
    switch (lo >> 25) {
    case 0x04: return dest ? it : 0;
    case 0x08: case 0x09: case 0x14: case 0x16: case 0x17: case 0x18: case 0x1A: case 0x1B: case 0x1C: case 0x21: case 0x25: return it;
    case 0x10: case 0x12: case 0x13: return 1u;
    default: return 0;
    }
}
inline bool is_branch(std::uint32_t lo) {
    const std::uint32_t op = lower_major(lo);
    return op == 0x20 || op == 0x21 || op == 0x24 || op == 0x25 || (op >= 0x28 && op <= 0x2F && op != 0x2A && op != 0x2B);
}
inline unsigned cond_branch_vi_reads(std::uint32_t lo, std::uint32_t hi) {
    if (hi & 0x80000000u) return 0;
    const std::uint32_t op = lower_major(lo);
    const unsigned is = (lo >> 11) & 15u, it = (lo >> 16) & 15u;
    if (op == 0x28 || op == 0x29) return ((1u << is) | (1u << it)) & ~1u;
    if (op >= 0x2C && op <= 0x2F) return (1u << is) & ~1u;
    return 0;
}
inline unsigned vu0_poll_mask(const std::uint8_t *code, std::uint32_t pc) {
    std::uint32_t lo, hi, delay_lo, delay_hi;
    std::memcpy(&lo, code + pc, 4);
    std::memcpy(&hi, code + pc + 4u, 4);
    std::memcpy(&delay_lo, code + ((pc + 8u) & 4095u), 4);
    std::memcpy(&delay_hi, code + ((pc + 12u) & 4095u), 4);
    const unsigned op = lo >> 25, is = (lo >> 11) & 15u, it = (lo >> 16) & 15u;
    if ((op != 0x28 && op != 0x29) || is == it ||
        hi != 0x2ffu || delay_hi != 0x2ffu || delay_lo != 0x8000033cu) return 0;
    const unsigned mask = ((1u << is) | (1u << it)) & ~1u;
    if ((lo & 0x7ffu) == 0x7ffu) return mask;
    std::uint32_t b_lo, b_hi, b_delay_lo, b_delay_hi;
    std::memcpy(&b_lo, code + ((pc + 16u) & 4095u), 4);
    std::memcpy(&b_hi, code + ((pc + 20u) & 4095u), 4);
    std::memcpy(&b_delay_lo, code + ((pc + 24u) & 4095u), 4);
    std::memcpy(&b_delay_hi, code + ((pc + 28u) & 4095u), 4);
    if (b_hi == 0x2ffu && b_lo == 0x400007fdu && b_delay_hi == 0x2ffu && b_delay_lo == 0x8000033cu) return mask;
    return 0;
}

inline bool branch_in_delay_slot(const std::uint8_t *code, std::uint32_t mask, std::uint32_t pc) {
    std::uint32_t lo, hi, next_lo, next_hi;
    std::memcpy(&lo, code + (pc & mask), 4);
    std::memcpy(&hi, code + ((pc + 4u) & mask), 4);
    std::memcpy(&next_lo, code + ((pc + 8u) & mask), 4);
    std::memcpy(&next_hi, code + ((pc + 12u) & mask), 4);
    return !(hi & 0x80000000u) && is_branch(lo) && !(next_hi & 0x80000000u) && is_branch(next_lo);
}
inline bool is_jump_register(std::uint32_t lo) { return lower_major(lo) == 0x24 || lower_major(lo) == 0x25; }
inline bool is_unconditional(std::uint32_t lo) { return lower_major(lo) == 0x20 || lower_major(lo) == 0x21; }
inline bool links(std::uint32_t lo) { return lower_major(lo) == 0x21 || lower_major(lo) == 0x25; }
inline std::uint32_t branch_target(std::uint32_t lo, std::uint32_t pc, std::uint32_t mask) {
    const std::int32_t imm11 = static_cast<std::int32_t>(lo << 21) >> 21;
    return (pc + 8u + static_cast<std::uint32_t>(imm11) * 8u) & mask;
}

inline std::vector<std::uint32_t> reachable(const std::uint8_t *code, std::uint32_t mask, std::uint32_t entry) {
    std::vector<std::uint8_t> seen((mask + 1) / 8, 0);
    std::vector<std::uint32_t> work{entry & mask}, out;
    while (!work.empty()) {
        std::uint32_t pc = work.back();
        work.pop_back();
        int stop_after = -1;
        for (int guard = 0; guard < 4096; ++guard) {
            const std::uint8_t need = stop_after == 0 ? 1u : 2u;
            if (seen[pc >> 3] & need) break;
            if (!(seen[pc >> 3] & 1u)) out.push_back(pc);
            seen[pc >> 3] |= stop_after == 0 ? 1u : 3u;
            if (stop_after == 0) break;
            if (stop_after > 0) --stop_after;
            std::uint32_t lo, hi;
            std::memcpy(&lo, code + pc, 4);
            std::memcpy(&hi, code + pc + 4, 4);
            if (hi & 0x40000000u) stop_after = 0;
            if (!(hi & 0x80000000u) && is_branch(lo)) {
                if (!is_jump_register(lo)) work.push_back(branch_target(lo, pc, mask));
                if (links(lo)) work.push_back((pc + 16u) & mask);
                if (is_unconditional(lo) || is_jump_register(lo)) stop_after = 0;
            }
            pc = (pc + 8u) & mask;
        }
    }
    std::vector<std::uint32_t> sorted(out);
    std::sort(sorted.begin(), sorted.end());
    return sorted;
}

inline std::uint32_t q_unit_latency(std::uint32_t lo, std::uint32_t hi) {
    if ((hi & 0x80000000u) || lower_major(lo) != 0x40 || (lo & 0x3Cu) != 0x3Cu) return 0;
    const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
    return index == 0x38 || index == 0x39 ? 7u : index == 0x3A ? 13u : 0u;
}

inline bool waits_q(std::uint32_t lo, std::uint32_t hi) {
    return !(hi & 0x80000000u) && lower_major(lo) == 0x40 && (lo & 0x3Fu) == 0x3Fu && ((lo >> 6) & 31u) == 0x0Eu;
}

inline std::uint32_t p_unit_latency(std::uint32_t lo, std::uint32_t hi) {
    if ((hi & 0x80000000u) || lower_major(lo) != 0x40 || (lo & 0x3Cu) != 0x3Cu) return 0;
    switch (((lo >> 6) & 31u) * 4u + (lo & 3u)) {
    case 0x70: return 11;
    case 0x71: case 0x72: case 0x79: return 18;
    case 0x73: return 24;
    case 0x74: case 0x75: case 0x7D: return 54;
    case 0x76: case 0x78: case 0x7A: return 12;
    case 0x7C: return 29;
    case 0x7E: return 44;
    default: return 0;
    }
}

inline bool waits_p(std::uint32_t lo, std::uint32_t hi) {
    return !(hi & 0x80000000u) && lower_major(lo) == 0x40 && (lo & 0x3Fu) == 0x3Fu && ((lo >> 6) & 31u) == 0x1Eu;
}

struct VfUse {
    std::uint8_t lanes_read[16] = {}, lanes_written[8] = {};
    std::uint8_t nr = 0, nw = 0, vi_load = 0, q_wait = 0, q_set = 0, p_wait = 0, p_set = 0;
    bool store = false;
    std::uint16_t vi_reads = 0;
    void read_vi(unsigned r) { vi_reads = static_cast<std::uint16_t>(vi_reads | ((1u << (r & 15u)) & ~1u)); }
    void read(unsigned r, unsigned m) {
        if (r)
            for (unsigned lane = 0; lane < 4; ++lane)
                if (m & (8u >> lane)) lanes_read[nr++] = static_cast<std::uint8_t>(r * 4u + lane);
    }
    void write(unsigned r, unsigned m) {
        if (r)
            for (unsigned lane = 0; lane < 4; ++lane)
                if (m & (8u >> lane)) lanes_written[nw++] = static_cast<std::uint8_t>(r * 4u + lane);
    }
};

inline VfUse vf_use(std::uint32_t lo, std::uint32_t hi) {
    VfUse u;
    const unsigned dest = (hi >> 21) & 15u, ft = (hi >> 16) & 31u, fs = (hi >> 11) & 31u, fd = (hi >> 6) & 31u, bc = 8u >> (hi & 3u), funct = hi & 63u;
    if (funct < 0x3C) {
        if (funct < 0x1C) {
            u.read(fs, dest);
            u.read(ft, bc);
        } else if (funct < 0x28) {
            u.read(fs, dest);
        } else if (funct == 0x2E) {
            u.read(fs, 0xE);
            u.read(ft, 0xE);
        } else {
            u.read(fs, dest);
            u.read(ft, dest);
        }
        u.write(fd, funct == 0x2E ? 0xE : dest);
    } else {
        const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
        if (index < 0x10 || (index >= 0x18 && index < 0x1C)) {
            u.read(fs, dest);
            u.read(ft, bc);
        } else if (index < 0x18 || index == 0x1D) {
            u.read(fs, dest);
            u.write(ft, dest);
        } else if (index == 0x1F) {
            u.read(fs, 0xE);
            u.read(ft, 1);
        } else if (index < 0x28) {
            u.read(fs, dest);
        } else if (index == 0x2E) {
            u.read(fs, 0xE);
            u.read(ft, 0xE);
        } else if (index < 0x2F) {
            u.read(fs, dest);
            u.read(ft, dest);
        }
    }
    if (hi & 0x80000000u) return u;
    const unsigned ldest = (lo >> 21) & 15u, lft = (lo >> 16) & 31u, lfs = (lo >> 11) & 31u, fsf = 8u >> ((lo >> 21) & 3u), ftf = 8u >> ((lo >> 23) & 3u);
    const unsigned it = (lo >> 16) & 15u, is = (lo >> 11) & 15u, major = lower_major(lo);
    if (major == 0x00 || major == 0x08 || major == 0x09 || major == 0x18 || major == 0x1A || major == 0x1B || major == 0x24 || major == 0x25 || (major >= 0x2C && major <= 0x2F)) u.read_vi(is);
    u.store = major == 0x01 || major == 0x05;
    if (major == 0x01) u.read_vi(it);
    if (major == 0x04 || major == 0x05 || major == 0x28 || major == 0x29) u.read_vi(is);
    if (major == 0x05 || major == 0x28 || major == 0x29) u.read_vi(it);
    if (major == 0x04) u.vi_load = it;
    if (major == 0x40 && (lo & 0x3Cu) != 0x3Cu) {
        const unsigned funct = lo & 0x3Fu;
        if (funct == 0x30 || funct == 0x31 || funct == 0x32 || funct == 0x34 || funct == 0x35) u.read_vi(is);
        if (funct == 0x30 || funct == 0x31 || funct == 0x34 || funct == 0x35) u.read_vi(it);
    }
    if (major == 0x40 && (lo & 0x3Cu) == 0x3Cu) {
        const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
        if (index == 0x34 || index == 0x36 || index == 0x3D || index == 0x3E || index == 0x3F || index == 0x6C) u.read_vi(is);
        u.store = index == 0x35 || index == 0x37 || index == 0x3F;
        if (u.store) u.read_vi(it);
        if (index == 0x3E) u.vi_load = it;
    }
    if (major == 0x00) u.write(lft, ldest);
    else if (major == 0x01) u.read(lfs, ldest);
    else if (major == 0x40 && (lo & 0x3Cu) == 0x3Cu) {
        const unsigned index = ((lo >> 6) & 31u) * 4u + (lo & 3u);
        switch (index) {
        case 0x30: u.read(lfs, ldest); u.write(lft, ldest); break;
        case 0x31: u.read(lfs, ((ldest >> 1) | (ldest << 3)) & 15u); u.write(lft, ldest); break;
        case 0x34: case 0x36: case 0x3D: case 0x40: case 0x41: case 0x64: u.write(lft, ldest); break;
        case 0x35: case 0x37: u.read(lfs, ldest); break;
        case 0x38: case 0x3A: u.read(lfs, fsf); u.read(lft, ftf); break;
        case 0x39: u.read(lft, ftf); break;
        case 0x3C: case 0x42: case 0x43: u.read(lfs, fsf); break;
        default: if (index >= 0x70) u.read(lfs, 0xF); break;
        }
    }
    u.q_set = static_cast<std::uint8_t>(q_unit_latency(lo, hi));
    u.q_wait = u.q_set || waits_q(lo, hi);
    if (const std::uint32_t p = p_unit_latency(lo, hi)) u.p_set = static_cast<std::uint8_t>(p - 1u);
    u.p_wait = u.p_set || waits_p(lo, hi);
    return u;
}

inline std::uint32_t issue(const VfUse &u, std::uint32_t cycle, const std::uint32_t (&ready)[32][4], const std::uint32_t (&vi_ready)[16]) {
    const std::uint32_t *lanes = &ready[0][0];
    for (unsigned i = 0; i < u.nr; ++i) cycle = std::max(cycle, lanes[u.lanes_read[i]]);
    for (unsigned m = u.vi_reads; m; m &= m - 1u) cycle = std::max(cycle, vi_ready[__builtin_ctz(m)]);
    return cycle;
}

inline void retire(const VfUse &u, std::uint32_t cycle, std::uint32_t (&ready)[32][4], std::uint32_t (&vi_ready)[16]) {
    std::uint32_t *lanes = &ready[0][0];
    for (unsigned i = 0; i < u.nw; ++i) lanes[u.lanes_written[i]] = cycle + 4u;
    if (u.vi_load) vi_ready[u.vi_load] = cycle + 4u;
}

inline std::uint32_t issue_cycle(const VfUse &u, std::uint32_t cycle, const std::uint32_t (&ready)[32][4], const std::uint32_t (&vi_ready)[16], std::uint32_t q_ready,
                                 std::uint32_t p_ready = 0) {
    cycle = issue(u, cycle, ready, vi_ready);
    if (u.p_wait) cycle = std::max(cycle, p_ready);
    return u.q_wait ? std::max(cycle, q_ready) : cycle;
}

inline unsigned pipe_stall(const PipeState &s, const VfUse &u) {
    unsigned wait = 0;
    for (unsigned i = 0; i < u.nr; ++i) wait = std::max<unsigned>(wait, s[u.lanes_read[i]]);
    for (unsigned m = u.vi_reads; m; m &= m - 1u) wait = std::max<unsigned>(wait, s[kPipeVi + static_cast<unsigned>(__builtin_ctz(m))]);
    if (u.q_wait) wait = std::max<unsigned>(wait, s[kPipeQ]);
    if (u.p_wait) wait = std::max<unsigned>(wait, s[kPipeP]);
    return wait ? wait - 1u : 0u;
}

inline PipeState pipe_step(const PipeState &s, const VfUse &u, unsigned stall) {
    PipeState o;
    for (unsigned i = 0; i < kPipeSize; ++i) o[i] = s[i] > stall + 1u ? static_cast<std::uint8_t>(s[i] - stall - 1u) : 0;
    for (unsigned i = 0; i < u.nw; ++i) o[u.lanes_written[i]] = 4;
    if (u.vi_load) o[kPipeVi + u.vi_load] = 4;
    if (u.q_set) o[kPipeQ] = u.q_set;
    if (u.p_set) o[kPipeP] = u.p_set;
    return o;
}

inline bool is_xgkick(std::uint32_t lo, std::uint32_t hi) {
    return !(hi & 0x80000000u) && lower_major(lo) == 0x40 && (lo & 0x7FFu) == 0x6FCu;
}

inline unsigned upper_pipe_flag_kind(std::uint32_t hi) {
    const unsigned dest = (hi >> 21) & 15u, funct = hi & 63u;
    if (funct < 0x3C) {
        if (funct == 0x2E) return 1u;
        if (!dest) return 0u;
        return (funct <= 0x0F || (funct >= 0x18 && funct <= 0x1C) || funct == 0x1E || (funct >= 0x20 && funct <= 0x2A) || funct == 0x2C || funct == 0x2D) ? 1u : 0u;
    }
    const unsigned index = ((hi >> 6) & 31u) * 4u + (funct & 3u);
    if (index == 0x1F) return 2u;
    if (index == 0x2E) return 1u;
    if (!dest) return 0u;
    return (index <= 0x0F || (index >= 0x18 && index <= 0x1C) || index == 0x1E || (index >= 0x20 && index <= 0x2A) || index == 0x2C || index == 0x2D) ? 1u : 0u;
}

inline void propagate_handoff(const std::uint8_t *code, std::uint32_t mask, const std::vector<std::uint32_t> &pcs,
                              std::uint32_t entry, const std::array<std::uint8_t, 2048> &in_pcs, std::array<std::uint8_t, 2048> &handoff) {
    bool any = false;
    for (std::uint32_t pc : pcs)
        if (handoff[pc >> 3]) { any = true; break; }
    if (!any) return;
    std::array<std::uint8_t, 2048> direct{};
    direct[(entry & mask) >> 3] = 1;
    for (std::uint32_t pc : pcs) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (!(hi & 0x80000000u) && is_branch(lo)) {
            if (!is_jump_register(lo)) direct[branch_target(lo, pc, mask) >> 3] = 1;
            if (links(lo)) direct[((pc + 16u) & mask) >> 3] = 1;
        }
    }
    struct Pred {
        std::uint16_t src;
        std::uint8_t via_branch;
        std::int32_t next;
    };
    std::array<std::int32_t, 2048> head;
    head.fill(-1);
    std::vector<Pred> edges;
    edges.reserve(pcs.size() * 2u);
    const auto add_pred = [&](std::uint32_t dst, std::uint32_t src, std::uint8_t via_branch) {
        const std::size_t di = dst >> 3;
        edges.push_back(Pred{static_cast<std::uint16_t>(src), via_branch, head[di]});
        head[di] = static_cast<std::int32_t>(edges.size() - 1u);
    };
    for (std::uint32_t pc : pcs) {
        const std::uint32_t slot = (pc + 8u) & mask;
        const std::uint32_t prev = (pc - 8u) & mask;
        bool continues = true;
        if (in_pcs[prev >> 3]) {
            std::uint32_t plo, phi;
            std::memcpy(&plo, code + prev, 4);
            std::memcpy(&phi, code + prev + 4, 4);
            const bool prev_lower = !(phi & 0x80000000u);
            if ((phi & 0x40000000u) || (prev_lower && (is_jump_register(plo) || is_unconditional(plo))))
                continues = direct[pc >> 3] != 0;
            if (prev_lower && is_branch(plo) && !is_jump_register(plo)) {
                const std::uint32_t tgt = branch_target(plo, prev, mask);
                if (in_pcs[tgt >> 3]) add_pred(tgt, pc, 1);
            }
        }
        if (continues && in_pcs[slot >> 3]) add_pred(slot, pc, 0);
    }
    std::array<std::uint16_t, 2048> vi_need{};
    std::vector<std::uint16_t> work;
    work.reserve(pcs.size());
    std::array<std::uint8_t, 2048> queued{};
    const auto enqueue = [&](std::uint32_t pc) {
        const std::size_t idx = pc >> 3;
        if (!queued[idx]) {
            queued[idx] = 1;
            work.push_back(static_cast<std::uint16_t>(pc));
        }
    };
    for (std::uint32_t pc : pcs) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        if (const unsigned rd = cond_branch_vi_reads(lo, hi)) {
            vi_need[pc >> 3] = static_cast<std::uint16_t>(rd);
            enqueue(pc);
        }
    }
    for (std::size_t q = 0; q < work.size(); ++q) {
        const std::uint32_t u = work[q];
        const std::size_t ui = u >> 3;
        queued[ui] = 0;
        const std::uint16_t need = vi_need[ui];
        for (std::int32_t ei = head[ui]; ei >= 0; ei = edges[ei].next) {
            const std::uint32_t p = edges[ei].src;
            const std::size_t pi = p >> 3;
            std::uint32_t lo, hi;
            std::memcpy(&lo, code + p, 4);
            std::memcpy(&hi, code + p + 4, 4);
            if (hi & 0x80000000u) continue;
            const unsigned wreg = !branch_delay_exempt(lo) ? vi_written_reg(lo, hi) : 0u;
            if (wreg && ((need >> wreg) & 1u)) {
                const std::uint16_t nv = static_cast<std::uint16_t>(vi_need[pi] | (1u << wreg));
                if (nv != vi_need[pi]) {
                    vi_need[pi] = nv;
                    enqueue(p);
                }
            }
        }
    }
    work.clear();
    constexpr std::uint8_t kMaxPipeDist = 12u;
    std::array<std::uint8_t, 2048> rem_dist{};
    std::array<std::uint8_t, 2048> need_div_status{};
    for (std::uint32_t pc : pcs) {
        const std::size_t idx = pc >> 3;
        if (!handoff[idx]) continue;
        rem_dist[idx] = kMaxPipeDist;
        need_div_status[idx] = 1;
        enqueue(pc);
    }
    for (std::size_t q = 0; q < work.size(); ++q) {
        const std::uint32_t u = work[q];
        const std::size_t ui = u >> 3;
        queued[ui] = 0;
        const std::uint8_t d = rem_dist[ui];
        const bool u_hop = handoff[ui] != 0;
        const bool u_div_st = need_div_status[ui] != 0;
        const std::uint16_t u_vi = vi_need[ui];
        const unsigned step = kMaxPipeDist + 1u - d;
        for (std::int32_t ei = head[ui]; ei >= 0; ei = edges[ei].next) {
            const std::uint32_t p = edges[ei].src;
            const std::size_t pi = p >> 3;
            if (handoff[pi]) continue;
            const bool via_branch = edges[ei].via_branch != 0;
            std::uint32_t lo, hi;
            std::memcpy(&lo, code + p, 4);
            std::memcpy(&hi, code + p + 4, 4);
            const bool has_lower = !(hi & 0x80000000u);
            const unsigned wreg = has_lower && !branch_delay_exempt(lo) ? vi_written_reg(lo, hi) : 0u;
            bool pull = u_hop && wreg != 0u && ((u_vi >> wreg) & 1u) != 0u;
            if (!pull && u_hop) {
                const bool has_kick = is_xgkick(lo, hi);
                if (!via_branch) {
                    const bool has_e = (hi & 0x40000000u) != 0u;
                    const bool has_pending = has_lower && (is_branch(lo) || has_kick);
                    if (has_e || has_pending) pull = true;
                } else if (has_kick) {
                    pull = true;
                }
            }
            const unsigned fkind = upper_pipe_flag_kind(hi);
            const bool flushes_status = (fkind & 1u) != 0u || (has_lower && lower_major(lo) == 0x15u);
            if (!pull && (d > 0 || u_div_st)) {
                if (d > 0 && step <= 3u && fkind != 0u) {
                    pull = true;
                } else {
                    const VfUse fu = vf_use(lo, hi);
                    if ((d > 0 && ((step <= 3u && (fu.nw > 0 || fu.vi_load)) || (fu.q_set > 0 && step < fu.q_set))) ||
                        (u_div_st && fu.q_set > 0 && !flushes_status))
                        pull = true;
                }
            }
            if (pull) {
                handoff[pi] = 1;
                rem_dist[pi] = kMaxPipeDist;
                need_div_status[pi] = 1;
                enqueue(p);
            } else {
                bool changed = false;
                if (d > 1u && rem_dist[pi] < d - 1u) {
                    rem_dist[pi] = static_cast<std::uint8_t>(d - 1u);
                    changed = true;
                }
                if (u_div_st && !flushes_status && !need_div_status[pi]) {
                    need_div_status[pi] = 1;
                    changed = true;
                }
                if (changed) enqueue(p);
            }
        }
    }
}

struct StallPlan {
    struct Edge {
        std::uint32_t from, to;
        std::vector<std::uint8_t> next;
    };
    bool ok = true;
    bool any_tracked = false;
    unsigned start = 0;
    std::vector<std::uint8_t> stall;
    std::vector<std::uint8_t> tracked;
    std::vector<std::uint8_t> stall_varies;
    std::vector<std::vector<std::uint8_t>> by_state;
    std::vector<Edge> edges;
    std::vector<std::vector<PipeState>> exits;

    const Edge *edge(std::uint32_t from, std::uint32_t to) const {
        for (const Edge &e : edges)
            if (e.from == from && e.to == to) return &e;
        return nullptr;
    }
};

inline StallPlan stall_plan(const std::uint8_t *code, std::uint32_t mask, const std::vector<std::uint32_t> &pcs, std::uint32_t entry,
                            const std::vector<std::uint32_t> *jump_targets = nullptr, const std::set<std::uint32_t> &handoffs = {},
                            const std::map<std::uint32_t, std::vector<std::uint32_t>> *returns = nullptr) {
    constexpr std::size_t kMaxStates = 24, kMaxSteps = 200000;
    const std::size_t slots = (mask + 1u) / 8u;
    StallPlan plan;
    plan.stall.assign(slots, 0);
    plan.tracked.assign(slots, 0);
    plan.stall_varies.assign(slots, 0);
    plan.by_state.resize(slots);
    plan.exits.resize(slots);
    entry &= mask;
    std::vector<VfUse> use(slots);
    std::vector<std::uint32_t> lower(slots, 0), upper(slots, 0);
    std::vector<std::uint8_t> in(slots, 0), direct(slots, 0);
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        std::memcpy(&lower[at], code + pc, 4);
        std::memcpy(&upper[at], code + pc + 4, 4);
        use[at] = vf_use(lower[at], upper[at]);
        in[at] = 1;
    }
    direct[entry >> 3] = 1;
    std::vector<std::uint32_t> dynamic;
    if (jump_targets)
        for (std::uint32_t t : *jump_targets)
            if (in[(t & mask) >> 3]) {
                dynamic.push_back(t & mask);
                direct[(t & mask) >> 3] = 1;
            }
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        if (!(upper[at] & 0x80000000u) && is_branch(lower[at]) && !is_jump_register(lower[at])) direct[(branch_target(lower[at], pc, mask) & mask) >> 3] = 1;
    }
    struct Next {
        std::uint32_t pc[2];
        unsigned n = 0;
        const std::vector<std::uint32_t> *more = nullptr;
        unsigned size() const { return n + (more ? static_cast<unsigned>(more->size()) : 0u); }
        std::uint32_t at(unsigned k) const { return k < n ? pc[k] : (*more)[k - n]; }
    };
    const auto successors = [&](std::uint32_t pc) {
        Next s;
        const std::uint32_t prev = (pc - 8u) & mask, after = (pc + 8u) & mask;
        const std::size_t p = prev >> 3;
        bool slot = false, continues = true;
        if (in[p]) {
            const bool lower_op = !(upper[p] & 0x80000000u);
            if (upper[p] & 0x40000000u || (lower_op && is_jump_register(lower[p]))) {
                slot = true;
                continues = false;
                if (!(upper[p] & 0x40000000u) && returns) {
                    if (const auto own = returns->find(prev); own != returns->end()) s.more = &own->second;
                } else if (!(upper[p] & 0x40000000u) && !dynamic.empty()) {
                    s.more = &dynamic;
                }
            } else if (lower_op && is_branch(lower[p])) {
                slot = true;
                continues = !is_unconditional(lower[p]);
                const std::uint32_t target = branch_target(lower[p], prev, mask) & mask;
                if (in[target >> 3]) s.pc[s.n++] = target;
            }
        }
        if ((continues || (slot && direct[pc >> 3])) && in[after >> 3] && !(s.n && s.pc[0] == after)) s.pc[s.n++] = after;
        return s;
    };
    struct Need {
        std::uint64_t w[3] = {};
        bool test(unsigned i) const { return (w[i >> 6] >> (i & 63u)) & 1u; }
        void set(unsigned i) { w[i >> 6] |= 1ull << (i & 63u); }
        void merge(const Need &o) {
            for (int i = 0; i < 3; ++i) w[i] |= o.w[i];
        }
    };
    const auto jump_slot = [&](std::uint32_t pc) {
        const auto prev = ((pc - 8u) & mask) >> 3;
        return mask == 16383u && in[prev] && !(upper[prev] & 0xC0000000u) && is_jump_register(lower[prev]) && !(returns && returns->count((pc - 8u) & mask));
    };
    std::vector<Need> reads(slots), near1(slots), near2(slots);
    std::vector<std::uint8_t> q_distance(slots, 255), p_distance(slots, 255);
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        const VfUse &u = use[at];
        for (unsigned i = 0; i < u.nr; ++i) reads[at].set(u.lanes_read[i]);
        for (unsigned m = u.vi_reads; m; m &= m - 1u) reads[at].set(kPipeVi + static_cast<unsigned>(__builtin_ctz(m)));
        if (u.q_wait) q_distance[at] = 0;
        if (u.p_wait) p_distance[at] = 0;
        if (jump_slot(pc) || handoffs.count(pc)) {
            for (auto &word : reads[at].w) word = ~0ull;
        }
    }
    for (int round = 0; round < 2; ++round) {
        std::vector<Need> &from = round ? near1 : reads, &to = round ? near2 : near1;
        for (std::uint32_t pc : pcs) {
            const std::size_t at = pc >> 3;
            to[at] = reads[at];
            const Next s = successors(pc);
            for (unsigned k = 0; k < s.size(); ++k) to[at].merge(from[s.at(k) >> 3]);
        }
    }
    for (int round = 0; round < 12; ++round)
        for (std::uint32_t pc : pcs) {
            const Next s = successors(pc);
            for (unsigned k = 0; k < s.size(); ++k) q_distance[pc >> 3] = static_cast<std::uint8_t>(std::min<unsigned>(q_distance[pc >> 3], q_distance[s.at(k) >> 3] + 1u));
        }
    for (int round = 0; round < 54; ++round)
        for (std::uint32_t pc : pcs) {
            const Next s = successors(pc);
            for (unsigned k = 0; k < s.size(); ++k) p_distance[pc >> 3] = static_cast<std::uint8_t>(std::min<unsigned>(p_distance[pc >> 3], p_distance[s.at(k) >> 3] + 1u));
        }
    const auto canonical = [&](PipeState s, std::uint32_t pc) {
        for (unsigned i = 0; i < kPipeQ; ++i)
            if (!near2[pc >> 3].test(i)) s[i] = 0;
        if (q_distance[pc >> 3] > 11) s[kPipeQ] = 0;
        if (p_distance[pc >> 3] > 52 || s[kPipeP] <= p_distance[pc >> 3] + 1u) s[kPipeP] = 0;
        return s;
    };
    std::vector<std::vector<PipeState>> states(slots);
    std::vector<std::size_t> done(slots, 0);
    std::vector<std::uint32_t> work;
    const auto reach = [&](std::uint32_t pc, const PipeState &raw) {
        const PipeState s = canonical(raw, pc);
        std::vector<PipeState> &v = states[pc >> 3];
        for (const PipeState &known : v)
            if (known == s) return;
        if (v.size() >= kMaxStates) {
            plan.ok = false;
            return;
        }
        v.push_back(s);
        work.push_back(pc);
    };
    reach(entry, PipeState{});
    for (std::size_t steps = 0; !work.empty() && plan.ok; ++steps) {
        if (steps > kMaxSteps) {
            plan.ok = false;
            break;
        }
        const std::uint32_t pc = work.back();
        work.pop_back();
        const std::size_t at = pc >> 3;
        const Next s = successors(pc);
        for (; done[at] < states[at].size(); ++done[at]) {
            const PipeState now = states[at][done[at]];
            const PipeState after = pipe_step(now, use[at], pipe_stall(now, use[at]));
            for (unsigned k = 0; k < s.size(); ++k) reach(s.at(k), after);
        }
    }
    if (!plan.ok) return plan;
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        const std::vector<PipeState> &v = states[at];
        if (v.empty()) continue;
        std::vector<std::uint8_t> stalls;
        for (const PipeState &s : v) stalls.push_back(static_cast<std::uint8_t>(pipe_stall(s, use[at])));
        plan.stall[at] = stalls[0];
        if (jump_slot(pc) || handoffs.count(pc)) {
            bool busy = false;
            for (std::size_t i = 0; i < v.size(); ++i) {
                auto pending = handoffs.count(pc) ? v[i] : pipe_step(v[i], use[at], stalls[i]);
                pending[kPipeQ] = 0;
                pending[kPipeP] = 0;
                for (unsigned r = 0; r < kPipeQ; ++r) {
                    if (pending[r] <= 1) pending[r] = 0;
                    else busy = true;
                }
                plan.exits[at].push_back(pending);
            }
            if (!busy) {
                plan.exits[at].clear();
            } else if (std::all_of(plan.exits[at].begin() + 1, plan.exits[at].end(), [&](const PipeState &p) { return p == plan.exits[at][0]; })) {
                plan.exits[at].resize(1);
            }
        }
        if (v.size() > 1) {
            plan.tracked[at] = 1;
            if (std::any_of(stalls.begin() + 1, stalls.end(), [&](std::uint8_t x) { return x != stalls[0]; })) {
                plan.stall_varies[at] = 1;
                plan.by_state[at] = stalls;
            }
        }
        const Next s = successors(pc);
        for (unsigned k = 0; k < s.size(); ++k) {
            const std::vector<PipeState> &target = states[s.at(k) >> 3];
            if (target.size() < 2) continue;
            StallPlan::Edge e{pc, s.at(k), {}};
            for (std::size_t i = 0; i < v.size(); ++i) {
                const PipeState after = canonical(pipe_step(v[i], use[at], stalls[i]), s.at(k));
                std::size_t found = 0;
                while (found < target.size() && !(target[found] == after)) ++found;
                if (found == target.size()) return plan.ok = false, plan;
                e.next.push_back(static_cast<std::uint8_t>(found));
            }
            plan.edges.push_back(std::move(e));
        }
    }
    for (std::uint32_t pc : pcs) {
        const std::size_t at = pc >> 3;
        if (plan.stall_varies[at] || plan.exits[at].size() > 1) {
            plan.any_tracked = true;
            break;
        }
    }
    if (!plan.any_tracked) {
        std::fill(plan.tracked.begin(), plan.tracked.end(), 0);
        plan.edges.clear();
    }
    for (std::size_t i = 0; i < states[entry >> 3].size(); ++i)
        if (states[entry >> 3][i] == PipeState{}) plan.start = static_cast<unsigned>(i);
    return plan;
}

inline bool reads_q(std::uint32_t hi) {
    const unsigned funct = hi & 63u, op = funct < 0x3C ? funct : ((hi >> 6) & 31u) * 4u + (funct & 3u);
    return op == 0x1C || op == 0x20 || op == 0x21 || op == 0x24 || op == 0x25;
}

enum QRead : std::uint8_t { kQDynamic, kQNew, kQOld };

inline QRead q_read_kind(const std::uint8_t *code, std::uint32_t mask, const std::vector<std::uint32_t> &pcs, std::uint32_t entry, std::uint32_t pc) {
    const auto load = [&](std::uint32_t a, std::uint32_t &lo, std::uint32_t &hi) {
        std::memcpy(&lo, code + (a & mask), 4);
        std::memcpy(&hi, code + (a & mask) + 4, 4);
    };
    pc &= mask;
    entry &= mask;
    std::vector<std::uint8_t> in((mask + 1u) / 8u, 0), direct((mask + 1u) / 8u, 0);
    for (std::uint32_t a : pcs) in[(a & mask) >> 3] = 1;
    if (!in[pc >> 3]) return kQDynamic;
    {
        std::uint32_t lo, hi;
        load(pc, lo, hi);
        if (waits_q(lo, hi) || q_unit_latency(lo, hi)) return kQNew;
    }
    std::vector<std::pair<std::uint32_t, std::uint32_t>> jumps;
    direct[entry >> 3] = 1;
    for (std::uint32_t a : pcs) {
        std::uint32_t lo, hi;
        load(a, lo, hi);
        if (!(hi & 0x80000000u) && is_branch(lo) && !is_jump_register(lo)) {
            const std::uint32_t target = branch_target(lo, a, mask);
            direct[target >> 3] = 1;
            if (in[((a + 8u) & mask) >> 3] && in[target >> 3]) jumps.emplace_back(target, (a + 8u) & mask);
        }
    }
    const auto preds = [&](std::uint32_t y) {
        std::vector<std::uint32_t> out;
        const std::uint32_t x = (y - 8u) & mask, b = (y - 16u) & mask;
        if (in[x >> 3]) {
            bool continues = true;
            if (in[b >> 3]) {
                std::uint32_t lo, hi;
                load(b, lo, hi);
                const bool lower_op = !(hi & 0x80000000u);
                if ((hi & 0x40000000u) || (lower_op && is_jump_register(lo))) continues = false;
                else if (lower_op && is_branch(lo)) continues = !is_unconditional(lo);
            }
            if (continues || direct[x >> 3]) out.push_back(x);
        }
        for (const auto &[target, slot] : jumps)
            if (target == y && std::find(out.begin(), out.end(), slot) == out.end()) out.push_back(slot);
        return out;
    };
    const auto contexts = [&](std::uint32_t div) {
        std::vector<std::vector<std::uint32_t>> out;
        std::vector<std::vector<std::uint32_t>> stack{{div}};
        while (!stack.empty() && out.size() < 64) {
            const std::vector<std::uint32_t> chain = std::move(stack.back());
            stack.pop_back();
            const std::vector<std::uint32_t> from = preds(chain.back());
            if (chain.size() == 4 || from.empty() || chain.back() == entry) {
                std::vector<std::uint32_t> c(chain.rbegin(), chain.rend() - 1);
                out.push_back(std::move(c));
                if (chain.size() == 4 || from.empty()) continue;
            }
            for (std::uint32_t p : from) {
                std::vector<std::uint32_t> next = chain;
                next.push_back(p);
                stack.push_back(std::move(next));
            }
        }
        return out;
    };
    const auto complete = [&](const std::vector<std::uint32_t> &context, const std::vector<std::uint32_t> &back, std::uint32_t latency) {
        std::vector<std::uint32_t> order = context;
        order.insert(order.end(), back.rbegin(), back.rend());
        std::uint32_t ready[32][4] = {}, vi_ready[16] = {};
        std::uint32_t cycle = 0, issued = 0, p_ready = 0;
        for (std::size_t i = 0; i < order.size(); ++i) {
            std::uint32_t lo, hi;
            load(order[i], lo, hi);
            const VfUse u = vf_use(lo, hi);
            cycle = issue(u, cycle + 1u, ready, vi_ready);
            if (u.p_wait) cycle = std::max(cycle, p_ready);
            if (u.p_set) p_ready = cycle + u.p_set;
            if (i == context.size()) issued = cycle;
            retire(u, cycle, ready, vi_ready);
        }
        return cycle >= issued + latency;
    };
    bool any_new = false, any_old = false;
    unsigned budget = 4096;
    std::vector<std::vector<std::uint32_t>> stack{{pc}};
    while (!stack.empty()) {
        if (!--budget) return kQDynamic;
        const std::vector<std::uint32_t> path = std::move(stack.back());
        stack.pop_back();
        const std::uint32_t at = path.back();
        if (path.size() > 1) {
            std::uint32_t lo, hi;
            load(at, lo, hi);
            if (const std::uint32_t latency = q_unit_latency(lo, hi)) {
                for (const std::vector<std::uint32_t> &context : contexts(at)) (complete(context, path, latency) ? any_new : any_old) = true;
                if (any_new && any_old) return kQDynamic;
                continue;
            }
            if (waits_q(lo, hi) || path.size() > 15) {
                any_new = true;
                continue;
            }
        }
        const std::vector<std::uint32_t> from = preds(at);
        if (from.empty() && at != entry) any_new = true;
        for (std::uint32_t p : from) {
            std::vector<std::uint32_t> next = path;
            next.push_back(p);
            stack.push_back(std::move(next));
        }
        if (any_new && any_old) return kQDynamic;
    }
    return any_old ? kQOld : kQNew;
}

inline std::uint64_t program_key_moved(const std::uint8_t *code, const std::vector<std::uint32_t> &pcs, std::uint32_t entry, std::uint32_t mask) {
    std::uint64_t h = 0xCBF29CE484222325ull ^ 0x4D4F564544ull;
    const auto mix = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            h ^= (v >> (i * 8)) & 0xFFu;
            h *= 0x100000001B3ull;
        }
    };
    const std::size_t first = static_cast<std::size_t>(std::lower_bound(pcs.begin(), pcs.end(), entry & mask) - pcs.begin());
    for (std::size_t k = 0; k < pcs.size(); ++k) {
        const std::uint32_t pc = pcs[(first + k) % pcs.size()];
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        mix((pc - entry) & mask);
        if (hi & 0x80000000u) {
            h ^= 0x100u;
            h *= 0x100000001B3ull;
        } else {
            mix(lo);
        }
        mix(hi);
    }
    return h;
}

inline std::uint64_t program_key(const std::uint8_t *code, const std::vector<std::uint32_t> &pcs, std::uint32_t entry) {
    std::uint64_t h = 0xCBF29CE484222325ull ^ entry;
    const auto mix = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            h ^= (v >> (i * 8)) & 0xFFu;
            h *= 0x100000001B3ull;
        }
    };
    for (std::uint32_t pc : pcs) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, code + pc, 4);
        std::memcpy(&hi, code + pc + 4, 4);
        mix(pc);
        mix(lo);
        mix(hi);
    }
    return h;
}

}

namespace ps2::vuops {

PS2_VU_INLINE float fin(std::uint32_t x) {
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) x &= 0x80000000u;
    else if (e == 0x7F800000u) x = (x & 0x80000000u) | 0x7F7FFFFFu;
    float f;
    std::memcpy(&f, &x, 4);
    return f;
}

PS2_VU_INLINE std::uint32_t fout(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t e = x & 0x7F800000u;
    if (!e) return x & 0x80000000u;
    if (e == 0x7F800000u) return (x & 0x80000000u) | 0x7F7FFFFFu;
    return x;
}

PS2_VU_INLINE float norm(float f) { return fin(fout(f)); }
PS2_VU_INLINE std::uint32_t add(std::uint32_t a, std::uint32_t b) { return fout(fin(a) + fin(b)); }
PS2_VU_INLINE std::uint32_t sub(std::uint32_t a, std::uint32_t b) { return fout(fin(a) - fin(b)); }
PS2_VU_INLINE std::uint32_t mul(std::uint32_t a, std::uint32_t b) { return fout(fin(a) * fin(b)); }
PS2_VU_INLINE std::uint32_t madd(std::uint32_t acc, std::uint32_t a, std::uint32_t b) { return fout(fin(acc) + norm(fin(a) * fin(b))); }
PS2_VU_INLINE std::uint32_t msub(std::uint32_t acc, std::uint32_t a, std::uint32_t b) { return fout(fin(acc) - norm(fin(a) * fin(b))); }
PS2_VU_INLINE std::uint32_t max(std::uint32_t a, std::uint32_t b) { return fp::max(a, b); }
PS2_VU_INLINE std::uint32_t min(std::uint32_t a, std::uint32_t b) { return fp::min(a, b); }

typedef std::uint32_t v4u __attribute__((vector_size(16)));
typedef std::int32_t v4i __attribute__((vector_size(16)));
typedef float v4f __attribute__((vector_size(16)));

PS2_VU_INLINE v4u vload(const Reg128 &r) {
    v4u v;
    std::memcpy(&v, &r, 16);
    return v;
}
PS2_VU_INLINE void vstore(Reg128 &r, v4u v) { std::memcpy(&r, &v, 16); }
PS2_VU_INLINE v4u vload_ptr(const void *p) {
    v4u v;
    std::memcpy(&v, p, 16);
    return v;
}
PS2_VU_INLINE v4u vsplat(std::uint32_t x) { return v4u{x, x, x, x}; }
PS2_VU_INLINE v4u vsel(v4u old, v4u now, v4u mask) { return (now & mask) | (old & ~mask); }
template <int A, int B, int C, int D>
PS2_VU_INLINE v4u vswz(v4u v) { return __builtin_shufflevector(v, v, A, B, C, D); }
PS2_VU_INLINE v4u vfix_generic(v4u x) {
    const v4i clamped = __builtin_elementwise_min((v4i)(x & 0x7FFFFFFFu), (v4i){0x7F7FFFFF, 0x7F7FFFFF, 0x7F7FFFFF, 0x7F7FFFFF});
    const v4i normal = (v4f)clamped >= (v4f)(v4i){0x00800000, 0x00800000, 0x00800000, 0x00800000};
    return (x & 0x80000000u) | (v4u)(clamped & normal);
}
#if defined(__SSE4_1__)
PS2_VU_INLINE v4u vfix(v4u x) {
    const __m128i xi = (__m128i)x;
    const __m128i magnitude = _mm_and_si128(xi, _mm_set1_epi32(0x7FFFFFFF));
    const __m128i clamped = _mm_min_epu32(magnitude, _mm_set1_epi32(0x7F7FFFFF));
    const __m128i normal = _mm_cmpgt_epi32(clamped, _mm_set1_epi32(0x007FFFFF));
    return (v4u)_mm_or_si128(_mm_and_si128(xi, _mm_set1_epi32(static_cast<int>(0x80000000u))), _mm_and_si128(clamped, normal));
}
#elif defined(__SSE2__)
PS2_VU_INLINE v4u vfix(v4u x) {
    const __m128i xi = (__m128i)x;
    const __m128 magnitude = _mm_castsi128_ps(_mm_and_si128(xi, _mm_set1_epi32(0x7FFFFFFF)));
    const __m128 clamped = _mm_min_ps(magnitude, _mm_castsi128_ps(_mm_set1_epi32(0x7F7FFFFF)));
    const __m128 normal = _mm_cmpge_ps(clamped, _mm_castsi128_ps(_mm_set1_epi32(0x00800000)));
    return (v4u)_mm_or_si128(_mm_and_si128(xi, _mm_set1_epi32(static_cast<int>(0x80000000u))), _mm_castps_si128(_mm_and_ps(clamped, normal)));
}
#else
PS2_VU_INLINE v4u vfix(v4u x) { return vfix_generic(x); }
#endif
PS2_VU_INLINE v4f vin(v4u x) { return (v4f)vfix(x); }
PS2_VU_INLINE v4u vout(v4f f) { return vfix((v4u)f); }
PS2_VU_INLINE v4f vnorm(v4f f) { return (v4f)vfix((v4u)f); }
PS2_VU_INLINE v4u vaddn(v4u a, v4u b) { return vout((v4f)a + (v4f)b); }
PS2_VU_INLINE v4u vsubn(v4u a, v4u b) { return vout((v4f)a - (v4f)b); }
PS2_VU_INLINE v4u vmuln(v4u a, v4u b) { return vout((v4f)a * (v4f)b); }
PS2_VU_INLINE v4u vmaddn(v4u acc, v4u a, v4u b) { return vout((v4f)acc + vnorm((v4f)a * (v4f)b)); }
PS2_VU_INLINE v4u vmsubn(v4u acc, v4u a, v4u b) { return vout((v4f)acc - vnorm((v4f)a * (v4f)b)); }
PS2_VU_INLINE v4u vadd(v4u a, v4u b) { return vaddn(vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vsub(v4u a, v4u b) { return vsubn(vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vmul(v4u a, v4u b) { return vmuln(vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vmadd(v4u acc, v4u a, v4u b) { return vmaddn(vfix(acc), vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vmsub(v4u acc, v4u a, v4u b) { return vmsubn(vfix(acc), vfix(a), vfix(b)); }
PS2_VU_INLINE v4u vturn(v4u a, v4u b) { return (v4u)((v4i)(a & b) >> 31) >> 1; }
PS2_VU_INLINE v4u vmax(v4u a, v4u b) {
    const v4u t = vturn(a, b);
    return (v4u)__builtin_elementwise_max((v4i)(a ^ t), (v4i)(b ^ t)) ^ t;
}
PS2_VU_INLINE v4u vmin(v4u a, v4u b) {
    const v4u t = vturn(a, b);
    return (v4u)__builtin_elementwise_min((v4i)(a ^ t), (v4i)(b ^ t)) ^ t;
}
PS2_VU_INLINE v4u vabs(v4u a) { return a & 0x7FFFFFFFu; }
PS2_VU_INLINE v4u vftoi_generic(v4u x, int fraction) {
    const v4f f = (v4f)vfix(x) * static_cast<float>(1u << fraction);
    const v4i big = f >= 2147483648.0f;
    const v4i small = f < -2147483648.0f;
    const v4i out = big | small;
    const v4i t = __builtin_convertvector((v4f)((v4i)f & ~out), v4i);
    return (v4u)((t & ~out) | (big & 0x7FFFFFFF) | (small & (v4i)vsplat(0x80000000u)));
}
#if defined(__SSE2__)
PS2_VU_INLINE v4u vftoi_clean(v4u x, int fraction) {
    const __m128 f = _mm_mul_ps((__m128)x, _mm_set1_ps(static_cast<float>(1u << fraction)));
    const __m128i t = _mm_cvttps_epi32(f);
    const __m128 big = _mm_cmpge_ps(f, _mm_set1_ps(2147483648.0f));
    return (v4u)_mm_xor_si128(t, _mm_castps_si128(big));
}
PS2_VU_INLINE v4u vftoi(v4u x, int fraction) { return vftoi_clean(vfix(x), fraction); }
#else
PS2_VU_INLINE v4u vftoi(v4u x, int fraction) { return vftoi_generic(x, fraction); }
PS2_VU_INLINE v4u vftoi_clean(v4u x, int fraction) { return vftoi_generic(x, fraction); }
#endif
PS2_VU_INLINE v4u vitof(v4u x, int fraction) {
    const v4i v = (v4i)x;
    v4f f = __builtin_convertvector(v, v4f);
    if (__builtin_reduce_or((v4i)(x + 0x01000000u > 0x02000000u))) {
        const v4i big = f >= 2147483648.0f;
        const v4i back = __builtin_convertvector((v4f)((v4i)f & ~big), v4i);
        const v4i over = big | ((v >= 0) & (back > v)) | ((v < 0) & (back < v));
        f = (v4f)((v4i)f + over);
    }
    return (v4u)(f * (1.0f / static_cast<float>(1u << fraction)));
}

PS2_VU_INLINE void flags(Vu0Regs &r, const Reg128 &v, unsigned dest) {
    std::uint32_t mac = 0;
    for (int i = 0; i < 4; ++i) {
        if (!(dest & (8u >> i))) continue;
        const std::uint32_t bit = 3u - static_cast<std::uint32_t>(i);
        const std::uint32_t x = v.w[i];
        if (!(x & 0x7F800000u)) mac |= 1u << bit;
        if (x & 0x80000000u) mac |= 1u << (bit + 4);
        if ((x & 0x7FFFFFFFu) == 0x7FFFFFFFu) mac |= 1u << (bit + 12);
    }
    r.mac = mac;
    std::uint32_t status = r.status & 0xFF0u;
    if (mac & 0x000Fu) status |= 0x1u;
    if (mac & 0x00F0u) status |= 0x2u;
    if (mac & 0x0F00u) status |= 0x4u;
    if (mac & 0xF000u) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    r.status = (status & ~0x30u) | (r.status & 0x30u);
}

#if defined(__SSE2__)
inline constexpr std::uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
PS2_VU_INLINE void flags(Vu0Regs &r, v4u v, unsigned dest) {
    const __m128i x = (__m128i)v;
    const unsigned zero = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128()))));
    const unsigned sign = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(x)));
    const unsigned over = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7FFFFFFF)), _mm_set1_epi32(0x7FFFFFFF)))));
    const std::uint32_t z = kReverse4[zero] & dest, s = kReverse4[sign] & dest, o = kReverse4[over] & dest;
    r.mac = z | (s << 4) | (o << 12);
    std::uint32_t status = r.status & 0xFF0u;
    if (z) status |= 0x1u;
    if (s) status |= 0x2u;
    if (o) status |= 0x8u;
    status |= (status & 0xFu) << 6;
    r.status = (status & ~0x30u) | (r.status & 0x30u);
}
#else
PS2_VU_INLINE void flags(Vu0Regs &r, v4u v, unsigned dest) {
    Reg128 uf;
    std::memcpy(&uf, &v, 16);
    flags(r, uf, dest);
}
#endif

PS2_VU_INLINE std::uint32_t clip_value(const Vu0Regs &r, const Reg128 &s, std::uint32_t w) {
    const std::int32_t lim = fp::key(w & fp::kAbs);
    std::uint32_t f = 0;
    for (int i = 0; i < 3; ++i) {
        const std::int32_t x = fp::key(s.w[i]);
        if (x > lim) f |= 1u << (i * 2);
        if (x < -lim) f |= 2u << (i * 2);
    }
    return ((r.clip << 6) | f) & 0xFFFFFFu;
}

inline constexpr std::uint8_t kClipSpread[8] = {0, 1, 4, 5, 16, 17, 20, 21};
PS2_VU_INLINE std::uint32_t vclip_value(const Vu0Regs &r, const Reg128 &s, std::uint32_t w) {
#if defined(__SSE2__)
    __m128i v;
    std::memcpy(&v, &s, 16);
    const __m128i zero_exp = _mm_cmpeq_epi32(_mm_and_si128(v, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    const __m128i mag = _mm_andnot_si128(zero_exp, _mm_and_si128(v, _mm_set1_epi32(0x7FFFFFFF)));
    const std::uint32_t lim = (w & 0x7F800000u) ? (w & 0x7FFFFFFFu) : 0u;
    const __m128i above = _mm_cmpgt_epi32(mag, _mm_set1_epi32(static_cast<int>(lim)));
    const unsigned pos = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_andnot_si128(v, above)))) & 7u;
    const unsigned neg = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_and_si128(v, above)))) & 7u;
    return ((r.clip << 6) | kClipSpread[pos] | (static_cast<std::uint32_t>(kClipSpread[neg]) << 1)) & 0xFFFFFFu;
#else
    return clip_value(r, s, w);
#endif
}

PS2_VU_INLINE void clip(Vu0Regs &r, const Reg128 &s, std::uint32_t w) {
    const std::int32_t lim = fp::key(w & fp::kAbs);
    std::uint32_t f = 0;
    for (int i = 0; i < 3; ++i) {
        const std::int32_t x = fp::key(s.w[i]);
        if (x > lim) f |= 1u << (i * 2);
        if (x < -lim) f |= 2u << (i * 2);
    }
    r.clip = ((r.clip << 6) | f) & 0xFFFFFFu;
}

struct FlagPipe {
    std::uint32_t t = vu::kStartCycle;
    std::uint32_t mac_ts[8] = {}, mac_v[8] = {}, status_v[8] = {}, clip_ts[8] = {}, clip_v[8] = {};
    unsigned mh = 0, ch = 0;
    std::uint32_t q_value = 0, q_ready = 0;
    bool q_pending = false;
    std::uint32_t p_ready = 0;
    std::uint8_t vf_rem[128] = {};
    std::uint8_t vi_rem[16] = {};

    PS2_VU_INLINE std::uint32_t begin_q(Vu0Regs &r) {
        flush_q(r);
        return r.q;
    }
    PS2_VU_INLINE void end_q(Vu0Regs &r, std::uint32_t before, std::uint32_t latency) {
        q_value = r.q;
        r.q = before;
        q_ready = t + latency;
        q_pending = true;
    }
    PS2_VU_INLINE void sync_q(Vu0Regs &r) {
        if (q_pending && t >= q_ready) flush_q(r);
    }
    PS2_VU_INLINE void flush_q(Vu0Regs &r) {
        if (!q_pending) return;
        r.q = q_value;
        q_pending = false;
    }
    PS2_VU_INLINE std::uint32_t begin_q(Vu0Regs &r, v4u &now, v4u next) {
        flush_q(r, now, next);
        return r.q;
    }
    PS2_VU_INLINE void sync_q(Vu0Regs &r, v4u &now, v4u next) {
        if (q_pending && t >= q_ready) flush_q(r, now, next);
    }
    PS2_VU_INLINE void flush_q(Vu0Regs &r, v4u &now, v4u next) {
        if (q_pending) now = next;
        flush_q(r);
    }

    void start(const Vu0Regs &r) {
        for (int i = 0; i < 8; ++i) {
            mac_ts[i] = clip_ts[i] = 0;
            mac_v[i] = r.mac;
            status_v[i] = r.status;
            clip_v[i] = r.clip;
        }
    }
    PS2_VU_INLINE void set_mac(std::uint32_t mac, std::uint32_t status) {
        const unsigned i = mh++ & 7u;
        mac_ts[i] = t;
        mac_v[i] = mac;
        status_v[i] = status;
    }
    PS2_VU_INLINE void set_clip(std::uint32_t clip, std::uint32_t at) {
        const unsigned i = ch++ & 7u;
        clip_ts[i] = at;
        clip_v[i] = clip;
    }
    PS2_VU_INLINE void force_mac(std::uint32_t mac, std::uint32_t status) {
        set_mac(mac, status);
        mac_ts[(mh - 1) & 7u] = t - 4u;
    }
    PS2_VU_INLINE unsigned mac_slot() const {
        for (unsigned k = 1; k <= 8; ++k) {
            const unsigned i = (mh - k) & 7u;
            if (mac_ts[i] + 4u <= t) return i;
        }
        return (mh - 8) & 7u;
    }
    PS2_VU_INLINE std::uint32_t mac() const { return mac_v[mac_slot()]; }
    PS2_VU_INLINE std::uint32_t status() const { return status_v[mac_slot()]; }
    PS2_VU_INLINE std::uint32_t status_low() const { return status() & 0xFu; }
    PS2_VU_INLINE std::uint32_t clip() const {
        for (unsigned k = 1; k <= 8; ++k) {
            const unsigned i = (ch - k) & 7u;
            if (clip_ts[i] + 4u <= t) return clip_v[i];
        }
        return clip_v[(ch - 8) & 7u];
    }
};

struct FlagPipeV : FlagPipe {
    v4u fv[8];
    std::uint32_t fts[8];
    unsigned fn = 0;
    std::uint32_t mac0 = 0;
    v4i lo_mag = (v4i){0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF};
    v4u signs = v4u{0u, 0u, 0u, 0u};
    std::uint32_t status0 = 0;

    void start(const Vu0Regs &r) {
        for (int i = 0; i < 8; ++i) {
            clip_ts[i] = 0;
            clip_v[i] = r.clip;
        }
        mac0 = r.mac;
        status0 = r.status;
    }
    static PS2_VU_INLINE std::uint32_t mac_of(v4u v) {
#if defined(__SSE2__)
        const __m128i x = (__m128i)v;
        const unsigned zero = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128()))));
        const unsigned sign = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(x)));
        const unsigned over = static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7FFFFFFF)), _mm_set1_epi32(0x7FFFFFFF)))));
        return kReverse4[zero] | (static_cast<std::uint32_t>(kReverse4[sign]) << 4) | (static_cast<std::uint32_t>(kReverse4[over]) << 12);
#else
        Vu0Regs t{};
        Reg128 u;
        std::memcpy(&u, &v, 16);
        flags(t, u, 15u);
        return t.mac;
#endif
    }
    template <unsigned D>
    static PS2_VU_INLINE v4u written(v4u v) {
        if constexpr (D != 15u)
            v = vsel(vsplat(0x3F800000u), v, v4u{D & 8u ? ~0u : 0u, D & 4u ? ~0u : 0u, D & 2u ? ~0u : 0u, D & 1u ? ~0u : 0u});
        return v;
    }
    PS2_VU_INLINE void add_sticky(v4u v) {
        const v4i m = (v4i)(v & 0x7FFFFFFFu);
        lo_mag = __builtin_elementwise_min(lo_mag, m);
        signs |= v;
    }
    template <unsigned D, bool S = true>
    PS2_VU_INLINE void push(v4u v) {
        v = written<D>(v);
        const unsigned i = fn++ & 7u;
        fv[i] = v;
        fts[i] = t;
        if constexpr (S) add_sticky(v);
    }
    template <unsigned D, bool S = true>
    PS2_VU_INLINE void stick(v4u v) {
        if constexpr (S) add_sticky(written<D>(v));
    }
    template <unsigned D, bool S = true>
    PS2_VU_INLINE void push_last(v4u v) {
        v = written<D>(v);
        fv[0] = v;
        fn = 1;
        if constexpr (S) add_sticky(v);
    }
    PS2_VU_INLINE std::uint32_t mac() const {
        for (unsigned k = 1; k <= 8; ++k) {
            if (k > fn) return mac0;
            const unsigned i = (fn - k) & 7u;
            if (fts[i] + 4u <= t) return mac_of(fv[i]);
        }
        return mac_of(fv[(fn - 8) & 7u]);
    }
    std::uint32_t status() const = delete;
    static PS2_VU_INLINE std::uint32_t low_of(std::uint32_t mac) {
        return ((mac & 0x000Fu) ? 0x1u : 0u) | ((mac & 0x00F0u) ? 0x2u : 0u) | ((mac & 0xF000u) ? 0x8u : 0u);
    }
    PS2_VU_INLINE std::uint32_t status_low() const {
        for (unsigned k = 1; k <= 8; ++k) {
            if (k > fn) return status0 & 0xFu;
            const unsigned i = (fn - k) & 7u;
            if (fts[i] + 4u <= t) return low_of(mac_of(fv[i]));
        }
        return low_of(mac_of(fv[(fn - 8) & 7u]));
    }
    PS2_VU_INLINE void finish(Vu0Regs &r) const {
        std::uint32_t status = r.status;
        if (fn) {
            const std::uint32_t mac = mac_of(fv[(fn - 1) & 7u]);
            r.mac = mac;
            status &= 0xFF0u;
            if (mac & 0x000Fu) status |= 0x1u;
            if (mac & 0x00F0u) status |= 0x2u;
            if (mac & 0xF000u) status |= 0x8u;
        }
        if (__builtin_reduce_or((v4u)(lo_mag < 0x00800000))) status |= 0x40u;
        if (__builtin_reduce_or(signs) & 0x80000000u) status |= 0x80u;
        r.status = status;
    }
};

template <std::uint32_t Mask = vu::kVu1Qwords - 1>
PS2_VU_INLINE std::uint8_t *qword(std::uint8_t *mem, std::uint32_t index) { return mem + (index & Mask) * 16u; }
PS2_VU_INLINE void set_vi(Vu0Regs &r, unsigned i, std::uint32_t v) {
    if (i) r.vi[i] = static_cast<std::uint16_t>(v);
}
PS2_VU_INLINE void set_vi(std::uint16_t &dst, std::uint32_t v) { dst = static_cast<std::uint16_t>(v); }
PS2_VU_INLINE void drop_vi(std::uint32_t) {}

// Arithmetic below uses the carry-save and digit selection rules from the PS2Float interpreter research
// (PCSX2 PR 12001, PS2Float.cpp), adapted here for the EFU.
// SPDX-FileCopyrightText: 2002-2024 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

struct EfuPartial {
    std::uint32_t sum, carry;

    EfuPartial add(std::uint32_t row) const {
        return {sum ^ carry ^ row, ((sum & carry) | (row & (sum ^ carry))) << 1};
    }
};

inline __attribute__((noinline)) std::uint32_t efu_product_bit(std::uint32_t a, std::uint32_t b) {
    constexpr int digits[] = {0, 1, 1, 2, -2, -1, -1, 0};
    std::uint32_t row[8], correction[8];
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned shift = 2 * i;
        const int d = digits[((b << 1) >> shift) & 7u];
        row[i] = (a * static_cast<std::uint32_t>(d) - (d < 0)) << shift;
        correction[i] = static_cast<std::uint32_t>(d < 0) << shift;
    }
    const auto low = EfuPartial{row[1], row[2]}.add(row[3]).add(row[0]);
    auto high = EfuPartial{row[4] & ~0x7FFu, row[5] & ~0xFFFu}.add(row[6]);
    high.carry |= correction[6] | (row[5] & 0x800u);
    const auto last = row[7] | ((row[5] & 0x400u) + correction[5]);
    const auto product = high.add(last).add(low.carry).add(low.sum);
    return (product.sum ^ (product.carry + correction[7])) & 0x8000u;
}

inline std::uint32_t efu_mul(std::uint32_t x, std::uint32_t y) {
    const auto sign = (x ^ y) & fp::kSign;
    if (!fp::exponent(x) || !fp::exponent(y)) return sign;
    const auto a = fp::mantissa(x), b = fp::mantissa(y);
    auto product = static_cast<std::uint64_t>(a) * b;
    if ((product & 0x7FFFFFu) < 0x8000u && (b & 0xFFFFu))
        product -= (product & 0x8000u) ^ efu_product_bit(a, b);
    const int high = static_cast<int>(product >> 47);
    const int e = static_cast<int>(fp::exponent(x) + fp::exponent(y)) - 127 + high;
    return fp::pack(sign, e, static_cast<std::uint32_t>(product >> (23 + high)));
}

template <bool Root>
inline __attribute__((noinline)) bool efu_last_digit(std::uint32_t dividend, std::uint32_t divisor) {
    constexpr std::uint32_t k22 = ~0u << 22, k23 = ~0u << 23, k24 = ~0u << 24;
    constexpr std::int32_t kUp = 1 << 23, kDown = -(1 << 24);
    std::uint32_t x = dividend | 1u, y = 0, twice = 1u << 25;
    std::uint32_t t = Root ? ~(1u << 24) : ~divisor;
    std::int32_t before = 0;
    for (std::uint32_t bit = 1u << 23;; bit >>= 1) {
        const auto up = static_cast<std::int32_t>((x & k22) + (y & k23) + (t & k22));
        const auto down = static_cast<std::int32_t>((x & k23) + (y & k24) + (t & k23));
        const std::int32_t high = __builtin_unpredictable(t != 0) ? up : down;
        const std::int32_t low = __builtin_unpredictable(t != 0) ? down : before - kUp;
        const bool one = high >= kUp, minus = low < kDown;
        if (bit == 1) return one | minus;
        const std::uint32_t sum = x ^ (t | 1u), carry = y + 2 * (x & t);
        const std::uint32_t add = Root ? twice - bit : divisor, subtract = Root ? ~(twice | bit) : ~divisor;
        before = up;
        x = 2 * (sum ^ carry) + 1;
        y = 4 * (sum & carry);
        t = __builtin_unpredictable(minus) ? add : 0u;
        t = __builtin_unpredictable(one) ? subtract : t;
        if (Root) {
            const std::uint32_t less = twice - 2 * bit, more = twice + 2 * bit;
            twice = __builtin_unpredictable(minus) ? less : twice;
            twice = __builtin_unpredictable(one) ? more : twice;
        }
    }
}

inline std::uint32_t efu_quotient_digits(std::uint32_t n, std::uint32_t d) {
    const auto dividend = static_cast<std::int64_t>(n) << 24;
    const auto exact = static_cast<std::uint32_t>(static_cast<double>(dividend) / static_cast<double>(d));
    const auto left = static_cast<std::uint32_t>(dividend) - exact * d;
    const std::uint32_t rest = left + ((0u - (exact & 1u)) & d);
    if (rest - 0x800000u < 2 * d - 0x1000000u) return exact | 1u;
    const std::uint64_t margin = static_cast<std::uint64_t>(d - 0x800000u) * (exact & (0u - exact));
    if (!(exact & 1u) & (rest < 0x400000u) & (rest < margin)) return exact;
    return exact + ((exact ^ efu_last_digit<false>(n << 2, d << 2)) & 1u);
}

inline std::uint32_t efu_root_digits(std::uint32_t n) {
    const auto square = static_cast<std::int64_t>(n) << 22;
    const auto exact = static_cast<std::uint32_t>(__builtin_sqrt(static_cast<double>(square)));
    const auto next = static_cast<std::int64_t>(exact) + 1;
    if (next * next - square > 0x800000u) return exact;
    return exact + !efu_last_digit<true>(n, 0);
}

inline std::uint32_t efu_quotient(std::uint32_t num, std::uint32_t den) {
    const auto sign = (num ^ den) & fp::kSign;
    if (!fp::exponent(den)) return sign | fp::kAbs;
    if (!fp::exponent(num)) return sign;
    const int e = static_cast<int>(fp::exponent(num)) - static_cast<int>(fp::exponent(den)) + 127;
    const auto q = efu_quotient_digits(fp::mantissa(num), fp::mantissa(den));
    const int high = static_cast<int>(q >> 24);
    return fp::pack(sign, e - 1 + high, q >> high);
}

inline std::uint32_t efu_reciprocal(std::uint32_t x) {
    return efu_quotient(fp::kOne, x);
}

inline std::uint32_t efu_root(std::uint32_t x) {
    const auto e = fp::exponent(x);
    if (!e) return 0;
    return fp::pack(0, (e + 127) >> 1, efu_root_digits(fp::mantissa(x) << (2 - (e & 1u))));
}

inline __attribute__((noinline, cold)) std::uint32_t efu_squares_long(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    return fp::add(fp::add(efu_mul(x, x), efu_mul(y, y)), efu_mul(z, z));
}

inline std::uint32_t efu_squares(const Reg128 &v) {
    typedef double Double4 __attribute__((vector_size(32)));
    typedef double Double2 __attribute__((vector_size(16)));
    typedef std::int64_t Long4 __attribute__((vector_size(32)));
    typedef std::uint64_t Long2 __attribute__((vector_size(16)));
    constexpr std::uint64_t kCut = ~0ull << 29;
    const auto word = __builtin_bit_cast(v4u, v);
    const Double4 value = __builtin_convertvector((v4f)word, Double4), square = value * value;
    const Long4 near = ((Long4)square & 0x0FE00000) == 0, whole = __builtin_convertvector((v4i)((word & 0xFFFFu) == 0), Long4);
    if (!__builtin_reduce_or(near & ~whole & Long4{-1, -1, -1, 0})) {
        const auto cut = [](Double2 x) { return (Double2)((Long2)x & kCut); };
        const Double2 xy = cut(__builtin_shufflevector(square, square, 0, 1)), z = cut(__builtin_shufflevector(square, square, 2, 3));
        const auto sum = ((Long2)cut(cut(xy + __builtin_shufflevector(xy, xy, 1, 1)) + z))[0];
        if ((sum >> 52) - (1023 - 90) < 90 + 127) return static_cast<std::uint32_t>(sum >> 29) - ((1023u - 127u) << 23);
    }
    return efu_squares_long(v.w[0], v.w[1], v.w[2]);
}

inline std::uint32_t efu_arctangent(std::uint32_t y, std::uint32_t x) {
    constexpr std::uint32_t kCoef[8] = {0x3F7FFFF5u, 0xBEAAA61Cu, 0x3E4C40A6u, 0xBE0E6C63u,
                                        0x3DC577DFu, 0xBD6501C4u, 0x3CB31652u, 0xBB84D7E7u};
    const auto t = efu_quotient(fp::sub(y, x), fp::add(y, x));
    const auto t2 = efu_mul(t, t);
    auto power = efu_mul(t2, t), sum = efu_mul(kCoef[0], t);
    for (int i = 1; i < 7; ++i) {
        sum = fp::add(sum, efu_mul(power, kCoef[i]));
        power = efu_mul(power, t2);
    }
    sum = fp::add(sum, 0x3F490FDAu);
    return fp::add(sum, efu_mul(power, kCoef[7]));
}

inline std::uint32_t efu_sine(std::uint32_t x) {
    constexpr std::uint32_t kCoef[4] = {0xBE2AAAA4u, 0x3C08873Eu, 0xB94FB21Fu, 0x362E9C14u};
    const auto x2 = efu_mul(x, x);
    auto power = efu_mul(x2, x), sum = x;
    for (int i = 0; i < 4; ++i) {
        sum = fp::add(sum, efu_mul(power, kCoef[i]));
        if (i != 3) power = efu_mul(power, x2);
    }
    return sum;
}

inline std::uint32_t efu_exponential(std::uint32_t x) {
    constexpr std::uint32_t kCoef[6] = {0x3E7FFFA8u, 0x3D0007F4u, 0x3B29D3FFu, 0x3933E553u, 0x36B63510u, 0x353961ACu};
    auto power = efu_mul(x, x), sum = efu_mul(x, kCoef[0]);
    for (int i = 1; i < 5; ++i) {
        sum = fp::add(sum, efu_mul(power, kCoef[i]));
        power = efu_mul(power, x);
    }
    sum = fp::add(fp::add(sum, fp::kOne), efu_mul(power, kCoef[5]));
    sum = efu_mul(sum, sum);
    return efu_reciprocal(efu_mul(sum, sum));
}

inline std::uint32_t efu_inverse_root(std::uint32_t x) {
    const auto e = fp::exponent(x);
    if (!e) return fp::kAbs;
    const auto root = efu_root_digits(fp::mantissa(x) << (2 - (e & 1u)));
    return ((252 - ((e + 127) >> 1)) << 23) + efu_quotient_digits(0x800000u, root);
}

template <std::uint32_t (*Function)(std::uint32_t)>
PS2_VU_INLINE std::uint32_t efu_known(std::uint32_t x) {
    static std::atomic<std::uint64_t> known[1024]{};
    if (!fp::exponent(x)) return Function(x);
    auto &entry = known[(x * 0x9E3779B9u) >> 22];
    const auto word = entry.load(std::memory_order_relaxed);
    if (static_cast<std::uint32_t>(word) == x) return static_cast<std::uint32_t>(word >> 32);
    const auto result = Function(x);
    entry.store((static_cast<std::uint64_t>(result) << 32) | x, std::memory_order_relaxed);
    return result;
}

inline __attribute__((noinline)) void efu_other(Vu0Regs &r, unsigned index, unsigned fs, unsigned fsf) {
    const Reg128 &v = r.vf[fs];
    switch (index) {
    case 0x70: r.p = efu_squares(v); break;
    case 0x71: r.p = efu_known<efu_reciprocal>(efu_squares(v)); break;
    case 0x72: r.p = efu_known<efu_root>(efu_squares(v)); break;
    case 0x74: r.p = efu_arctangent(v.w[1], v.w[0]); break;
    case 0x75: r.p = efu_arctangent(v.w[2], v.w[0]); break;
    case 0x76: r.p = fp::add(fp::add(fp::add(v.w[0], v.w[1]), v.w[2]), v.w[3]); break;
    case 0x78: r.p = efu_known<efu_root>(v.w[fsf]); break;
    case 0x79: r.p = efu_known<efu_inverse_root>(v.w[fsf]); break;
    case 0x7A: r.p = efu_known<efu_reciprocal>(v.w[fsf]); break;
    case 0x7C: r.p = efu_sine(v.w[fsf]); break;
    case 0x7D: r.p = efu_arctangent(v.w[fsf], fp::kOne); break;
    case 0x7E: r.p = efu_known<efu_exponential>(v.w[fsf]); break;
    default: break;
    }
}

inline __attribute__((noinline)) void efu(Vu0Regs &r, unsigned index, unsigned fs, unsigned fsf) {
    if (index != 0x73) return efu_other(r, index, fs, fsf);
    r.p = efu_known<efu_inverse_root>(efu_squares(r.vf[fs]));
}

#if defined(__SSE4_1__) && !defined(PS2_VU_NO_DAZ)
#define PS2_VU_DAZ 1
#else
#define PS2_VU_DAZ 0
#endif

inline constexpr std::uint32_t kNoHop = 0xFFFFFFFFu;
PS2_VU_INLINE v4u vshadow_eager(const Reg128 &r) { return vfix(vload(r)); }
PS2_VU_INLINE v4u vqd_eager(std::uint32_t q) { return vfix(vsplat(q)); }
PS2_VU_INLINE void vhop(std::uint32_t &hop, std::uint32_t pc) { hop = pc; }

#if PS2_VU_DAZ
#define PS2_VU_BODY static __attribute__((noinline))
inline constexpr unsigned kMxcsrDaz = 0x0040u;
inline constexpr unsigned kMxcsrRoundZero = 0x6000u;
inline constexpr unsigned kMxcsrFlush = 0x8000u;
inline constexpr unsigned kMxcsrVu = kMxcsrDaz | kMxcsrRoundZero | kMxcsrFlush;
PS2_VU_INLINE v4u vopaque(v4u x) {
    __m128i t = (__m128i)x;
    __asm__("" : "+x"(t));
    return (v4u)t;
}
PS2_VU_INLINE v4u vclamp(v4u x) {
    return (v4u)_mm_min_epi32(_mm_min_epu32((__m128i)x, _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu))), _mm_set1_epi32(0x7F7FFFFF));
}
PS2_VU_INLINE v4u vshadow(const Reg128 &r) { return vopaque(vclamp(vload(r))); }
PS2_VU_INLINE v4u vqd(std::uint32_t q) { return vopaque(vclamp(vsplat(q))); }
PS2_VU_INLINE v4u vaddd(v4u a, v4u b) { return vopaque((v4u)((v4f)a + (v4f)b)); }
PS2_VU_INLINE v4u vsubd(v4u a, v4u b) { return vopaque((v4u)((v4f)a - (v4f)b)); }
PS2_VU_INLINE v4u vmuld(v4u a, v4u b) { return vopaque((v4u)((v4f)a * (v4f)b)); }
PS2_VU_INLINE v4u vmaddd(v4u acc, v4u a, v4u b) { return vaddd(acc, (v4u)((v4f)a * (v4f)b)); }
PS2_VU_INLINE v4u vmsubd(v4u acc, v4u a, v4u b) { return vsubd(acc, (v4u)((v4f)a * (v4f)b)); }
PS2_VU_INLINE void vdivz(Vu0Regs &r, std::uint32_t s, std::uint32_t t, v4u &operand, v4u divisor) {
    const std::uint32_t es = (s >> 23) & 0xFFu, et = (t >> 23) & 0xFFu;
    if (es - 1u < 254u && et - 1u < 254u && es - et + 125u <= 252u) [[likely]] {
        const __m128 q = _mm_div_ss((__m128)vopaque((v4u)_mm_cvtsi32_si128(static_cast<int>(s))), (__m128)vopaque(divisor));
        operand = (v4u)_mm_shuffle_ps(q, q, 0);
        r.q = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(q)));
        r.status &= ~0x30u;
    } else {
        vu::div(r, s, t);
        operand = vqd(r.q);
    }
}
PS2_VU_INLINE void vdivz(Vu0Regs &r, std::uint32_t s, std::uint32_t t) {
    v4u operand;
    vdivz(r, s, t, operand, vsplat(t));
}
PS2_VU_INLINE v4u vitofd(v4u x, int fraction) {
    return (v4u)(__builtin_convertvector((v4i)vopaque(x), v4f) * (1.0f / static_cast<float>(1u << fraction)));
}
inline constexpr unsigned kMxcsrStatus = 0x003Fu;
inline thread_local unsigned t_vu_csr = 0;
PS2_VU_INLINE unsigned vcsr() {
    if (t_vu_csr == 0) [[unlikely]] t_vu_csr = _mm_getcsr();
    assert((_mm_getcsr() | kMxcsrStatus) == (t_vu_csr | kMxcsrStatus));
    return t_vu_csr;
}
struct VuDaz {
    unsigned csr;
    bool on = true;
    VuDaz() : csr(vcsr()) { _mm_setcsr(csr | kMxcsrVu); }
    ~VuDaz() {
        if (on) _mm_setcsr(csr);
    }
    VuDaz(const VuDaz &) = delete;
    VuDaz &operator=(const VuDaz &) = delete;
};
inline __attribute__((noinline)) void vkick(unsigned csr, vu::Kick &packet, std::uint32_t limit = vu::kVu1Qwords) {
    _mm_setcsr(csr);
    vu::kick(packet, limit);
    _mm_setcsr(csr | kMxcsrVu);
}
inline __attribute__((noinline)) void vlate_stores(unsigned csr, vu::Kick &packet, std::uint32_t index, const vu::StoreNote *notes, std::uint32_t now) {
    _mm_setcsr(csr);
    vu::late_stores(packet, index, notes, now);
    _mm_setcsr(csr | kMxcsrVu);
}
inline __attribute__((noinline)) void vkick_last(VuDaz &daz, vu::Kick &packet) {
    _mm_setcsr(daz.csr);
    daz.on = false;
    vu::kick(packet);
}
#else
#define PS2_VU_BODY static __attribute__((noinline))
#if defined(__x86_64__) || defined(__i386__)
PS2_VU_INLINE v4u vopaque(v4u x) {
    __asm__("" : "+x"(x));
    return x;
}
#elif defined(__aarch64__)
PS2_VU_INLINE v4u vopaque(v4u x) {
    __asm__("" : "+w"(x));
    return x;
}
#else
PS2_VU_INLINE v4u vopaque(v4u x) { return x; }
#endif
PS2_VU_INLINE v4u vclamp(v4u x) { return vfix(x); }
PS2_VU_INLINE v4u vshadow(const Reg128 &r) { return vfix(vload(r)); }
PS2_VU_INLINE v4u vqd(std::uint32_t q) { return vfix(vsplat(q)); }
PS2_VU_INLINE v4u vaddd(v4u a, v4u b) { return vaddn(a, b); }
PS2_VU_INLINE v4u vsubd(v4u a, v4u b) { return vsubn(a, b); }
PS2_VU_INLINE v4u vmuld(v4u a, v4u b) { return vmuln(a, b); }
PS2_VU_INLINE v4u vmaddd(v4u acc, v4u a, v4u b) { return vmaddn(acc, a, b); }
PS2_VU_INLINE v4u vmsubd(v4u acc, v4u a, v4u b) { return vmsubn(acc, a, b); }
PS2_VU_INLINE void vdivz(Vu0Regs &r, std::uint32_t s, std::uint32_t t) { vu::div(r, s, t); }
PS2_VU_INLINE void vdivz(Vu0Regs &r, std::uint32_t s, std::uint32_t t, v4u &operand, v4u) {
    vu::div(r, s, t);
    operand = vqd(r.q);
}
PS2_VU_INLINE v4u vitofd(v4u x, int fraction) { return vitof(x, fraction); }
#if defined(FE_TOWARDZERO) && defined(FE_TONEAREST)
inline void vround_body() { std::fesetround(FE_TOWARDZERO); }
inline void vround_caller() { std::fesetround(FE_TONEAREST); }
#else
inline void vround_body() {}
inline void vround_caller() {}
#endif
struct VuDaz {
    unsigned csr = 0;
    bool on = true;
    VuDaz() { vround_body(); }
    ~VuDaz() {
        if (on) vround_caller();
    }
    VuDaz(const VuDaz &) = delete;
    VuDaz &operator=(const VuDaz &) = delete;
};
inline __attribute__((noinline)) void vkick(unsigned, vu::Kick &packet, std::uint32_t limit = vu::kVu1Qwords) {
    vround_caller();
    vu::kick(packet, limit);
    vround_body();
}
inline __attribute__((noinline)) void vlate_stores(unsigned, vu::Kick &packet, std::uint32_t index, const vu::StoreNote *notes, std::uint32_t now) {
    vround_caller();
    vu::late_stores(packet, index, notes, now);
    vround_body();
}
inline __attribute__((noinline)) void vkick_last(VuDaz &daz, vu::Kick &packet) {
    vround_caller();
    daz.on = false;
    vu::kick(packet);
}
#endif
inline void vefu(unsigned, Vu0Regs &r, unsigned index, unsigned fs, unsigned fsf) { efu(r, index, fs, fsf); }

#if defined(__clang__) && __has_attribute(preserve_all) && \
    (defined(__x86_64__) || (defined(__aarch64__) && __clang_major__ >= 17))
#define PS2_VU_PRESERVE_ALL __attribute__((preserve_all))
#define PS2_VU_HAS_PRESERVE_ALL 1
#else
#define PS2_VU_PRESERVE_ALL
#define PS2_VU_HAS_PRESERVE_ALL 0
#endif
#if !defined(_WIN32)
#define PS2_VU_HIDDEN __attribute__((visibility("hidden")))
#else
#define PS2_VU_HIDDEN
#endif

#if PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX512F__)
using KickPrefixRet = float __attribute__((vector_size(64)));
#define PS2_VU_KICK_PREFIX_FN ps2_vu_kick_prefix_avx512
#elif PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX__)
using KickPrefixRet = float __attribute__((vector_size(32)));
#define PS2_VU_KICK_PREFIX_FN ps2_vu_kick_prefix_avx
#else
using KickPrefixRet = void;
#define PS2_VU_KICK_PREFIX_FN ps2_vu_kick_prefix
#endif

extern "C" PS2_VU_PRESERVE_ALL PS2_VU_HIDDEN inline __attribute__((noinline, cold))
KickPrefixRet PS2_VU_KICK_PREFIX_FN(vu::Kick *packet, std::uint32_t offset, std::uint32_t count, VuDaz *daz) {
    if (packet->active() && offset >= packet->sent) {
        if (daz && daz->on) vkick(daz->csr, *packet, count);
        else vu::kick(*packet, count);
    }
#if PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX__)
    __asm__ volatile("" : : "X"(&PS2_VU_KICK_PREFIX_FN));
    return KickPrefixRet{};
#endif
}

#if PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX512F__)
#define PS2_VU_LATE_STORES_FN ps2_vu_late_stores_avx512
#elif PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX__)
#define PS2_VU_LATE_STORES_FN ps2_vu_late_stores_avx
#else
#define PS2_VU_LATE_STORES_FN ps2_vu_late_stores
#endif
extern "C" PS2_VU_PRESERVE_ALL PS2_VU_HIDDEN inline __attribute__((noinline, cold))
KickPrefixRet PS2_VU_LATE_STORES_FN(vu::Kick *packet, std::uint32_t index, const vu::StoreNote *notes, std::uint32_t now, VuDaz *daz) {
    if (packet->active()) {
        if (daz && daz->on) vlate_stores(daz->csr, *packet, index, notes, now);
        else vu::late_stores(*packet, index, notes, now);
    }
#if PS2_VU_HAS_PRESERVE_ALL && defined(__x86_64__) && defined(__AVX__)
    __asm__ volatile("" : : "X"(&PS2_VU_LATE_STORES_FN));
    return KickPrefixRet{};
#endif
}

template <int kLow, int kHigh, unsigned kLast>
PS2_VU_INLINE std::uint8_t *store_group(std::uint8_t *mem, vu::Kick &packet, std::uint32_t now, VuDaz *daz, const vu::StoreNote *notes, std::uint32_t index) {
    const std::int32_t low = static_cast<std::int32_t>((index + static_cast<std::uint32_t>(kHigh) - packet.address) & (vu::kVu1Qwords - 1)) - (kHigh - kLow);
    const std::int32_t p = static_cast<std::int32_t>(now + kLast - packet.cycle) >> 1;
    if (low < p) [[unlikely]] (void)PS2_VU_LATE_STORES_FN(&packet, index, notes, now, daz);
    return qword(mem, index);
}

PS2_VU_INLINE std::uint8_t *store_qword(std::uint8_t *mem, vu::Kick &packet, std::uint32_t now, VuDaz *daz, std::uint32_t index) {
    const std::uint32_t offset = (index - packet.address) & (vu::kVu1Qwords - 1);
    const std::int32_t p = static_cast<std::int32_t>(now - packet.cycle) >> 1;
    if (static_cast<std::int32_t>(offset) < p) [[unlikely]] (void)PS2_VU_KICK_PREFIX_FN(&packet, offset, static_cast<std::uint32_t>(p), daz);
    return qword(mem, index);
}

template <bool kQ, bool kP>
PS2_VU_INLINE void advance_waits(vu::Entry &start, std::uint32_t now) {
    if constexpr (kQ || kP) {
        if ((kQ && start.q_wait) || (kP && start.p_wait)) [[unlikely]] {
            const std::uint32_t dt = now - start.cycle;
            if constexpr (kQ) start.q_wait = start.q_wait > 1u && dt < static_cast<std::uint32_t>(start.q_wait - 1u) ? static_cast<std::uint8_t>(start.q_wait - dt) : 0u;
            if constexpr (kP) start.p_wait = start.p_wait > 1u && dt < static_cast<std::uint32_t>(start.p_wait - 1u) ? static_cast<std::uint8_t>(start.p_wait - dt) : 0u;
        }
    }
}

}
