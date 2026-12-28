#include "ps2/ee_live.hpp"

#ifdef __EMSCRIPTEN__

namespace ps2::ee::live {
void start(const std::string &, const std::string &, const std::string &) {}
void start(std::span<const std::uint8_t>, const std::string &, const std::string &) {}
bool started() { return false; }
bool active() { return false; }
bool translate_missing(std::uint32_t) { return false; }
bool translate_missing_async(std::uint32_t) { return false; }
bool nothing_at(std::uint32_t) { return false; }
void drain_misses() {}
void program_changed(std::span<const std::uint8_t>, const std::string &) {}
void boot_program_runs() {}
void frame_tick() {}
}

#else

#include "live_build.hpp"
#include "dispatch_cache.hpp"

#include "eerecomp_gen.hpp"
#include "interp.hpp"
#include "r5900.hpp"
#include "ps2/crash.hpp"
#include "ps2/ee_live_abi.hpp"
#include "ps2/generated.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <unordered_set>
#include <vector>

extern const char kLiveHdrCpu[], kLiveHdrFpu[], kLiveHdrVu[], kLiveHdrMemory[], kLiveHdrMmi[], kLiveHdrGenerated[], kLiveHdrEeLiveAbi[];

namespace ps2 {
std::string dispatch_stats_line();
}

namespace lb = ::ps2::live;
namespace fs = std::filesystem;

namespace ps2::ee::live {

namespace {

constexpr const char *kGeneratorVersion = "ee-live 7";

using Clock = lb::Clock;

enum JobState { kQueued, kRunning, kBuilt, kFailed, kCancelled };

struct BgJob {
    std::uint32_t base = 0;
    std::string name;
    std::vector<std::uint8_t> image;
    std::uint64_t frame = 0;
    Clock::time_point queued = Clock::now();
    std::atomic<int> state{kQueued};
    std::atomic<bool> urgent{false};
    std::atomic<bool> cancel{false};
    bool quick = false;
    bool upgrade = false;
    bool sparse = false;
    std::vector<std::uint32_t> candidates;
    std::vector<std::uint32_t> entries;
    std::set<std::uint32_t> accepted;
    std::set<std::uint32_t> quick_accepted;
    bool miss = false;
    bool focused = false;
    bool region = false;
    std::uint32_t miss_pc = 0;
    std::vector<std::uint32_t> served;
    std::size_t calls = 0;
    std::uint32_t text_begin = 0, text_end = 0;
    fs::path marker;
    fs::path library;
    std::string error;
    bool no_code = false;
    lb::Timing timing;
    double seconds = 0;
    std::size_t code = 0, files = 0, entry_points = 0, static_calls = 0, known_entries = 0;
};

struct Watch {
    std::uint64_t hash = 0;
    std::uint32_t extent = 0;
    int stable = 0;
    bool handled = false;
    int jobs = 0;
};

struct View {
    std::string name;
    std::string source;
    std::uint32_t base = 0;
    int rank = 0;
    std::vector<std::uint32_t> checks;
    std::vector<ps2::UnitInfo> units;
    std::deque<std::vector<std::uint16_t>> tables;
    ps2::ModuleInfo info{};
    std::size_t entries = 0, of = 0;
};

struct State {
    std::vector<std::uint8_t> program;
    fs::path cache;
    fs::path game_dir;
    bool told_unpacked = false;
    fs::path compiler;
    std::vector<std::uint32_t> windows;
    std::vector<std::uint32_t> window_caps;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> segments;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> file_segments;
    std::uint64_t stamp = 0;
    std::vector<std::string> flags;
    std::vector<std::string> quick_flags;
    bool two_step = false;
    std::set<std::string> fast;
    std::set<std::string> reused_upgrades;
    struct PendingUpgrade {
        fs::path marker;
        std::string name;
        std::vector<std::uint8_t> image;
        bool focused = false;
        std::uint32_t base = 0, size = 0, text_begin = 0, text_end = 0;
        std::size_t count = 0;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> words;
        std::vector<std::uint32_t> candidates, served;
        std::set<std::uint32_t> accepted;
    };
    std::vector<PendingUpgrade> pending;
    std::vector<std::pair<const ps2::ModuleInfo *, int>> unmarked;
    std::atomic<int> priority_work{0};
    std::size_t jobs = 4;
    std::size_t jobs_now = 4;
    bool keep_work = false;
    bool ready = false;
    bool headers = false;
    int failures = 0;
    std::set<std::uint32_t> failed;
    std::map<std::string, std::string> overlay_kept;
    bool overlay_limit_said = false;
    std::set<std::string> whole;
    std::unordered_set<const UnitInfo *> whole_units;
    std::unique_ptr<recomp::StaticProgram> program_analysis;
    std::vector<std::uint8_t> boot_program;
    std::string program_module;
    std::uint32_t program_base = 0;
    std::vector<std::unique_ptr<recomp::StaticProgram>> retired;
    std::vector<std::uint32_t> main_entries;
    bool analysed = false;
    std::size_t libraries = 0;
    Clock::time_point began = Clock::now();
    std::atomic<std::uint64_t> log_frame{0};

