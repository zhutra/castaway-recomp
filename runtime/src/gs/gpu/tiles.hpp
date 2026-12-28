#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace ps2::gs::gpu::tiles {

constexpr std::uint32_t kPrimWords = 28;
constexpr std::uint32_t kKindMask = 0xFFu;
constexpr std::size_t kMaxBacklog = 64;
constexpr std::uint32_t kMinJob = 16;
constexpr std::uint32_t kStreamStep = 1024;
constexpr std::size_t kKeepWords = 1u << 20;

struct Words {
    std::unique_ptr<std::uint32_t[]> words;
    std::size_t used = 0, capacity = 0;

    void append(const std::uint32_t *from, std::size_t count) {
        if (used + count > capacity) grow(used + count);
        std::memcpy(words.get() + used, from, count * 4);
        used += count;
    }
    void grow(std::size_t need) {
        std::size_t next = std::max<std::size_t>(capacity * 2, 1u << 16);
        while (next < need) next *= 2;
        auto bigger = std::make_unique_for_overwrite<std::uint32_t[]>(next);
        if (used) std::memcpy(bigger.get(), words.get(), used * 4);
        words = std::move(bigger);
        capacity = next;
    }
    std::uint32_t *discard_and_reserve(std::size_t count) {
        if (count > capacity) {
            std::size_t next = std::max<std::size_t>(capacity * 2, 1u << 14);
            while (next < count) next *= 2;
            words = std::make_unique_for_overwrite<std::uint32_t[]>(next);
            capacity = next;
        }
        used = count;
        return words.get();
    }
    void swap(Words &other) {
        words.swap(other.words);
        std::swap(used, other.used);
        std::swap(capacity, other.capacity);
    }
    std::size_t size() const { return used; }
    bool empty() const { return !used; }
    void clear() { used = 0; }
    void free_memory() {
        words.reset();
        used = capacity = 0;
    }
    std::uint32_t *data() { return words.get(); }
    const std::uint32_t *data() const { return words.get(); }
    std::uint32_t &operator[](std::size_t i) { return words[i]; }
    const std::uint32_t &operator[](std::size_t i) const { return words[i]; }
};

void configure(int scale, int tile, bool strips = false, double strip_ratio = 4.0);
int strips();

struct Lists {
    std::uint32_t tiles = 0, total = 0, words = 0;
    std::uint32_t table = 2;
    bool strips = false;
};

using Room = std::uint32_t *(*)(void *context, std::size_t words);

Lists build_now(const std::uint32_t *prims, std::uint32_t count, Room room, void *context);

struct Job {
    std::atomic<const std::uint32_t *> prims{nullptr};
    std::atomic<std::uint32_t> count{0};
    std::atomic<std::uint32_t> state{0};
    std::atomic<std::uint32_t> done{0};
    std::uint64_t ticket = 0;
    std::atomic<std::uint64_t> claim{~0ull};
    Words lists;
    Lists result;
    std::uint32_t param = 0, command = 0;
    std::uint64_t held = 0;
};

bool threaded();

Job *start(const std::uint32_t *prims, std::uint32_t count);
bool owner();
std::size_t backlog();
void build_waiting();
Job *open(const std::uint32_t *prims, std::uint32_t count);
void feed(Job *job, const std::uint32_t *prims, std::uint32_t count);
void close(Job *job, const std::uint32_t *prims, std::uint32_t count);
void cancel(Job *job);
Job *next_finished(bool wait);
void release(Job *job);

bool logging();
void note_lists(const std::uint32_t *words, const Lists &lists);
void report();

}
