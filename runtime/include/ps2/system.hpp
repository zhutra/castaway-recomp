#pragma once

#include "cpu.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <span>
#include <vector>

namespace ps2 {

inline constexpr std::uint64_t kEeClock = 294912000ull;
inline constexpr std::uint32_t kHandlerReturn = 0x00001000u;
inline constexpr std::uint32_t kIdle = 0x00001010u;

extern Cpu g_cpu;

struct Press {
    std::uint64_t frame;
    std::uint32_t frames;
    std::uint16_t buttons;
    std::uint8_t stick = 0;
    std::uint8_t pad = 0;
};

struct Patch {
    std::uint8_t place;
    std::uint8_t bytes;
    std::uint32_t address;
    std::uint64_t value;
};

struct AxisPress {
    std::uint64_t frame;
    std::uint32_t frames;
    int axis;
    std::uint8_t value;
};

struct NetplayPad {
    std::uint16_t buttons = 0;
    std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    bool connected = false;
};

struct Options {
    bool trace_syscalls = false;
    bool trace_io = false;
    bool trace_threads = false;
    bool pal = true;
    bool widescreen = false;
    bool widescreen_built = false;
    unsigned language = 0;
    bool rate_forced = false;
    std::uint64_t max_frames = 0;
    int run_ahead = 0;
    std::string misses_path;
    std::string disc_path;
    bool trace_iop_modules = false;
    bool trace_iop_hle = false;
    std::string frames_dir;
    std::uint32_t frame_every = 60;
    std::vector<std::uint64_t> frame_capture_frames;
    bool sync_pictures = false;
    std::vector<Press> presses;
    std::vector<AxisPress> axis_presses;
    std::vector<Patch> patches;
    std::vector<Patch> wide_patches;
    std::function<void()> on_vblank;
    std::function<bool(std::uint64_t frame, bool replay, NetplayPad &local, NetplayPad &remote, std::uint64_t &rollback_from)> netplay_frame;
    std::function<bool(std::uint64_t first, std::uint64_t last, bool &rewind)> netplay_confirm;
    std::function<bool(std::uint64_t frame, std::uint64_t digest)> netplay_check;
    bool netplay_enabled = false;
    int netplay_player = 1;
    std::uint32_t netplay_rollback_frames = 8;
    std::uint16_t netplay_port = 28960;
    bool netplay_lobby_advertise = false;
    std::function<bool()> netplay_cancel_wait;
    std::string netplay_game_id;
    std::function<bool(bool host, const std::string &address, std::uint16_t port, std::string &error)> netplay_relaunch;
    std::function<void()> on_rollback;
    std::function<void()> before_latch;
    std::function<void()> keep_alive;
    std::function<void(const std::function<void()> &work)> while_busy;
    std::function<void(const std::string &name, const std::uint8_t *code, std::size_t size)> on_vu_program;
    std::string memcard_path;
    std::function<void()> on_memcard_saved;
    std::string save_state_path;
    std::uint64_t save_state_frame = 0;
    bool disc_program = false;
    std::string program_path;
    std::string game_dir;
    std::string command_line;
    std::string quick_dir;
    std::function<std::string(std::size_t lines)> recent_log;
    std::function<std::string(std::size_t lines)> first_log;
    std::function<void()> on_exit;
    bool auto_record = false;
    std::string record_path;
    std::string replay_path;
    bool replay_continue = false;
    std::string load_state_path;
    std::uint64_t rtc_epoch = 0;
};

extern Options g_options;

struct ThreadContext {
    Reg128 r[32];
    Reg128 hi, lo;
    std::uint32_t sa, pc;
    std::uint32_t f[32];
    std::uint32_t facc, fcr31;
};

void save_context(const Cpu &c, ThreadContext &t);
void load_context(Cpu &c, const ThreadContext &t);

std::uint64_t now();
std::int64_t slice_used();
std::uint64_t slice_number();
std::uint64_t now_at(std::int64_t used);
bool frame_capture_requested(std::uint64_t frame);
std::uint64_t rtc_seconds();
std::uint64_t hblank_cycles();
void set_budget(Cpu &c, std::int64_t cycles);
void schedule(int event, std::uint64_t at, std::function<void()> action);
std::uint64_t scheduled_at(int event);
bool preempt(Cpu &c);

bool has_code(std::uint32_t pc);
void filter_served_addrs(std::vector<std::uint32_t> &addrs, std::uint32_t base, std::uint32_t size, bool keep_served);
void raise_intc(unsigned cause);
void request_reschedule();
void cut_slice(std::int64_t cycles);
void request_iop_sync();
void sync_iop();
void sync_iop_for_read();

bool load_elf(const std::string &path, std::uint32_t &entry);
bool load_elf(std::span<const std::uint8_t> data, std::uint32_t &entry);
void read_switches();
void boot(std::uint32_t entry, const std::vector<std::string> &args);
int run();
void halt(const std::string &reason);
bool save_state(const std::string &path);
bool load_state(const std::string &path);
bool load_state(const std::uint8_t *data, std::size_t size);
bool capture_state(std::vector<std::uint8_t> &data);
bool halted();
const std::string &halt_reason();
std::uint64_t frame_count();

bool display_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);

struct WindowTarget {
    enum Kind { X11, Wayland, Canvas, Win32, Metal } kind = X11;
    void *display = nullptr;
    std::uint64_t window = 0;
    void *surface = nullptr;
    const char *selector = nullptr;
    std::uint32_t width = 0, height = 0;
};

bool attach_window(const WindowTarget &target);
void resize_window(std::uint32_t width, std::uint32_t height);
bool present_frame();
void init_graphics();
void start_render_thread();
void start_vu_thread();
void drain_vu_thread();
void run_vu_thread();
double vu_thread_idle_ms();
std::uint64_t vu1_interpreted_calls();
void post_present();
std::uint32_t picture_frame();
enum class Rendered { idle, presented, busy };
Rendered render_pending(bool surface, const std::function<void(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height)> &copy,
                        const std::function<void()> &before_present, double budget_ms);
void wait_render_work(int timeout_ms);
void wake_render_thread();
bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
bool parse_press(const std::string &spec, Press &press);
bool parse_axis(const std::string &spec, AxisPress &press);
bool load_patches(const std::string &path);
bool load_widescreen_patches(const std::string &path);
void set_widescreen(bool on);
bool widescreen_wanted();
double gpu_busy_ms();
void browser_yield();
std::uint64_t frames_run();
std::uint64_t primitives_drawn();
int pad_count();
void set_pad_buttons(std::uint16_t pressed, int pad = 0);
void set_pad_axis(int axis, std::uint8_t value, int pad = 0);
void set_pad_pressure(int button, std::uint8_t value, int pad = 0);
void set_pad_connected(int pad, bool connected);
std::uint16_t pad_rumble(int pad = 0);
void latch_pads_now();
void set_audio_sink(std::function<void(const std::int16_t *samples, std::size_t frames)> sink);
void flush_memory_card(bool hurry = false);
bool memory_card_image(std::vector<std::uint8_t> &out, bool wait);
int save_memory_card_after_crash(const char **where);

enum class QuickKey { save, load, report, renderer };
void quick_request(QuickKey key);
struct QuickNotice {
    std::string text;
    int kind = 0;
};
bool quick_notice(QuickNotice &notice);
void quick_watchdog();
std::string quick_folder(const char *kind);
std::string quick_newest_state();

bool replay_begin();
bool replay_active();
int replay_status();
void record_begin_run();

}
