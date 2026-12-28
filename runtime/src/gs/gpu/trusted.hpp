#pragma once
#include <cstdint>
#include <string>

namespace ps2::gs::gpu {

inline bool trusted_shader(std::uint32_t vendor_id, bool is_windows, const std::string &env_value, const char **why = nullptr,
                           bool d3d12 = true) {
    auto say = [&](const char *text) { if (why) *why = text; };
    if (env_value == "1") { say("PS2_GPU_TRUSTED=1"); return true; }
    if (env_value == "0") { say("PS2_GPU_TRUSTED=0"); return false; }
    if (is_windows && vendor_id == 0x8086) { say("Intel graphics on Windows; PS2_GPU_TRUSTED=0 turns it off"); return true; }
    if (is_windows && d3d12 && vendor_id == 0x10DE) { say("NVIDIA graphics on Windows; PS2_GPU_TRUSTED=0 turns it off"); return true; }
    say("");
    return false;
}

}
