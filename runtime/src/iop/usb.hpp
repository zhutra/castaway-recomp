#pragma once

#include <cstdint>

namespace ps2::state {
class Stream;
}

namespace ps2::iop::usb {

using CaptureFn = int (*)(std::int16_t *dst, int frames);
void set_capture(CaptureFn fn);

bool enabled();
void step_frame();
void plug_for_test(bool on);

void reset();
void soft_reset();
std::uint32_t read(std::uint32_t a);
void write(std::uint32_t a, std::uint32_t v);
void state(ps2::state::Stream &s);

}
