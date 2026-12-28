#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ps2::vurecomp {

struct Input {
    std::uint64_t key = 0;
    std::uint32_t entry = 0;
    std::vector<std::uint8_t> code;
    int unit = 1;
    std::uint64_t order = 0;
};

struct Result {
    std::size_t programs = 0;
    std::size_t jump_targets = 0;
    std::size_t skipped = 0;
    std::vector<std::uint64_t> keys;
};

Result generate_files(std::vector<Input> inputs, const std::filesystem::path &out_dir, std::uint64_t live_stamp, std::size_t per_file = 16, bool with_targets = true);

std::uint64_t input_key(const Input &in);
bool better_input(const Input &a, const Input &b);

extern const char *const kGeneratorVersion;

}
