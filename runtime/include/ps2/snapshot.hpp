#pragma once

#include <cstddef>

namespace ps2::snapshot {

inline thread_local bool predicting = false;
inline bool speculating() { return predicting; }

bool save(bool live = false);
void commit();
void restore();
void discard();
std::size_t dirty_pages();

}
