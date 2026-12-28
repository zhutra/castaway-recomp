#pragma once
#include <cstdint>

namespace ps2 {
// Display-only options, independent of emulated GS state and save states.
// bit 0: edge antialiasing.
// bit 2: sharp enlargement (cubic plus light contrast-adaptive sharpening), the other two bits are not used with it.
// bit 1: soft enlargement (a smooth blend everywhere) instead of the sharp one (hard pixels, only their borders blend).
void set_video_options(std::uint32_t options);
std::uint32_t video_options();
void set_video_scale(std::uint32_t scale);
std::uint32_t video_scale();
// Deinterlace mode for the Classic GPU present pass: 0 = auto (an interlaced picture's two fields
// blended), 1 = off (the field alone), 2 = blend (each picture blended over three of its own lines).
void set_deinterlace_mode(int mode);
int deinterlace_mode();
// The PCSX2 texture pack: whether one was loaded at start-up, and whether its replacements are drawn (the F1 menu switches it live).
void set_tex_pack_loaded(bool loaded);
bool tex_pack_loaded();
void set_tex_pack_on(bool on);
bool tex_pack_on();
// Which set of pictures the pack shows: 0 its folder itself, 1 the folder with "-xbox-layout" added to its name, 2 "-ps-xbox-layout"
// (castaway/buttons.py). PCSX2's renderer only.
void set_tex_pack_set(int set);
int tex_pack_set();
}
