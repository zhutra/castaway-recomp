#pragma once

#include "ps2/cpu.hpp"
#include "ps2/pace.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ps2::state {
class Stream;
}

namespace ps2::kernel {

void state(ps2::state::Stream &s);
std::function<void()> alarm_action(int id);

void reset();
void start_main_thread(std::uint32_t entry, std::uint32_t gp, std::uint32_t argc, std::uint32_t argv);
std::uint32_t boot_argv();
void handle_syscall(Cpu &c, std::uint32_t pc);
void service(Cpu &c);
bool must_unwind();
bool in_handler();
bool interruptible();
void take_pending(Cpu &c);
int current_thread();
void on_vblank_start();
std::uint64_t yield_skipped_cycles();
void on_hblank();
void wake_idle();
void dump();

std::string thread_summary();
std::string thread_report();

extern bool g_trace_irq;
void trace_raise(bool dmac, unsigned cause);
void trace_register_write(int reg, std::uint32_t value, std::uint32_t before, std::uint32_t after);
std::string interrupt_report(const char *prefix);
std::string routine_report(const char *prefix);

void pace_setup(const pace::Setting &set, const char *source);
pace::Setting pace_setting();
void pace_picture(bool lead);
void pace_copy();
void pace_report();
std::uint64_t pace_pictures();
std::uint64_t pace_refreshes();
std::uint64_t pace_copies();

}

namespace ps2 {

bool event_due();

bool exec_file(Cpu &c, const std::string &path, const std::vector<std::string> &args, std::string &why);
void exec_entry(Cpu &c, std::uint32_t entry, std::uint32_t gp, const std::vector<std::string> &args);

}
