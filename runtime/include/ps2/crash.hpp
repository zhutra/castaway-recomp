#pragma once

#include <atomic>
#include <cstdint>

namespace ps2::crash {

enum class Thread : std::uint8_t { Main, Game, VectorUnit, Gpu, Sound, LiveEe, LiveVu, Log, Watchdog, Tiles, Count };

void enter_thread(Thread thread);

const char *thread_name();

struct Where {
    std::uint64_t frame;
    std::uint32_t pc, ra, sp;
    int ee_thread;
    std::uint32_t syscall, syscall_pc;
    bool syscall_known;
};
Where where();

extern std::atomic<std::uint64_t> g_last_syscall;
inline void note_syscall(std::uint32_t number, std::uint32_t pc) {
    g_last_syscall.store((static_cast<std::uint64_t>(number) << 32) | pc, std::memory_order_relaxed);
}

void note_live_library(Thread kind, const void *inside);
struct LiveLibrary {
    std::uint64_t base;
    const void *inside;
    Thread kind;
};
const LiveLibrary *live_libraries(int &count);

void set_thread_hook(void (*hook)());

void test_parse(const char *spec);
extern int g_test_thread;
void test_fire(Thread thread);
inline void test_poll(Thread thread) {
    if (__builtin_expect(g_test_thread == static_cast<int>(thread), 0)) test_fire(thread);
}
void test_here(const char *where);

}
