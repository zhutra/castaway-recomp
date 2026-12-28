#pragma once

#include <cstddef>

namespace crash {

using After = void (*)(bool crashed, const char *report, std::size_t size);

void install(After after);

}
