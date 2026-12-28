#pragma once

#include "analysis.hpp"
#include "codegen.hpp"
#include "elf.hpp"
#include "snr2.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace recomp {

struct Entries {
    std::vector<std::uint32_t> main;
    std::map<std::string, std::vector<std::uint32_t>> modules;
};
Entries read_entries(const std::string &path);

std::set<std::uint32_t> dynamic_sites(const Links &links);

std::vector<std::uint32_t> window_entries(const Image &image, const Program &program, std::uint32_t base, std::uint32_t size);

std::vector<std::pair<std::uint32_t, std::uint32_t>> checks_for_window(const Snr2Module &o, const Program &program);

struct HeadChecks {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> hard;
    std::vector<std::uint32_t> soft;
};
HeadChecks entry_head_checks(const Snr2Module &o, const Program &program);

inline constexpr std::uint32_t kWindowUnit = 0x4000;
inline constexpr std::uint32_t kWindowCap = 0x40000;
std::vector<std::uint32_t> code_windows(const std::vector<std::uint8_t> &elf);

std::uint32_t window_cap(const std::vector<std::uint8_t> &elf, std::uint32_t base);

std::vector<std::pair<std::uint32_t, std::uint32_t>> file_segments(const std::vector<std::uint8_t> &elf);

std::vector<std::pair<std::uint32_t, std::uint32_t>> code_segments(const std::vector<std::uint8_t> &elf);

std::uint32_t window_extent(const std::uint8_t *ram, std::uint32_t ram_size, std::uint32_t base, std::uint32_t cap = kWindowCap);

std::string window_name(std::uint32_t base, const std::uint8_t *image, std::size_t size);

class StaticProgram {
public:
    StaticProgram(const std::string &elf_path, const std::vector<std::uint32_t> &entries);
    StaticProgram(Image image, const std::vector<std::uint32_t> &entries);
    std::vector<std::uint32_t> calls_into(std::uint32_t base, std::uint32_t size) const;
    std::pair<std::uint32_t, std::uint32_t> code_range() const;
    std::optional<std::uint32_t> word(std::uint32_t address) const { return image_.word(address); }

private:
    Image image_;
    Program program_;
};

struct LiveRequest {
    std::uint32_t base = 0;
    std::vector<std::uint8_t> image;
    std::string name;
    std::string prefix;
    std::vector<std::uint32_t> entries;
    std::uint64_t stamp = 0;
    bool focused = false;
    bool sparse_checks = false;
    std::vector<std::uint32_t> candidates;
    std::uint32_t text_begin = 0, text_end = 0;
    std::vector<std::uint32_t> served;
};

struct LiveResult {
    bool ok = false;
    std::string error;
    std::size_t units = 0;
    std::size_t code = 0;
    std::set<std::uint32_t> accepted;
    std::set<std::uint32_t> rejected;
    double analyse_s = 0, codegen_s = 0;
};

LiveResult generate_live(const LiveRequest &request, const std::filesystem::path &out_dir);

}
