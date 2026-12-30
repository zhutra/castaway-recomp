#include "sio2.hpp"

#include "hw.hpp"
#include "iop.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/system.hpp"

#include "ps2/state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <io.h>
#elif !defined(__EMSCRIPTEN__)
#include <unistd.h>
#endif

namespace ps2::iop::sio2 {

namespace {

constexpr std::uint8_t kDigital = 0x41, kAnalog = 0x73, kPressure = 0x79, kConfig = 0xF3;

struct Pad {
    bool connected = false;
    std::uint16_t buttons = 0;
    std::uint8_t axes[4] = {0x80, 0x80, 0x80, 0x80};
    std::uint8_t mode = kDigital;
    bool config = false;
    bool locked = false;
    std::uint8_t poll_mask[3] = {0xFF, 0xFF, 0x03};
};

constexpr std::uint8_t kLibpadMotors[6] = {0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFF};

struct Feel {
    std::uint8_t motors[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    std::uint8_t pressure[16] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    std::atomic<std::uint16_t> rumble{0};
};

struct Dma {
    bool armed = false;
    std::uint32_t madr = 0, block_words = 0, blocks = 0;
};

constexpr std::uint32_t kPageBytes = 528, kPages = 0x4000, kBlockPages = 16;
constexpr std::size_t kCardBytes = static_cast<std::size_t>(kPageBytes) * kPages;

struct Card {
    bool present = false;
    bool looked = false;
    std::string file;
    std::string crash_file;
    os::FileLock owner;
    bool backed_up = false;
    std::chrono::steady_clock::time_point backup_time{};
    std::vector<std::uint8_t> data;
    std::size_t address = 0;
    std::uint8_t term = 0x55;
    std::mutex lock, file_lock;
    std::atomic<bool> dirty{false}, saving{false};
    std::future<void> job;
    std::atomic<std::uint32_t> quiet{0};
    std::uint64_t reads = 0, writes = 0, erases = 0, reported = 0;
};

constexpr int kHostPads = 4;

int host_pad(int port, int slot) {
    if (port < 0 || port > 1) return -1;
    if (slot == 0) return port;
    return port == 0 && slot < kHostPads ? slot : -1;
}

struct Multitap {
    std::uint8_t pad_slot = 0;
    std::uint8_t card_slot = 0;
};

std::uint32_t g_send3[16];
std::uint32_t g_ctrl1[4], g_ctrl2[4];
std::uint32_t g_index = 0;
std::uint32_t g_stat = 0;
std::deque<std::uint8_t> g_in, g_out;
Pad g_pads[kHostPads];
bool g_plugged[kHostPads] = {true, false, false, false};
Feel g_feel[kHostPads];
Multitap g_mtap[2];
bool g_multitap = false;
Card g_card;
Dma g_dma[2];

std::map<std::size_t, std::array<std::uint8_t, kPageBytes>> g_predicted_pages;

std::uint8_t *card_page(Card &card, std::size_t page, bool writing) {
    auto *data = card.data.data() + page * kPageBytes;
    if (!snapshot::speculating()) return data;
    if (!writing) {
        const auto it = g_predicted_pages.find(page);
        return it == g_predicted_pages.end() ? data : it->second.data();
    }
    auto [it, inserted] = g_predicted_pages.try_emplace(page);
    if (inserted) std::copy_n(data, kPageBytes, it->second.begin());
    return it->second.data();
}

void no_device() { g_stat |= 0xC000u | (0x10000u << (g_index & 15u)); }

bool pad_log() {
    static const bool on = [] {
        const std::string value = os::env("PS2_PAD_LOG");
        return !value.empty() && value != "0";
    }();
    return on;
}

const char *pad_mode_name(std::uint8_t mode, bool config) {
    if (config) return "config mode";
    return mode == kPressure ? "analog with pressure" : mode == kAnalog ? "analog" : "digital";
}

void log_pad_command(int port, int slot, std::uint8_t cmd, const std::vector<std::uint8_t> &in, const Pad &p) {
    if (snapshot::speculating()) return;
    static std::uint64_t polls[2][4] = {};
    static int last_poll_mode[2][4] = {{-1, -1, -1, -1}, {-1, -1, -1, -1}};
    const int port_index = port & 1, slot_index = slot & 3;
    char where[32];
    if (g_multitap) std::snprintf(where, sizeof where, "port %d slot %d", port + 1, slot + 1);
    else std::snprintf(where, sizeof where, "port %d", port + 1);
    const int mode = p.config ? kConfig : p.mode;
    if (cmd == 0x42) {
        ++polls[port_index][slot_index];
        if (last_poll_mode[port_index][slot_index] == mode) return;
        last_poll_mode[port_index][slot_index] = mode;
        std::fprintf(stderr, "[pad] frame %llu %s poll: pad is in %s (id %02X), %llu polls so far\n", static_cast<unsigned long long>(ps2::frames_run()), where,
                     pad_mode_name(p.mode, p.config), mode, static_cast<unsigned long long>(polls[port_index][slot_index]));
        return;
    }
    static const char *const kNames[] = {"0x40 ?", "0x41 query poll mask", "0x42 poll", "0x43 config mode", "0x44 set mode", "0x45 query model", "0x46 query act",
                                         "0x47 query comb", "0x48 ?", "0x49 ?", "0x4A ?", "0x4B ?", "0x4C query mode", "0x4D motor mapping", "0x4E ?", "0x4F pressure mode"};
    char args[32] = {};
    for (std::size_t i = 3; i < in.size() && i < 9; ++i) std::snprintf(args + (i - 3) * 3, 4, "%02X ", in[i]);
    std::fprintf(stderr, "[pad] frame %llu %s command %s %s-> %s%s\n", static_cast<unsigned long long>(ps2::frames_run()), where,
                 cmd >= 0x40 && cmd <= 0x4F ? kNames[cmd - 0x40] : "unknown", args, pad_mode_name(p.mode, p.config), p.locked ? ", locked" : "");
}

void controller(int port, std::size_t at, std::uint32_t out_size) {
    const std::vector<std::uint8_t> in(g_in.begin(), g_in.end());
    const int slot = g_multitap ? g_mtap[port & 1].pad_slot : 0;
    const int pad = host_pad(port, slot);
    if (pad < 0 || !g_pads[pad].connected || in.empty() || in[0] != 0x01) {
        no_device();
        return;
    }
    Pad &p = g_pads[pad];
    Feel &f = g_feel[pad];
    const std::uint8_t cmd = in.size() > 1 ? in[1] : 0;
    auto put = [&](std::size_t i, std::uint8_t v) {
        if (i < out_size) g_out[at + i] = v;
    };
    put(0, 0xFF);
    put(1, p.config ? kConfig : p.mode);
    put(2, 0x5A);
    const std::uint16_t raw = static_cast<std::uint16_t>(~p.buttons);
    auto data = [&]() {
        put(3, static_cast<std::uint8_t>(raw));
        put(4, static_cast<std::uint8_t>(raw >> 8));
        if (p.mode != kDigital) {
            put(5, p.axes[0]);
            put(6, p.axes[1]);
            put(7, p.axes[2]);
            put(8, p.axes[3]);
        }
        if (p.mode == kPressure) {
            static const int kBits[12] = {5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9};
            for (int i = 0; i < 12; ++i) put(9 + static_cast<std::size_t>(i), (p.buttons >> kBits[i]) & 1u ? f.pressure[kBits[i]] : 0x00);
        }
    };
    switch (cmd) {
    case 0x40:
        put(3, 0); put(4, 0); put(5, 2); put(6, 0); put(7, 0); put(8, 0x5A);
        break;
    case 0x41:
        if (p.mode == kDigital) for (int i = 3; i < 9; ++i) put(static_cast<std::size_t>(i), 0);
        else { put(3, p.poll_mask[0]); put(4, p.poll_mask[1]); put(5, p.poll_mask[2]); put(6, 0); put(7, 0); put(8, 0x5A); }
        break;
    case 0x42: {
        data();
        std::uint8_t small = 0, large = 0;
        for (std::size_t i = 0; i < 6 && 3 + i < in.size(); ++i) {
            if (f.motors[i] == 0x00) small = in[3 + i] & 1u;
            if (f.motors[i] == 0x01) large = in[3 + i];
        }
        if (!snapshot::speculating()) f.rumble.store(static_cast<std::uint16_t>(small | (large << 8)), std::memory_order_relaxed);
        break;
    }
    case 0x43:
        if (!p.config) data();
        else for (int i = 3; i < 9; ++i) put(static_cast<std::size_t>(i), 0);
        if (in.size() > 3) p.config = in[3] == 1;
        break;
    case 0x44:
        if (in.size() > 4) {
            p.mode = in[3] ? kAnalog : kDigital;
            p.locked = in[4] == 3;
        }
        for (int i = 3; i < 9; ++i) put(static_cast<std::size_t>(i), 0);
        break;
    case 0x45:
        put(3, 0x03); put(4, 0x02); put(5, p.mode == kDigital ? 0 : 1); put(6, 0x02); put(7, 0x01); put(8, 0x00);
        break;
    case 0x46:
        put(3, 0);
        if (in.size() > 3 && in[3] == 0) { put(4, 0x00); put(5, 0x01); put(6, 0x02); put(7, 0x00); put(8, 0x0A); }
        else { put(4, 0x00); put(5, 0x01); put(6, 0x01); put(7, 0x01); put(8, 0x14); }
        break;
    case 0x47:
        put(3, 0); put(4, 0x00); put(5, 0x02); put(6, 0x00); put(7, 0x01); put(8, 0x00);
        break;
    case 0x4C:
        put(3, 0);
        if (in.size() > 3 && in[3] == 0) { put(4, 0); put(5, 0); put(6, 0x04); put(7, 0); put(8, 0); }
        else { put(4, 0); put(5, 0); put(6, 0x07); put(7, 0); put(8, 0); }
        break;
    case 0x4D:
        for (int i = 3; i < 9; ++i) put(static_cast<std::size_t>(i), 0xFF);
        for (std::size_t i = 0; i < 6 && 3 + i < in.size(); ++i) f.motors[i] = in[3 + i];
        if (!snapshot::speculating()) f.rumble.store(0, std::memory_order_relaxed);
        break;
    case 0x4F:
        if (in.size() > 5) {
            p.poll_mask[0] = in[3];
            p.poll_mask[1] = in[4];
            p.poll_mask[2] = in[5];
        }
        p.mode = kPressure;
        put(3, 0); put(4, 0); put(5, 0); put(6, 0); put(7, 0); put(8, 0x5A);
        break;
    default:
        data();
        break;
    }
    if (pad_log()) log_pad_command(port, slot, cmd, in, p);
}

std::uint8_t xor_of(const std::uint8_t *p, std::size_t n) {
    std::uint8_t v = 0;
    for (std::size_t i = 0; i < n; ++i) v ^= p[i];
    return v;
}

std::string beside(const std::string &card, const char *tag) {
    const std::filesystem::path p = os::path(card);
    std::filesystem::path name = p.stem();
    name += std::string(".") + tag;
    name += p.extension();
    return os::utf8(p.parent_path() / name);
}

bool exists(const std::string &file) {
    std::error_code error;
    return std::filesystem::exists(os::path(file), error);
}

void chunk_ecc(const std::uint8_t *chunk, std::uint8_t *ecc) {
    struct Tables {
        std::uint8_t parity[256], column[256];
    };
    static const Tables t = [] {
        Tables made{};
        static const std::uint8_t kMasks[7] = {0x55, 0x33, 0x0F, 0x00, 0xAA, 0xCC, 0xF0};
        for (int b = 0; b < 256; ++b) {
            int bits = 0;
            for (int v = b; v; v >>= 1) bits ^= v & 1;
            made.parity[b] = static_cast<std::uint8_t>(bits);
        }
        for (int b = 0; b < 256; ++b)
            for (int i = 0; i < 7; ++i) made.column[b] |= static_cast<std::uint8_t>(made.parity[b & kMasks[i]] << i);
        return made;
    }();
    std::uint8_t column = 0x77, line0 = 0x7F, line1 = 0x7F;
    for (int i = 0; i < 128; ++i) {
        column ^= t.column[chunk[i]];
        if (t.parity[chunk[i]]) {
            line0 ^= static_cast<std::uint8_t>(~i);
            line1 ^= static_cast<std::uint8_t>(i);
        }
    }
    ecc[0] = column;
    ecc[1] = line0 & 0x7F;
    ecc[2] = line1 & 0x7F;
}

bool chunk_readable(const std::uint8_t *chunk, const std::uint8_t *stored) {
    std::uint8_t computed[3];
    chunk_ecc(chunk, computed);
    const int d0 = computed[0] ^ stored[0], d1 = computed[1] ^ stored[1], d2 = computed[2] ^ stored[2];
    if (!d0 && !d1 && !d2) return true;
    const int d3 = d1 ^ d2, d4 = ((d0 & 0x70) >> 4) ^ (d0 & 0x07);
    if (d3 == 0x7F && d4 == 0x07) return true;
    return __builtin_popcount(static_cast<unsigned>(d3)) + __builtin_popcount(static_cast<unsigned>(d4)) == 1;
}

}

void page_ecc(const std::uint8_t *data, std::uint8_t *spare) {
    for (int i = 0; i < 4; ++i) chunk_ecc(data + i * 128, spare + i * 3);
    std::memset(spare + 12, 0, 4);
}

std::string card_problem(const std::uint8_t *data, std::size_t size) {
    if (size != kCardBytes) return "it has " + std::to_string(size) + " bytes, a card has " + std::to_string(kCardBytes);
    std::size_t bad = 0, first_bad = 0;
    for (std::size_t page = 0; page < kPages; ++page) {
        const std::uint8_t *p = data + page * kPageBytes, *spare = p + 512;
        if (spare[15] == 0xFF) continue;
        for (int i = 0; i < 4; ++i)
            if (!chunk_readable(p + i * 128, spare + i * 3)) {
                if (!bad++) first_bad = page;
                break;
            }
    }
    if (bad) return std::to_string(bad) + " page(s) do not fit their error-check bytes (ECC), the first is page " + std::to_string(first_bad);
    if (data[512 + 15] != 0xFF) {
        static const char kMagic[] = "Sony PS2 Memory Card Format ";
        const auto u16 = [&](std::size_t at) { return static_cast<unsigned>(data[at] | data[at + 1] << 8); };
        const auto u32 = [&](std::size_t at) { return u16(at) | u16(at + 2) << 16; };
        if (std::memcmp(data, kMagic, sizeof kMagic - 1) != 0) return "page 0 is neither erased nor the start of a formatted card";
        if (u16(40) != 512 || u16(42) != 2 || u16(44) != kBlockPages || u32(48) != kPages / 2) return "the superblock (page 0) does not describe an 8 MB card";
    }
    return {};
}

namespace {

enum class CardFile { missing, empty, good, unusable, damaged };

CardFile read_card_file(const std::string &file, std::vector<std::uint8_t> &data, std::string &why) {
    namespace fs = std::filesystem;
    const fs::path p = os::path(file);
    std::error_code error;
    const fs::file_status status = fs::status(p, error);
    if (status.type() == fs::file_type::not_found) return CardFile::missing;
    if (error) {
        why = "it cannot be looked at (" + error.message() + ")";
        return CardFile::unusable;
    }
    if (!fs::is_regular_file(status)) {
        why = "it is not a file (a folder card of another emulator?)";
        return CardFile::unusable;
    }
    const std::uintmax_t size = fs::file_size(p, error);
    if (error) {
        why = "its size cannot be read (" + error.message() + ")";
        return CardFile::unusable;
    }
    if (size == 0) return CardFile::empty;
    if (size != kCardBytes) {
        why = "it has " + std::to_string(size) + " bytes, a card file has " + std::to_string(kCardBytes) +
              (size == static_cast<std::uintmax_t>(512) * kPages ? " (a raw image without the spare ECC bytes?)" : "");
        return CardFile::damaged;
    }
    std::vector<std::uint8_t> got(kCardBytes);
    std::ifstream in(p, std::ios::binary);
    if (in) in.read(reinterpret_cast<char *>(got.data()), static_cast<std::streamsize>(kCardBytes));
    if (!in || in.gcount() != static_cast<std::streamsize>(kCardBytes)) {
        why = "it cannot be read (does another program have it open, or is it not allowed?)";
        return CardFile::unusable;
    }
    why = card_problem(got.data(), got.size());
    data.swap(got);
    return why.empty() ? CardFile::good : CardFile::damaged;
}

constexpr std::size_t kKeepBackups = 10;
constexpr std::chrono::minutes kBackupEvery{15};

std::filesystem::path backups_dir(const std::string &card) {
    const std::filesystem::path p = os::path(card);
    std::filesystem::path name = p.stem();
    name += ".backups";
    return p.parent_path() / name;
}

std::string now_text() {
    const std::time_t t = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%d_%H-%M-%S", &local);
    return text;
}

std::vector<std::filesystem::path> list_backups(const std::string &card) {
    namespace fs = std::filesystem;
    const std::string prefix = os::utf8(os::path(card).stem()) + "_";
    std::vector<std::pair<fs::file_time_type, fs::path>> found;
    std::error_code error;
    for (fs::directory_iterator it(backups_dir(card), error), end; !error && it != end; it.increment(error)) {
        const std::string name = os::utf8(it->path().filename());
        if (name.size() <= prefix.size() + 4 || name.compare(0, prefix.size(), prefix) != 0 || name.compare(name.size() - 4, 4, ".ps2") != 0) continue;
        std::error_code time_error;
        found.emplace_back(fs::last_write_time(it->path(), time_error), it->path());
    }
    std::sort(found.begin(), found.end(), [](const auto &a, const auto &b) { return a.first != b.first ? a.first > b.first : a.second > b.second; });
    std::vector<fs::path> paths;
    for (auto &entry : found) paths.push_back(std::move(entry.second));
    return paths;
}

void back_up(Card &c, bool must) {
#ifdef __EMSCRIPTEN__
    (void)c;
    (void)must;
#else
    namespace fs = std::filesystem;
    const auto now = std::chrono::steady_clock::now();
    if (!must && c.backed_up && now - c.backup_time < kBackupEvery) return;
    c.backed_up = true;
    c.backup_time = now;
    std::vector<std::uint8_t> current;
    std::string why;
    if (read_card_file(c.file, current, why) != CardFile::good) return;
    const std::vector<fs::path> earlier = list_backups(c.file);
    if (!earlier.empty()) {
        std::vector<std::uint8_t> newest;
        if (read_card_file(os::utf8(earlier.front()), newest, why) == CardFile::good && newest == current) return;
    }
    const fs::path dir = backups_dir(c.file);
    std::error_code error;
    fs::create_directories(dir, error);
    const std::string base = os::utf8(os::path(c.file).stem()) + "_" + now_text();
    fs::path target = dir / os::path(base + ".ps2");
    for (int n = 2; fs::exists(target, error) && n < 100; ++n) target = dir / os::path(base + "_" + std::to_string(n) + ".ps2");
    if (!os::replace_file(os::utf8(target), current.data(), current.size(), &why)) {
        static bool complained = false;
        if (!complained) std::fprintf(stderr, "[mc] warning: no backup of the card was made: %s\n", why.c_str());
        complained = true;
        return;
    }
    std::fprintf(stderr, "[mc] backup of the card file before it is replaced: %s\n", os::utf8(target).c_str());
    const std::vector<fs::path> all = list_backups(c.file);
    for (std::size_t i = kKeepBackups; i < all.size(); ++i) fs::remove(all[i], error);
#endif
}

bool restore_backup(const std::string &named, bool empty, std::vector<std::uint8_t> &data) {
#ifdef __EMSCRIPTEN__
    (void)named;
    (void)empty;
    (void)data;
    return false;
#else
    std::string why;
    for (const std::filesystem::path &backup : list_backups(named)) {
        std::vector<std::uint8_t> got;
        if (read_card_file(os::utf8(backup), got, why) != CardFile::good) {
            std::fprintf(stderr, "[mc] the backup %s is damaged too (%s); trying an older one\n", os::utf8(backup).c_str(), why.c_str());
            continue;
        }
        if (!empty) {
            const std::string aside = beside(named, ("damaged-" + now_text()).c_str());
            if (!os::move_replacing(named, aside, &why)) {
                std::fprintf(stderr, "[mc]          It cannot be moved aside (%s), so it is not replaced by a backup.\n", why.c_str());
                return false;
            }
            std::fprintf(stderr, "[mc]          The damaged file is kept as %s.\n", aside.c_str());
        }
        if (!os::replace_file(named, got.data(), got.size(), &why))
            std::fprintf(stderr, "[mc] warning: the backup cannot be copied to %s (%s); it is used from memory and written there on the next save\n",
                         named.c_str(), why.c_str());
        std::fprintf(stderr, "[mc]          The card was restored from the backup %s.\n", os::utf8(backup).c_str());
        data.swap(got);
        return true;
    }
    return false;
#endif
}

void load_card() {
    Card &c = g_card;
    if (c.present || c.looked || g_options.memcard_path.empty()) return;
    std::lock_guard<std::mutex> hold(c.lock);
    c.looked = true;
    const std::string &named = g_options.memcard_path;
    const std::string fresh = beside(named, "fresh");
    bool busy = false;
    std::string why;
    if (!c.owner.take(named + ".lock", busy, why)) {
        if (busy) {
            std::fprintf(stderr, "[mc] warning: another copy of the game is running with the memory card %s.\n", named.c_str());
            std::fprintf(stderr, "[mc]          Two runs would write their saves over each other's, so this run has no card in slot 1.\n");
            return;
        }
        std::fprintf(stderr, "[mc] note: cannot make the lock file %s.lock (%s); the card is used without it.\n", named.c_str(), why.c_str());
    }
    std::vector<std::uint8_t> data;
    c.file = named;
    CardFile got = read_card_file(named, data, why);
    const bool has_backups = !list_backups(named).empty();
    if ((got == CardFile::damaged && (has_backups || data.size() == kCardBytes)) || (got == CardFile::empty && has_backups)) {
        std::fprintf(stderr, "[mc] warning: the memory card %s is damaged: %s.\n", named.c_str(), got == CardFile::empty ? "the file is empty" : why.c_str());
        std::vector<std::uint8_t> restored;
        if (restore_backup(named, got == CardFile::empty, restored)) {
            data.swap(restored);
            got = CardFile::good;
        } else if (got == CardFile::damaged && data.size() == kCardBytes) {
            const std::string aside = beside(named, ("damaged-" + now_text()).c_str());
            if (os::replace_file(aside, data.data(), data.size(), &why))
                std::fprintf(stderr, "[mc]          There is no good backup, so it is used as it is; a copy of it is kept as %s.\n", aside.c_str());
            else
                std::fprintf(stderr, "[mc]          There is no good backup, so it is used as it is (no copy of it could be made: %s).\n", why.c_str());
            got = CardFile::good;
        } else if (got == CardFile::empty) {
            got = CardFile::missing;
        }
    }
    if (got == CardFile::damaged) got = CardFile::unusable;
    if (got == CardFile::unusable) {
        std::fprintf(stderr, "[mc] warning: %s cannot be used as a memory card: %s.\n", named.c_str(), why.c_str());
        std::fprintf(stderr, "[mc]          It is left exactly as it is. This run uses the card %s instead, so saves go there.\n", fresh.c_str());
        c.file = fresh;
        got = read_card_file(fresh, data, why);
        if (got == CardFile::unusable || got == CardFile::damaged) {
            std::fprintf(stderr, "[mc] warning: %s cannot be used either: %s. No card is in slot 1; nothing is written.\n", fresh.c_str(), why.c_str());
            return;
        }
    } else if (exists(fresh)) {
        std::fprintf(stderr, "[mc] note: there is also %s, a card made on a run when %s could not be used; its saves are not on this card.\n", fresh.c_str(),
                     named.c_str());
    }
    c.crash_file = beside(c.file, "crash");
    if (exists(c.crash_file))
        std::fprintf(stderr, "[mc] note: %s holds the card as it was when the program crashed on an earlier run; %s is the last card written normally.\n",
                     c.crash_file.c_str(), c.file.c_str());
    if (got == CardFile::good) c.data.swap(data);
    else c.data.assign(kCardBytes, 0xFF);
    c.present = true;
    std::fprintf(stderr, "[mc] card in slot 1: %s%s\n", c.file.c_str(), got == CardFile::good ? "" : " (new, unformatted)");
}

void memory_card(std::size_t at, std::uint32_t out_size) {
    Card &c = g_card;
    std::lock_guard<std::mutex> hold(c.lock);
    const std::vector<std::uint8_t> in(g_in.begin(), g_in.end());
    if (!c.present || in.size() < 2 || in[0] != 0x81) {
        no_device();
        return;
    }
    const std::size_t n = out_size;
    auto put = [&](std::size_t i, std::uint8_t v) {
        if (i < n) g_out[at + i] = v;
    };
    auto ack = [&](std::size_t from) {
        for (std::size_t i = from; i + 2 < n; ++i) put(i, 0x00);
        if (n >= 2) put(n - 2, 0x2B);
        if (n >= 1) put(n - 1, c.term);
    };
    const std::uint8_t cmd = in[1];
    std::uint8_t *page_data = nullptr;
    auto next_byte = [&]() -> std::uint8_t & {
        const std::size_t address = c.address++;
        if (!page_data || address % kPageBytes == 0) page_data = card_page(c, address / kPageBytes, cmd == 0x42);
        return page_data[address % kPageBytes];
    };
    static const bool trace_enabled = std::getenv("PS2_TRACE_MC") != nullptr;
    const bool trace = trace_enabled && !snapshot::speculating();
    if (trace) std::fprintf(stderr, "[mc] cmd %02X in %zu out %zu page %zu packet %u\n", cmd, in.size(), n, c.address / kPageBytes, g_index);
    switch (cmd) {
    case 0x21: case 0x22: case 0x23: {
        const std::uint32_t page = in.size() > 5 ? static_cast<std::uint32_t>(in[2] | (in[3] << 8) | (in[4] << 16) | (in[5] << 24)) : 0u;
        c.address = static_cast<std::size_t>(std::min(page, kPages - 1)) * kPageBytes;
        if (trace) std::fprintf(stderr, "[mc] %s page %u (frame %llu)\n", cmd == 0x21 ? "erase" : cmd == 0x22 ? "write" : "read", page, static_cast<unsigned long long>(ps2::frames_run()));
        if (!snapshot::speculating()) {
            if (cmd == 0x22) ++c.writes;
            if (cmd == 0x23) ++c.reads;
        }
        ack(2);
        break;
    }
    case 0x26: {
        const std::uint8_t spec[8] = {0x00, 0x02, kBlockPages, 0x00, 0x00, 0x40, 0x00, 0x00};
        put(2, 0x2B);
        for (std::size_t i = 0; i < 8; ++i) put(3 + i, spec[i]);
        put(11, xor_of(spec, 8));
        put(12, c.term);
        break;
    }
    case 0x27: {
        const std::uint8_t old = c.term;
        if (in.size() > 2) c.term = in[2];
        ack(2);
        put(n - 1, old);
        break;
    }
    case 0x28:
        put(2, 0x2B);
        put(3, c.term);
        put(4, 0x55);
        break;
    case 0x42: {
        const std::size_t len = in.size() > 2 ? in[2] : 0;
        for (std::size_t i = 0; i < len && 3 + i < in.size() && c.address < kCardBytes; ++i) next_byte() = in[3 + i];
        if (!snapshot::speculating()) {
            c.dirty = true;
            c.quiet = 0;
        }
        ack(2);
        put(n - 2, 0x00);
        put(2, 0x2B);
        put(3, c.term);
        break;
    }
    case 0x43: {
        const std::size_t len = in.size() > 2 ? in[2] : 0;
        std::uint8_t sum = 0;
        put(2, 0x2B);
        put(3, c.term);
        for (std::size_t i = 0; i < len; ++i) {
            const std::uint8_t v = c.address < kCardBytes ? next_byte() : 0xFF;
            sum ^= v;
            put(4 + i, v);
        }
        put(4 + len, sum);
        put(5 + len, c.term);
        break;
    }
    case 0x82: {
        const std::size_t first = c.address / kPageBytes / kBlockPages * kBlockPages;
        for (std::size_t i = 0; i < kBlockPages && first + i < kPages; ++i) std::fill_n(card_page(c, first + i, true), kPageBytes, 0xFF);
        if (!snapshot::speculating()) {
            ++c.erases;
            c.dirty = true;
            c.quiet = 0;
        }
        ack(2);
        break;
    }
    default:
        ack(2);
        break;
    }
}

void multitap(int port, std::size_t at, std::uint32_t out_size) {
    const std::vector<std::uint8_t> in(g_in.begin(), g_in.end());
    if (in.size() < 2 || in[0] != 0x21) {
        no_device();
        return;
    }
    auto put = [&](std::size_t i, std::uint8_t v) {
        if (i < out_size) g_out[at + i] = v;
    };
    const std::uint8_t cmd = in[1];
    switch (cmd) {
    case 0x12:
    case 0x13:
        put(0, 0xFF); put(1, 0x80); put(2, 0x5A); put(3, 0x04); put(4, 0x00); put(5, 0x5A);
        break;
    case 0x21:
    case 0x22: {
        const std::uint8_t slot = in.size() > 2 ? in[2] : 0xFF;
        const bool there = slot < 4;
        if (there) {
            if (cmd == 0x21) g_mtap[port & 1].pad_slot = slot;
            else g_mtap[port & 1].card_slot = slot;
        }
        put(0, 0xFF); put(1, 0x80); put(2, 0x5A); put(3, 0x00); put(4, 0x00);
        put(5, there ? slot : 0xFF);
        put(6, there ? 0x5A : 0x66);
        break;
    }
    default:
        no_device();
        break;
    }
}

void process() {
    const std::uint32_t reg = g_send3[g_index & 15u];
    const std::uint32_t in_size = (reg >> 8) & 0x1FFu, out_size = (reg >> 18) & 0x1FFu;
    if (g_in.size() < in_size) return;
    const int port = static_cast<int>(reg & 3u);
    const std::size_t at = g_out.size();
    for (std::uint32_t i = 0; i < out_size; ++i) g_out.push_back(0xFF);
    if (g_index == 0) g_stat = 0x1100u;
    const std::uint32_t device = g_ctrl2[port];
    const std::uint8_t mode = g_in.empty() ? 0xFF : g_in[0];
    if (g_multitap && mode == 0x21) multitap(port, at, out_size);
    else if (port == 2) memory_card(at, out_size);
    else if (device == 0x5FFFFu || device == 0x00030064u || port >= 2) no_device();
    else controller(port, at, out_size);
    g_in.clear();
    ++g_index;
}

void run_transfer() {
    Dma &in = g_dma[0], &out = g_dma[1];
    if (in.armed) {
        g_index = 0;
        g_in.clear();
        for (std::uint32_t b = 0; b < in.blocks; ++b) {
            for (std::uint32_t i = 0; i < in.block_words * 4; ++i) g_in.push_back(read8(in.madr + b * in.block_words * 4 + i));
            process();
        }
        in.armed = false;
        hw::dma_done(11);
    }
    if (out.armed) {
        for (std::uint32_t b = 0; b < out.blocks && b < 16; ++b) {
            const std::uint32_t size = (g_send3[b] >> 18) & 0x1FFu;
            for (std::uint32_t i = 0; i < size && !g_out.empty(); ++i) {
                write8(out.madr + b * out.block_words * 4 + i, g_out.front());
                g_out.pop_front();
            }
        }
        out.armed = false;
        hw::dma_done(12);
    }
    hw::raise_interrupt(17);
}

}

void read_switches() {
    const std::string value = os::env("PS2_MULTITAP");
    g_multitap = !value.empty() && value != "0";
}

bool multitap_enabled() { return g_multitap; }

void reset() {
    std::memset(g_send3, 0, sizeof g_send3);
    std::memset(g_ctrl1, 0, sizeof g_ctrl1);
    std::memset(g_ctrl2, 0, sizeof g_ctrl2);
    g_index = 0;
    g_stat = 0;
    g_in.clear();
    g_out.clear();
    for (Pad &p : g_pads) p = Pad{};
    for (int p = 0; p < kHostPads; ++p) g_pads[p].connected = g_plugged[p];
    g_mtap[0] = Multitap{};
    g_mtap[1] = Multitap{};
    for (Feel &f : g_feel) {
        std::fill(std::begin(f.motors), std::end(f.motors), 0xFF);
        if (!snapshot::speculating()) f.rumble.store(0);
    }
    g_dma[0] = g_dma[1] = Dma{};
    if (!snapshot::speculating()) load_card();
}

namespace {

bool write_card_file(Card &c, const std::vector<std::uint8_t> &data, bool hurry) {
    const std::string problem = card_problem(data.data(), data.size());
    static bool said = false;
    if (!problem.empty() && !said) std::fprintf(stderr, "[mc] warning: the card the game has now fails the check (%s); the card file is copied before it is replaced\n", problem.c_str());
    said = said || !problem.empty();
    if (!hurry || !problem.empty()) back_up(c, !problem.empty());
    return os::replace_file(c.file, data.data(), data.size());
}

void test_hook(Card &c) {
    static const std::string spec = os::env("PS2_TEST_CARD_DIRTY");
    if (spec.empty() || !c.present) return;
    const std::uint64_t at = std::strtoull(spec.c_str(), nullptr, 10);
    if (ps2::frames_run() > at && spec.find(",hold") != std::string::npos) c.quiet = 0;
    if (ps2::frames_run() != at) return;
    {
        std::lock_guard<std::mutex> hold(c.lock);
        char marker[64];
        std::snprintf(marker, sizeof marker, "ps2-native-recomp card flush test, frame %llu", static_cast<unsigned long long>(ps2::frames_run()));
        std::uint8_t *page = c.data.data() + static_cast<std::size_t>(4000) * kPageBytes;
        std::memcpy(page, marker, std::strlen(marker) + 1);
        if (spec.find(",raw") == std::string::npos) page_ecc(page, page + 512);
        c.dirty = true;
        c.quiet = 0;
    }
    std::fprintf(stderr, "[mc] test: card marked as changed at frame %llu\n", static_cast<unsigned long long>(ps2::frames_run()));
    if (spec.find(",stop") != std::string::npos) ps2::halt("memory card test");
    if (spec.find(",crash") != std::string::npos) {
        volatile int *nowhere = nullptr;
        *nowhere = 1;
    }
}

std::vector<std::uint8_t> take_card(Card &c) {
    c.saving = true;
    c.dirty = false;
    c.quiet = 0;
    return c.data;
}

void store_card(Card &c, const std::vector<std::uint8_t> &data, bool hurry) {
    const bool written = write_card_file(c, data, hurry);
    if (!written) c.dirty = true;
    c.saving = false;
    if (!written) {
        static bool complained = false;
        if (!complained) std::fprintf(stderr, "[mc] cannot write %s (the card stays in memory and is tried again)\n", c.file.c_str());
        complained = true;
        return;
    }
    std::fprintf(stderr, "[mc] card file written: %s\n", c.file.c_str());
    if (g_options.on_memcard_saved) g_options.on_memcard_saved();
}

template <typename Lock>
bool lock_soon(Lock &lock, bool hurry) {
    if (!hurry) lock.lock();
    else
        for (int i = 0; i < 100 && !lock.try_lock(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return lock.owns_lock();
}

void write_card(bool hurry) {
    Card &c = g_card;
    if (!c.present || (!c.dirty && !c.saving) || c.file.empty()) return;
    for (int i = 0; c.saving && (!hurry || i < 1000); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::unique_lock<std::mutex> file(c.file_lock, std::defer_lock), hold(c.lock, std::defer_lock);
    if (!lock_soon(file, hurry) || !lock_soon(hold, hurry)) {
        std::fprintf(stderr, "[mc] the card is busy, so %s is not written now; it keeps the card written last\n", c.file.c_str());
        return;
    }
    if (!c.dirty) return;
    const std::vector<std::uint8_t> data = take_card(c);
    hold.unlock();
    store_card(c, data, hurry);
}

}

void flush_cards() {
    if (snapshot::speculating()) return;
    Card &c = g_card;
    test_hook(c);
    if (!c.dirty || c.quiet.fetch_add(1) + 1 < 50) return;
    if (!c.present || c.saving || c.file.empty()) return;
    std::vector<std::uint8_t> data;
    {
        std::lock_guard<std::mutex> hold(c.lock);
        data = take_card(c);
    }
    c.job = std::async(std::launch::async, [&c, data = std::move(data)] {
        std::lock_guard<std::mutex> file(c.file_lock);
        store_card(c, data, false);
    });
}

void flush_cards_now(bool hurry) {
    if (snapshot::speculating()) return;
    write_card(hurry);
    Card &c = g_card;
    const std::uint64_t used = c.reads + c.writes + c.erases;
    if (!hurry && used != c.reported) {
        c.reported = used;
        std::fprintf(stderr, "[mc] card use so far: %llu page reads, %llu page writes, %llu block erases\n", static_cast<unsigned long long>(c.reads),
                     static_cast<unsigned long long>(c.writes), static_cast<unsigned long long>(c.erases));
    }
}

int save_card_after_crash(const char **where) {
    Card &c = g_card;
    if (!c.present || (!c.dirty && !c.saving) || c.crash_file.empty()) return 0;
    std::unique_lock<std::mutex> hold(c.lock, std::defer_lock);
    for (int i = 0; i < 100 && !hold.try_lock(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (!hold.owns_lock()) return 2;
    if (!os::replace_file(c.crash_file, c.data.data(), c.data.size())) return 3;
    if (where) *where = c.crash_file.c_str();
    return 1;
}

bool card_image(std::vector<std::uint8_t> &out, bool wait, bool *dirty) {
    Card &c = g_card;
    if (!c.present) return false;
    std::unique_lock<std::mutex> hold(c.lock, std::defer_lock);
    if (wait) hold.lock();
    else
        for (int i = 0; i < 40 && !hold.try_lock(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (!hold.owns_lock()) return false;
    out = c.data;
    if (dirty) *dirty = c.dirty.load(std::memory_order_relaxed);
    return true;
}

bool restore_card_image(const std::vector<std::uint8_t> &image, bool dirty) {
    Card &c = g_card;
    if (!c.present) return image.empty();
    if (image.size() != c.data.size()) return false;
    std::lock_guard<std::mutex> hold(c.lock);
    c.data = image;
    c.dirty.store(dirty, std::memory_order_relaxed);
    c.quiet.store(0, std::memory_order_relaxed);
    return true;
}

std::uint32_t read(std::uint32_t a) {
    if (a >= 0x1F808200u && a < 0x1F808240u) return g_send3[(a - 0x1F808200u) / 4];
    if (a >= 0x1F808240u && a < 0x1F808260u) {
        const std::uint32_t port = (a - 0x1F808240u) / 8;
        return (a & 4u) ? g_ctrl2[port] : g_ctrl1[port];
    }
    switch (a) {
    case 0x1F808264u: {
        if (g_out.empty()) return 0xFF;
        const std::uint8_t v = g_out.front();
        g_out.pop_front();
        return v;
    }
    case 0x1F808268u: return 0;
    case 0x1F80826Cu: return g_stat;
    case 0x1F808270u: return 0xF;
    case 0x1F808274u: return 0;
    default: return 0;
    }
}

void write(std::uint32_t a, std::uint32_t v) {
    if (a >= 0x1F808200u && a < 0x1F808240u) { g_send3[(a - 0x1F808200u) / 4] = v; return; }
    if (a >= 0x1F808240u && a < 0x1F808260u) {
        const std::uint32_t port = (a - 0x1F808240u) / 8;
        if (a & 4u) g_ctrl2[port] = v;
        else g_ctrl1[port] = v;
        return;
    }
    switch (a) {
    case 0x1F808260u:
        g_in.push_back(static_cast<std::uint8_t>(v));
        process();
        break;
    case 0x1F808268u:
        if ((v & 0xCu) == 0xCu) {
            g_index = 0;
            g_in.clear();
            g_out.clear();
        }
        if (v & 1u) run_transfer();
        break;
    default:
        break;
    }
}

void arm_dma(int channel, std::uint32_t madr, std::uint32_t block_words, std::uint32_t blocks) {
    Dma &d = g_dma[channel == 11 ? 0 : 1];
    d.armed = true;
    d.madr = madr;
    d.block_words = block_words;
    d.blocks = blocks;
}

void set_buttons(int pad, std::uint16_t pressed_mask) {
    if (pad >= 0 && pad < kHostPads) g_pads[pad].buttons = pressed_mask;
}

void set_axis(int pad, int axis, std::uint8_t value) {
    if (pad >= 0 && pad < kHostPads && axis >= 0 && axis < 4) g_pads[pad].axes[axis] = value;
}

void set_pressure(int pad, int button, std::uint8_t value) {
    if (pad >= 0 && pad < kHostPads && button >= 0 && button < 16) g_feel[pad].pressure[button] = value;
}

void set_connected(int pad, bool connected) {
    if (pad >= 0 && pad < kHostPads) g_pads[pad].connected = g_plugged[pad] = connected;
}

std::uint16_t rumble(int pad) { return pad >= 0 && pad < kHostPads ? g_feel[pad].rumble.load(std::memory_order_relaxed) : 0; }

}

namespace ps2::iop::sio2 {

void state(ps2::state::Stream &s) {
    s.tag("sio2");
    s.pod(g_send3);
    s.pod(g_ctrl1);
    s.pod(g_ctrl2);
    s.pod(g_index);
    s.pod(g_stat);
    s.deque(g_in);
    s.deque(g_out);
    if (s.version() >= 12) {
        s.pod(g_pads);
        s.pod(g_mtap);
    } else {
        for (int p = 0; p < 2; ++p) s.pod(g_pads[p]);
        g_pads[2] = Pad{};
        g_pads[3] = Pad{};
        g_mtap[0] = Multitap{};
        g_mtap[1] = Multitap{};
    }
    if (s.version() >= 14) {
        for (Feel &f : g_feel) s.pod(f.pressure);
    }
    if (s.transient()) {
        s.pod(g_plugged);
        for (Feel &f : g_feel) {
            s.pod(f.motors);
            s.pod(f.pressure);
        }
        g_predicted_pages.clear();
    } else if (s.loading()) {
        for (int p = 0; p < kHostPads; ++p) g_pads[p].connected = g_plugged[p];
        for (Feel &f : g_feel) {
            std::copy(std::begin(kLibpadMotors), std::end(kLibpadMotors), f.motors);
            f.rumble.store(0);
        }
    }
    s.pod(g_dma);
    s.size(g_card.address);
    s.pod(g_card.term);
}

}

namespace ps2 {

void flush_memory_card(bool hurry) { iop::sio2::flush_cards_now(hurry); }

bool memory_card_image(std::vector<std::uint8_t> &out, bool wait) { return iop::sio2::card_image(out, wait); }

int save_memory_card_after_crash(const char **where) { return iop::sio2::save_card_after_crash(where); }

}
