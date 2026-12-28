#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace ps2::pace {

inline std::atomic_bool film_active{false};

enum class Sign { flip, copy };

struct Listed {
    const char *serial;
    int every;
    Sign sign;
    const char *why;
};
inline constexpr Listed kListed[] = {
    {"SLUS-20592", 2, Sign::flip, "HSX Hypersonic Xtreme (USA): about 30 pictures a second on a PS2, its speed tied to them (#44)"},
    {"SLUS-21191", 1, Sign::copy, "Crash Tag Team Racing (USA): its Driving Games menu does not wait for the TV and draws about three pictures "
                                  "per refresh (#310)"},
};

inline std::string serial_of(const std::string &path) {
    std::string name = path.substr(path.find_last_of("/\\:") + 1);
    name = name.substr(0, name.find(';'));
    if (name.size() != 11 || name[4] != '_' || name[8] != '.') return {};
    for (int i : {0, 1, 2, 3}) {
        char &c = name[static_cast<std::size_t>(i)];
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (c < 'A' || c > 'Z') return {};
    }
    for (int i : {5, 6, 7, 9, 10})
        if (name[static_cast<std::size_t>(i)] < '0' || name[static_cast<std::size_t>(i)] > '9') return {};
    return name.substr(0, 4) + "-" + name.substr(5, 3) + name.substr(9, 2);
}

inline const Listed *listed(const std::string &serial) {
    for (const Listed &l : kListed)
        if (serial == l.serial) return &l;
    return nullptr;
}

struct Setting {
    int every = 0;
    Sign sign = Sign::flip;
    bool cap = false;
    bool on() const { return every > 1 || cap; }
    bool operator==(const Setting &) const = default;
};

inline Setting setting_of(const Listed &l) { return {l.every, l.sign, l.every == 1}; }

inline Setting parse_setting(std::string text) {
    Setting out;
    bool named = false;
    std::string word;
    for (char c : text) word += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    while (!word.empty() && (word.back() == ' ' || word.back() == '\t' || word.back() == '\r')) word.pop_back();
    while (!word.empty() && (word.front() == ' ' || word.front() == '\t')) word.erase(word.begin());
    if (const std::size_t space = word.find_first_of(" \t"); space != std::string::npos) {
        std::string method = word.substr(space);
        while (!method.empty() && (method.front() == ' ' || method.front() == '\t')) method.erase(method.begin());
        if (method == "copy") out.sign = Sign::copy;
        else if (method != "flip") return {};
        named = true;
        word.resize(space);
    }
    if (word == "off" || word == "no" || word == "none" || word == "0") out.every = 1;
    else if (word == "60" || word == "50") out.every = 1, out.cap = named;
    else if (word == "30" || word == "25") out.every = 2;
    else if (word == "20") out.every = 3;
    else if (word == "15") out.every = 4;
    else return {};
    return out;
}

inline int parse(std::string text) { return parse_setting(std::move(text)).every; }

inline std::string line_of(const Setting &s) {
    return "pace " + std::to_string(s.every) + (s.sign == Sign::copy ? " copy" : "") + (s.cap ? " once" : "");
}
inline bool read_line(const char *line, Setting &out) {
    unsigned every = 0;
    char a[16] = "", b[16] = "";
    if (std::sscanf(line, "pace %u %15s %15s", &every, a, b) < 1 || every < 1 || every > 8) return false;
    out.every = static_cast<int>(every);
    out.sign = std::strcmp(a, "copy") == 0 ? Sign::copy : Sign::flip;
    out.cap = every == 1 && (std::strcmp(a, "once") == 0 || std::strcmp(b, "once") == 0);
    return true;
}

inline bool into_shown(std::uint64_t frame, std::uint64_t pmode, std::uint64_t dispfb1, std::uint64_t dispfb2) {
    const std::uint64_t fbp = frame & 0x1FFu;
    return ((pmode & 1u) && (dispfb1 & 0x1FFu) == fbp) || ((pmode & 2u) && (dispfb2 & 0x1FFu) == fbp);
}

inline int lead_circuit(std::uint64_t pmode) { return (pmode & 1u) || !(pmode & 2u) ? 0 : 1; }

inline constexpr std::uint64_t kFilmRefreshes = 4;

inline constexpr std::uint64_t kLoadRefreshes = 4;

struct Hold {
    int every = 1;
    bool cap = false;
    bool have_last = false;
    std::uint64_t last = 0;
    std::uint64_t disc_at = 0;
    std::uint64_t film_until = 0;

    void decoder(std::uint64_t frame) {
        film_until = frame + kFilmRefreshes;
        if (cap) rest(film_until);
    }

    void disc(std::uint64_t frame) {
        if (!cap) return;
        if ((!have_last && frame < last) || (disc_at && frame - disc_at <= kLoadRefreshes)) rest(frame + kLoadRefreshes);
        disc_at = frame;
    }

    void rest(std::uint64_t until) {
        if (have_last || last < until) last = until;
        have_last = false;
    }

    std::uint64_t saved() const { return last | (cap ? disc_at << 32 : 0); }
    void load(std::uint64_t v) { last = v & 0xFFFFFFFFu, disc_at = v >> 32; }

    std::uint64_t picture(std::uint64_t frame) {
        if (cap) return once(frame);
        if (have_last && frame <= last) return 0;
        if (every > 1 && have_last && frame >= film_until && frame < last + static_cast<std::uint64_t>(every)) {
            last += static_cast<std::uint64_t>(every);
            return last;
        }
        have_last = true;
        last = frame;
        return 0;
    }

    std::uint64_t copied(std::uint64_t frame) { return cap ? once(frame) : picture(frame + 1); }

    std::uint64_t once(std::uint64_t frame) {
        if (frame < last) return 0;
        const bool second = have_last && frame == last;
        have_last = true;
        last = second ? frame + 1 : frame;
        return second ? last : 0;
    }
};

inline int hold_thread(bool in_handler, int current, bool current_runs, int busiest) {
    if (in_handler) return -1;
    if (current > 0 && current_runs) return current;
    return busiest > 0 ? busiest : -1;
}

struct Busy {
    std::uint32_t marks[256] = {};
    void ran(int thread) { ++marks[static_cast<unsigned>(thread) & 255u]; }
    void refresh() {
        for (std::uint32_t &m : marks) m >>= 1;
    }
    int busiest() const {
        int best = 0;
        for (int i = 1; i < 256; ++i)
            if (marks[i] > marks[best]) best = i;
        return marks[best] ? best : 0;
    }
};

struct Count {
    std::uint64_t refreshes = 0;
    std::uint64_t pictures = 0;
    std::uint64_t again = 0;
    std::uint64_t holds = 0;
    std::uint64_t gaps[4] = {};
    bool have_seen = false;
    std::uint64_t seen = 0;

    void picture(std::uint64_t frame) {
        if (have_seen && frame == seen) {
            ++again;
            return;
        }
        if (have_seen && frame > seen) ++gaps[frame - seen >= 4 ? 3 : frame - seen - 1];
        have_seen = true;
        seen = frame;
        ++pictures;
    }
};

}
