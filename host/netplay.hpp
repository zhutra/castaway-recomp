#pragma once

#include "ps2/system.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ps2::host {

class NetplaySession {
public:
    static constexpr bool valid_epoch(std::uint64_t seconds) {
        return seconds >= 946684800ull - 32400 && seconds < 4102444800ull - 32400;
    }
    enum class Role { Host, Client };

    NetplaySession();
    ~NetplaySession();
    NetplaySession(const NetplaySession &) = delete;
    NetplaySession &operator=(const NetplaySession &) = delete;

    bool open(Role role, const std::string &address, std::uint16_t port, bool pal, std::uint32_t rollback_frames,
              std::uint64_t preferred_epoch, std::string &error, bool wait_for_lobby_peer = false,
              const std::function<bool()> &cancel_wait = {}, const std::function<void()> &pump_events = {},
              const std::string &game_id = {}, const std::string &room_title = {},
              const std::string &data_dir_override = {},
              const std::function<bool(const std::string &)> &approve_peer = {});
    bool verify_initial_state(std::uint64_t state_hash, std::string &error);

    std::uint64_t rtc_epoch() const;
    std::uint32_t rollback_frames() const;
    int local_player() const;
    std::string local_peer_id() const;

    bool frame(std::uint64_t frame, bool replay, NetplayPad &local, NetplayPad &remote,
               std::uint64_t &rollback_from, std::string &error);

    bool confirm(std::uint64_t first, std::uint64_t last, bool &changed, std::string &error);
    bool check(std::uint64_t frame, std::uint64_t digest, std::string &error);
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
