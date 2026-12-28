// Part of ps2-native-recomp, GPL-3.0-or-later.
// What our side needs to open PCSX2's graphics part (pcsx2-gs) besides its own entrance, pcsx2/GS/GS.h.
#pragma once

#include <cstdint>
#include <string>

namespace ps2::gs {
struct Backend;
}

namespace ps2::gs::pcsx2 {

const Backend& backend();

enum class Window { none, win32, x11, wayland, macos };

void set_window(Window type, void* display, void* handle, std::uint32_t width, std::uint32_t height, float scale = 1.0f, float refresh_rate = 0.0f);

void set_cache_folder(std::string folder);

void set_game(std::string serial, std::uint32_t crc, std::string title);

void set_panel(const std::uint32_t* rgba, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y);

void set_loss_calls(void (*lost)(const char* why), void (*closing)());
void refuse_loss(const char* why);
void device_closing();
bool dead();
void next_loss_run();
void count_vsync();

void use_strips(bool own);
std::uint64_t queue_sum();
std::uint64_t own_vertices();

void set_log_level(int level);

}

extern "C" bool ps2_pcsx2_gs_open(const char* renderer, std::uint8_t* registers);
