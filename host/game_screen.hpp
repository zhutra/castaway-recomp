#pragma once
#include <cstdint>

#include "ps2/memory.hpp"

namespace castaway {

enum class Screen {
    title,
    menu,
    play,
};

inline std::uint32_t loadings() { return ps2::ld32(0x0057B0B8); }
inline bool on_island() { return ps2::ld32(0x0050A714) > 8; }

inline Screen screen() {
    if (!loadings()) return Screen::title;
    if (!on_island()) return Screen::menu;
    return ps2::ld16(0x01A32FC2) ? Screen::menu : Screen::play;
}

constexpr int kNameLength = 15, kNameRows = 6;
inline std::uint32_t name_entry() {
    const std::uint32_t text = ps2::ld32(0x00499800);
    return text >= 0x00100000 && text < ps2::kRamSize - 2 * (kNameLength + 1) && !(text & 1) ? text : 0;
}

}
