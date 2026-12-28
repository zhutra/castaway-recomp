#pragma once

#include <cstdint>
#include <string>
#include <span>
#include <vector>

namespace ps2::ee::live {

void start(const std::string &program, const std::string &cache, const std::string &game_dir);
void start(std::span<const std::uint8_t> program, const std::string &cache, const std::string &game_dir);

bool started();
bool active();

bool translate_missing(std::uint32_t pc);

bool translate_missing_async(std::uint32_t pc);

bool nothing_at(std::uint32_t pc);

void drain_misses();

void program_changed(std::span<const std::uint8_t> elf, const std::string &name);
void boot_program_runs();

void frame_tick();

}

namespace ps2 {

void set_program_units(bool on);
bool program_units_on();

void note_program_words();
void check_program_units();

bool window_covered(std::uint32_t base, std::uint32_t size);

std::string module_report(std::uint32_t pc);

struct ModuleInfo;

struct SoftChecks {
    const std::uint32_t *words = nullptr;
    std::uint32_t count = 0;
};
bool add_modules_ranked(const ModuleInfo *modules, std::uint32_t count, int rank, const SoftChecks *soft = nullptr);

int serving_rank(std::uint32_t pc);

struct SoftIndex;
struct CoveringModule {
    const ModuleInfo *module;
    int rank;
    const SoftIndex *soft;
    bool soft_entry(std::uint32_t offset) const;
};
std::vector<CoveringModule> modules_covering(std::uint32_t pc);
void add_view_module(const ModuleInfo &view, int rank, bool covers, std::vector<std::uint32_t> served = {});
bool window_reused(std::uint32_t base, std::uint32_t size);
bool module_in_place(const ModuleInfo &m);

}
