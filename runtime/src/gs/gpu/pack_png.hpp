// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps2::gs::gpu::pcsx2tex {

inline constexpr std::uint32_t kMaxPngWords = 64u << 20;

bool read_pack_png(const std::string &path, std::uint32_t max_side, std::uint32_t &width, std::uint32_t &height, std::vector<std::uint8_t> &rgba,
                   std::string &why) noexcept;

}
