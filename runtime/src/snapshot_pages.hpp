#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace ps2::snapshot {

class Pages {
public:
    static constexpr std::size_t page_size = 4096;

    Pages() = default;
    Pages(const Pages &) = delete;
    Pages &operator=(const Pages &) = delete;
    ~Pages() { discard(); }

    bool add(void *base, std::size_t bytes);
    bool begin();
    void rollback();
    void discard();
    std::size_t dirty_pages() const { return recording_ ? writable_.load(std::memory_order_relaxed) : logged_; }

private:
    struct Handler;
    bool write_fault(std::uintptr_t address) noexcept;

    struct Region {
        std::uint8_t *base;
        std::size_t bytes, first;
    };
    struct Dirty {
        std::uint8_t *page;
        std::uint32_t index, idle;
    };
    enum State : std::uint8_t { Clean, Copying, Writable, Failed };
    static_assert(std::atomic<State>::is_always_lock_free && std::atomic<std::size_t>::is_always_lock_free);

    Region regions_[16]{};
    std::size_t regions_used_ = 0, pages_ = 0;
    std::unique_ptr<std::atomic<State>[]> state_;
    std::unique_ptr<Dirty[]> dirty_;
    std::unique_ptr<std::uint8_t[]> undo_;
    std::atomic<std::size_t> writable_{0};
    bool recording_ = false;
    std::size_t logged_ = 0;
};

}
