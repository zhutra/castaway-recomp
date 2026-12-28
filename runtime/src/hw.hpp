#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>
#include <functional>

namespace ps2::state {
class Stream;
}

namespace ps2 {

extern std::uint8_t g_vu0_code[4096];
extern std::uint8_t g_vu0_mem[4096];
extern std::uint8_t g_vu1_code[16384];
extern std::uint8_t g_vu1_mem[16384];

std::uint32_t physical(std::uint32_t a);

namespace hw {

void state(ps2::state::Stream &s);
std::function<void()> event_action(int id, std::uint64_t at);

enum Event {
    kEventVblank,
    kEventVblankEnd,
    kEventTimer0,
    kEventTimer1,
    kEventTimer2,
    kEventTimer3,
    kEventDma0,
    kEventVif1Read = kEventDma0 + 1,
    kEventIop = kEventDma0 + 10,
    kEventGsFinish,
    kEventCount
};

void vblank_start();
std::uint32_t intc_pending();
void intc_raise(unsigned cause);
void intc_ack(unsigned cause);
bool intc_set_mask(unsigned cause, bool enabled);
std::uint32_t dmac_pending();
void dmac_ack(unsigned channel);
void dmac_raise(unsigned channel);
bool dmac_set_mask(unsigned channel, bool enabled);
std::uint32_t intc_stat_raw();
std::uint32_t intc_mask_raw();
std::uint32_t dmac_stat_raw();
std::uint64_t gs_imr();
std::uint64_t gs_csr();
void gs_set_imr(std::uint64_t value);
void gs_set_crt(std::uint32_t interlace, std::uint32_t mode, std::uint32_t field);
std::uint32_t crt_mode();

std::uint32_t read32(std::uint32_t a);
std::uint32_t read_intc_stat();
extern std::uint64_t g_slow_seq;
extern std::uint64_t g_span_seq;
struct StoreProbe {
    static constexpr std::size_t kBlocks = 32;
    struct Block {
        std::uint32_t at;
        std::uint8_t old[16];
    };
    bool on = false;
    bool changed = false;
    bool live = false;
    std::size_t blocks = 0;
    Block block[kBlocks];
};
extern StoreProbe g_store_probe;
void store_probe(bool on);
bool store_probe_same();
std::uint64_t spin_skipped_cycles();
void write32(std::uint32_t a, std::uint32_t v);
std::uint64_t read64(std::uint32_t a);
void write64(std::uint32_t a, std::uint64_t v);
void read128(std::uint32_t a, Reg128 &out);
void write128(std::uint32_t a, const Reg128 &v);

void reset();

}

}
