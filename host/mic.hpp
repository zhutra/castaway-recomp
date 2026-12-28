#pragma once

#include <cstdint>

namespace ps2host {
void mic_start();
void mic_stop();
void mic_device_event(bool added, std::uint32_t which);
}
