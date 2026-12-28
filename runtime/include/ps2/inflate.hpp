#pragma once
#include <cstddef>
#include <cstdint>

namespace ps2 {

bool inflate_raw(const std::uint8_t *in, std::size_t n, std::uint8_t *out, std::size_t cap, std::size_t *produced, const char **error);

}
