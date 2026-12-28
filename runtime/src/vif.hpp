#pragma once

#include <cstdint>

namespace ps2::state {
class Stream;
}
namespace ps2::gs {
struct TripTicket;
}

namespace ps2::vif {

void state(ps2::state::Stream &s);

void reset();
void reset_vu_side();
std::uint32_t itop(int unit);
bool lost_stream(int unit);
void stats();
void describe_vu1();
void transfer(int unit, const std::uint8_t *data, std::uint32_t qwc);
void transfer_words(int unit, const std::uint32_t *words, std::uint32_t count);
struct Batch {
    explicit Batch(int unit);
    ~Batch() { end(); }
    void end();
    Batch(const Batch &) = delete;
    Batch &operator=(const Batch &) = delete;
    bool on;
};
bool transfer_trip(int unit, const std::uint8_t *data, std::uint32_t qwc, const gs::TripTicket &ticket);
bool stalled(int unit);
std::uint32_t read(int unit, std::uint32_t reg);
void write(int unit, std::uint32_t reg, std::uint32_t value);
void flush(int unit);

}
