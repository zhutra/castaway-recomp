// Part of ps2-native-recomp, GPL-3.0-or-later.
// What pcsx2-gs tells our runner when the graphics device is lost, so that the game goes on with the classic renderer.
// Answered in runtime/src/gs/pcsx2/shim.cpp.
#pragma once

#include <cstdint>

bool ps2_gs_lost(const char* why);

void ps2_gs_dead(bool can_reopen = false);

bool ps2_gs_check_failed(const char* file, int line, const char* func, const char* msg);

void ps2_gs_copy_cut(const char* what, int left, int top, int right, int bottom, int width, int height, std::uint32_t to_x, std::uint32_t to_y, int to_width, int to_height);

bool ps2_gs_test_loss(const char* way);
