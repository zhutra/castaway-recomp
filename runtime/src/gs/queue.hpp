#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace ps2::gs::queue {

enum Type : std::uint32_t { kWrap, kGif, kGifReset, kReset, kSoftReset, kVblank, kPresent, kDownload, kVif1, kVif1Write, kVuReset, kState, kVuFence, kDownloadAsync, kPath3Idle, kDownloadTrip, kIdle, kRegisters, kRenderer };

enum class Role { Emulation, Vu, Render };

struct Header {
    std::uint32_t type, bytes, arg0, arg1;
};

class Ring {
public:
    void start(std::size_t capacity);
    bool active() const { return capacity_ != 0; }
    bool empty() const { return write_ == tail_.load(std::memory_order_acquire); }
    void post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes);
    void hold() { holding_ = true; }
    void flush();
    void show();
    bool peek(Header &header, const std::uint8_t *&payload);
    void pop(const Header &header);
    void wait_for_work(int timeout_ms);
    void wake();

    static constexpr std::uint64_t kBatchBytes = 16u << 10;
    static constexpr std::uint64_t kWakeBytes = 256u << 10;
    void set_wake_bytes(std::uint64_t bytes) { wake_bytes_ = bytes; }
    static constexpr std::uint32_t kSpilled = 0x80000000u;

    void lend_into(Ring &out);
    static constexpr std::uint32_t kLent = 0x40000000u;
    static constexpr std::uint32_t kLendMin = 256;

private:
    void put(const Header &header, const void *data, std::uint32_t ring_bytes);
    void post_spilled(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes);
    void publish(bool force = false);
    void wait_for_space(std::uint64_t until_tail);
    void wake_producer();
    void post_lent(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes);
    void note_loan(std::uint64_t start);
    void release_loans(bool block);
    std::uint64_t space_end(std::memory_order order) const;

    std::unique_ptr<std::uint8_t[]> buffer_;
    std::uint64_t capacity_ = 0, mask_ = 0, spill_above_ = 0, wake_bytes_ = kWakeBytes;
    alignas(64) std::uint64_t write_ = 0, published_ = 0, tail_seen_ = 0;
    bool holding_ = false, wake_owed_ = false;
    std::uint64_t owed_from_ = 0;
    Ring *lender_ = nullptr;
    alignas(64) std::uint64_t read_ = 0, head_seen_ = 0;
    std::uint8_t *spilled_ = nullptr;
    const std::uint8_t *window_lo_ = nullptr, *window_hi_ = nullptr;
    bool lent_ = false;
    std::uint64_t lent_upto_ = 0, next_check_ = 0;
    Ring *borrower_ = nullptr;
    struct Loan { std::uint64_t start, upto; };
    std::unique_ptr<Loan[]> loans_;
    std::uint32_t loan_first_ = 0, loan_end_ = 0;
    static constexpr std::uint32_t kLoans = 1u << 14;
    static constexpr std::uint64_t kLendCheck = 256u << 10;
    alignas(64) std::atomic<std::uint64_t> head_{0};
    alignas(64) std::atomic<std::uint64_t> tail_{0};
    std::atomic<std::uint64_t> held_{~0ull};
    alignas(64) std::atomic<std::uint32_t> posted_{0}, consumer_waiting_{0};
    alignas(64) std::atomic<std::uint32_t> freed_{0}, producer_waiting_{0};
};

bool guard(void *at, std::size_t bytes, bool on);
void on_guard_fault(bool (*handler)(std::uintptr_t address));
std::size_t guard_page();
Ring &render();
Ring &vu();
Role &role();
Ring &outbox();

bool active();
bool vu_active();
void post(Type type, std::uint32_t arg0, std::uint32_t arg1, const void *data, std::uint32_t bytes);

enum class Wait : unsigned { Other, Present, Download, State, RingFull, Count };

void wait(std::atomic<std::uint32_t> &value, std::uint32_t seen, Wait why = Wait::Other);
void notify(std::atomic<std::uint32_t> &value);

bool wait_stats();
void note_finish();
void note_window_busy(std::uint64_t ns);
void stats_vblank(std::uint32_t frame, std::uint32_t presents_in_flight, std::uint64_t pictures, std::uint64_t refreshes, std::uint64_t copies);

}
