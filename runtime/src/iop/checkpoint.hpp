#pragma once

#include "ps2/state.hpp"

#include <type_traits>
#include <utility>

namespace ps2::iop {

template <auto &Value>
void checkpoint_object(ps2::state::Stream &s) {
    static std::remove_reference_t<decltype(Value)> saved{};
    if (s.saving()) saved = Value;
    else std::swap(saved, Value);
}

}
