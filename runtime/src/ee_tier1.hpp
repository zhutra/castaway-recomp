#pragma once

#include "ps2/cpu.hpp"
#include "r5900.hpp"

namespace ps2::ee::tier1 {

#if defined(__x86_64__) && (defined(_WIN32) || defined(__linux__))
inline constexpr bool supported = true;
#else
inline constexpr bool supported = false;
#endif

struct Stats {
    std::uint64_t blocks = 0, runs = 0, instructions = 0, bytes = 0, invalidations = 0;
};
Stats stats();
void set_enabled(bool on);
bool enabled();

struct Result {
    std::uint32_t plain = 0;
    recomp::Insn branch{};
    std::uint32_t value = 0;
    bool slow = true;
};
Result run(Cpu &c, std::uint32_t pc, const std::uint64_t *labels, std::uint64_t generation);

using Helper = void (*)(Cpu &, std::uint32_t word);
Helper register_helper(recomp::Op op);

}
