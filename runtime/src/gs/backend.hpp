#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::gs {

struct State;

struct PrivRegs {
    std::uint64_t pmode, smode1, smode2, srfsh, synch1, synch2, syncv, dispfb1, display1, dispfb2, display2, extbuf, extdata, extwrite, bgcolor;
    std::uint64_t field;
};

struct PathState {
    std::uint64_t tag[2];
    std::uint32_t reg;
};

struct Extras {
    bool transfer = false;
    std::uint32_t x = 0, y = 0, part_bytes = 0;
    std::uint8_t part[4] = {};
    bool clut = false;
    std::uint32_t clut_cbp[2] = {kNoCbp, kNoCbp};
    static constexpr std::uint32_t kNoCbp = ~0u;
};

struct BackendOptions {
    std::string api;
    std::string cache_folder;
    float scale = 1.0f;
    bool widescreen = false;
    int blending = -1;
    std::string fixes;
    bool stats = false;
    void (*lost)(const char *why, void (*stays)(const char *why)) = nullptr;
};

struct BackendStats {
    double chip_ms = 0.0;
    std::uint64_t draws = 0, reads = 0;
};

struct Backend {
    const char *name;
    bool (*open)(const BackendOptions &options);
    void (*transfer)(int path, const std::uint8_t *data, std::uint32_t qwc);
    void (*end_packet)(int path);
    void (*gif_reset)();
    void (*reset)(bool power_on);
    void (*vsync)(const PrivRegs &regs);
    void (*read_image)(std::uint8_t *data, std::uint32_t qwords);
    bool (*trip_save)(std::uint32_t slot, std::uint64_t buf, std::uint64_t pos, std::uint64_t reg, std::uint32_t bytes);
    bool (*trip_restore)(std::uint32_t slot, int path, std::uint32_t qwc);
    bool (*trip_read)(std::uint32_t slot, std::uint8_t *data, std::uint32_t bytes);
    void (*transfer_registers)(std::uint64_t &buf, std::uint64_t &pos, std::uint64_t &reg);
    bool (*picture)(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height);
    bool (*set_window)(int kind, void *display, std::uint64_t window, void *surface, std::uint32_t width, std::uint32_t height);
    void (*resize_window)(std::uint32_t width, std::uint32_t height);
    void (*present_again)();
    void (*overlay)(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y);
    std::uint32_t max_scale;
    std::uint32_t (*set_scale)(std::uint32_t scale);
    void (*set_widescreen)(bool wide);
    void (*wait_idle)();
    void (*load)(const State &state, const std::uint8_t *memory, const Extras &extras);
    bool (*save)(State &state, std::uint8_t *memory, Extras &extras);
    void (*load_paths)(const PathState (&paths)[4]);
    BackendStats (*stats)();
    double (*busy_ms)();
    void (*close)();
};

void offer(const Backend &backend);
extern std::atomic<const Backend *> g_backend;
inline bool backend_on() { return g_backend.load(std::memory_order_relaxed) != nullptr; }

extern bool g_backend_open;
const Backend *open_backend();
void close_backend();
const char *offered_backend();
bool use_backend(bool other, std::string &why);
inline const Backend *backend() {
    const Backend *b = g_backend.load(std::memory_order_relaxed);
    return !b || g_backend_open ? b : open_backend();
}

}
