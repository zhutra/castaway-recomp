#pragma once

#include <cstdint>

namespace ps2 {
void invalidate_window_instances();
void checkpoint_dispatch(bool saving);
const std::uint64_t *soft_epoch_ptr();
void bump_soft_epoch();
}