    bool background = true;
    bool verbose = false;
    std::vector<Watch> watch;
    std::uint32_t tick = 0;
    std::vector<std::shared_ptr<BgJob>> active;
    std::set<std::string> bg_seen;
    struct Started {
        std::uint32_t base = 0, size = 0;
        std::vector<std::uint64_t> units;
    };
    std::vector<Started> started;
    int bg_failures = 0;
    std::uint64_t looks = 0, look_us = 0, look_max_us = 0;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::shared_ptr<BgJob>> queue;
    std::vector<std::shared_ptr<BgJob>> done;
    std::atomic<std::size_t> done_count{0};
    bool worker_started = false;
    bool priority_worker = true;
    bool priority_worker_started = false;
    bool miss_worker_started = false;
    std::atomic<int> worker_busy{0};
    std::atomic<bool> quitting{false};
    std::mutex prep_mutex;
    std::mutex generate_mutex;
    std::thread prepare;
    bool prepare_started = false;
    std::atomic<bool> prepare_done{false};
    bool end_asked = false;
    std::set<std::uint32_t> async_pcs;
    std::map<std::uint32_t, int> async_tries;
    std::uint64_t async_misses = 0, async_jobs = 0;
    int reuse = 2;
    std::deque<std::unique_ptr<View>> views;
    bool views_full_said = false;
};

State *g = nullptr;

void say(const char *format, auto... args) {
    char text[4096];
    const int n = std::snprintf(text, sizeof text, "[ee-live +%.1fs f%llu] ", lb::seconds_since(g->began), static_cast<unsigned long long>(g->log_frame.load(std::memory_order_relaxed)));
    if constexpr (sizeof...(args) == 0) std::snprintf(text + n, sizeof text - static_cast<std::size_t>(n), "%s", format);
    else std::snprintf(text + n, sizeof text - static_cast<std::size_t>(n), format, args...);
    std::string line = text;
    line += '\n';
    std::fputs(line.c_str(), stderr);
}

EeLiveHost &host() {
    static EeLiveHost h = [] {
        EeLiveHost x{};
        x.layout = static_cast<std::uint64_t>(sizeof(Cpu)) | (static_cast<std::uint64_t>(sizeof(EeLiveHost)) << 32);
        x.ram = g_ram;
        x.spr = g_spr;
        x.soft_epoch = soft_epoch_ptr();
        x.watch_on = g_watch_on;
        x.watch_base = g_watch_base;
        x.watch_end = g_watch_end;
        x.dispatch = &ps2::dispatch;
#define X(R, name, params, args) x.name = &ps2::name;
        PS2_EE_LIVE_FUNCTIONS(X)
#undef X
        return x;
    }();
    return h;
}

bool load_library(const fs::path &path, std::size_t &modules, int rank, bool whole = false, std::vector<const ModuleInfo *> *loaded = nullptr) {
    void *library = lb::open_library(path);
    if (!library) return false;
    using StampFn = std::uint64_t (*)();
    using InitFn = const ModuleInfo *(*)(const EeLiveHost *, std::uint32_t *);
    const auto stamp = reinterpret_cast<StampFn>(lb::find_symbol(library, "ps2_ee_live_stamp"));
    const auto init = reinterpret_cast<InitFn>(lb::find_symbol(library, "ps2_ee_live_init"));
    if (!stamp || !init || stamp() != g->stamp) return false;
    crash::note_live_library(crash::Thread::LiveEe, reinterpret_cast<const void *>(init));
    std::uint32_t n = 0;
    const ModuleInfo *table = init(&host(), &n);
    if (!table || !n) return false;
    using SoftFn = const std::uint32_t *(*)(std::uint32_t, std::uint32_t *);
    const auto soft_of = reinterpret_cast<SoftFn>(lb::find_symbol(library, "ps2_ee_live_soft"));
    std::vector<ps2::SoftChecks> soft(n);
    if (soft_of)
        for (std::uint32_t k = 0; k < n; ++k) soft[k].words = soft_of(k, &soft[k].count);
    if (!ps2::add_modules_ranked(table, n, rank, soft.data())) return false;
    if (loaded)
        for (std::uint32_t k = 0; k < n; ++k) loaded->push_back(&table[k]);
    if (whole)
        for (std::uint32_t k = 0; k < n; ++k) g->whole_units.insert(table[k].units);
    modules += n;
    ++g->libraries;
    return true;
}

bool is_cache_library(const fs::path &p, std::string &prefix) {
    const std::string name = ps2::os::utf8(p.filename());
    const std::size_t dash = name.find('-');
    if (dash != 8 || !name.ends_with(lb::kLibraryExtension)) return false;
    for (std::size_t i = 0; i < 8; ++i)
        if (!std::isxdigit(static_cast<unsigned char>(name[i]))) return false;
    prefix = name.substr(0, 8);
    return true;
}

std::uint32_t extent_at(std::uint32_t base) {
    for (std::size_t i = 0; i < g->windows.size(); ++i)
        if (g->windows[i] == base) return recomp::window_extent(g_ram, kRamSize, base, g->window_caps[i]);
    return recomp::window_extent(g_ram, kRamSize, base);
}

std::vector<std::uint8_t> read_file(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

constexpr std::size_t kOverlaysPerBase = 8, kOverlaysTotal = 32;
constexpr std::uint64_t kOverlayBytes = 16u << 20;

struct SavedOverlay {
    fs::path file;
    std::string name;
    std::uint32_t base = 0;
    std::uint64_t size = 0;
    fs::file_time_type time;
};

bool overlay_file(const fs::path &p, std::string &name, std::uint32_t &base) {
    name = ps2::os::utf8(p.stem());
    if (p.extension() != ".bin" || name.size() != 17 || name[8] != '_') return false;
    for (std::size_t i = 0; i < 17; ++i)
        if (i != 8 && !std::isxdigit(static_cast<unsigned char>(name[i]))) return false;
    base = static_cast<std::uint32_t>(std::stoul(name.substr(0, 8), nullptr, 16));
    return true;
}

std::vector<SavedOverlay> list_overlays(const fs::path &dir) {
    std::vector<SavedOverlay> all;
    std::error_code error;
    for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
        SavedOverlay o;
        if (!it->is_regular_file(error) || !overlay_file(it->path(), o.name, o.base)) continue;
        o.file = it->path();
        o.size = it->file_size(error);
        o.time = it->last_write_time(error);
        all.push_back(std::move(o));
    }
    return all;
}

bool near_duplicate(const std::vector<std::uint8_t> &a, const std::vector<std::uint8_t> &b) {
    const std::size_t common = std::min(a.size(), b.size()) / 4, longest = std::max(a.size(), b.size()) / 4;
    std::size_t different = longest - common;
    for (std::size_t i = 0; i < common && different * 16 <= longest; ++i)
        if (std::memcmp(a.data() + i * 4, b.data() + i * 4, 4) != 0) ++different;
    return different * 16 <= longest;
}

void trim_overlays(std::vector<SavedOverlay> all, const std::string &keep) {
    static const std::size_t total_limit = [] {
        const std::string v = ps2::os::env("PS2_EE_LIVE_OVERLAYS");
        const long n = v.empty() ? 0 : std::strtol(v.c_str(), nullptr, 10);
        return n > 0 ? std::min<std::size_t>(static_cast<std::size_t>(n), kOverlaysTotal) : kOverlaysTotal;
    }();
    std::stable_sort(all.begin(), all.end(), [&](const SavedOverlay &a, const SavedOverlay &b) {
        if ((a.name == keep) != (b.name == keep)) return a.name == keep;
        return a.time > b.time;
    });
    std::map<std::uint32_t, std::size_t> per_base;
    std::size_t kept = 0, removed = 0;
    std::uint64_t bytes = 0;
    for (const SavedOverlay &o : all) {
        const bool fits = per_base[o.base] < std::min(kOverlaysPerBase, total_limit) && kept < total_limit && bytes + o.size <= kOverlayBytes;
        if (fits || o.name == keep) {
            ++per_base[o.base];
            ++kept;
            bytes += o.size;
            continue;
        }
        std::error_code error;
        if (fs::remove(o.file, error)) ++removed;
    }
    if (removed && !g->overlay_limit_said) {
        g->overlay_limit_said = true;
        say("the folder overlays\\ is at its limit (%zu images per window address, %zu in all, %u MiB): removed %zu of the images used least recently; this is said once", std::min(kOverlaysPerBase, total_limit), total_limit,
            static_cast<unsigned>(kOverlayBytes >> 20), removed);
    }
}

std::string save_overlay(const fs::path &dir, const std::string &name, std::uint32_t base, const std::vector<std::uint8_t> &image) {
    std::error_code error;
    const auto touch = [&](const fs::path &f) { fs::last_write_time(f, fs::file_time_type::clock::now(), error); };
    const fs::path file = dir / (name + ".bin");
    if (fs::exists(file, error)) {
        touch(file);
        return name;
    }
    std::vector<SavedOverlay> all = list_overlays(dir);
    std::vector<const SavedOverlay *> same_base;
    for (const SavedOverlay &o : all)
        if (o.base == base) same_base.push_back(&o);
    std::sort(same_base.begin(), same_base.end(), [](const SavedOverlay *a, const SavedOverlay *b) { return a->time > b->time; });
    for (const SavedOverlay *o : same_base)
        if (o->size >= image.size() / 2 && o->size <= image.size() * 2 && near_duplicate(read_file(o->file), image)) {
            touch(o->file);
            return o->name;
        }
    {
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
    }
    SavedOverlay added;
    added.file = file;
    added.name = name;
    added.base = base;
    added.size = image.size();
    added.time = fs::file_time_type::clock::now();
    all.push_back(std::move(added));
    trim_overlays(std::move(all), name);
    return name;
}

const recomp::StaticProgram *current_analysis();

bool file_has_code(const std::vector<std::uint8_t> &image, std::uint32_t base, std::uint32_t entry) {
    const recomp::StaticProgram *analysis = current_analysis();
    if (!analysis) return true;
    int other = 0;
    for (std::uint32_t k = 0; k < 4; ++k) {
        const std::uint32_t at = entry - base + 4 * k;
        if (at + 4 > image.size()) break;
        std::uint32_t now;
        std::memcpy(&now, image.data() + at, 4);
        const auto file = analysis->word(entry + 4 * k);
        other += !file || *file != now;
    }
    return other < 2;
}

void remember(const std::string &name, std::uint32_t base, const std::vector<std::uint8_t> &image, const std::vector<std::uint32_t> &entries, bool program) {
    if (g->game_dir.empty()) return;
    std::error_code error;
    std::string kept = name;
    const fs::path overlays = g->game_dir / "overlays";
    if (!program && fs::is_directory(overlays, error)) {
        const auto it = g->overlay_kept.find(name);
        if (it != g->overlay_kept.end()) kept = it->second;
        else g->overlay_kept[name] = kept = save_overlay(overlays, name, base, image);
    }
    const fs::path entries_file = g->game_dir / "entries.txt";
    if (fs::is_regular_file(entries_file, error)) {
        std::set<std::uint32_t> known;
        const recomp::Entries have = recomp::read_entries(ps2::os::utf8(entries_file));
        const bool started = program && !g->program_module.empty();
        if (started) {
            kept = g->program_module;
            base = g->program_base;
        }
        if (program && !started) known.insert(have.main.begin(), have.main.end());
        else if (const auto it = have.modules.find(kept); it != have.modules.end()) known.insert(it->second.begin(), it->second.end());
        std::string text;
        for (const std::uint32_t entry : entries) {
            if (entry < base && (!program || started)) continue;
            if (program && !started && !file_has_code(image, base, entry)) {
                if (!std::exchange(g->told_unpacked, true))
                    say("the code at 0x%08X is not what the program's file has there (the program unpacked it), so it is kept in the cache only, not noted for the next build", entry);
                continue;
            }
            if (!known.insert(program && !started ? entry : entry - base).second) continue;
            char token[96];
            if (program && !started) std::snprintf(token, sizeof token, "%x\n", entry);
            else std::snprintf(token, sizeof token, "%s:%x\n", kept.c_str(), entry - base);
            text += token;
        }
        if (!text.empty()) {
            bool needs_newline = false;
            if (std::ifstream in(entries_file, std::ios::binary | std::ios::ate); in && in.tellg() > 0) {
                in.seekg(-1, std::ios::end);
                needs_newline = in.get() != '\n';
            }
            std::ofstream out(entries_file, std::ios::binary | std::ios::app);
            if (needs_newline) out << '\n';
            out << text;
        }
    }
}

struct Built {
    bool ok = false;
    fs::path library;
    fs::path work;
    lb::Timing timing;
    recomp::LiveResult generated;
    std::size_t files = 0;
    std::string why;
};

void ensure_analysis() {
    std::error_code error;
    std::lock_guard lock(g->prep_mutex);
    if (g->analysed) return;
    g->analysed = true;
    if (!g->game_dir.empty() && fs::is_regular_file(g->game_dir / "entries.txt", error)) {
        const recomp::Entries have = recomp::read_entries(ps2::os::utf8(g->game_dir / "entries.txt"));
        if (g->program_module.empty()) g->main_entries = have.main;
        else if (const auto it = have.modules.find(g->program_module); it != have.modules.end())
            for (const std::uint32_t off : it->second) g->main_entries.push_back(g->program_base + off);
    }
    if (g->program.empty()) return;
    try {
        g->program_analysis = std::make_unique<recomp::StaticProgram>(recomp::Image::load(g->program), g->main_entries);
    } catch (const std::exception &e) {
        say("cannot read the program for its calls into the window: %s", e.what());
    }
}

const recomp::StaticProgram *current_analysis() {
    ensure_analysis();
    std::lock_guard lock(g->prep_mutex);
    return g->program_analysis.get();
}

constexpr std::uint32_t kStretchReach = 0x20000;
constexpr std::uint32_t kStretchZeros = 16;

std::pair<std::uint32_t, std::uint32_t> code_stretch(std::uint32_t pc, const recomp::LiveRequest &request) {
    constexpr std::uint32_t kJrRa = 0x03E00008u;
    const auto lo = request.base;
    const auto hi = lo + static_cast<std::uint32_t>(request.image.size());
    const auto word = [&](std::uint32_t at) {
        std::uint32_t w;
        std::memcpy(&w, request.image.data() + (at - lo), 4);
        return w;
    };
    const auto code = [&](std::uint32_t at) { return recomp::decode(word(at), at).op != recomp::Op::Invalid; };
    pc &= ~3u;
    if (pc < lo || pc >= hi) return {pc, pc};
    std::uint32_t end = pc, zeros = 0;
    for (std::uint32_t at = pc; at + 8 <= hi && at - pc < kStretchReach && code(at); at += 4) {
        zeros = word(at) ? 0 : zeros + 1;
        if (zeros > kStretchZeros) break;
        if (word(at) == kJrRa) end = at + 8;
    }
    std::uint32_t begin = pc;
    zeros = 0;
    for (std::uint32_t at = pc; at >= lo + 4 && pc - (at - 4) <= kStretchReach && code(at - 4); at -= 4) {
        zeros = word(at - 4) ? 0 : zeros + 1;
        if (zeros > kStretchZeros) break;
        begin = at - 4;
    }
    return {begin, std::max(end, pc + 4)};
}

void program_code_range(recomp::LiveRequest &request, const std::vector<std::uint32_t> &misses) {
    const recomp::StaticProgram *analysis = current_analysis();
    if (!analysis) return;
    auto [begin, end] = analysis->code_range();
    if (begin >= end) return;
    static const bool no_stretch = !ps2::os::env("PS2_EE_LIVE_NO_STRETCH").empty();
    for (const std::uint32_t pc : misses) {
        if (pc >= begin && pc < end) continue;
        const auto [first, last] = no_stretch ? std::pair{pc, pc + 4} : code_stretch(pc, request);
        if (g->verbose) say("0x%08X lies outside the code the build reached (0x%08X to 0x%08X): the code around it, 0x%08X to 0x%08X, counts too", pc, begin, end, first, last);
        begin = std::min(begin, first);
        end = std::max(end, last);
    }
    request.text_begin = begin;
    request.text_end = end;
}

void add_window_entries(recomp::LiveRequest &request, std::size_t &static_calls, std::size_t &known_entries) {
    std::error_code error;
    if (const recomp::StaticProgram *analysis = current_analysis())
        for (const std::uint32_t t : analysis->calls_into(request.base, static_cast<std::uint32_t>(request.image.size()))) {
            request.entries.push_back(t);
            ++static_calls;
        }
    if (!g->game_dir.empty() && fs::is_regular_file(g->game_dir / "entries.txt", error)) {
        const recomp::Entries have = recomp::read_entries(ps2::os::utf8(g->game_dir / "entries.txt"));
        if (const auto it = have.modules.find(request.name); it != have.modules.end())
            for (const std::uint32_t off : it->second) {
                request.entries.push_back(request.base + off);
                ++known_entries;
            }
    }
    std::sort(request.entries.begin(), request.entries.end());
    request.entries.erase(std::unique(request.entries.begin(), request.entries.end()), request.entries.end());
}

std::uint64_t build_id() {
    static std::atomic<std::uint64_t> last{0};
    const auto now = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    auto old = last.load();
    for (;;) {
        const auto next = std::max(now, old + 1);
        if (last.compare_exchange_weak(old, next)) return next;
    }
}

Built build_library(recomp::LiveRequest request, const std::string &what, bool background, const std::atomic<bool> *urgent, const std::atomic<bool> *cancel, bool quick = false, bool upgrade = false) {
    Built b;
    const std::string id = lb::hex(build_id(), 11) + (background ? "b" : "") + (request.focused ? "" : "w") + (quick ? "q" : "");
    request.prefix = "m_" + request.name + "_" + id + "_";
    request.stamp = g->stamp;
    b.work = g->cache / ("work-" + id);
    const fs::path src = b.work / "src";
    std::error_code error;
    fs::create_directories(src, error);
    {
        std::lock_guard lock(g->prep_mutex);
        if (error || !(g->headers = g->headers || lb::write_headers(g->cache / "include", {{"cpu.hpp", kLiveHdrCpu}, {"fpu.hpp", kLiveHdrFpu}, {"vu.hpp", kLiveHdrVu}, {"memory.hpp", kLiveHdrMemory}, {"mmi.hpp", kLiveHdrMmi}, {"generated.hpp", kLiveHdrGenerated}, {"ee_live_abi.hpp", kLiveHdrEeLiveAbi}}))) {
            b.why = "cannot write into " + ps2::os::utf8(g->cache);
            return b;
        }
    }
    auto t = Clock::now();
    {
        std::lock_guard lock(g->generate_mutex);
        if (background && g->quitting.load()) return b;
        b.generated = recomp::generate_live(request, src);
    }
    b.timing.generate = lb::seconds_since(t);
    if (!b.generated.ok) {
        b.why = "the translator could not use " + what + ": " + b.generated.error;
        return b;
    }

    lb::Job job;
    for (const auto &e : fs::directory_iterator(src, error))
        if (e.path().extension() == ".cpp") job.sources.push_back(e.path());
    std::sort(job.sources.begin(), job.sources.end(), [&](const fs::path &a, const fs::path &b) {
        std::error_code e1, e2;
        const auto sa = fs::file_size(a, e1), sb = fs::file_size(b, e2);
        return sa != sb ? sa > sb : a < b;
    });
    job.include_dir = g->cache / "include";
    job.work = b.work;
    job.library = b.work / ("library" + std::string(lb::kLibraryExtension));
    job.compiler = g->compiler;
    job.flags = quick ? g->quick_flags : g->flags;
    job.jobs = std::min(background ? g->jobs : g->jobs_now, job.sources.size());
    job.jobs_urgent = std::min(g->jobs_now, job.sources.size());
    job.below_normal = background;
    job.starve = !background;
    job.urgent = urgent;
    job.cancel = cancel;
    job.hold = upgrade ? &g->priority_work : nullptr;
    job.say = [](const std::string &text) { say("%s", text.c_str()); };
    b.files = job.sources.size();
    if (!lb::compile_and_link(job, b.timing)) return b;

    b.library = g->cache / (lb::hex(g->stamp >> 32, 8) + "-" + id + lb::kLibraryExtension);
    fs::rename(job.library, b.library, error);
    if (error) {
        b.why = "cannot move the library into " + ps2::os::utf8(g->cache) + ": " + error.message();
        return b;
    }
    if (!g->keep_work) fs::remove_all(b.work, error);
    b.ok = true;
    return b;
}

constexpr std::size_t kMaxViews = 256;
constexpr std::size_t kViewTries = 16;
constexpr double kViewCovers = 0.9;
constexpr double kViewFocus = 0.5;

struct JrReach {
    enum Kind : std::uint8_t { kAny, kConst, kTable } kind = kAny;
    std::uint32_t target = 0;
    std::uint32_t table = 0, count = 0, stride = 0;
};

template <class Word, class Join>
JrReach jr_reach(std::uint32_t base, std::uint32_t at, const Word &word, const Join &join) {
    constexpr std::uint32_t kLook = 32;
    using recomp::Op;
    const std::optional<std::uint32_t> jw = word(at);
    if (!jw) return {};
    const recomp::Insn jr = recomp::decode(*jw, base + at);
    std::uint32_t start = at, guard = UINT32_MAX;
    for (std::uint32_t steps = 0; steps < kLook && start >= 4 && !join(start); ++steps) {
        const std::uint32_t q = start - 4;
        const std::optional<std::uint32_t> w = word(q);
        if (!w) break;
        const recomp::Insn i = recomp::decode(*w, base + q);
        const recomp::Flow f = recomp::flow(i.op);
        if (f == recomp::Flow::None) {
            start = q;
            continue;
        }
        if (f == recomp::Flow::Stop) break;
        const bool test = guard == UINT32_MAX && (i.op == Op::Beq || i.op == Op::Beql) && (i.rs() == 0) != (i.rt() == 0) && q + 8 <= at;
        if (!test) {
            start = q + 8 <= at ? q + 8 : at;
            break;
        }
        guard = q;
        start = q;
    }
    struct Abs {
        enum Kind : std::uint8_t { kUnknown, kConst, kBelow, kAddr, kLoaded, kTest } kind = kUnknown;
        std::uint32_t c = 0, n = 0;
        std::uint8_t s = 0, r = 0;
    };
    const auto konst = [](std::uint32_t c) { return Abs{Abs::kConst, c}; };
    const auto zero = [](const Abs &a) { return a.kind == Abs::kConst && a.c == 0; };
    const auto plus = [&](const Abs &a, const Abs &b) -> Abs {
        if (zero(b)) return a;
        if (zero(a)) return b;
        if (a.kind == Abs::kConst && b.kind == Abs::kConst) return konst(a.c + b.c);
        const Abs &k = a.kind == Abs::kConst ? a : b, &o = a.kind == Abs::kConst ? b : a;
        if (k.kind != Abs::kConst) return {};
        if (o.kind == Abs::kAddr) return {Abs::kAddr, o.c + k.c, o.n, o.s};
        if (o.kind == Abs::kBelow) return {Abs::kAddr, k.c, o.n, 0};
        return {};
    };
    const auto shifted = [&](const Abs &a, std::uint32_t sa) -> Abs {
        if (a.kind == Abs::kConst) return konst(a.c << sa);
        if (a.kind == Abs::kBelow && a.n <= 0x8000u && sa <= 16) return {Abs::kAddr, 0, a.n, static_cast<std::uint8_t>(sa)};
        if (a.kind == Abs::kAddr && a.c == 0 && a.n <= 0x8000u && a.s + sa <= 16) return {Abs::kAddr, 0, a.n, static_cast<std::uint8_t>(a.s + sa)};
        return {};
    };
    std::array<Abs, 32> r{};
    r[0] = konst(0);
    const auto set = [&](std::uint32_t d, const Abs &v) {
        if (!d) return;
        r[d] = v;
        for (Abs &x : r)
            if (x.kind == Abs::kTest && x.r == d) x = {};
    };
    for (std::uint32_t off = start; off < at; off += 4) {
        const recomp::Insn i = recomp::decode(*word(off), base + off);
        if (off == guard) {
            const Abs t = r[i.rs() ? i.rs() : i.rt()];
            if (t.kind == Abs::kTest) set(t.r, {Abs::kBelow, 0, t.n});
            if (i.op == Op::Beql) off += 4;
            continue;
        }
        const Abs a = r[i.rs()], b = r[i.rt()];
        switch (i.op) {
        case Op::Lui: set(i.rt(), konst(i.uimm() << 16)); break;
        case Op::Addiu:
        case Op::Daddiu: set(i.rt(), plus(a, konst(static_cast<std::uint32_t>(i.simm())))); break;
        case Op::Ori: set(i.rt(), a.kind == Abs::kConst ? konst(a.c | i.uimm()) : i.uimm() == 0 ? a : Abs{}); break;
        case Op::Andi: set(i.rt(), {Abs::kBelow, 0, i.uimm() + 1u}); break;
        case Op::Addu:
        case Op::Daddu: set(i.rd(), plus(a, b)); break;
        case Op::Or: set(i.rd(), zero(a) ? b : zero(b) ? a : a.kind == Abs::kConst && b.kind == Abs::kConst ? konst(a.c | b.c) : Abs{}); break;
        case Op::Sll:
        case Op::Dsll: set(i.rd(), shifted(b, i.sa())); break;
        case Op::Sltiu: set(i.rt(), i.simm() > 0 ? Abs{Abs::kTest, 0, static_cast<std::uint32_t>(i.simm()), 0, static_cast<std::uint8_t>(i.rs())} : Abs{}); break;
        case Op::Lw: set(i.rt(), a.kind == Abs::kAddr ? Abs{Abs::kLoaded, a.c + static_cast<std::uint32_t>(i.simm()), a.n, a.s} : Abs{}); break;
        default:
            set(i.rt(), {});
            set(i.rd(), {});
            break;
        }
    }
    const Abs v = r[jr.rs()];
    if (v.kind == Abs::kConst) return {JrReach::kConst, v.c};
    if (v.kind == Abs::kLoaded && v.s >= 2 && !(v.c & 3u) && v.n >= 1 && v.n <= 4096) return {JrReach::kTable, 0, v.c, v.n, 1u << v.s};
    return {};
}

struct ViewPlan {
    bool ok = false;
    std::vector<std::uint32_t> checks;
    std::vector<std::uint32_t> served;
    std::vector<std::vector<std::uint16_t>> tables;
    std::size_t entries = 0, of = 0;
    std::size_t switches = 0, bounded = 0;
    std::string why;
};

ViewPlan plan_view(const ps2::CoveringModule &source, std::uint32_t pc, double wanted = kViewCovers) {
    const ps2::ModuleInfo &m = *source.module;
    ViewPlan p;
    const std::uint32_t n = m.check_count, base = m.fixed_base;
    const std::uint32_t *ck = m.checks;
    if (!base || !n || !m.count || base >= kRamSize || m.size > kRamSize - base) {
        p.why = "not a window module with check words";
        return p;
    }
    for (std::uint32_t k = 1; k < n; ++k)
        if (ck[2 * k] <= ck[2 * (k - 1)] || (ck[2 * k] & 3u)) {
            p.why = "its check words are not in order";
            return p;
        }
    const auto index_of = [&](std::uint32_t off) -> std::int64_t {
        std::uint32_t lo = 0, hi = n;
        while (lo < hi) {
            const std::uint32_t mid = (lo + hi) / 2;
            if (ck[2 * mid] < off) lo = mid + 1;
            else hi = mid;
        }
        return lo < n && ck[2 * lo] == off ? static_cast<std::int64_t>(lo) : -1;
    };
    const auto now = [&](std::uint32_t off) {
        std::uint32_t w;
        std::memcpy(&w, g_ram + base + off, 4);
        return w;
    };
    const auto same = [&](std::int64_t k) { return now(ck[2 * k]) == ck[2 * k + 1]; };
    const auto unit_of = [&](std::uint32_t off) -> std::int64_t {
        for (std::uint32_t u = 0; u < m.count; ++u)
            if (off - m.units[u].base < m.units[u].size) return u;
        return -1;
    };
    struct Fail {
        const char *what = "";
        std::uint32_t at = 0;
        bool differs = false;
    } fail;
    const auto no = [&](const char *what, std::uint32_t at, bool differs = false) {
        fail = {what, at, differs};
        return false;
    };
    std::vector<std::uint8_t> joins;
    const auto join = [&](std::uint32_t off) {
        if (joins.empty()) {
            joins.assign(m.size / 4 + 1, 0);
            for (std::uint32_t u = 0; u < m.count; ++u)
                for (std::uint32_t x = 0; x < m.units[u].size / 4; ++x)
                    if (m.units[u].entries[x] && m.units[u].base / 4 + x < joins.size()) joins[m.units[u].base / 4 + x] = 1;
            const auto mark = [&](std::uint32_t o) {
                if (o < m.size) joins[o / 4] = 1;
            };
            for (std::uint32_t k = 0; k < n; ++k) {
                const recomp::Insn i = recomp::decode(ck[2 * k + 1], base + ck[2 * k]);
                const recomp::Flow f = recomp::flow(i.op);
                if (f == recomp::Flow::Branch || f == recomp::Flow::BranchLikely || f == recomp::Flow::Jump || f == recomp::Flow::Call) mark(i.branch_target_of() - base);
                if (f == recomp::Flow::Call || f == recomp::Flow::CallRegister) mark(ck[2 * k] + 8);
                if (i.op == recomp::Op::Syscall) mark(ck[2 * k] + 4);
            }
        }
        return off / 4 >= joins.size() || joins[off / 4] != 0;
    };
    const auto translated = [&](std::uint32_t off) -> std::optional<std::uint32_t> {
        const std::int64_t k = off < m.size ? index_of(off) : -1;
        if (k < 0 || !same(k)) return std::nullopt;
        return ck[2 * k + 1];
    };
    std::unordered_map<std::uint32_t, JrReach> reaches;
    const auto reach_of = [&](std::uint32_t k) -> const JrReach & {
        auto at = reaches.find(k);
        if (at != reaches.end()) return at->second;
        JrReach r = g->reuse >= 2 ? jr_reach(base, ck[2 * k], translated, join) : JrReach{};
        if (r.kind == JrReach::kTable && (r.table - base >= m.size || (m.size - (r.table - base)) / r.stride < r.count)) r = {};
        return reaches.emplace(k, r).first->second;
    };
    const auto next_of = [&](std::uint32_t k, std::vector<std::uint32_t> &out, std::int64_t &slot) {
        out.clear();
        slot = -1;
        const std::uint32_t off = ck[2 * k];
        if (source.soft_entry(off)) return no("needs an entry-specific check", off);
        if (now(off) != ck[2 * k + 1]) return no("differs from what was translated", off, true);
        bool ok = true;
        const auto to = [&](std::uint32_t target) {
            if (target >= m.size) return;
            const std::int64_t t = index_of(target);
            if (t >= 0) out.push_back(static_cast<std::uint32_t>(t));
            else if (ok) ok = no("is inside the module but was not translated by it", target);
        };
        const recomp::Insn i = recomp::decode(ck[2 * k + 1], base + off);
        const recomp::Flow f = recomp::flow(i.op);
        if (f == recomp::Flow::None) {
            to(off + 4);
            return ok;
        }
        if (f == recomp::Flow::Stop) return true;
        slot = off + 4 < m.size ? index_of(off + 4) : -1;
        if (slot < 0) return no("(a delay slot) was not translated by it", off + 4);
        if (!same(slot)) return no("(a delay slot) differs from what was translated", off + 4, true);
        const recomp::Insn ds = recomp::decode(ck[2 * slot + 1], base + off + 4);
        if (recomp::has_delay_slot(ds.op) || ds.op == recomp::Op::Syscall) return no("(a delay slot) is a branch or a system call", off + 4);
        const std::uint32_t target = i.branch_target_of() - base;
        switch (f) {
        case recomp::Flow::Branch:
        case recomp::Flow::BranchLikely:
            to(target);
            if (!recomp::always_branch(i) || g->reuse < 2) to(off + 8);
            break;
        case recomp::Flow::Call:
            to(target);
            to(off + 8);
            break;
        case recomp::Flow::Jump:
            to(target);
            break;
        case recomp::Flow::JumpRegister:
            if (i.rs() != 31) {
                const std::int64_t u = unit_of(off);
                if (u < 0) return no("(a jr) lies in no unit of the module", off);
                const JrReach &reach = reach_of(k);
                if (reach.kind == JrReach::kAny) {
                    out.push_back(n + static_cast<std::uint32_t>(u));
                    break;
                }
                const ps2::UnitInfo &unit = m.units[u];
                const auto aim = [&](std::uint32_t address) {
                    const std::uint32_t rel = address - base - unit.base;
                    if (rel >= unit.size || !unit.entries[rel >> 2]) return;
                    to(unit.base + (rel & ~3u));
                };
                if (reach.kind == JrReach::kConst) aim(reach.target);
                else
                    for (std::uint32_t x = 0; x < reach.count; ++x) aim(now(reach.table - base + x * reach.stride));
            }
            break;
        case recomp::Flow::CallRegister:
            to(off + 8);
            break;
        default:
            return no("is an instruction the view does not know", off);
        }
        return ok;
    };
    const auto unit_entries = [&](std::uint32_t u, std::vector<std::uint32_t> &out) {
        out.clear();
        const ps2::UnitInfo &unit = m.units[u];
        for (std::uint32_t x = 0; x < unit.size / 4; ++x)
            if (unit.entries[x]) {
                const std::int64_t t = index_of(unit.base + 4 * x);
                if (t < 0) return no("(an entry of the unit) was not translated by it", unit.base + 4 * x);
                out.push_back(static_cast<std::uint32_t>(t));
            }
        return true;
    };
    std::vector<std::uint32_t> next;
    std::int64_t slot = -1;

    if (!pc) {
        std::uint32_t differ = 0;
        for (std::uint32_t k = 0; k < n; ++k) differ += !same(k);
        if (static_cast<double>(differ) > (1.0 - wanted) * static_cast<double>(n)) {
            p.why = wanted >= kViewCovers ? "more than a tenth of its words differ" : "more than half of its words differ";
            return p;
        }
    }

    if (pc) {
        const std::int64_t start = pc - base < m.size ? index_of(pc - base) : -1;
        if (start < 0) {
            p.why = "pc is not a word of its code";
            return p;
        }
        std::vector<std::int32_t> from(n + m.count, -2);
        std::vector<std::uint32_t> stack{static_cast<std::uint32_t>(start)};
        from[start] = -1;
        while (!stack.empty()) {
            const std::uint32_t v = stack.back();
            stack.pop_back();
            if (v >= n ? !unit_entries(v - n, next) : !next_of(v, next, slot)) {
                char text[320];
                std::uint32_t jr = UINT32_MAX;
                for (std::int64_t w = v; w >= 0 && from[w] >= -1; w = from[w])
                    if (w >= n && from[w] >= 0) {
                        jr = ck[2 * from[w]];
                        break;
                    }
                if (jr != UINT32_MAX)
                    std::snprintf(text, sizeof text, "its code can reach the jr at 0x%08X, which can go to any entry of its 16 KiB unit, and 0x%08X %s", base + jr, base + fail.at, fail.what);
                else if (base + fail.at == pc)
                    std::snprintf(text, sizeof text, "0x%08X %s", pc, fail.what);
                else
                    std::snprintf(text, sizeof text, "its code can reach 0x%08X, which %s", base + fail.at, fail.what);
                p.why = text;
                if (fail.differs) {
                    const std::int64_t f = index_of(fail.at);
                    std::snprintf(text, sizeof text, " (0x%08X then, 0x%08X now)", f >= 0 ? ck[2 * f + 1] : 0u, now(fail.at));
                    p.why += text;
                }
                return p;
            }
            for (const std::uint32_t t : next)
                if (from[t] == -2) {
                    from[t] = static_cast<std::int32_t>(v);
                    stack.push_back(t);
                }
        }
    }

    const std::uint32_t nodes = n + m.count;
    std::vector<std::uint8_t> bad(nodes, 0);
    std::vector<std::int32_t> slots(n, -1);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> edges;
    edges.reserve(static_cast<std::size_t>(n) * 2);
    for (std::uint32_t k = 0; k < n; ++k) {
        if (!next_of(k, next, slot)) {
            bad[k] = 1;
            continue;
        }
        slots[k] = static_cast<std::int32_t>(slot);
        for (const std::uint32_t t : next) edges.emplace_back(k, t);
    }
    for (std::uint32_t u = 0; u < m.count; ++u) {
        if (!unit_entries(u, next)) bad[n + u] = 1;
        else
            for (const std::uint32_t t : next) edges.emplace_back(n + u, t);
    }
    const auto rows = [&](bool reverse, std::vector<std::uint32_t> &start, std::vector<std::uint32_t> &list) {
        start.assign(nodes + 1, 0);
        list.resize(edges.size());
        for (const auto &[a, b] : edges) ++start[(reverse ? b : a) + 1];
        for (std::uint32_t k = 0; k < nodes; ++k) start[k + 1] += start[k];
        std::vector<std::uint32_t> fill(start.begin(), start.end() - 1);
        for (const auto &[a, b] : edges) list[fill[reverse ? b : a]++] = reverse ? a : b;
    };
    std::vector<std::uint32_t> start, list, stack;
    rows(true, start, list);
    for (std::uint32_t k = 0; k < nodes; ++k)
        if (bad[k]) stack.push_back(k);
    while (!stack.empty()) {
        const std::uint32_t v = stack.back();
        stack.pop_back();
        for (std::uint32_t e = start[v]; e < start[v + 1]; ++e)
            if (!bad[list[e]]) {
                bad[list[e]] = 1;
                stack.push_back(list[e]);
            }
    }
    std::vector<std::uint8_t> reached(nodes, 0);
    p.tables.resize(m.count);
    bool serves_pc = pc == 0;
    for (std::uint32_t u = 0; u < m.count; ++u) {
        const ps2::UnitInfo &unit = m.units[u];
        std::vector<std::uint16_t> table(unit.entries, unit.entries + unit.size / 4);
        bool all = true;
        for (std::uint32_t x = 0; x < table.size(); ++x) {
            if (!table[x]) continue;
            ++p.of;
            const std::int64_t t = index_of(unit.base + 4 * x);
            if (t < 0 || bad[t]) {
                table[x] = 0;
                all = false;
                continue;
            }
            ++p.entries;
            if (base + unit.base + 4 * x == pc) serves_pc = true;
            if (!reached[t]) {
                reached[t] = 1;
                stack.push_back(static_cast<std::uint32_t>(t));
            }
        }
        if (!all) p.tables[u] = std::move(table);
    }
    for (const auto &[k, r] : reaches) {
        ++p.switches;
        p.bounded += r.kind != JrReach::kAny;
    }
    if (!serves_pc || !p.entries) {
        p.why = "no entry of it is word for word in memory";
        return p;
    }
    rows(false, start, list);
    while (!stack.empty()) {
        const std::uint32_t v = stack.back();
        stack.pop_back();
        if (bad[v]) {
            p.why = "served code reaches a word that is not";
            return p;
        }
        for (std::uint32_t e = start[v]; e < start[v + 1]; ++e)
            if (!reached[list[e]]) {
                reached[list[e]] = 1;
                stack.push_back(list[e]);
            }
    }
    std::vector<std::pair<std::uint32_t, std::uint32_t>> words;
    for (std::uint32_t k = 0; k < n; ++k)
        if (reached[k]) {
            p.served.push_back(ck[2 * k]);
            words.emplace_back(ck[2 * k], ck[2 * k + 1]);
            if (slots[k] >= 0) words.emplace_back(ck[2 * slots[k]], ck[2 * slots[k] + 1]);
        }
    for (const auto &[k, r] : reaches)
        if (reached[k] && r.kind == JrReach::kTable) {
            p.served.clear();
            for (std::uint32_t x = 0; x < r.count; ++x) {
                const std::uint32_t off = r.table - base + x * r.stride;
                words.emplace_back(off, now(off));
            }
        }
    std::sort(words.begin(), words.end());
    words.erase(std::unique(words.begin(), words.end(), [](const auto &a, const auto &b) { return a.first == b.first; }), words.end());
    for (const auto &[off, word] : words) {
        p.checks.push_back(off);
        p.checks.push_back(word);
    }
    p.ok = true;
    return p;
}

bool add_view(const ps2::ModuleInfo &m, int rank, ViewPlan &&plan, const std::string &source) {
    if (g->views.size() >= kMaxViews) {
        if (!g->views_full_said) say("%zu views of translated code were made in this run: no more (each new image is translated as before)", g->views.size());
        g->views_full_said = true;
        return false;
    }
    auto v = std::make_unique<View>();
    v->name = std::string(m.name) + "~reuse" + std::to_string(g->views.size() + 1);
    v->source = source;
    v->base = m.fixed_base;
    v->rank = rank;
    v->checks = std::move(plan.checks);
    v->entries = plan.entries;
    v->of = plan.of;
    v->units.assign(m.units, m.units + m.count);
    for (std::uint32_t u = 0; u < m.count; ++u)
        if (!plan.tables[u].empty()) v->units[u].entries = v->tables.emplace_back(std::move(plan.tables[u])).data();
    v->info = m;
    v->info.name = v->name.c_str();
    v->info.checks = v->checks.data();
    v->info.check_count = static_cast<std::uint32_t>(v->checks.size() / 2);
    v->info.units = v->units.data();
    const bool covers = static_cast<double>(v->entries) >= kViewCovers * static_cast<double>(v->of);
    ps2::add_view_module(v->info, rank, covers, std::move(plan.served));
    g->views.push_back(std::move(v));
    return true;
}

std::vector<ps2::CoveringModule> reuse_candidates(std::uint32_t pc) {
    std::vector<ps2::CoveringModule> c = ps2::modules_covering(pc);
    std::reverse(c.begin(), c.end());
    std::stable_sort(c.begin(), c.end(), [](const ps2::CoveringModule &a, const ps2::CoveringModule &b) { return a.rank > b.rank; });
    return c;
}

bool has_entry(const ps2::ModuleInfo &m, std::uint32_t pc) {
    const std::uint32_t off = pc - m.fixed_base;
    for (std::uint32_t u = 0; u < m.count; ++u)
        if (off - m.units[u].base < m.units[u].size) return m.units[u].entries[(off - m.units[u].base) >> 2] != 0;
    return false;
}

bool reuse_for_miss(std::uint32_t pc, const std::string &where, int *reused_rank = nullptr, std::string *reused_source = nullptr) {
    if (!g->reuse || pc & 3u || g->views.size() >= kMaxViews) return false;
    const auto began = Clock::now();
    std::size_t tried = 0;
    for (const ps2::CoveringModule &c : reuse_candidates(pc)) {
        if (!has_entry(*c.module, pc)) continue;
        if (++tried > kViewTries) break;
        ViewPlan plan = plan_view(c, pc);
        if (!plan.ok) {
            if (g->verbose) say("miss 0x%08X: the module %s does not serve it: %s", pc, c.module->name, plan.why.c_str());
            continue;
        }
        const std::size_t entries = plan.entries, of = plan.of, words = plan.checks.size() / 2;
        char switches[96] = "";
        if (plan.switches) std::snprintf(switches, sizeof switches, ", %zu of its %zu switches bounded by their code", plan.bounded, plan.switches);
        const std::string source = c.module->name;
        if (!add_view(*c.module, c.rank, std::move(plan), source) || !ps2::has_code(pc)) return false;
        if (reused_rank) *reused_rank = c.rank;
        if (reused_source) *reused_source = source;
        say("no translated code at 0x%08X (%s): the code there is word for word what %s was translated from, its translation is used again (%zu of its %zu entries, %zu words checked%s, %.1f ms): the game goes on", pc, where.c_str(), source.c_str(), entries, of, words,
            switches, lb::seconds_since(began) * 1e3);
        return true;
    }
    return false;
}

bool reuse_for_window(std::uint32_t base, std::uint32_t extent) {
    if (!g->reuse || g->views.size() >= kMaxViews) return false;
    const auto began = Clock::now();
    std::size_t tried = 0;
    for (const ps2::CoveringModule &c : reuse_candidates(base)) {
        if (c.module->fixed_base != base || c.module->size < extent) continue;
        if (++tried > kViewTries / 2) break;
        ViewPlan plan = plan_view(c, 0);
        if (!plan.ok || static_cast<double>(plan.entries) < kViewCovers * static_cast<double>(plan.of)) continue;
        const std::size_t entries = plan.entries, of = plan.of;
        const std::string source = c.module->name;
        if (!add_view(*c.module, c.rank, std::move(plan), source)) return false;
        if (g->verbose) say("window 0x%08X settled with content that %s serves as it is (%zu of its %zu entries, %.1f ms): no translation of its own", base, source.c_str(), entries, of, lb::seconds_since(began) * 1e3);
        return ps2::window_covered(base, extent);
    }
    return false;
}

bool mostly_known(std::uint32_t pc, std::string &how) {
    if (g->reuse < 2 || pc & 3u) return false;
    const auto began = Clock::now();
    for (auto v = g->views.rbegin(); v != g->views.rend(); ++v) {
        const View &view = **v;
        if (pc - view.base >= view.info.size || !g->whole.count(view.source) || static_cast<double>(view.entries) < kViewFocus * static_cast<double>(view.of)) continue;
        if (!ps2::module_in_place(view.info)) continue;
        how = "a view of " + view.source + " serves " + std::to_string(view.entries) + " of its " + std::to_string(view.of) + " entries";
        return true;
    }
    std::size_t tried = 0;
    for (const ps2::CoveringModule &c : reuse_candidates(pc)) {
        if (!g->whole.count(c.module->name)) continue;
        if (ps2::module_in_place(*c.module)) {
            how = std::string(c.module->name) + " is in place";
            return true;
        }
        if (++tried > kViewTries / 2 || g->views.size() >= kMaxViews) break;
        ViewPlan plan = plan_view(c, 0, kViewFocus);
        if (!plan.ok || static_cast<double>(plan.entries) < kViewFocus * static_cast<double>(plan.of)) {
            if (g->verbose) say("miss 0x%08X: %s serves too little of the window as it is now to stand for it: %s", pc, c.module->name, plan.ok ? "fewer than half its entries" : plan.why.c_str());
            continue;
        }
        const std::size_t entries = plan.entries, of = plan.of;
        const std::string source = c.module->name;
        if (!add_view(*c.module, c.rank, std::move(plan), source)) break;
        char text[160];
        std::snprintf(text, sizeof text, "a view of %s made now serves %zu of its %zu entries, %.1f ms", source.c_str(), entries, of, lb::seconds_since(began) * 1e3);
        how = text;
        return true;
    }
    return false;
}

void refresh_views(const std::string &name) {
    std::vector<std::pair<std::uint32_t, std::string>> stale;
    for (const std::unique_ptr<View> &v : g->views)
        if (v->rank == 0 && v->source == name) stale.emplace_back(v->base, v->source);
    std::set<std::uint32_t> done;
    for (const auto &[base, source] : stale) {
        if (!done.insert(base).second) continue;
        for (const ps2::CoveringModule &c : reuse_candidates(base)) {
            if (c.rank < 1 || c.module->fixed_base != base || source != c.module->name) continue;
            ViewPlan plan = plan_view(c, 0, g->reuse >= 2 ? kViewFocus : kViewCovers);
            if (plan.ok) add_view(*c.module, c.rank, std::move(plan), source);
            break;
        }
    }
}

void worker_main(int kind) {
    crash::enter_thread(crash::Thread::LiveEe);
    for (;;) {
        std::shared_ptr<BgJob> job;
        {
            std::unique_lock lock(g->mutex);
            const auto next = [kind] {
                if (kind == 1) return std::find_if(g->queue.begin(), g->queue.end(), [](const std::shared_ptr<BgJob> &j) { return j->miss; });
                if (kind == 2) return std::find_if(g->queue.begin(), g->queue.end(), [](const std::shared_ptr<BgJob> &j) { return !j->upgrade; });
                return g->queue.begin();
            };
            g->wake.wait(lock, [&] { return g->quitting.load() || next() != g->queue.end(); });
            if (g->quitting.load()) return;
            crash::test_poll(crash::Thread::LiveEe);
            const auto at = next();
            job = *at;
            g->queue.erase(at);
            job->state = kRunning;
            ++g->worker_busy;
        }
        const auto began = Clock::now();
        recomp::LiveRequest request;
        request.base = job->base;
        request.image = job->image;
        request.name = job->name;
        request.focused = job->focused;
        request.sparse_checks = job->sparse;
        request.candidates = job->candidates;
        request.entries = job->entries;
        if (job->calls) {
            request.text_begin = job->text_begin;
            request.text_end = job->text_end;
            request.sparse_checks = true;
            request.served = job->served;
        } else if (job->region) {
            program_code_range(request, request.entries);
            request.sparse_checks = true;
            request.served = job->served;
        } else if (!request.focused) {
            add_window_entries(request, job->static_calls, job->known_entries);
        } else {
            request.served = job->served;
        }
        const std::string what = job->calls ? std::to_string(job->calls) + " functions of the program that an image calls" : "the window " + job->name;
        const Built built = g->quitting.load() || job->cancel.load() ? Built{} : build_library(request, what, true, &job->urgent, &job->cancel, job->quick, job->upgrade);
        job->timing = built.timing;
        job->files = built.files;
        job->code = built.generated.code;
        job->entry_points = built.generated.accepted.size();
        job->accepted = built.generated.accepted;
        if (!job->upgrade) job->entries = std::move(request.entries);
        job->library = built.library;
        job->error = built.why;
        job->no_code = !built.ok && built.generated.error.rfind("none of the entry points is code", 0) == 0;
        job->seconds = lb::seconds_since(began);
        if (!job->upgrade) --g->priority_work;
        {
            std::lock_guard lock(g->mutex);
            job->state = built.ok ? kBuilt : kFailed;
            g->done.push_back(job);
            g->done_count = g->done.size();
            --g->worker_busy;
        }
        g->wake.notify_all();
    }
}

bool stop_at_run_end() {
    if (!g->end_asked) {
        g->end_asked = true;
        g->quitting = true;
        for (const std::shared_ptr<BgJob> &j : g->active) j->cancel = true;
        if (g->worker_started) lb::stop_all();
        std::lock_guard lock(g->mutex);
        g->wake.notify_all();
    }
    return (!g->prepare_started || g->prepare_done.load()) && g->worker_busy.load() == 0;
}

void quit_worker() {
    if (g->looks) std::fprintf(stderr, "[ee-live] background watch: %llu looks at %zu windows, %.0f us each on average, %.0f us at most; %zu windows translated in the background\n", static_cast<unsigned long long>(g->looks), g->windows.size(),
                               static_cast<double>(g->look_us) / static_cast<double>(g->looks), static_cast<double>(g->look_max_us), g->started.size());
    if (g->end_asked) return;
    if (g->prepare.joinable()) g->prepare.join();
    if (!g->worker_started) return;
    g->quitting = true;
    g->wake.notify_all();
    lb::stop_all();
    for (int i = 0; i < 300 && g->worker_busy.load() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

void write_marker(const std::string &name, bool fast) {
    std::ofstream(g->cache / (lb::hex(g->stamp >> 32, 8) + "-whole-" + name + ".mark")) << (fast ? "fast\n" : "whole image translated\n");
}

void write_upgrade_marker(const fs::path &file, const recomp::LiveRequest &request, std::size_t calls, const std::set<std::uint32_t> &accepted) {
    std::ofstream out(file, std::ios::binary);
    out << std::hex << (calls ? "calls " : "image ") << request.base << ' ' << request.image.size() << ' ' << request.text_begin << ' ' << request.text_end << ' ' << calls << '\n';
    for (const std::uint32_t e : request.entries) {
        std::uint32_t word = 0;
        if (e - request.base < request.image.size() && request.image.size() - (e - request.base) >= 4) std::memcpy(&word, request.image.data() + (e - request.base), 4);
        out << "e " << e << ' ' << word << '\n';
    }
    for (const std::uint32_t c : request.candidates) out << "c " << c << '\n';
    for (const std::uint32_t s : request.served) out << "s " << s << '\n';
    for (const std::uint32_t a : accepted) out << "a " << a << '\n';
    if (calls) return;
    if (request.focused) out << "f 1\n";
    out << "m " << request.name.substr(request.name.rfind('_') + 1) << '\n';
    out.write(reinterpret_cast<const char *>(request.image.data()), static_cast<std::streamsize>(request.image.size()));
}

bool read_upgrade_marker(const fs::path &file, State::PendingUpgrade &p) {
    std::ifstream in(file, std::ios::binary);
    std::string tag;
    if (!(in >> tag) || (tag != "calls" && tag != "image")) return false;
    const bool calls = tag == "calls";
    in >> std::hex >> p.base >> p.size >> p.text_begin >> p.text_end >> p.count;
    if (!in || !p.size || p.base >= kRamSize || kRamSize - p.base < p.size) return false;
    std::uint32_t at = 0, word = 0;
    while (in >> tag >> at) {
        if (tag == "e" && in >> word) p.words.emplace_back(at, word);
        else if (tag == "c") p.candidates.push_back(at);
        else if (tag == "s") p.served.push_back(at);
        else if (tag == "a") p.accepted.insert(at);
        else if (tag == "f") p.focused = at != 0;
        else if (tag == "m" && !calls && in.get() == '\n') {
            p.image.resize(p.size);
            if (!in.read(reinterpret_cast<char *>(p.image.data()), p.size)) return false;
            p.name = recomp::window_name(p.base, p.image.data(), p.image.size());
            if (static_cast<std::uint32_t>(std::strtoul(p.name.c_str() + p.name.rfind('_') + 1, nullptr, 16)) != at) return false;
            break;
        } else return false;
    }
    p.marker = file;
    return !p.words.empty() && (calls || !p.image.empty());
}

fs::path mark_image(const fs::path &library, const recomp::LiveRequest &request, const std::set<std::uint32_t> &accepted) {
    fs::path marker = library;
    marker.replace_extension(".image");
    write_upgrade_marker(marker, request, 0, accepted);
    return marker;
}

void enqueue(const std::shared_ptr<BgJob> &job) {
    {
        std::lock_guard lock(g->mutex);
        auto at = g->queue.begin();
        while (at != g->queue.end() && !(*at)->upgrade) ++at;
        if (job->calls) at = g->queue.end();
        if (!job->upgrade) ++g->priority_work;
        g->queue.insert(at, job);
        if (!g->worker_started) {
            g->worker_started = true;
            std::thread(worker_main, 0).detach();
        }
        if (!job->upgrade && !g->priority_worker_started && g->priority_worker) {
            g->priority_worker_started = true;
            std::thread(worker_main, 2).detach();
        }
        if (job->miss && !g->miss_worker_started) {
            g->miss_worker_started = true;
            g->worker_started = true;
            std::thread(worker_main, 1).detach();
        }
    }
    g->active.push_back(job);
    g->wake.notify_all();
}

void queue_upgrade(std::uint32_t base, const std::string &name, std::vector<std::uint8_t> image, bool sparse = false, std::vector<std::uint32_t> candidates = {}, std::vector<std::uint32_t> entries = {},
                   std::set<std::uint32_t> quick_accepted = {}, bool focused = false, fs::path marker = {}) {
    if (!g->two_step || !g->background || (!focused && !g->fast.count(name)) || g->bg_failures >= 2) return;
    for (const std::shared_ptr<BgJob> &j : g->active)
        if (j->upgrade && j->name == name && j->focused == focused && (!focused || j->entries == entries)) return;
    auto job = std::make_shared<BgJob>();
    job->base = base;
    job->image = std::move(image);
    job->name = name;
    job->frame = ps2::frame_count();
    job->upgrade = true;
    job->sparse = sparse;
    job->focused = focused;
    job->candidates = std::move(candidates);
    job->entries = std::move(entries);
    job->quick_accepted = std::move(quick_accepted);
    job->marker = std::move(marker);
    if (g->verbose) say("window 0x%08X (image %s): the quick library is in use, making it again with the normal flags in the background", base, name.c_str());
    enqueue(job);
}

void queue_calls_upgrade(recomp::LiveRequest request, std::size_t count, std::set<std::uint32_t> accepted, fs::path marker) {
    if (!g->two_step || !g->background || g->bg_failures >= 2) return;
    auto job = std::make_shared<BgJob>();
    job->base = request.base;
    job->name = std::move(request.name);
    job->image = std::move(request.image);
    job->frame = ps2::frame_count();
    job->upgrade = true;
    job->focused = true;
    job->sparse = true;
    job->calls = count;
    job->text_begin = request.text_begin;
    job->text_end = request.text_end;
    job->served = std::move(request.served);
    job->candidates = std::move(request.candidates);
    job->entries = std::move(request.entries);
    job->quick_accepted = std::move(accepted);
    job->marker = std::move(marker);
    enqueue(job);
}

void finish_background(const std::shared_ptr<BgJob> &job) {
    std::error_code error;
    if (!job->upgrade) g->async_pcs.clear();
    const std::uint32_t size = static_cast<std::uint32_t>(job->image.size());
    if (job->cancel.load()) {
        if (g->verbose) say("the background translation of window 0x%08X (image %s) was ended: the window changed", job->base, job->name.c_str());
        return;
    }
    if (job->no_code) {
        if (g->verbose) say("window 0x%08X (image %s) holds no code: nothing to translate", job->base, job->name.c_str());
        return;
    }
    if (job->state != kBuilt) {
        say("the background translation of window 0x%08X (image %s) did not work%s%s", job->base, job->name.c_str(), job->error.empty() ? "" : ": ", job->error.c_str());
        if (++g->bg_failures >= 2) {
            g->background = false;
            say("no more windows are translated in the background (the game still translates what it needs when it needs it)");
        }
        return;
    }
    if (job->upgrade) {
        std::size_t modules = 0;
        if (!load_library(job->library, modules, 1, !job->focused)) {
            say("the library made in the background does not load (%s)", ps2::os::utf8(job->library.filename()).c_str());
            if (++g->bg_failures >= 2) g->background = false;
            return;
        }
        std::size_t missing = 0;
        for (const std::uint32_t entry : job->quick_accepted) missing += job->accepted.count(entry) == 0;
        if (!job->marker.empty()) fs::remove(job->marker, error);
        if (job->calls) {
            if (missing) {
                say("the %zu functions of the program that the image calls, made again with the normal flags, lack %zu of the %zu entries of the quick ones: the quick library stays in use for them", job->calls, missing, job->quick_accepted.size());
                return;
            }
            say("switched in the %zu functions of the program that the image calls, made again with the normal flags in the background: %.1f s after the quick ones (translate %.1f, compile %.1f, link %.1f), %zu instructions, %zu files", job->calls,
                lb::seconds_since(job->queued), job->timing.generate, job->timing.compile, job->timing.link, job->code, job->files);
            return;
        }
        if (missing) {
            say("the library of window 0x%08X (image %s) made with the normal flags lacks %zu of the %zu entries of the quick one: the quick library stays in use for them and the image still counts as quick", job->base, job->name.c_str(), missing, job->quick_accepted.size());
            return;
        }
        if (!job->focused) {
            g->whole.insert(job->name);
            g->fast.erase(job->name);
            write_marker(job->name, false);
            refresh_views(job->name);
        }
        say("switched in the library of window 0x%08X (image %s, %u KiB) made with the normal flags: %.1f s after the quick one (translate %.1f, compile %.1f, link %.1f), %zu instructions, %zu files", job->base, job->name.c_str(), size / 1024,
            lb::seconds_since(job->queued), job->timing.generate, job->timing.compile, job->timing.link, job->code, job->files);
        return;
    }
    if (job->miss) {
        std::size_t modules = 0;
        if (!load_library(job->library, modules, job->quick ? 0 : 1, !job->focused)) {
            say("the library made for the miss at 0x%08X does not load (%s)", job->miss_pc, ps2::os::utf8(job->library.filename()).c_str());
            return;
        }
        if (!job->focused) {
            g->whole.insert(job->name);
            if (job->quick) g->fast.insert(job->name);
            write_marker(job->name, job->quick);
        }
        if (ps2::has_code(job->miss_pc)) g->async_tries.erase(job->base);
        if (!job->sparse || job->region) remember(job->name, job->base, job->image, {job->miss_pc}, job->region);
        say("switched in after %.1f s of background translation for the miss at 0x%08X (%s 0x%08X, image %s, %u KiB%s): translate %.1f, compile %.1f, link %.1f, %zu entry points, %zu instructions, %zu files",
            lb::seconds_since(job->queued), job->miss_pc, job->region ? "program code at" : "window", job->base, job->name.c_str(), size / 1024, job->quick ? ", quick" : "", job->timing.generate, job->timing.compile, job->timing.link, job->entry_points,
            job->code, job->files);
        if (job->quick) {
            fs::path marker;
            if (job->sparse) {
                recomp::LiveRequest request;
                request.base = job->base;
                request.image = job->image;
                request.name = job->name;
                request.entries = job->entries;
                request.candidates = job->candidates;
                marker = mark_image(job->library, request, job->accepted);
            }
            queue_upgrade(job->base, job->name, job->image, job->sparse, job->candidates, job->entries, job->accepted, false, std::move(marker));
        }
        return;
    }
    const bool same = extent_at(job->base) == size && std::memcmp(g_ram + job->base, job->image.data(), size) == 0;
    if (!same) {
        say("dropped the background translation of window 0x%08X (image %s): the window changed while it was built", job->base, job->name.c_str());
        fs::remove(job->library, error);
        return;
    }
    if (ps2::window_covered(job->base, size)) {
        say("the background translation of window 0x%08X (image %s) is not needed any more: another library serves it", job->base, job->name.c_str());
        return;
    }
    std::size_t modules = 0;
    if (!load_library(job->library, modules, job->quick ? 0 : 1, true)) {
        say("the library made in the background does not load (%s)", ps2::os::utf8(job->library.filename()).c_str());
        if (++g->bg_failures >= 2) g->background = false;
        return;
    }
    g->whole.insert(job->name);
    if (job->quick) g->fast.insert(job->name);
    write_marker(job->name, job->quick);
    remember(job->name, job->base, job->image, {}, false);
    say("switched in the background translation of window 0x%08X (image %s, %u KiB%s): settled at frame %llu, ready %.1f s later (translate %.1f, compile %.1f, link %.1f), %zu entry points%s%s, %zu instructions, %zu files",
        job->base, job->name.c_str(), size / 1024, job->quick ? ", quick" : "", static_cast<unsigned long long>(job->frame), lb::seconds_since(job->queued), job->timing.generate, job->timing.compile, job->timing.link, job->entry_points,
        job->static_calls ? " (calls of the program included)" : "", job->known_entries ? " (entries.txt included)" : "", job->code, job->files);
    if (job->quick) queue_upgrade(job->base, job->name, job->image, false, job->candidates, job->entries, job->accepted);
}

void take_finished() {
    std::vector<std::shared_ptr<BgJob>> finished;
    {
        std::lock_guard lock(g->mutex);
        finished.swap(g->done);
        g->done_count = 0;
    }
    for (const std::shared_ptr<BgJob> &job : finished) {
        g->active.erase(std::remove(g->active.begin(), g->active.end(), job), g->active.end());
        finish_background(job);
    }
}

template <class Work>
auto while_pumping(Work &&work) -> decltype(work()) {
    if (!ps2::g_options.keep_alive) return work();
    using Result = decltype(work());
    std::optional<Result> result;
    std::atomic<bool> finished{false};
    std::thread helper([&] {
        result.emplace(work());
        finished.store(true);
    });
    while (!finished.load()) {
        ps2::g_options.keep_alive();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    helper.join();
    return std::move(*result);
}

bool use_background(std::uint32_t pc, std::uint32_t base, const std::string &name) {
    std::shared_ptr<BgJob> job;
    for (const std::shared_ptr<BgJob> &candidate : g->active)
        if (candidate->base == base && candidate->name == name && !candidate->upgrade) job = candidate;
    if (!job) return false;
    if (job->state == kQueued) {
        std::lock_guard lock(g->mutex);
        const auto at = std::find(g->queue.begin(), g->queue.end(), job);
        if (at != g->queue.end()) {
            g->queue.erase(at);
            job->state = kCancelled;
            --g->priority_work;
            g->active.erase(std::remove(g->active.begin(), g->active.end(), job), g->active.end());
            return false;
        }
    }
    if (job->state == kRunning) {
        job->urgent = true;
        say("no translated code at 0x%08X: the background translation of window 0x%08X (image %s) is under way for %.1f s, the game waits for it", pc, base, name.c_str(), lb::seconds_since(job->queued));
        while (job->state.load() == kRunning) {
            if (ps2::g_options.keep_alive) ps2::g_options.keep_alive();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    take_finished();
    return ps2::has_code(pc);
}

std::uint64_t hash_words(const std::uint8_t *p, std::size_t n) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

bool has_return(const std::uint8_t *p, std::size_t n) {
    for (std::size_t i = 0; i + 4 <= n; i += 4) {
        std::uint32_t w;
        std::memcpy(&w, p + i, 4);
        if (w == 0x03E00008u) return true;
    }
    return false;
}

bool all_zero(const std::uint8_t *p, std::size_t n) {
    for (std::size_t i = 0; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        if (w) return false;
    }
    return true;
}

constexpr std::uint32_t kWatchEvery = 8;
constexpr int kSettledChecks = 3;
constexpr int kJobsPerWindow = 4;
constexpr std::size_t kMaxActive = 4;

std::vector<std::uint64_t> unit_hashes(const std::uint8_t *p, std::uint32_t size) {
    std::vector<std::uint64_t> out;
    for (std::uint32_t at = 0; at + recomp::kWindowUnit <= size; at += recomp::kWindowUnit) out.push_back(hash_words(p + at, recomp::kWindowUnit));
    return out;
}

bool inside_started(std::uint32_t base, std::uint32_t extent, const std::vector<std::uint64_t> &units) {
    for (const State::Started &s : g->started) {
        if (base < s.base || base + extent > s.base + s.size || (base - s.base) % recomp::kWindowUnit) continue;
        const std::size_t first = (base - s.base) / recomp::kWindowUnit;
        if (std::equal(units.begin(), units.end(), s.units.begin() + static_cast<std::ptrdiff_t>(first))) return true;
    }
    return false;
}

bool start_background(Watch &w, std::uint32_t base, std::uint32_t extent) {
    if (all_zero(g_ram + base, extent) || !has_return(g_ram + base, extent)) return true;
    if (ps2::window_covered(base, extent)) {
        if (g->fast.empty() || w.jobs >= kJobsPerWindow) return true;
        const std::string name = recomp::window_name(base, g_ram + base, extent);
        if (!g->fast.count(name)) return true;
        if (g->active.size() >= kMaxActive) return false;
        ++w.jobs;
        queue_upgrade(base, name, std::vector<std::uint8_t>(g_ram + base, g_ram + base + extent));
        return true;
    }
    if (reuse_for_window(base, extent)) return true;
    if (w.jobs >= kJobsPerWindow) return true;
    const std::vector<std::uint64_t> units = unit_hashes(g_ram + base, extent);
    if (inside_started(base, extent, units)) return true;
    if (g->active.size() >= kMaxActive) return false;
    auto job = std::make_shared<BgJob>();
    job->base = base;
    job->image.assign(g_ram + base, g_ram + base + extent);
    job->name = recomp::window_name(base, job->image.data(), job->image.size());
    if (g->whole.count(job->name) || !g->bg_seen.insert(job->name).second) return true;
    job->frame = ps2::frame_count();
    job->quick = g->two_step;
    ++w.jobs;
    g->started.push_back({base, extent, units});
    if (g->verbose) say("window 0x%08X settled (%u KiB, image %s): translating it in the background while the game goes on", base, extent / 1024, job->name.c_str());
    enqueue(job);
    return true;
}

void drop_stale_jobs() {
    for (std::size_t i = 0; i < g->active.size();) {
        const std::shared_ptr<BgJob> job = g->active[i];
        const std::uint32_t size = static_cast<std::uint32_t>(job->image.size());
        const bool state_ok = (job->state == kQueued || job->state == kRunning) && !job->upgrade && !job->miss;
        if (state_ok && !job->cancel.load() && (extent_at(job->base) != size || std::memcmp(g_ram + job->base, job->image.data(), size) != 0)) {
            job->cancel = true;
            if (job->state == kQueued) {
                std::lock_guard lock(g->mutex);
                const auto at = std::find(g->queue.begin(), g->queue.end(), job);
                if (at != g->queue.end()) {
                    g->queue.erase(at);
                    job->state = kCancelled;
                    if (!job->upgrade) --g->priority_work;
                    g->async_pcs.clear();
                    g->active.erase(g->active.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
            }
        }
        ++i;
    }
}

void prepare_in_background() {
    if (g->prepare_started) return;
    g->prepare_started = true;
    g->prepare = std::thread([] {
        crash::enter_thread(crash::Thread::LiveEe);
        crash::test_poll(crash::Thread::LiveEe);
        ensure_analysis();
        g->prepare_done = true;
    });
}

void queue_pending_upgrades() {
    if (g->pending.empty() || !g->two_step || g->priority_work.load() || g->active.size() >= kMaxActive) return;
    const auto there = [](const State::PendingUpgrade &p) {
        return std::all_of(p.words.begin(), p.words.end(), [](const std::pair<std::uint32_t, std::uint32_t> &w) {
            return w.first < kRamSize - 4 && std::memcmp(g_ram + w.first, &w.second, 4) == 0;
        });
    };
    const auto is_image = [](const State::PendingUpgrade &p) { return !p.name.empty(); };
    if (auto at = std::find_if(g->pending.begin(), g->pending.end(), is_image); at != g->pending.end()) {
        if (!g->active.empty()) return;
        if (const auto now = std::find_if(at, g->pending.end(), [&](const State::PendingUpgrade &p) { return is_image(p) && there(p); }); now != g->pending.end()) at = now;
        State::PendingUpgrade p = std::move(*at);
        g->pending.erase(at);
        std::vector<std::uint32_t> entries;
        for (const auto &[entry, word] : p.words) entries.push_back(entry);
        say("the library of the loaded code at 0x%08X (image %s, %u KiB) is the quick one an earlier run made: making it again with the normal flags in the background", p.base, p.name.c_str(), p.size / 1024);
        g->reused_upgrades.insert(p.name);
        queue_upgrade(p.base, p.name, std::move(p.image), true, std::move(p.candidates), std::move(entries), std::move(p.accepted), p.focused, std::move(p.marker));
        if (std::any_of(g->pending.begin(), g->pending.end(), is_image)) return;
    }
    for (std::size_t i = 0; i < g->pending.size();) {
        State::PendingUpgrade &p = g->pending[i];
        if (!there(p)) {
            ++i;
            continue;
        }
        recomp::LiveRequest request;
        request.base = p.base;
        request.image.assign(g_ram + p.base, g_ram + p.base + p.size);
        request.name = "main_" + recomp::window_name(request.base, request.image.data(), request.image.size());
        for (const auto &[entry, word] : p.words) request.entries.push_back(entry);
        request.candidates = std::move(p.candidates);
        request.text_begin = p.text_begin;
        request.text_end = p.text_end;
        request.served = std::move(p.served);
        say("%zu functions of the program that an image calls are the quick ones an earlier run made: making them again with the normal flags in the background", p.count);
        queue_calls_upgrade(std::move(request), p.count, std::move(p.accepted), std::move(p.marker));
        g->pending.erase(g->pending.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

void find_unmarked(const std::vector<const ps2::ModuleInfo *> &quick, const std::vector<const ps2::ModuleInfo *> &normal) {
    for (const ps2::ModuleInfo *m : quick) {
        const std::string name = m->name;
        if (name.starts_with("main_") || !m->check_count || m->fixed_base >= kRamSize || kRamSize - m->fixed_base < m->size) continue;
        if (std::find(g->windows.begin(), g->windows.end(), m->fixed_base) != g->windows.end()) continue;
        if (std::any_of(g->pending.begin(), g->pending.end(), [&](const State::PendingUpgrade &p) { return p.name == name; })) continue;
        if (std::any_of(g->unmarked.begin(), g->unmarked.end(), [&](const auto &u) { return name == u.first->name; })) continue;
        std::vector<const ps2::ModuleInfo *> same;
        std::copy_if(normal.begin(), normal.end(), std::back_inserter(same), [&](const ps2::ModuleInfo *n) { return name == n->name; });
        std::size_t entries = 0, better = 0;
        for (std::uint32_t u = 0; u < m->count; ++u)
            for (std::uint32_t at = 0; at < m->units[u].size; at += 4) {
                if (!m->units[u].entries[at >> 2]) continue;
                ++entries;
                better += std::any_of(same.begin(), same.end(), [&](const ps2::ModuleInfo *n) { return has_entry(*n, m->fixed_base + m->units[u].base + at); });
            }
        if (static_cast<double>(better) < kViewCovers * static_cast<double>(entries)) g->unmarked.emplace_back(m, 0);
    }
}

void queue_unmarked() {
    if (g->unmarked.empty() || !g->two_step || g->priority_work.load() || g->active.size() >= kMaxActive) return;
    for (std::size_t i = 0; i < g->unmarked.size(); ++i) {
        const ps2::ModuleInfo &m = *g->unmarked[i].first;
        if (!ps2::module_in_place(m)) {
            g->unmarked[i].second = 0;
            continue;
        }
        if (++g->unmarked[i].second < kSettledChecks) continue;
        g->unmarked.erase(g->unmarked.begin() + static_cast<std::ptrdiff_t>(i));
        if (!g->reused_upgrades.insert(m.name).second) return;
        std::vector<std::uint32_t> entries, candidates;
        for (std::uint32_t k = 0; k < m.check_count; ++k)
            if ((k == 0 || m.checks[2 * k] != m.checks[2 * k - 2] + 4) && has_entry(m, m.fixed_base + m.checks[2 * k])) entries.push_back(m.fixed_base + m.checks[2 * k]);
        for (std::uint32_t u = 0; u < m.count; ++u)
            for (std::uint32_t at = 0; at < m.units[u].size; at += 4)
                if (m.units[u].entries[at >> 2]) candidates.push_back(m.fixed_base + m.units[u].base + at);
        if (entries.empty()) return;
        say("the library of the loaded code at 0x%08X (image %s, %u KiB) is a quick one that was never made again: making it again with the normal flags in the background", m.fixed_base, m.name, m.size / 1024);
        g->fast.insert(m.name);
        queue_upgrade(m.fixed_base, m.name, std::vector<std::uint8_t>(g_ram + m.fixed_base, g_ram + m.fixed_base + m.size), true, std::move(candidates), entries, std::set<std::uint32_t>(entries.begin(), entries.end()));
        return;
    }
}

void watch_windows() {
    const auto began = Clock::now();
    drop_stale_jobs();
    queue_unmarked();
    queue_pending_upgrades();
    std::vector<std::pair<std::uint32_t, std::size_t>> settled;
    for (std::size_t i = 0; i < g->windows.size(); ++i) {
        const std::uint32_t base = g->windows[i];
        if (base >= kRamSize || kRamSize - base < recomp::kWindowUnit) continue;
        Watch &w = g->watch[i];
        const std::uint32_t extent = recomp::window_extent(g_ram, kRamSize, base, g->window_caps[i]);
        const std::uint64_t hash = hash_words(g_ram + base, extent);
        if (hash != w.hash || extent != w.extent) {
            static const std::string trace = ps2::os::env("PS2_EE_LIVE_WATCH");
            if (!trace.empty() && trace.find(lb::hex(base, 8)) != std::string::npos) say("window 0x%08X changed: %u KiB, hash %016llx", base, extent / 1024, static_cast<unsigned long long>(hash));
            w.hash = hash;
            w.extent = extent;
            w.stable = 0;
            w.handled = false;
            if (!g->prepare_started && !all_zero(g_ram + base, extent) && has_return(g_ram + base, extent) && !ps2::window_covered(base, extent)) prepare_in_background();
            continue;
        }
        if (w.handled || ++w.stable < kSettledChecks) continue;
        w.handled = true;
        settled.emplace_back(base, i);
    }
    std::sort(settled.begin(), settled.end(), [](const auto &a, const auto &b) { return a.first != b.first ? a.first < b.first : g->watch[a.second].extent > g->watch[b.second].extent; });
    for (const auto &[base, i] : settled)
        if (!start_background(g->watch[i], base, g->watch[i].extent)) g->watch[i].handled = false;
    const std::uint64_t us = static_cast<std::uint64_t>(lb::seconds_since(began) * 1e6);
    ++g->looks;
    g->look_us += us;
    g->look_max_us = std::max(g->look_max_us, us);
    if (g->verbose && g->looks % 100 == 0)
        say("background watch: %llu looks at %zu windows, %.0f us each on average, %.0f us at most", static_cast<unsigned long long>(g->looks), g->windows.size(), static_cast<double>(g->look_us) / static_cast<double>(g->looks), static_cast<double>(g->look_max_us));
}

}

void drain_misses() {
    if (!g || !g->ready) return;
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    while (std::any_of(g->active.begin(), g->active.end(), [](const auto &job) { return !job->upgrade; })) {
        std::unique_lock lock(g->mutex);
        if (!g->wake.wait_until(lock, deadline, [] { return g->done_count.load() != 0; })) {
            say("timed out draining pending translations after the run");
            break;
        }
        lock.unlock();
        take_finished();
    }
}

void frame_tick() {
    bump_soft_epoch();
    if (!g || !g->ready) return;
    g->log_frame.store(ps2::frame_count(), std::memory_order_relaxed);
    if (g->verbose && ps2::frame_count() % 300 == 0)
        if (const std::string line = ps2::dispatch_stats_line(); !line.empty()) say("%s", line.c_str());
    if (g->verbose && ps2::async_for_misses() && ps2::frame_count() % 300 == 0) {
        static std::uint64_t last = 0;
        const std::uint64_t now = ps2::interp_instructions();
        say("tier 1 and interpreter: %llu cycles in the last 300 frames, %zu builds under way, %llu misses seen, %llu builds started", static_cast<unsigned long long>(now - last), g->active.size(), static_cast<unsigned long long>(g->async_misses),
            static_cast<unsigned long long>(g->async_jobs));
        last = now;
    }
    if (g->done_count.load()) take_finished();
    if (!g->background) return;
    if (++g->tick < kWatchEvery) return;
    g->tick = 0;
    watch_windows();
}

namespace {

void set_program(std::span<const std::uint8_t> elf, const std::string &module) {
    {
        std::lock_guard lock(g->prep_mutex);
        if (g->program_analysis) g->retired.push_back(std::move(g->program_analysis));
        g->analysed = false;
        g->main_entries.clear();
        g->program.assign(elf.begin(), elf.end());
        g->program_module = module;
        g->segments = recomp::code_segments(g->program);
        g->program_base = g->segments.empty() ? 0 : UINT32_MAX;
        for (const auto &[address, size] : g->segments) g->program_base = std::min(g->program_base, address & ~3u);
    }
    const auto &bytes = g->program;
    g->windows = recomp::code_windows(bytes);
    g->window_caps.clear();
    for (const std::uint32_t base : g->windows) g->window_caps.push_back(recomp::window_cap(bytes, base));
    g->file_segments = recomp::file_segments(bytes);
    g->watch.assign(g->windows.size(), Watch{});
    for (const auto &job : g->active)
        if (job->region) job->cancel = true;
    g->failed.clear();
    g->async_pcs.clear();
    g->async_tries.clear();
}

}

void program_changed(std::span<const std::uint8_t> elf, const std::string &name) {
    if (!g) return;
    set_program(elf, name);
    say("the game started another program (%s): its code is translated from memory as it runs", name.empty() ? "code it put in memory" : name.c_str());
}

void boot_program_runs() {
    if (!g || (g->program_module.empty() && g->program == g->boot_program)) return;
    const std::vector<std::uint8_t> boot = g->boot_program;
    set_program(boot, std::string());
}

void start(const std::string &program, const std::string &cache, const std::string &game_dir) {
    const auto elf = read_file(ps2::os::path(program));
    start(elf, cache, game_dir);
}

void start(std::span<const std::uint8_t> program, const std::string &cache, const std::string &game_dir) {
    if (g || cache.empty()) return;
    g = new State;
    g->program.assign(program.begin(), program.end());
    g->boot_program = g->program;
    g->cache = ps2::os::path(cache);
    g->game_dir = ps2::os::path(game_dir);
    const auto &elf = g->program;
    g->windows = recomp::code_windows(elf);
    for (const std::uint32_t base : g->windows) g->window_caps.push_back(recomp::window_cap(elf, base));
    g->segments = recomp::code_segments(elf);
    g->file_segments = recomp::file_segments(elf);
    if (elf.empty()) return;

    std::string opt = "-O1";
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_OPT"); !v.empty()) opt = v;
    g->flags = lb::compile_flags(opt);
    std::string quick = "-O0";
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_QUICK"); !v.empty()) quick = v;
    g->quick_flags = lb::compile_flags(quick == "off" ? opt : quick);
    g->two_step = quick != "off" && g->quick_flags != g->flags;
    g->keep_work = !ps2::os::env("PS2_EE_LIVE_KEEP").empty();
    g->priority_worker = ps2::os::env("PS2_EE_LIVE_PRIORITY_WORKER") != "0";
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_REUSE"); v == "0" || v == "1") g->reuse = v[0] - '0';
    g->jobs = std::clamp<std::size_t>(std::thread::hardware_concurrency() * 3 / 4, 2, 9);
    g->jobs_now = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 2, 16);
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_JOBS"); !v.empty()) g->jobs = g->jobs_now = std::clamp<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1, 16);
    if (const std::string v = ps2::os::env("PS2_EE_LIVE_BGJOBS"); !v.empty()) g->jobs = std::clamp<std::size_t>(std::strtoul(v.c_str(), nullptr, 10), 1, 16);

    std::uint64_t h = 0xCBF29CE484222325ull;
    h = lb::fnv(h, kGeneratorVersion, std::strlen(kGeneratorVersion));
    for (const char *text : {kLiveHdrCpu, kLiveHdrFpu, kLiveHdrVu, kLiveHdrMemory, kLiveHdrMmi, kLiveHdrGenerated, kLiveHdrEeLiveAbi})
        h = lb::fnv(h, text, std::strlen(text));
    for (const std::string &f : g->flags)
        if (f.rfind("-O", 0) != 0) h = lb::fnv(h, f.data(), f.size() + 1);
    h = lb::fnv(h, elf.data(), elf.size());
    const std::size_t layout = sizeof(Cpu);
    h = lb::fnv(h, &layout, sizeof layout);
    g->stamp = h;

    std::size_t modules = 0, files = 0;
    std::error_code error;
    if (fs::is_directory(g->cache, error)) {
        const std::string mine = lb::hex(g->stamp >> 32, 8);
        std::vector<fs::path> libraries;
        for (const auto &e : fs::directory_iterator(g->cache, error)) {
            std::string prefix;
            const std::string file = ps2::os::utf8(e.path().filename());
            if (e.is_regular_file() && file.size() > 18 && file.ends_with(".mark") && file.compare(8, 7, "-whole-") == 0) {
                if (file.compare(0, 8, mine) == 0) {
                    const std::string name = file.substr(15, file.size() - 20);
                    g->whole.insert(name);
                    if (std::ifstream in(e.path()); in && in.get() == 'f') g->fast.insert(name);
                } else {
                    fs::remove(e.path(), error);
                }
            } else if (e.is_regular_file() && file.size() > 15 && file[8] == '-' && (file.ends_with(".calls") || file.ends_with(".image"))) {
                State::PendingUpgrade p;
                if (file.compare(0, 8, mine) == 0 && read_upgrade_marker(e.path(), p)) g->pending.push_back(std::move(p));
                else fs::remove(e.path(), error);
            } else if (e.is_regular_file() && is_cache_library(e.path(), prefix)) {
                if (prefix == mine) libraries.push_back(e.path());
                else fs::remove(e.path(), error);
            } else if (e.is_directory() && ps2::os::utf8(e.path().filename()).rfind("work-", 0) == 0) {
                fs::remove_all(e.path(), error);
            }
        }
        std::sort(libraries.begin(), libraries.end());
        std::vector<const ps2::ModuleInfo *> quick_modules, normal_modules;
        for (const fs::path &p : libraries) {
            const std::string stem = ps2::os::utf8(p.stem());
            const int rank = stem.find('q', 9) == std::string::npos ? 1 : 0;
            const bool whole = stem.find('w', 9) != std::string::npos;
            if (load_library(p, modules, rank, whole, rank ? &normal_modules : &quick_modules)) ++files;
            else fs::remove(p, error);
        }
        std::erase_if(g->pending, [&](const State::PendingUpgrade &p) {
            if (p.name.empty()) return false;
            fs::path library = p.marker;
            library.replace_extension(lb::kLibraryExtension);
            if (!fs::exists(library, error)) {
                fs::remove(p.marker, error);
                return true;
            }
            if (!p.focused) {
                g->whole.insert(p.name);
                g->fast.insert(p.name);
            }
            return false;
        });
        find_unmarked(quick_modules, normal_modules);
    }
    if (files) say("loaded %zu translated code windows from %zu files in %s", modules, files, cache.c_str());

    g->compiler = lb::find_compiler();
    if (g->compiler.empty()) {
        say("no C++ compiler found (PS2_VU_CXX names one, or put one in a compiler folder next to the runner): no new live libraries will be built");
        return;
    }
    lb::use_environment();
    const std::string bg = ps2::os::env("PS2_EE_LIVE_BG");
    g->background = bg != "0" && bg != "off";
    g->verbose = !ps2::os::env("PS2_EE_LIVE_VERBOSE").empty();
    g->watch.assign(g->windows.size(), Watch{});
    ps2::os::at_exit(quit_worker);
    ps2::os::at_run_end(stop_at_run_end);
    g->ready = true;
    say("translating code the build does not have while the game runs%s, with %s, into %s", g->background ? " (windows that settle are translated in the background)" : "", ps2::os::utf8(g->compiler).c_str(), cache.c_str());
}

bool started() { return g != nullptr; }
bool active() { return g && g->ready; }

constexpr std::uint32_t kLoadedCap = 0x400000;

bool loaded_run(std::uint32_t pc, std::uint32_t &base, std::uint32_t &size) {
    constexpr std::uint32_t kUnit = recomp::kWindowUnit, kLowest = 0x00100000u;
    if (pc < kLowest || pc >= kRamSize || (pc & 3u)) return false;
    const auto filled = [](std::uint32_t at) {
        for (std::uint32_t i = 0; i < kUnit; i += 8) {
            std::uint64_t word;
            std::memcpy(&word, g_ram + at + i, 8);
            if (word) return true;
        }
        return false;
    };
    std::uint32_t first = pc & ~(kUnit - 1), last = first;
    if (!filled(first)) return false;
    while (first > kLowest && last - first + kUnit < kLoadedCap / 2 && filled(first - kUnit)) first -= kUnit;
    while (last + 2 * kUnit <= kRamSize && last + kUnit - first < kLoadedCap && filled(last + kUnit)) last += kUnit;
    std::uint32_t begin = first, end = last + kUnit;
    for (const auto &[address, bytes] : g->file_segments) {
        if (pc - address < bytes) return false;
        if (address >= end || address + bytes <= begin) continue;
        if (address > pc) end = std::min(end, address);
        else begin = std::max(begin, (address + bytes + 3u) & ~3u);
    }
    if (end - begin < 0x400u) return false;
    base = begin;
    size = end - begin;
    return true;
}

std::vector<std::uint32_t> pointers_into(std::uint32_t base, std::uint32_t size) {
    std::vector<std::uint32_t> found;
    for (std::uint32_t at = 0; at + 4 <= kRamSize; at += 4) {
        std::uint32_t word;
        std::memcpy(&word, g_ram + at, 4);
        if (word - base < size && !(word & 3u)) found.push_back(word);
    }
    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    found.erase(std::remove_if(found.begin(), found.end(), [&](std::uint32_t target) {
        std::uint32_t word;
        std::memcpy(&word, g_ram + target, 4);
        return word == 0;
    }), found.end());
    ps2::filter_served_addrs(found, base, size, false);
    return found;
}

std::vector<std::uint32_t> function_starts(std::vector<std::uint32_t> pointers) {
    constexpr std::uint32_t kJrRa = 0x03E00008u;
    const auto word = [](std::uint32_t at) {
        std::uint32_t w;
        std::memcpy(&w, g_ram + at, 4);
        return w;
    };
    pointers.erase(std::remove_if(pointers.begin(), pointers.end(), [&](std::uint32_t target) {
        std::uint32_t at = target;
        for (int pad = 0; pad < 9; ++pad) {
            if (at < 8) return true;
            at -= 4;
            if (word(at)) return word(at) != kJrRa && word(at - 4) != kJrRa;
        }
        return true;
    }), pointers.end());
    return pointers;
}

void segment_image(std::uint32_t address, std::uint32_t bytes, std::uint32_t at, std::uint32_t &base, std::uint32_t &size) {
    const std::uint32_t first = address & ~3u, last = first + (bytes & ~3u);
    base = first;
    if (last - first > kLoadedCap) base = std::max(first, std::min((at & ~3u) > kLoadedCap / 2 ? (at & ~3u) - kLoadedCap / 2 : first, last - kLoadedCap));
    size = std::min<std::uint32_t>(std::min(kLoadedCap, last - base), kRamSize - base);
    if (size < 2 * recomp::kWindowUnit) size = std::min<std::uint32_t>(2 * recomp::kWindowUnit, kRamSize - base);
}

bool flat_whole_present(std::uint32_t pc, std::uint32_t base, std::uint32_t size) {
    if (size < 4) return false;
    const std::vector<ps2::CoveringModule> covering = ps2::modules_covering(pc);
    std::unordered_set<std::string_view> seen_names;
    for (auto it = covering.rbegin(); it != covering.rend(); ++it) {
        const ps2::ModuleInfo &m = *it->module;
        if (!g->whole_units.count(m.units) || m.fixed_base != base || !m.check_count || m.size < 4 ||
            m.fixed_base >= kRamSize || m.size > kRamSize - m.fixed_base || m.check_count > m.size / 4)
            continue;
        if (!seen_names.insert(m.name).second) continue;
        const std::uint32_t need = m.check_count < 8 ? m.check_count : (m.check_count + 1) / 2;
        const std::uint32_t max_miss = m.check_count - need;
        std::uint32_t same = 0, miss = 0;
        bool valid = true;
        for (std::uint32_t k = 0; k < m.check_count; ++k) {
            const std::uint32_t off = m.checks[2 * k];
            if (off > m.size - 4) { valid = false; break; }
            if (off > size - 4) {
                if (++miss > max_miss) break;
                continue;
            }
            std::uint32_t word;
            std::memcpy(&word, g_ram + m.fixed_base + off, 4);
            if (word == m.checks[2 * k + 1]) {
                if (++same >= need) break;
            } else if (++miss > max_miss) {
                break;
            }
        }
        if (valid && same >= need) return true;
    }
    return false;
}

bool program_image(std::uint32_t pc, std::uint32_t &base, std::uint32_t &size) {
    for (const auto *segments : {&g->segments, &g->file_segments})
        for (const auto &[address, bytes] : *segments)
            if (pc - address < bytes) {
                segment_image(address, bytes, pc, base, size);
                return true;
            }
    return false;
}

std::vector<std::uint32_t> served_calls(const std::vector<std::uint8_t> &image, std::uint32_t base) {
    std::vector<std::uint32_t> targets;
    for (std::size_t at = 0; at + 4 <= image.size(); at += 4) {
        std::uint32_t word;
        std::memcpy(&word, image.data() + at, 4);
        if ((word >> 26) != 2u && (word >> 26) != 3u) continue;
        const std::uint32_t target = ((base + static_cast<std::uint32_t>(at) + 4u) & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2);
        if (target - base < image.size()) targets.push_back(target);
    }
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    ps2::filter_served_addrs(targets, base, static_cast<std::uint32_t>(image.size()), true);
    return targets;
}

void limit_to_new_code(recomp::LiveRequest &request, const std::vector<std::uint32_t> &misses) {
    program_code_range(request, misses);
    request.sparse_checks = true;
    request.served = served_calls(request.image, request.base);
}

struct CallsUpgrade {
    recomp::LiveRequest request;
    std::size_t count = 0;
    std::set<std::uint32_t> accepted;
    fs::path marker;
};

std::vector<CallsUpgrade> translate_program_calls(const std::vector<std::uint8_t> &image, std::uint32_t base) {
    std::vector<CallsUpgrade> upgrades;
    std::map<std::size_t, std::vector<std::uint32_t>> by_segment;
    for (std::size_t at = 0; at + 4 <= image.size(); at += 4) {
        std::uint32_t word;
        std::memcpy(&word, image.data() + at, 4);
        if ((word >> 26) != 2u && (word >> 26) != 3u) continue;
        const std::uint32_t target = ((base + static_cast<std::uint32_t>(at) + 4u) & 0xF0000000u) | ((word & 0x03FFFFFFu) << 2);
        if (target - base < image.size()) continue;
        for (std::size_t k = 0; k < g->segments.size(); ++k)
            if (target - g->segments[k].first < g->segments[k].second) {
                by_segment[k].push_back(target);
                break;
            }
    }
    for (auto &[k, targets] : by_segment) {
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        targets.erase(std::remove_if(targets.begin(), targets.end(), [](std::uint32_t t) { return ps2::has_code(t); }), targets.end());
        while (!targets.empty()) {
        std::uint32_t seg_base = 0, seg_size = 0;
        segment_image(g->segments[k].first, g->segments[k].second, targets.front(), seg_base, seg_size);
        std::vector<std::uint32_t> mine;
        for (const std::uint32_t t : targets)
            if (t - seg_base < seg_size) mine.push_back(t);
        if (mine.empty()) break;
        targets.erase(std::remove_if(targets.begin(), targets.end(), [&](std::uint32_t t) { return t - seg_base < seg_size; }), targets.end());
        recomp::LiveRequest request;
        request.base = seg_base;
        request.image.assign(g_ram + seg_base, g_ram + seg_base + seg_size);
        request.name = "main_" + recomp::window_name(request.base, request.image.data(), request.image.size());
        request.focused = true;
        request.entries = mine;
        request.candidates = function_starts(pointers_into(request.base, static_cast<std::uint32_t>(request.image.size())));
        limit_to_new_code(request, mine);
        const bool quick = g->two_step && g->background;
        say("the image calls %zu functions of the program that no translated code has: translating them now%s, the game waits", mine.size(), quick ? " (quick)" : "");
        const auto began = Clock::now();
        const Built built = while_pumping([&] { return build_library(request, "functions of the program that " + std::to_string(mine.size()) + " calls reach", false, nullptr, nullptr, quick); });
        std::size_t modules = 0;
        if (!built.ok || !load_library(built.library, modules, quick ? 0 : 1)) {
            if (!built.why.empty()) say("%s", built.why.c_str());
            continue;
        }
        say("switched in %zu functions of the program that the image calls: %.1f s%s (translate %.1f, compile %.1f, link %.1f), %zu instructions, %zu files%s", mine.size(), lb::seconds_since(began), quick ? " (quick)" : "", built.timing.generate,
            built.timing.compile, built.timing.link, built.generated.code, built.files, quick ? "; they are made again with the normal flags in the background while the game goes on" : "");
        remember(request.name, request.base, request.image, mine, true);
        if (quick) {
            fs::path marker = built.library;
            marker.replace_extension(".calls");
            write_upgrade_marker(marker, request, mine.size(), built.generated.accepted);
            upgrades.push_back({std::move(request), mine.size(), built.generated.accepted, std::move(marker)});
        }
        }
    }
    return upgrades;
}

bool translate_missing(std::uint32_t pc) {
    if (!g || !g->ready || g->failed.count(pc)) return false;
    ps2::check_program_units();
    const auto began = Clock::now();
    std::error_code error;
    struct Waiting {
        Waiting() { ++g->priority_work; }
        ~Waiting() { --g->priority_work; }
    } waiting;

    if (g->done_count.load()) {
        take_finished();
        if (ps2::has_code(pc)) return true;
    }

    std::uint32_t base = 0, size = 0;
    bool found = false;
    for (std::size_t i = 0; i < g->windows.size(); ++i) {
        const std::uint32_t b = g->windows[i];
        const std::uint32_t extent = recomp::window_extent(g_ram, kRamSize, b, g->window_caps[i]);
        if (pc - b < extent && std::any_of(g_ram + b, g_ram + b + extent, [](std::uint8_t v) { return v != 0; })) {
            base = b;
            size = extent;
            found = true;
            break;
        }
    }
    bool region = false, flat = false;
    if (!found && program_image(pc, base, size)) found = region = true;
    if (!found && loaded_run(pc, base, size)) found = flat = true;
    if (!found) {
        g->failed.insert(pc);
        std::uint32_t words = 0;
        const std::uint32_t unit = pc & ~(recomp::kWindowUnit - 1);
        if (pc < kRamSize && unit + recomp::kWindowUnit <= kRamSize)
            for (std::uint32_t i = 0; i < recomp::kWindowUnit; i += 4) {
                std::uint32_t word;
                std::memcpy(&word, g_ram + unit + i, 4);
                words += word != 0;
            }
        say("no translated code at 0x%08X, and it is in none of the %zu code windows, not in the code of the program and not in memory the game loaded: the game stops (%u of %u words of memory in the 16 KiB at 0x%08X are not zero; %s)", pc,
            g->windows.size(), words, recomp::kWindowUnit / 4u, unit, ps2::module_report(pc).c_str());
        return false;
    }
    std::vector<std::uint8_t> image(g_ram + base, g_ram + base + size);
    const std::string name = (region ? "main_" : "") + recomp::window_name(base, image.data(), image.size());

    int reused_rank = 1;
    std::string reused_source;
    if (reuse_for_miss(pc, std::string(region ? "program code at 0x" : flat ? "loaded code at 0x" : "window 0x") + lb::hex(base, 8) + ", image " + name, &reused_rank, &reused_source)) {
        const bool waits = std::any_of(g->pending.begin(), g->pending.end(), [&](const State::PendingUpgrade &p) { return p.name == reused_source; });
        if (reused_rank == 0 && g->two_step && g->background && !region && !waits && g->reused_upgrades.insert(reused_source).second) {
            recomp::LiveRequest up;
            up.base = base;
            up.image = image;
            up.name = name;
            up.entries.push_back(pc);
            std::size_t sc = 0, ke = 0;
            add_window_entries(up, sc, ke);
            g->fast.insert(name);
            queue_upgrade(base, name, std::move(image), flat, pointers_into(base, size), std::move(up.entries), {}, false);
        }
        return true;
    }

    if (!region && !flat && use_background(pc, base, name)) {
        say("switched in after %.1f s of waiting for the background translation", lb::seconds_since(began));
        return true;
    }

    const bool whole_done = g->whole.count(name) != 0 || (flat && flat_whole_present(pc, base, size)) || (!region && !flat && ps2::window_reused(base, size));
    static const bool force_focus = !ps2::os::env("PS2_EE_LIVE_FOCUS").empty();
    std::string known;
    const bool partly = !whole_done && !region && !flat && !force_focus && mostly_known(pc, known);
    if (g->verbose) say("miss 0x%08X: %s", pc, ps2::module_report(pc).c_str());
    if (region) say("no translated code at 0x%08X (the program's own code, not reached by the build): translating it now, the game waits", pc);
    else if (partly) say("no translated code at 0x%08X (window 0x%08X, image %s, %u KiB): most of the window is code translated before (%s), translating only what is missing, the game waits", pc, base, name.c_str(), size / 1024, known.c_str());
    else say("no translated code at 0x%08X (%s 0x%08X, image %s, %u KiB): translating it now, the game waits", pc, flat ? "loaded code at" : "window", base, name.c_str(), size / 1024);

    recomp::LiveRequest request;
    request.base = base;
    request.image = image;
    request.name = name;
    request.focused = region || whole_done || partly || force_focus;
    request.sparse_checks = flat;
    if (region) limit_to_new_code(request, {pc});
    if (partly) request.served = served_calls(request.image, base);
    const auto pointers_began = Clock::now();
    request.candidates = pointers_into(base, size);
    if (g->verbose && region) say("%zu pointers into the program's code, %zu of them follow a return", request.candidates.size(), function_starts(request.candidates).size());
    if (region) request.candidates = function_starts(std::move(request.candidates));
    const double pointers_s = lb::seconds_since(pointers_began);
    const bool quick = (!request.focused || flat) && g->two_step;
    request.entries.push_back(pc);
    std::size_t static_calls = 0, known_entries = 0;
    const auto entries_began = Clock::now();
    if (!request.focused) add_window_entries(request, static_calls, known_entries);
    const double entries_s = lb::seconds_since(entries_began);

    const auto fail = [&](const char *why) {
        g->failed.insert(pc);
        if (++g->failures >= 2) {
            g->ready = false;
            say("translating failed twice: no more code is translated while playing (a log is in the work-* folder of %s)", ps2::os::utf8(g->cache).c_str());
        } else {
            say("%s", why);
        }
        return false;
    };

    const Built built = while_pumping([&] { return build_library(request, "0x" + lb::hex(pc, 8), false, nullptr, nullptr, quick); });
    if (!built.ok) {
        if (!built.why.empty()) say("%s", built.why.c_str());
        return fail("the game stops");
    }
    std::size_t modules = 0;
    const auto load_began = Clock::now();
    if (!load_library(built.library, modules, quick ? 0 : 1, !request.focused)) {
        say("the library made just now does not load (%s)", ps2::os::utf8(built.library.filename()).c_str());
        return fail("the game stops");
    }
    g->failures = 0;
    if (g->verbose)
        say("the stop in parts: program analysis %.2f s, analysis of the window %.2f s, writing C++ %.2f s, compile %.2f s (processor time %.1f s, the longest compiler %.2f s, %zu files), link %.2f s, load %.2f s, the rest %.2f s",
            entries_s, built.generated.analyse_s, built.generated.codegen_s, built.timing.compile, built.timing.cpu, built.timing.longest, built.files, built.timing.link, lb::seconds_since(load_began),
            lb::seconds_since(began) - entries_s - built.timing.generate - built.timing.compile - built.timing.link - lb::seconds_since(load_began));
    say("switched in after %.1f s%s (translate %.1f, compile %.1f, link %.1f): %zu entry points%s%s, %zu pointers found in memory, %zu instructions, %zu files", lb::seconds_since(began), quick ? " (quick)" : "", built.timing.generate, built.timing.compile, built.timing.link,
        built.generated.accepted.size(), static_calls ? " (calls of the program included)" : "", known_entries ? " (entries.txt included)" : "", request.candidates.size(), built.generated.code, built.files);
    if (g->verbose) say("looking for pointers in memory took %.3f s", pointers_s);
    fs::path marker;
    if (quick && flat) marker = mark_image(built.library, request, built.generated.accepted);
    std::vector<CallsUpgrade> calls_upgrades;
    if (!region) calls_upgrades = translate_program_calls(image, base);
    if (!request.focused) {
        g->whole.insert(name);
        if (quick) g->fast.insert(name);
        write_marker(name, quick);
    }
    if (!flat) remember(name, base, image, {pc}, region);
    if (quick) {
        g->reused_upgrades.insert(name);
        queue_upgrade(base, name, std::move(image), flat, std::move(request.candidates), std::move(request.entries), std::move(built.generated.accepted), request.focused, std::move(marker));
    }
    for (CallsUpgrade &u : calls_upgrades) queue_calls_upgrade(std::move(u.request), u.count, std::move(u.accepted), std::move(u.marker));
    return true;
}

bool nothing_at(std::uint32_t pc) {
    constexpr std::uint8_t zeros[64] = {};
    if (!g || snapshot::speculating() || pc > kRamSize - sizeof zeros || (pc & 3u) || std::memcmp(g_ram + pc, zeros, sizeof zeros)) return false;
    std::uint32_t base = 0, size = 0;
    for (std::size_t i = 0; i < g->windows.size(); ++i)
        if (pc - g->windows[i] < recomp::window_extent(g_ram, kRamSize, g->windows[i], g->window_caps[i])) return false;
    return !program_image(pc, base, size) && !loaded_run(pc, base, size);
}

bool translate_missing_async(std::uint32_t pc) {
    if (!g || !g->ready || pc >= kRamSize || (pc & 3u)) return false;
    if (g->done_count.load()) {
        take_finished();
        if (ps2::has_code(pc)) return true;
    }
    if (g->async_pcs.count(pc) || g->failed.count(pc)) return false;
    ++g->async_misses;
    if (pc <= kRamSize - 256)
        for (const std::shared_ptr<BgJob> &j : g->active)
            if (!j->upgrade && !j->cancel && pc - j->base < j->image.size() && j->image.size() - (pc - j->base) >= 256 && std::memcmp(j->image.data() + (pc - j->base), g_ram + pc, 256) == 0) {
                g->async_pcs.insert(pc);
                return false;
            }
    std::uint32_t base = 0, size = 0;
    bool found = false, region = false, flat = false;
    for (std::size_t i = 0; i < g->windows.size(); ++i) {
        const std::uint32_t b = g->windows[i];
        const std::uint32_t extent = recomp::window_extent(g_ram, kRamSize, b, g->window_caps[i]);
        if (pc - b < extent && std::any_of(g_ram + b, g_ram + b + extent, [](std::uint8_t v) { return v != 0; })) {
            base = b;
            size = extent;
            found = true;
            break;
        }
    }
    if (!found && program_image(pc, base, size)) found = region = true;
    if (!found && loaded_run(pc, base, size)) found = flat = true;
    if (!found) {
        g->failed.insert(pc);
        say("0x%08X lies outside the program, its %zu windows and loaded code: no library queued", pc, g->windows.size());
        return false;
    }
    ps2::check_program_units();
    std::vector<std::uint8_t> image(g_ram + base, g_ram + base + size);
    const std::string name = (region ? "main_" : "") + recomp::window_name(base, image.data(), image.size());
    if (reuse_for_miss(pc, std::string(region ? "program code at 0x" : flat ? "loaded code at 0x" : "window 0x") + lb::hex(base, 8) + ", image " + name)) return true;
    for (const std::shared_ptr<BgJob> &j : g->active)
        if (j->base == base && j->name == name && !j->upgrade && !j->cancel) {
            g->async_pcs.insert(pc);
            return false;
        }
    int &tries = g->async_tries[base];
    if (tries >= 4) {
        g->failed.insert(pc);
        return false;
    }
    ++tries;
    static const bool force_focus = !ps2::os::env("PS2_EE_LIVE_FOCUS").empty();
    const bool whole_done = g->whole.count(name) != 0 || (flat && flat_whole_present(pc, base, size)) || (!region && !flat && ps2::window_reused(base, size));
    std::string known;
    const bool partly = !whole_done && !region && !flat && !force_focus && mostly_known(pc, known);
    auto job = std::make_shared<BgJob>();
    job->base = base;
    job->image = std::move(image);
    job->name = name;
    job->frame = ps2::frame_count();
    job->miss = true;
    job->miss_pc = pc;
    job->region = region;
    job->sparse = flat;
    job->focused = region || whole_done || partly || force_focus;
    job->quick = !job->focused && g->two_step && g->background;
    job->entries.push_back(pc);
    job->candidates = pointers_into(base, size);
    if (region) job->candidates = function_starts(std::move(job->candidates));
    if (region || partly) job->served = served_calls(job->image, base);
    g->bg_seen.insert(name);
    g->async_pcs.insert(pc);
    ++g->async_jobs;
    say("no translated code at 0x%08X (%s 0x%08X, image %s, %u KiB): the game continues during background translation%s%s%s", pc, region ? "program code at" : flat ? "loaded code at" : "window", base, name.c_str(), size / 1024,
        partly ? " (only what is missing: " : "", known.c_str(), partly ? ")" : "");
    enqueue(job);
    return false;
}

}

#endif
