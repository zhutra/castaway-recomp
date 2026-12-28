#pragma once

#include "ps2/vu_ops.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::vu::live {

void start(const std::string &cache);

bool active();

void unknown(std::uint64_t key, std::uint32_t entry, const std::uint8_t *code);

void unknown_vu0(std::uint64_t key, std::uint32_t entry, const std::uint8_t *code);

void note_call(std::uint64_t key, int unit = 1);

extern std::atomic<bool> g_ready;
extern std::atomic<bool> g_ready_vu0;

inline bool ready() { return g_ready.load(std::memory_order_relaxed); }
inline bool ready_vu0() { return g_ready_vu0.load(std::memory_order_relaxed); }

std::vector<Program> take();
std::vector<Program> take_vu0();

}
