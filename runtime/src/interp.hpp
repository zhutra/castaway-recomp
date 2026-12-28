#pragma once

#include "ps2/generated.hpp"

#include <cstdint>

namespace ps2 {

extern bool g_turn_trace;

void interpret_from(Cpu &c, std::uint32_t start, std::uint32_t depth);

void call_quiet(Cpu &c, std::uint32_t target, std::uint32_t depth);

bool same_image(std::uint32_t from, std::uint32_t target);

void interpret(Cpu &c, std::uint32_t entry, std::uint32_t depth);

void read_dispatch_switches();
bool interp_forced_any();
bool interp_forced(std::uint32_t pc);

bool async_for_misses();

std::uint64_t interp_instructions();

std::uint32_t modules_epoch();

bool code_translated(std::uint32_t pc);

void missing_code(Cpu &c, std::uint32_t pc);

void interp_note_miss(std::uint32_t pc);

}
