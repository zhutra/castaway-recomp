#pragma once

#include "analysis.hpp"
#include "elf.hpp"
#include "snr2.hpp"

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace recomp {

struct Toggle {
    std::uint32_t word{};
    std::uint32_t cond_addr{};
    std::uint16_t value{};
    std::uint32_t least_addr{};
    std::uint32_t least{};
    bool own = false;
};

struct CodegenOptions {
    std::string output;
    std::uint32_t unit_bits = 14;
    std::set<std::uint32_t> probes;
    std::map<std::uint32_t, Toggle> toggles;
    std::uint64_t live_stamp = 0;
    bool quiet = false;
    bool entries_prepared = false;
};

struct Translation {
    const Image *image{};
    Program *program{};
    const Links *links{};
    std::string prefix;
    bool relocatable{};
    std::string name;
    std::uint32_t size{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> checks;
    bool fixed_module{};
    std::uint32_t fixed_base{};
    std::vector<std::uint32_t> soft{};
};

struct ComplexSlotEdges {
    std::set<std::uint32_t> fetched;
    std::set<std::uint32_t> reached;
    bool indirect_jump = false;
};
using Slots = std::map<std::uint32_t, ComplexSlotEdges>;

Slots prepare_entries(const Translation &t, const CodegenOptions &options);

void generate(const std::vector<Translation> &translations, const CodegenOptions &options);

}
