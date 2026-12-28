#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::iop::live {

struct NativeCtx {
    std::uint32_t *r;
    std::uint32_t *hi;
    std::uint32_t *lo;
    std::uint8_t *ram;
    std::uint64_t *code_lines;
    std::uint64_t *epoch;
    const std::uint32_t *watch_hi;
    std::int64_t budget;
    std::uint32_t next;
    std::uint32_t after;
};

using NativeFn = int (*)(NativeCtx *);

struct CompiledBlock {
    std::uint32_t p = 0;
    std::uint64_t hash = 0;
    NativeFn fn = nullptr;
};

struct BlockInput {
    std::uint32_t p = 0;
    std::uint64_t hash = 0;
    std::vector<std::uint32_t> words;
};

extern std::atomic<bool> g_ready;

inline std::uint64_t g_native_run = 0;

void start(const std::string &cache);

bool active();

constexpr std::uint64_t kHotWindow = 4u * 36864000u;
std::uint32_t hot_threshold();

void note_hot(std::uint32_t p, std::uint64_t hash, const std::uint32_t *words, std::uint16_t n);

std::vector<CompiledBlock> take();

std::vector<CompiledBlock> compile_now(const std::vector<BlockInput> &blocks, const std::string &work_dir);

std::uint64_t block_hash(std::uint32_t p, const std::uint32_t *words, std::uint16_t n);

}
