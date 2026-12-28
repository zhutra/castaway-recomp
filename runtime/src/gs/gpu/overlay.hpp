#pragma once

#include <cstdint>

namespace ps2::gs::gpu {

void set_overlay(const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y);
bool present_again();

}
