#pragma once

#include <cstdint>

namespace ps2::state {
class Stream;
}
namespace ps2::gs {
struct TripTicket;
}

namespace ps2::gif {

void state(ps2::state::Stream &s);
void renderer_changed(bool other);

void reset();
void stats();
void transfer(int path, const std::uint8_t *data, std::uint32_t qwc);
void transfer_ticket(int path, const gs::TripTicket &ticket, std::uint32_t qwc);
void end_runaway_kick(std::uint32_t address);
void render(int path, const std::uint8_t *data, std::uint32_t qwc);
void render_reset();
void scan_signals(int path, const std::uint8_t *data, std::uint32_t qwc);
bool busy(int path);
std::uint32_t read(std::uint32_t a);
void write(std::uint32_t a, std::uint32_t v);
void set_path3_masked(bool masked);
bool path3_masked();
void drop_held();
void vif1_idle();
extern bool g_path1_live;
bool deliver_path1_live();
inline bool path1_live() { return g_path1_live; }
inline bool deliver_path1() { return g_path1_live && deliver_path1_live(); }
void deliver_path1_before(std::uint32_t fence);
void path1_fence();
void save_path1();
void forget_path1();
void reset_path1_scan();

}
