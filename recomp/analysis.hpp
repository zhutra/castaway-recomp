#pragma once

#include "elf.hpp"
#include "r5900.hpp"

#include <cstdint>
#include <set>
#include <vector>

namespace recomp {

struct Program {
    std::uint32_t base{};
    std::uint32_t end{};
    std::vector<std::uint8_t> code;
    std::vector<std::uint8_t> proven_code;
    std::set<std::uint32_t> proven_entries;
    std::set<std::uint32_t> functions;
    std::set<std::uint32_t> entries;
    std::set<std::uint32_t> rejected;
    std::set<std::uint32_t> table_entries;
    std::size_t table_new = 0;
    std::set<std::uint32_t> dynamic;
    std::set<std::uint32_t> weak;
    std::set<std::uint32_t> local_checks;
    std::set<std::uint32_t> inline_guards;
    std::vector<std::uint8_t> hard_reachable;
    std::vector<std::uint8_t> soft_code;

    bool is_code(std::uint32_t address) const {
        return address >= base && address < end && (address & 3u) == 0 && code[(address - base) >> 2];
    }

    bool is_proven_code(std::uint32_t address) const {
        return !proven_code.empty() && address >= base && address < end && (address & 3u) == 0 && proven_code[(address - base) >> 2];
    }

    bool reaches_hard(std::uint32_t address) const {
        return !hard_reachable.empty() && address >= base && address < end && (address & 3u) == 0 && hard_reachable[(address - base) >> 2];
    }

    bool is_soft(std::uint32_t address) const {
        return !soft_code.empty() && address >= base && address < end && (address & 3u) == 0 && soft_code[(address - base) >> 2];
    }
};

struct Search {
    bool whole_image = true;
    bool after_return = false;
    std::vector<std::uint32_t> candidates;
    bool weak_speculative = false;
    std::set<std::uint32_t> served;
    bool init_tables = true;
};

Program analyse(const Image &image, const std::vector<std::uint32_t> &extra_entries, const std::set<std::uint32_t> &dynamic = {}, const Search &search = {});

}
