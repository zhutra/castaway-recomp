#pragma once
#include <cstdint>

namespace ps2 {
void set_video_options(std::uint32_t options);
std::uint32_t video_options();
void set_video_scale(std::uint32_t scale);
std::uint32_t video_scale();
void set_deinterlace_mode(int mode);
int deinterlace_mode();
void set_tex_pack_loaded(bool loaded);
bool tex_pack_loaded();
void set_tex_pack_on(bool on);
bool tex_pack_on();
void set_tex_pack_set(int set);
int tex_pack_set();
}
