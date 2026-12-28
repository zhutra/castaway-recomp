#pragma once

#include "gs.hpp"

namespace ps2::gs::raster {

void reset();
struct Probe {
    bool on = false;
    std::uint64_t frame = 0, number = 0;
};
extern Probe g_probe;
void draw(const State &s, const Vertex *v, int count);

}
