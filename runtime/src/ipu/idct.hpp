#pragma once

#include <cstdint>

namespace ps2::ipu {

void idct(const int *in, std::int16_t *out);
void idct_plain(const int *in, std::int16_t *out);

}
