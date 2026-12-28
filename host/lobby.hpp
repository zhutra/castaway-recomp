#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ps2::host {

struct LobbyRoom {
    std::string game_id;
    std::string title;
    std::string address;
    std::uint16_t port = 28960;
    std::uint32_t rollback_frames = 8;
    bool pal = true;
    bool compatible = true;
    bool in_progress = false;
};

class LobbyBrowser {
public:
    LobbyBrowser();
    ~LobbyBrowser();
    LobbyBrowser(const LobbyBrowser &) = delete;
    LobbyBrowser &operator=(const LobbyBrowser &) = delete;

    bool start(const std::string &game_id, bool pal, std::string &error);
    void refresh();
    void poll();
    void stop();
    const std::vector<LobbyRoom> &rooms() const;
    const std::string &status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}
