#pragma once
// What The Sims 2: Castaway (SLUS-21664) is showing, read from the game's own memory. The keyboard needs it: the game's menus and Create a
// Sim only listen to the D-pad, walking only to the left stick, and the first screen only to Start.
#include <cstdint>

#include "ps2/memory.hpp"

namespace castaway {

enum class Screen {
    title,  // from the start to "Press START button"
    menu,   // every menu and window that stops the game, the main menu and Create a Sim
    play,   // on the island
};

// Counts the game's loadings: 0 only on the first screen.
inline std::uint32_t loadings() { return ps2::ld32(0x0057B0B8); }
// How many steps the last loading had, which tells the kinds apart: 7 the main menu, 8 Create a Sim, 27 and 33 the islands.
inline bool on_island() { return ps2::ld32(0x0050A714) > 8; }

inline Screen screen() {
    if (!loadings()) return Screen::title;
    if (!on_island()) return Screen::menu;
    // the halfword the 60 fps patch looks at too: not 0 while a menu or a message stops the island
    return ps2::ld16(0x01A32FC2) ? Screen::menu : Screen::play;
}

// The game's keyboard on the screen (a Sim's first and last name): the text it writes to, 16-bit characters with a 0 at the end, or 0 while
// it is closed. Its keys are six rows; it opens on the first key of the first row and Enter is alone in the last one.
constexpr int kNameLength = 15, kNameRows = 6;
inline std::uint32_t name_entry() {
    const std::uint32_t text = ps2::ld32(0x00499800);
    return text >= 0x00100000 && text < ps2::kRamSize - 2 * (kNameLength + 1) && !(text & 1) ? text : 0;
}

}  // namespace castaway
