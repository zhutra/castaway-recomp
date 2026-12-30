#include "crash.hpp"
#include "ps2/crash.hpp"
#include "ps2/disc.hpp"
#include "ps2/disc_bundle.hpp"
#include "ps2/hide_home.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "ps2/ee_live.hpp"
#include "ps2/iop_live.hpp"
#include "ps2/vu_live.hpp"
#include "switch_file.hpp"
#ifdef PS2_GS_PCSX2
#include "../runtime/src/gs/backend.hpp"
#include "../runtime/src/gs/pcsx2/pcsx2_gs.hpp"
#endif
#include "netplay.hpp"
#include "netplay_args.hpp"
#include "lobby.hpp"

#include "big_stack_thread.hpp"
#ifdef PS2_WINDOW
#include "window.hpp"
#endif
#ifdef PS2_PROFILE
#include "profile.hpp"
#endif

#include <functional>
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <filesystem>
#include <string>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <process.h>
#endif
#include <atomic>
#include <chrono>
#include <thread>
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#ifdef PS2_WINDOW
#include <deque>
#include <mutex>
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <timeapi.h>
#include <shellapi.h>
#else
#include <unistd.h>
#ifdef __GLIBC__
#include <execinfo.h>
#endif
#ifdef PS2_WINDOW
#include <fcntl.h>
#endif
#endif

#ifndef _WIN32
extern char **environ;
#endif

void register_generated_code();
void register_generated_vu();

namespace {

std::filesystem::path find_game_dir(const std::string &program_location, const std::string &disc_path, const std::string &explicit_dir) {
    std::error_code error;
    if (!explicit_dir.empty()) return std::filesystem::absolute(ps2::os::path(explicit_dir), error);
    const std::filesystem::path program_file = std::filesystem::absolute(ps2::os::path(program_location), error);
    std::vector<std::filesystem::path> places{program_file.parent_path(), program_file.parent_path().parent_path()};
    if (!disc_path.empty()) {
        const std::filesystem::path disc = std::filesystem::absolute(ps2::os::path(disc_path), error);
        if (!error) places.push_back(disc.parent_path());
    }
    for (const auto &place : places)
        if (std::filesystem::is_directory(place / "vu1", error) || std::filesystem::is_regular_file(place / "entries.txt", error)) return place;
    return {};
}

unsigned language_number(const std::string &text) {
    static const char *const kCodes[] = {"ja", "en", "fr", "es", "de", "it", "nl", "pt"};
    for (unsigned n = 1; n < 8; ++n)
        if (text == kCodes[n]) return n;
    const unsigned n = static_cast<unsigned>(std::strtoul(text.c_str(), nullptr, 10));
    return n >= 1 && n <= 7 ? n : 0;
}

std::string disc_serial(const std::string &path) {
    std::string name = path.substr(path.find_last_of("/\\:") + 1);
    name = name.substr(0, name.find(';'));
    if (name.size() != 11 || name[4] != '_' || name[8] != '.') return {};
    for (int i : {0, 1, 2, 3})
        if (name[i] < 'A' || name[i] > 'Z') return {};
    for (int i : {5, 6, 7, 9, 10})
        if (name[i] < '0' || name[i] > '9') return {};
    return name.substr(0, 4) + "-" + name.substr(5, 3) + name.substr(9, 2);
}

int usage() {
    std::fprintf(stderr,
                 "usage: ps2run [elf] [--arg text]... [--frames n] [--run-ahead 0|1|2] [--ntsc] [--misses file]\n"
                 "              [--disc image.iso] [--memcard card.ps2] [--pal | --ntsc] [--trace-syscalls] [--trace-io] [--trace-threads]\n"
                 "              [--trace-iop] [--trace-iop-hle] [--frames-dir dir] [--frame-every n] [--frame-at n]...\n"
                 "              [--press frame:button[+button][:frames]]... [--window] [--fullscreen]\n"
                 "              [--save-state frame:file] [--load-state file|newest] [--quick-dir dir] [--widescreen] [--widescreen-patches file] [--patches file]\n"
                 "              [--record file] [--no-record] [--replay file [--replay-continue]] [--rtc seconds] [--game-dir dir]\n"
#ifdef PS2_NETPLAY
                 "              [--netplay-host | --netplay-connect host] [--netplay-port n] [--netplay-rollback 2..8]\n"
                 "              [--netplay-lobby-advertise (wait up to 3 hours)] [--netplay-game-id id]\n"
#endif
    );
    return 2;
}

#ifdef _WIN32
bool has_std_handle(DWORD which) {
    const HANDLE h = GetStdHandle(which);
    return h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
}

void connect_stream(std::FILE *stream, DWORD which, bool console) {
    const char *target = console ? "CONOUT$" : "NUL";
    if (!std::freopen(target, "wb", stream)) std::freopen("NUL", "wb", stream);
    const wchar_t *wide_target = console ? L"CONOUT$" : L"NUL";
    HANDLE h = CreateFileW(wide_target, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) SetStdHandle(which, h);
}

void connect_output() {
    const bool need_out = !has_std_handle(STD_OUTPUT_HANDLE), need_err = !has_std_handle(STD_ERROR_HANDLE);
    if (need_out || need_err) {
        const bool console = AttachConsole(ATTACH_PARENT_PROCESS) || GetLastError() == ERROR_ACCESS_DENIED;
        if (need_out) connect_stream(stdout, STD_OUTPUT_HANDLE, console);
        if (need_err) connect_stream(stderr, STD_ERROR_HANDLE, console);
    }
    for (std::FILE *stream : {stdout, stderr}) {
        const int fd = _fileno(stream);
        if (fd >= 0) _setmode(fd, _O_BINARY);
    }
}
#endif

#ifdef PS2_WINDOW
class LogTee {
public:
    ~LogTee() { stop(); }

    bool start(const std::filesystem::path &folder) {
        if (active_) return true;
        std::error_code error;
        std::filesystem::path place = folder;
        for (int attempt = 0; attempt < 2 && !file_; ++attempt) {
            if (attempt) {
                place = std::filesystem::temp_directory_path(error) / "ps2run-logs";
                if (error) break;
            }
            std::filesystem::create_directories(place, error);
            std::vector<std::filesystem::path> old;
            for (std::filesystem::directory_iterator it(place, error), end; !error && it != end; it.increment(error)) {
                const std::string name = ps2::os::utf8(it->path().filename());
                if (name.rfind("ps2run_", 0) == 0 && name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0) old.push_back(it->path());
            }
            std::sort(old.begin(), old.end());
            for (std::size_t i = 0; i + 9 < old.size(); ++i) std::filesystem::remove(old[i], error);
            const std::time_t t = std::time(nullptr);
            std::tm local{};
#ifdef _WIN32
            localtime_s(&local, &t);
#else
            localtime_r(&t, &local);
#endif
            char stamp[32];
            std::strftime(stamp, sizeof stamp, "%Y-%m-%d_%H-%M-%S", &local);
            std::filesystem::path file = place / (std::string("ps2run_") + stamp + ".log");
            for (int n = 2; std::filesystem::exists(file, error) && n < 100; ++n) file = place / (std::string("ps2run_") + stamp + "_" + std::to_string(n) + ".log");
            path_ = ps2::os::utf8(file);
            file_ = ps2::os::open(path_, "ab");
        }
        int fds[2];
#ifdef _WIN32
        err_fd_ = _fileno(stderr);
        if (err_fd_ < 0) {
            std::freopen("NUL", "wb", stderr);
            err_fd_ = _fileno(stderr);
        }
        if (err_fd_ < 0) err_fd_ = 2;
        if (_pipe(fds, 1 << 20, _O_BINARY) != 0) return false;
        saved_ = _dup(err_fd_);
        if (saved_ < 0) saved_ = _open("NUL", _O_WRONLY | _O_BINARY);
        if (_dup2(fds[1], err_fd_) != 0) return false;
        _setmode(err_fd_, _O_BINARY);
        SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(err_fd_)));
#else
        if (pipe(fds) != 0) return false;
        saved_ = dup(2);
        if (saved_ < 0) saved_ = open("/dev/null", O_WRONLY);
        if (dup2(fds[1], 2) < 0) return false;
#endif
        read_fd_ = fds[0];
        write_fd_ = fds[1];
        homes_ = &ps2::os::home_names();
        active_ = true;
        thread_ = std::thread([this] { pump(); });
        if (!file_) std::fprintf(stderr, "[log] no log file could be made in %s or in the temporary folder: this log is not written to disk\n", ps2::os::utf8(folder).c_str());
        else if (place != folder) std::fprintf(stderr, "[log] %s cannot be written to; this log is written to %s instead\n", ps2::os::utf8(folder).c_str(), path_.c_str());
        else std::fprintf(stderr, "[log] this log is also written to %s\n", path_.c_str());
        return true;
    }

    void flush_or_write(int wait_ms, char *last, std::size_t size) {
        if (!active_) return;
        if (flush(wait_ms)) return;
        if (path_.empty() || !size) return;
        char before = 0;
        size = ps2::os::hide_home(last, size, *homes_, true, before).out;
#ifdef _WIN32
        const HANDLE h = CreateFileW(ps2::os::path(path_).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        WriteFile(h, last, static_cast<DWORD>(size), &written, nullptr);
        CloseHandle(h);
#else
        const int fd = open(path_.c_str(), O_WRONLY | O_APPEND);
        if (fd < 0) return;
        const ssize_t ignored = write(fd, last, size);
        (void)ignored;
        close(fd);
#endif
    }

    bool flush(int wait_ms) {
        if (!active_) return true;
        const std::uint64_t want = ++sent_;
        put(write_fd_, kMarker, sizeof kMarker - 1);
        for (int waited = 0; seen_.load() < want && waited < wait_ms; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return seen_.load() >= want;
    }

    void stop() {
        if (!active_) return;
        flush(500);
        active_ = false;
#ifdef _WIN32
        _dup2(saved_, err_fd_);
        _setmode(err_fd_, _O_BINARY);
        SetStdHandle(STD_ERROR_HANDLE, reinterpret_cast<HANDLE>(_get_osfhandle(err_fd_)));
        _close(write_fd_);
#else
        dup2(saved_, 2);
        close(write_fd_);
#endif
        if (thread_.joinable()) thread_.join();
#ifdef _WIN32
        _close(read_fd_);
        _close(saved_);
#else
        close(read_fd_);
        close(saved_);
#endif
        if (file_) std::fclose(file_);
        file_ = nullptr;
    }

    std::string tail(std::size_t lines) {
        std::lock_guard<std::mutex> hold(m_);
        std::string out;
        for (std::size_t i = ring_.size() > lines ? ring_.size() - lines : 0; i < ring_.size(); ++i) out += ring_[i] + "\n";
        return out + partial_;
    }

    std::string head(std::size_t lines) {
        std::lock_guard<std::mutex> hold(m_);
        std::string out;
        for (std::size_t i = 0; i < head_.size() && i < lines; ++i) out += head_[i] + "\n";
        return out;
    }

private:
    static constexpr char kMarker[] = "\x1e<ps2run-log-flush>\x1e\n";
    static constexpr std::size_t kRingLines = 600, kHeadLines = 100;
    static constexpr std::size_t kFileLimit = 64u << 20;

    static void put(int fd, const char *data, std::size_t size) {
        while (size) {
#ifdef _WIN32
            const int n = _write(fd, data, static_cast<unsigned>(std::min<std::size_t>(size, 1u << 20)));
#else
            const ssize_t n = write(fd, data, size);
#endif
            if (n <= 0) return;
            data += n;
            size -= static_cast<std::size_t>(n);
        }
    }

    void pump() {
        ps2::crash::enter_thread(ps2::crash::Thread::Log);
        char buffer[8192];
        ps2::crash::test_here("tee");
        for (;;) {
#ifdef _WIN32
            const int n = _read(read_fd_, buffer, sizeof buffer);
#else
            const ssize_t n = read(read_fd_, buffer, sizeof buffer);
#endif
            if (n <= 0) {
                take({}, true);
                return;
            }
            std::string_view chunk(buffer, static_cast<std::size_t>(n));
            for (;;) {
                const std::size_t at = chunk.find(kMarker);
                const std::string_view part = at == std::string_view::npos ? chunk : chunk.substr(0, at);
                if (!part.empty()) take(part, false);
                if (at == std::string_view::npos) break;
                chunk.remove_prefix(at + sizeof kMarker - 1);
                take({}, true);
                ++seen_;
            }
        }
    }

    void take(std::string_view part, bool final) {
        if (held_.empty() && (!homes_ || homes_->count == 0)) {
            if (!part.empty()) record(part);
            return;
        }
        held_.append(part);
        if (held_.empty()) return;
        const ps2::os::Hidden r = ps2::os::hide_home(held_.data(), held_.size(), *homes_, final, prev_);
        if (r.out) record(std::string_view(held_.data(), r.out));
        held_.erase(0, r.used);
    }

    void record(std::string_view part) {
        put(saved_, part.data(), part.size());
        std::lock_guard<std::mutex> hold(m_);
        if (file_ && written_ < kFileLimit) {
            std::fwrite(part.data(), 1, part.size(), file_);
            std::fflush(file_);
            written_ += part.size();
            if (written_ >= kFileLimit) std::fputs("\n[log] this file reached 64 MB and stops here\n", file_);
        }
        for (const char c : part) {
            if (c != '\n') {
                if (partial_.size() < 4000) partial_ += c;
                continue;
            }
            if (!partial_.empty() && partial_.back() == '\r') partial_.pop_back();
            if (head_.size() < kHeadLines) head_.push_back(partial_);
            ring_.push_back(std::move(partial_));
            partial_.clear();
            if (ring_.size() > kRingLines) ring_.pop_front();
        }
    }

    bool active_ = false;
    int read_fd_ = -1, write_fd_ = -1, saved_ = -1, err_fd_ = 2;
    std::FILE *file_ = nullptr;
    std::string path_;
    const ps2::os::HomeNames *homes_ = nullptr;
    std::string held_;
    char prev_ = 0;
    std::thread thread_;
    std::mutex m_;
    std::atomic<std::uint64_t> sent_{0}, seen_{0};
    std::uint64_t written_ = 0;
    std::deque<std::string> ring_;
    std::vector<std::string> head_;
    std::string partial_;
};

LogTee g_log;
#endif

int crash_card_line(char *line, std::size_t size) {
    const char *where = nullptr;
    int length = 0;
    switch (ps2::save_memory_card_after_crash(&where)) {
    case 1:
        length = std::snprintf(line, size, "[mc] the card changed less than a second before the crash; that newest card is kept in %s (the card file keeps the last card written normally)\n", where);
        break;
    case 2: length = std::snprintf(line, size, "[mc] the card was being changed when the program crashed; the card file keeps the last card written normally\n"); break;
    case 3: length = std::snprintf(line, size, "[mc] the card changed before the crash, but no copy could be written; the card file keeps the last card written normally\n"); break;
    default: break;
    }
    return length < 0 ? 0 : std::min<int>(length, static_cast<int>(size) - 1);
}

#ifdef _WIN32
BOOL WINAPI on_console_event(DWORD) {
    ps2::flush_memory_card(true);
    return FALSE;
}
#else
int g_card_wake[2] = {-1, -1};
std::atomic<int> g_card_done{0};

void card_helper() {
    char what = 0;
    for (;;) {
        const ssize_t got = read(g_card_wake[0], &what, 1);
        if (got == 1) break;
        if (got < 0 && errno == EINTR) continue;
        return;
    }
    if (what == 'h') ps2::flush_memory_card(true);
    else {
        char line[640];
        const int length = crash_card_line(line, sizeof line);
        if (length > 0) {
            ssize_t ignored = write(2, line, static_cast<std::size_t>(length));
            (void)ignored;
        }
    }
    g_card_done.store(1);
}

void start_card_helper() {
    if (pipe(g_card_wake) == 0) std::thread(card_helper).detach();
    else g_card_wake[0] = g_card_wake[1] = -1;
}
#endif

void after_crash([[maybe_unused]] bool crashed, [[maybe_unused]] const char *report, [[maybe_unused]] std::size_t size) {
    static char all[8192 + 640];
    std::size_t length = 0;
#ifdef _WIN32
    char card[640];
    const int card_length = crash_card_line(card, sizeof card);
    if (card_length > 0) {
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), card, static_cast<DWORD>(card_length), &written, nullptr);
    }
#else
    const char what = crashed ? 'c' : 'h';
    if (g_card_wake[1] >= 0 && write(g_card_wake[1], &what, 1) == 1)
        for (int i = 0; i < 1000 && !g_card_done.load(); ++i) {
            struct timespec pause = {0, 10 * 1000 * 1000};
            nanosleep(&pause, nullptr);
        }
    const int card_length = 0;
    const char *card = "";
#endif
#ifdef PS2_WINDOW
    length = std::min(size, sizeof all - 640);
    std::memcpy(all, report, length);
    if (card_length > 0) {
        std::memcpy(all + length, card, static_cast<std::size_t>(card_length));
        length += static_cast<std::size_t>(card_length);
    }
    g_log.flush_or_write(1500, all, length);
#else
    (void)all, (void)length, (void)card;
#endif
}

}

static void while_window_open([[maybe_unused]] bool window, const std::function<void()> &work) {
#ifdef PS2_WINDOW
    if (window) return while_window_answers(work);
#endif
    work();
}

static void log_machine() {
    std::string name = "unknown processor";
#if defined(__x86_64__) || defined(__i386__)
    unsigned int regs[12] = {};
    if (__get_cpuid_max(0x80000000u, nullptr) >= 0x80000004u) {
        for (unsigned int i = 0; i < 3; ++i) __cpuid(0x80000002u + i, regs[i * 4], regs[i * 4 + 1], regs[i * 4 + 2], regs[i * 4 + 3]);
        name.assign(reinterpret_cast<const char *>(regs), 48);
        name.resize(std::strlen(name.c_str()));
        const auto first = name.find_first_not_of(' ');
        name = first == std::string::npos ? std::string("unknown processor") : name.substr(first);
    }
#endif
    char detail[160] = "";
    const unsigned int logical = std::thread::hardware_concurrency();
#ifdef _WIN32
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    std::vector<unsigned char> buffer(bytes);
    int cores = 0, best = -1, fast = 0;
    std::vector<int> classes;
    if (bytes && GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &bytes)) {
        for (DWORD at = 0; at < bytes;) {
            const auto *info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buffer.data() + at);
            if (info->Size == 0) break;
            ++cores;
            classes.push_back(info->Processor.EfficiencyClass);
            best = std::max<int>(best, info->Processor.EfficiencyClass);
            at += info->Size;
        }
        for (const int c : classes) fast += c == best;
    }
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    const double gigabytes = GlobalMemoryStatusEx(&memory) ? static_cast<double>(memory.ullTotalPhys) / (1024.0 * 1024.0 * 1024.0) : 0.0;
    if (cores > 0 && fast < cores) std::snprintf(detail, sizeof detail, "%d cores (%d fast, %d small), %u logical processors", cores, fast, cores - fast, logical);
    else if (cores > 0) std::snprintf(detail, sizeof detail, "%d cores, %u logical processors", cores, logical);
    else std::snprintf(detail, sizeof detail, "%u logical processors", logical);
    if (gigabytes > 0.0) std::snprintf(detail + std::strlen(detail), sizeof detail - std::strlen(detail), ", %.0f GB RAM", gigabytes);
#else
    std::snprintf(detail, sizeof detail, "%u logical processors", logical);
#endif
    std::fprintf(stderr, "[cpu] %s: %s\n", name.c_str(), detail);
}

static std::string short_path(const std::string &text) {
    const auto separator = [](char c) { return c == '/' || c == '\\'; };
    const auto first_separator = std::find_if(text.begin(), text.end(), separator);
    if (first_separator == text.end()) return text;
    std::size_t keep = 0;
    while (keep < text.size() && text[keep] >= '0' && text[keep] <= '9') ++keep;
    keep = keep && keep < text.size() && text[keep] == ':' ? keep + 1 : 0;
    std::string rest = text.substr(keep);
    while (rest.size() > 1 && separator(rest.back())) rest.pop_back();
    const auto cut = std::find_if(rest.rbegin(), rest.rend(), separator);
    std::string last = cut == rest.rend() ? rest : std::string(cut.base(), rest.end());
    if (last.empty()) last = rest;
    std::string user = ps2::os::env("USERNAME");
    if (user.empty()) user = ps2::os::env("USER");
    if (!user.empty() && user.size() == last.size() &&
        std::equal(user.begin(), user.end(), last.begin(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); }))
        last = "<user>";
    return text.substr(0, keep) + last;
}

static std::string for_log(std::string text) {
    if (text.size() > 100) text = text.substr(0, 100) + "...";
    return text.empty() || text.find_first_of(" \t") != std::string::npos ? "\"" + text + "\"" : text;
}

static std::vector<std::pair<std::string, std::string>> ps2_environment() {
    std::vector<std::pair<std::string, std::string>> found;
    const auto add = [&found](const std::string &entry) {
        const std::size_t equals = entry.find('=');
        if (equals == std::string::npos || equals <= 4) return;
        for (std::size_t i = 0; i < 4; ++i) {
            const char c = entry[i];
#ifdef _WIN32
            if (std::toupper(static_cast<unsigned char>(c)) != "PS2_"[i]) return;
#else
            if (c != "PS2_"[i]) return;
#endif
        }
        found.emplace_back(entry.substr(0, equals), entry.substr(equals + 1));
    };
#ifdef _WIN32
    if (wchar_t *block = GetEnvironmentStringsW()) {
        for (const wchar_t *at = block; *at; at += std::wcslen(at) + 1) add(ps2::os::utf8(at));
        FreeEnvironmentStringsW(block);
    }
#else
    for (char **at = environ; at && *at; ++at) add(*at);
#endif
    std::sort(found.begin(), found.end());
    return found;
}

static std::vector<std::string> g_switch_lines;

[[maybe_unused]] static void apply_switch_file() {
    std::filesystem::path file = ps2::os::path(ps2::quick_folder(switch_file::kName));
    if (file.empty()) return;
    std::string shown = switch_file::kName;
    std::error_code error;
    if (!std::filesystem::is_regular_file(file, error)) {
        std::filesystem::path doubled = file;
        doubled += ".txt";
        if (!std::filesystem::is_regular_file(doubled, error)) return;
        file = doubled;
        shown += ".txt";
    }
    std::string text;
    std::FILE *f = ps2::os::open(ps2::os::utf8(file), "rb");
    if (!f) {
        g_switch_lines.push_back("[switches] could not read " + shown);
        return;
    }
    char buffer[4096];
    for (std::size_t got; text.size() < (1u << 16) && (got = std::fread(buffer, 1, sizeof buffer, f)) > 0;) text.append(buffer, got);
    std::fclose(f);
    const switch_file::Parsed parsed = switch_file::parse(text);
    std::string taken, ignored;
    const auto add = [](std::string &list, const std::string &item) { list += (list.empty() ? "" : "; ") + item; };
    for (const auto &[name, value] : parsed.switches) {
        if (!ps2::os::env(name.c_str()).empty()) add(ignored, name + " (also set outside the file: that one counts)");
        else if (!ps2::os::set_env(name.c_str(), value)) add(ignored, name + " (the system refused it)");
        else taken += (taken.empty() ? "" : " ") + name + "=" + for_log(short_path(value));
    }
    for (const std::string &note : parsed.ignored) add(ignored, note);
    g_switch_lines.push_back(taken.empty() ? "[switches] " + shown + " sets no switch" : "[switches] from " + shown + ": " + taken);
    if (!ignored.empty()) g_switch_lines.push_back("[switches] ignored in " + shown + ": " + ignored);
}

static void log_start_lines(int argc, char **argv) {
    std::string line;
    for (int i = 0; i < argc; ++i) line += (i ? " " : "") + for_log(short_path(argv[i]));
    std::fprintf(stderr, "[run] started with: %s\n", line.c_str());
    for (const std::string &switches : g_switch_lines) std::fprintf(stderr, "%s\n", switches.c_str());
    line.clear();
    for (const auto &[name, value] : ps2_environment()) line += (line.empty() ? "" : " ") + name + "=" + for_log(short_path(value));
    if (line.empty()) std::fprintf(stderr, "[env] no PS2_ variable is set\n");
    else std::fprintf(stderr, "[env] PS2_ variables set: %s\n", line.c_str());
}

static int run_threads_headless(const std::function<int()> &emulate) {
    ps2::init_graphics();
    ps2::g_options.on_vblank = [] { ps2::post_present(); };
    const std::string pictures = ps2::g_options.frames_dir;
    ps2::g_options.frames_dir.clear();
    ps2::g_options.sync_pictures = true;
    ps2::start_render_thread();
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
    std::atomic<bool> done{false};
    int result = 0;
    ps2::host::BigStackThread emulation([&] {
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    });
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> none, save = [&](const std::uint32_t *rgba, std::uint32_t width, std::uint32_t height) {
        if (!ps2::frame_capture_requested(ps2::picture_frame())) return;
        char name[48];
        std::snprintf(name, sizeof name, "/frame_%05u.ppm", ps2::picture_frame());
        if (std::FILE *f = ps2::os::open(pictures + name, "wb")) {
            std::fprintf(f, "P6\n%u %u\n255\n", width, height);
            for (std::uint32_t i = 0; i < width * height; ++i) {
                const std::uint8_t px[3] = {static_cast<std::uint8_t>(rgba[i]), static_cast<std::uint8_t>(rgba[i] >> 8), static_cast<std::uint8_t>(rgba[i] >> 16)};
                std::fwrite(px, 1, 3, f);
            }
            std::fclose(f);
        }
    };
    while (!done.load())
        if (ps2::render_pending(false, pictures.empty() ? none : save, nullptr, 8.0) == ps2::Rendered::idle) ps2::wait_render_work(4);
    emulation.join();
#ifdef PS2_GS_PCSX2
    ps2::gs::close_backend();
#endif
    std::fflush(nullptr);
    std::_Exit(result);
}

extern "C" const int ps2run_compiled_for_avx2, ps2run_compiled_for_fma;
#ifdef __AVX2__
const int ps2run_compiled_for_avx2 = 1;
#else
const int ps2run_compiled_for_avx2 = 0;
#endif
#ifdef __FMA__
const int ps2run_compiled_for_fma = 1;
#else
const int ps2run_compiled_for_fma = 0;
#endif

#ifdef _WIN32
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

int main(int argc, char **argv) {
#ifdef _WIN32
    ps2::host::reserve_crash_stack();
#endif
    crash::install(after_crash);
#ifndef _WIN32
    start_card_helper();
#endif
    ps2::crash::enter_thread(ps2::crash::Thread::Main);
#ifdef PS2_GS_PCSX2
    ps2::gs::offer(ps2::gs::pcsx2::backend());
#endif
#ifdef _WIN32
    timeBeginPeriod(1);
    connect_output();
    std::vector<std::string> utf8_args;
    std::vector<char *> utf8_argv;
    int wide_argc = 0;
    if (wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &wide_argc)) {
        for (int i = 0; i < wide_argc; ++i) utf8_args.push_back(ps2::os::utf8(wide[i]));
        LocalFree(wide);
        for (std::string &a : utf8_args) utf8_argv.push_back(a.data());
        utf8_argv.push_back(nullptr);
        argc = wide_argc;
        argv = utf8_argv.data();
    }
#endif
    ps2::disc::SelfBundleInfo bundle_info;
    const bool use_self_bundle = (argc < 2 || argv[1][0] == '-') && ps2::disc::detect_self_bundle(&bundle_info);
    if ((argc < 2 || argv[1][0] == '-') && !use_self_bundle && !ps2::disc::bundle_problem().empty()) {
        const std::string problem = ps2::disc::bundle_problem();
#ifdef _WIN32
        if (argc < 2) {
            const std::wstring text = ps2::os::path(problem).wstring();
            MessageBoxW(nullptr, text.c_str(), L"The game cannot start", MB_OK | MB_ICONERROR);
        }
#endif
        return 1;
    }
    if (argc < 2 && !use_self_bundle) return usage();
    const bool from_disc = use_self_bundle || argv[1][0] == '-';
    std::string program = from_disc ? std::string() : argv[1];
    if (use_self_bundle) {
        const std::string saves_dir = ps2::disc::bundle_writable_data_dir();
        ps2::g_options.disc_path = ps2::disc::kBundleSentinel;
        if (!saves_dir.empty()) {
            ps2::g_options.memcard_path = saves_dir + "/memcard.ps2";
            ps2::g_options.quick_dir = saves_dir;
        }
    }
    std::vector<std::uint8_t> disc_elf;
#ifdef PS2_WINDOW
    {
        bool window_run = false;
        bool has_max_frames = false;
        std::string early_disc, early_game_dir;
        for (int i = from_disc ? 1 : 2; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--window" || a == "--fullscreen") window_run = true;
            else if (a == "--frames" && i + 1 < argc) { has_max_frames = true; ++i; }
            else if (a == "--memcard" && i + 1 < argc) ps2::g_options.memcard_path = argv[++i];
            else if (a == "--quick-dir" && i + 1 < argc) ps2::g_options.quick_dir = argv[++i];
            else if (a == "--disc" && i + 1 < argc) early_disc = argv[++i];
            else if (a == "--game-dir" && i + 1 < argc) early_game_dir = argv[++i];
        }
        if (use_self_bundle && !has_max_frames) window_run = true;
        if (!from_disc) ps2::g_options.program_path = argv[1];
        ps2::g_options.game_dir = use_self_bundle ? ps2::g_options.quick_dir
                                                  : ps2::os::utf8(find_game_dir(from_disc ? early_disc : argv[1], early_disc, early_game_dir).lexically_normal());
        apply_switch_file();
        ps2::crash::test_parse(ps2::os::env("PS2_CRASH_TEST").c_str());
        if (ps2::os::env("PS2_LOG_COPY") == "1") window_run = true;
        if (window_run && ps2::os::env("PS2_NO_LOG_COPY").empty() && g_log.start(ps2::os::path(ps2::quick_folder("logs")))) {
            ps2::g_options.recent_log = [](std::size_t lines) { return g_log.tail(lines); };
            ps2::g_options.first_log = [](std::size_t lines) { return g_log.head(lines); };
            ps2::g_options.on_exit = [] { g_log.stop(); };
            ps2::os::at_exit([] { g_log.stop(); });
        }
    }
#else
    ps2::crash::test_parse(ps2::os::env("PS2_CRASH_TEST").c_str());
#endif
    log_start_lines(argc, argv);
    ps2::read_switches();
    ps2::crash::test_here("main");
#ifdef _WIN32
    SetConsoleCtrlHandler(on_console_event, TRUE);
#endif
#ifdef _WIN32
    ps2::os::at_exit([] { timeEndPeriod(1); ps2::flush_memory_card(); });
#else
    ps2::os::at_exit([] { ps2::flush_memory_card(); });
#endif
    std::vector<std::string> args{from_disc ? std::string() : std::string(argv[1])};
    [[maybe_unused]] bool window = false, fullscreen = false;
    std::string load_path, given_game_dir;
    bool no_record = false, patches_given = false;
    bool netplay_host = false;
    std::string netplay_connect;
    std::uint16_t netplay_port = 28960;
    bool netplay_port_set = false;
    std::uint32_t netplay_rollback = 8;
    bool netplay_lobby_advertise = false;
    std::string netplay_game_id;
    ps2::g_options.disc_program = from_disc;
    for (int i = 0; i < argc; ++i) {
        const std::string a = argv[i];
        ps2::g_options.command_line += (i ? " " : "") + (a.find_first_of(" \t") == std::string::npos ? a : "\"" + a + "\"");
    }
    for (int i = from_disc ? 1 : 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--arg" && i + 1 < argc) args.push_back(argv[++i]);
        else if (a == "--run-ahead" && i + 1 < argc) {
            const std::string depth = argv[++i];
            if (depth != "0" && depth != "1" && depth != "2") {
                std::fprintf(stderr, "--run-ahead expects 0, 1 or 2 frames\n");
                return 1;
            }
            ps2::g_options.run_ahead = depth[0] - '0';
        }
        else if (a == "--frames" && i + 1 < argc) ps2::g_options.max_frames = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--ntsc" || a == "--pal") {
            ps2::g_options.pal = a == "--pal";
            ps2::g_options.rate_forced = true;
        }
        else if (a == "--misses" && i + 1 < argc) ps2::g_options.misses_path = argv[++i];
        else if (a == "--trace-syscalls") ps2::g_options.trace_syscalls = true;
        else if (a == "--widescreen") ps2::g_options.widescreen = true;
        else if (a == "--language" && i + 1 < argc) {
            ps2::g_options.language = language_number(argv[++i]);
            if (!ps2::g_options.language) return usage();
        }
        else if (a == "--patches" && i + 1 < argc) {
            if (!ps2::load_patches(argv[++i])) return usage();
            patches_given = true;
        }
        else if (a == "--widescreen-patches" && i + 1 < argc) {
            if (!ps2::load_widescreen_patches(argv[++i])) return usage();
        }
        else if (a == "--trace-io") ps2::g_options.trace_io = true;
        else if (a == "--trace-threads") ps2::g_options.trace_threads = true;
        else if (a == "--disc" && i + 1 < argc) ps2::g_options.disc_path = argv[++i];
        else if (a == "--game-dir" && i + 1 < argc) given_game_dir = argv[++i];
        else if (a == "--memcard" && i + 1 < argc) ps2::g_options.memcard_path = argv[++i];
        else if (a == "--trace-iop") ps2::g_options.trace_iop_modules = true;
        else if (a == "--trace-iop-hle") ps2::g_options.trace_iop_hle = true;
        else if (a == "--frames-dir" && i + 1 < argc) ps2::g_options.frames_dir = argv[++i];
        else if (a == "--frame-at" && i + 1 < argc) ps2::g_options.frame_capture_frames.push_back(std::strtoull(argv[++i], nullptr, 10));
        else if (a == "--press" && i + 1 < argc) {
            ps2::Press press;
            if (!ps2::parse_press(argv[++i], press)) return usage();
            ps2::g_options.presses.push_back(press);
        }
        else if (a == "--axis" && i + 1 < argc) {
            ps2::AxisPress press;
            if (!ps2::parse_axis(argv[++i], press)) return usage();
            ps2::g_options.axis_presses.push_back(press);
        }
#ifdef PS2_WINDOW
        else if (a == "--window") window = true;
        else if (a == "--fullscreen") window = fullscreen = true;
#endif
        else if (a == "--frame-every" && i + 1 < argc) ps2::g_options.frame_every = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--save-state" && i + 1 < argc) {
            const std::string spec = argv[++i];
            const auto colon = spec.find(':');
            if (colon == std::string::npos) return usage();
            ps2::g_options.save_state_frame = std::strtoull(spec.substr(0, colon).c_str(), nullptr, 10);
            ps2::g_options.save_state_path = spec.substr(colon + 1);
        }
        else if (a == "--load-state" && i + 1 < argc) load_path = argv[++i];
        else if (a == "--record" && i + 1 < argc) ps2::g_options.record_path = argv[++i];
        else if (a == "--no-record") no_record = true;
        else if (a == "--replay" && i + 1 < argc) ps2::g_options.replay_path = argv[++i];
        else if (a == "--replay-continue") ps2::g_options.replay_continue = true;
        else if (a == "--netplay-host") netplay_host = true;
        else if (a == "--netplay-connect" && i + 1 < argc) netplay_connect = argv[++i];
        else if (a == "--netplay-lobby-advertise") netplay_lobby_advertise = true;
        else if (a == "--netplay-game-id" && i + 1 < argc) netplay_game_id = argv[++i];
        else if (a == "--netplay-port" && i + 1 < argc) {
            const unsigned long value = std::strtoul(argv[++i], nullptr, 10);
            if (value == 0 || value > 65535) return usage();
            netplay_port = static_cast<std::uint16_t>(value);
            netplay_port_set = true;
        }
        else if (a == "--netplay-rollback" && i + 1 < argc) {
            const unsigned long value = std::strtoul(argv[++i], nullptr, 10);
            if (value < 2 || value > 8) return usage();
            netplay_rollback = static_cast<std::uint32_t>(value);
        }
        else if (a == "--rtc" && i + 1 < argc) ps2::g_options.rtc_epoch = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--quick-dir" && i + 1 < argc) ps2::g_options.quick_dir = argv[++i];
        else return usage();
    }
    if (netplay_host && !netplay_connect.empty()) {
        std::fprintf(stderr, "[netplay] choose either --netplay-host or --netplay-connect, not both\n");
        return usage();
    }
    const bool netplay_requested = netplay_host || !netplay_connect.empty();
#ifndef PS2_NETPLAY
    if (netplay_requested || netplay_lobby_advertise) {
        std::fprintf(stderr, "Rebuild with -DPS2_NETPLAY=ON to use netplay.\n");
        return 2;
    }
#endif
    if (netplay_lobby_advertise && !netplay_host) {
        std::fprintf(stderr, "[netplay] --netplay-lobby-advertise requires --netplay-host\n");
        return usage();
    }
    if (netplay_requested) {
        if (ps2::g_options.run_ahead) {
            std::fprintf(stderr, "[netplay] --run-ahead cannot be combined with netplay\n");
            return usage();
        }
        if (!window) {
            std::fprintf(stderr, "[netplay] rollback netplay currently requires --window for real-time pacing and controller input\n");
            return usage();
        }
        if (!ps2::g_options.replay_path.empty() || !ps2::g_options.record_path.empty() || !ps2::g_options.presses.empty() ||
            !ps2::g_options.axis_presses.empty() || ps2::g_options.save_state_frame) {
            std::fprintf(stderr, "[netplay] --record, --replay, scripted input, and --save-state cannot be combined with netplay\n");
            return usage();
        }
        const std::size_t colon = netplay_connect.rfind(':');
        if (colon != std::string::npos && colon + 1 < netplay_connect.size()) {
            const std::string port_text = netplay_connect.substr(colon + 1);
            const bool numeric = std::all_of(port_text.begin(), port_text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
            if (numeric) {
                const unsigned long value = std::strtoul(port_text.c_str(), nullptr, 10);
                if (value == 0 || value > 65535) return usage();
                if (!netplay_port_set) netplay_port = static_cast<std::uint16_t>(value);
                netplay_connect.resize(colon);
            }
        }
    }
    ps2::g_options.netplay_enabled = netplay_requested;
    ps2::g_options.netplay_rollback_frames = netplay_rollback;
    ps2::g_options.netplay_port = netplay_port;
    ps2::g_options.netplay_lobby_advertise = netplay_lobby_advertise;
    ps2::g_options.widescreen_built = ps2::g_options.widescreen && patches_given && ps2::g_options.wide_patches.empty();
    if (ps2::g_options.widescreen_built) std::fprintf(stderr, "[wide] the 16:9 picture comes with this game's patches: the widescreen switch is off\n");
#ifdef PS2_WINDOW
    if (use_self_bundle && !window && ps2::g_options.max_frames == 0) window = true;
#endif
    std::sort(ps2::g_options.frame_capture_frames.begin(), ps2::g_options.frame_capture_frames.end());
    ps2::g_options.frame_capture_frames.erase(
        std::unique(ps2::g_options.frame_capture_frames.begin(), ps2::g_options.frame_capture_frames.end()),
        ps2::g_options.frame_capture_frames.end());

    std::string program_location = program;
    if (from_disc) {
        if (ps2::g_options.disc_path.empty()) return usage();
        if (!ps2::disc::open(ps2::g_options.disc_path)) {
            std::fprintf(stderr, "[elf] cannot open disc image %s\n", ps2::g_options.disc_path.c_str());
            return 1;
        }
        std::string why;
        if (!ps2::disc::read_boot_elf(program, disc_elf, why)) {
            std::fprintf(stderr, "[elf] %s\n", why.c_str());
            return 1;
        }
        args[0] = program;
        std::string name = program;
        std::replace(name.begin(), name.end(), '\\', '/');
        name = name.substr(name.find_last_of("/:") + 1);
        name = name.substr(0, name.find(';'));
        program_location = use_self_bundle ? bundle_info.exe_path
                                           : ps2::os::utf8(ps2::os::path(ps2::g_options.disc_path).parent_path() / ps2::os::path(name));
        std::fprintf(stderr, "[elf] read %s from disc (%zu bytes)\n", program.c_str(), disc_elf.size());
    }
    ps2::g_options.program_path = program_location;
    if (netplay_game_id.empty()) {
        netplay_game_id = disc_serial(program_location);
        if (netplay_game_id.empty()) {
            std::string base = ps2::os::utf8(ps2::os::path(program_location).filename());
            const std::size_t dot = base.find_last_of('.');
            if (dot != std::string::npos) base.resize(dot);
            for (char &c : base) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) c = '_';
            netplay_game_id = base.empty() ? "ps2-custom-game" : "custom-" + base;
        }
    }
    ps2::g_options.netplay_game_id = netplay_game_id;

    std::error_code error;
    const std::filesystem::path program_file = std::filesystem::absolute(ps2::os::path(program_location), error);
    std::filesystem::path game_dir;
    if (!given_game_dir.empty()) {
        game_dir = std::filesystem::absolute(ps2::os::path(given_game_dir), error);
        if (error || !std::filesystem::is_directory(game_dir, error)) {
            std::fprintf(stderr, "[game] not a directory: %s\n", given_game_dir.c_str());
            return 1;
        }
    } else if (use_self_bundle) {
        game_dir = ps2::os::path(ps2::g_options.quick_dir);
    } else {
        game_dir = find_game_dir(program_location, ps2::g_options.disc_path, {});
    }
    game_dir = game_dir.lexically_normal();
    ps2::g_options.game_dir = ps2::os::utf8(game_dir);
    const std::filesystem::path data_dir = game_dir.empty() ? program_file.parent_path() : game_dir;

#ifdef PS2_WINDOW
#ifdef PS2_NETPLAY
    if (window && !netplay_requested) {
        const std::vector<std::string> original_args(argv, argv + argc);
        ps2::g_options.netplay_relaunch = [original_args, netplay_game_id, netplay_rollback](bool as_host, const std::string &address, std::uint16_t port, std::string &why) -> bool {
            if (ps2::g_options.run_ahead) {
                why = "Disable run-ahead before starting netplay.";
                return false;
            }
            std::vector<std::string> child_args;
            child_args.reserve(original_args.size() + 8);
            for (std::size_t i = 0; i < original_args.size(); ++i) {
                const std::string &arg = original_args[i];
                if (arg == "--netplay-host" || arg == "--netplay-lobby-advertise") continue;
                if (arg == "--netplay-connect" || arg == "--netplay-port" || arg == "--netplay-rollback" || arg == "--netplay-game-id") {
                    if (i + 1 < original_args.size()) ++i;
                    continue;
                }
                child_args.push_back(arg);
            }
            if (child_args.empty()) { why = "The original runner command line is unavailable."; return false; }
            if (as_host) {
                child_args.push_back("--netplay-host");
                child_args.push_back("--netplay-lobby-advertise");
            } else {
                child_args.push_back("--netplay-connect");
                child_args.push_back(address);
            }
            child_args.push_back("--netplay-port");
            child_args.push_back(std::to_string(port));
            child_args.push_back("--netplay-game-id");
            child_args.push_back(netplay_game_id);
            child_args.push_back("--netplay-rollback");
            child_args.push_back(std::to_string(netplay_rollback));
#ifdef _WIN32
            std::vector<std::wstring> wide_storage;
            wide_storage.reserve(child_args.size());
            const auto executable = ps2::os::path(child_args.front()).wstring();
            for (const auto &arg : child_args)
                wide_storage.push_back(ps2::host::quote_windows_arg(ps2::os::path(arg).wstring()));
            std::vector<const wchar_t *> wide_argv;
            wide_argv.reserve(wide_storage.size() + 1);
            for (const std::wstring &arg : wide_storage) wide_argv.push_back(arg.c_str());
            wide_argv.push_back(nullptr);
            g_log.stop();
            std::fflush(nullptr);
            _wexecv(executable.c_str(), wide_argv.data());
            why = "Windows could not restart the netplay runner in-place: " + std::string(std::strerror(errno));
            g_log.start(ps2::os::path(ps2::quick_folder("logs")));
            return false;
#else
            std::vector<char *> native_argv;
            native_argv.reserve(child_args.size() + 1);
            for (std::string &arg : child_args) native_argv.push_back(arg.data());
            native_argv.push_back(nullptr);
            g_log.stop();
            std::fflush(nullptr);
#if defined(__linux__)
            std::error_code executable_error;
            const std::filesystem::path runner_executable = std::filesystem::read_symlink("/proc/self/exe", executable_error);
            if (!executable_error && !runner_executable.empty())
                execv(runner_executable.c_str(), native_argv.data());
            else
                execvp(native_argv[0], native_argv.data());
#else
            execvp(native_argv[0], native_argv.data());
#endif
            why = "Could not restart the netplay runner in-place: " + std::string(std::strerror(errno));
            g_log.start(ps2::os::path(ps2::quick_folder("logs")));
            return false;
#endif
        };
    }
#endif
    if (window) {
        for (int unit : {1, 0}) {
            const char *setting = unit ? "PS2_VU_RECORD" : "PS2_VU0_RECORD";
            if (!ps2::os::env(setting).empty()) continue;
            const std::filesystem::path directory = (data_dir / (unit ? "vu1" : "vu0")).lexically_normal();
            if (std::filesystem::is_directory(directory, error) && ps2::os::set_env(setting, ps2::os::utf8(directory)))
                std::fprintf(stderr, "[vu%d] recording vector programs that are not compiled yet into %s\n", unit, ps2::os::env(setting).c_str());
        }
    }
    if (window && ps2::g_options.memcard_path.empty()) {
        if (game_dir.empty())
            std::fprintf(stderr, "[mc] no memory card in slot 1, so the game cannot save: start it with --memcard <file>.ps2 (a new file is made)\n");
        else
            std::fprintf(stderr, "[mc] no memory card in slot 1, so the game cannot save: start it with --memcard %s (the app's card for this game; a new file is made)\n",
                         ps2::os::utf8((game_dir / (ps2::os::utf8(game_dir.filename()) + ".ps2")).lexically_normal()).c_str());
    }
#ifdef PS2_GS_PCSX2
    {
        std::string serial = disc_serial(program_location);
        if (serial.empty()) serial = disc_serial(program);
        if (serial.empty()) {
            std::string boot, why;
            std::vector<std::uint8_t> elf;
            const bool open = ps2::disc::is_open() || (!ps2::g_options.disc_path.empty() && ps2::disc::open(ps2::g_options.disc_path));
            if (open && ps2::disc::read_boot_elf(boot, elf, why)) serial = disc_serial(boot);
        }
        ps2::gs::pcsx2::set_game(serial, 0, "");
    }
#endif
    if (window && ps2::os::env("PS2_WINDOW_TITLE").empty())
        if (const std::string serial = disc_serial(program_location); !serial.empty()) ps2::os::set_env("PS2_WINDOW_TITLE", serial);
    if (window && !open_window(fullscreen)) return 1;
    if (window) ps2::crash::enter_thread(ps2::crash::Thread::Gpu);
#endif
    {
        const std::string setting = ps2::os::env("PS2_VU_LIVE");
        if (setting != "0" && setting != "off" && (window || !setting.empty() || use_self_bundle)) {
            std::string cache = setting == "1" || setting == "on" ? std::string() : setting;
            if (cache.empty() && use_self_bundle) cache = ps2::disc::ensure_bundle_live_cache("vu1-live");
            if (cache.empty()) cache = ps2::os::utf8(data_dir / "vu1-live");
            while_window_open(window, [&] { ps2::vu::live::start(cache); });
        }
    }
    {
        const std::string setting = ps2::os::env("PS2_IOP_LIVE");
        if (setting != "0" && setting != "off" && (window || !setting.empty() || use_self_bundle)) {
            std::string cache = setting == "1" || setting == "on" ? std::string() : setting;
            if (cache.empty() && use_self_bundle) cache = ps2::disc::ensure_bundle_live_cache("iop-live");
            if (cache.empty()) cache = ps2::os::utf8(data_dir / "iop-live");
            while_window_open(window, [&] { ps2::iop::live::start(cache); });
        }
    }
    register_generated_code();
    if (ps2::g_has_switched_code) std::fprintf(stderr, "[video] frame rate %d\n", ps2::switched_code() ? 60 : 30);
    register_generated_vu();
    {
        const std::string setting = ps2::os::env("PS2_EE_LIVE");
        if (setting != "0" && setting != "off" && (window || !setting.empty() || use_self_bundle)) {
            std::string cache = setting.empty() || setting == "1" || setting == "on" ? ps2::os::utf8(data_dir / "ee-live") : setting;
            if (use_self_bundle && (setting.empty() || setting == "1" || setting == "on")) {
                const std::string packed = ps2::disc::ensure_bundle_live_cache("ee-live");
                if (!packed.empty()) cache = packed;
            }
            while_window_open(window, [&] {
                if (use_self_bundle) ps2::ee::live::start(disc_elf, cache, std::string());
                else if (from_disc) ps2::ee::live::start(disc_elf, cache, ps2::os::utf8(game_dir));
                else ps2::ee::live::start(program_location, cache, ps2::os::utf8(game_dir));
            });
        }
    }
    const auto emulate = [&]() -> int {
        ps2::crash::enter_thread(ps2::crash::Thread::Game);
        ps2::crash::test_here("emu");
        std::uint32_t entry = 0;
        const bool loaded = from_disc ? ps2::load_elf(disc_elf, entry) : ps2::load_elf(program, entry);
        if (!loaded) {
            std::fprintf(stderr, "cannot load %s\n", program.c_str());
            return 1;
        }
        std::vector<std::uint8_t>().swap(disc_elf);
        ps2::boot(entry, args);
        if (load_path == "newest") {
            load_path = ps2::quick_newest_state();
            if (load_path.empty()) std::fprintf(stderr, "[state] there is no quick save yet: starting from the beginning\n");
        }
        if (!load_path.empty() && !ps2::load_state(load_path)) return 1;
        ps2::g_options.load_state_path = load_path;
#ifdef PS2_NETPLAY
        ps2::host::NetplaySession netplay;
        if (netplay_requested) {
            std::string why;
            const std::string room_title = ps2::os::env("PS2_WINDOW_TITLE").empty() ? netplay_game_id : ps2::os::env("PS2_WINDOW_TITLE");
            const auto role = netplay_host ? ps2::host::NetplaySession::Role::Host : ps2::host::NetplaySession::Role::Client;
            std::function<bool(const std::string &)> approve;
#ifdef PS2_WINDOW
            if ((netplay_lobby_advertise || netplay_connect.size() == 64) &&
                !approve_netplay(netplay_host ?
                    "Advertise your game, network address and peer ID on the public DHT and LAN?" :
                    "Find this peer using public DHT and LAN discovery? This shares your address and peer ID.")) return 1;
            approve = [](const std::string &id) {
                return approve_netplay("Allow this player to join your game?\n\nPeer ID: " + id);
            };
#endif
            if (!netplay.open(role, netplay_connect, netplay_port, ps2::g_options.pal, netplay_rollback,
                              ps2::g_options.rtc_epoch, why, netplay_host && netplay_lobby_advertise, ps2::g_options.netplay_cancel_wait,
                              ps2::g_options.keep_alive, netplay_game_id, room_title, {}, approve)) {
                std::fprintf(stderr, "[netplay] %s\n", why.c_str());
                return 1;
            }
            ps2::g_options.rtc_epoch = netplay.rtc_epoch();
            ps2::g_options.netplay_player = netplay.local_player();
            ps2::g_options.netplay_rollback_frames = netplay.rollback_frames();
            std::vector<std::uint8_t> initial_state;
            if (!ps2::capture_state(initial_state)) {
                std::fprintf(stderr, "[netplay] could not capture the initial machine state\n");
                return 1;
            }
            std::uint64_t hash = 14695981039346656037ull;
            for (const std::uint8_t byte : initial_state) { hash ^= byte; hash *= 1099511628211ull; }
            if (!netplay.verify_initial_state(hash, why)) {
                std::fprintf(stderr, "[netplay] %s\n", why.c_str());
                return 1;
            }
            ps2::g_options.netplay_confirm = [&netplay](auto first, auto last, bool &changed) {
                std::string error;
                if (netplay.confirm(first, last, changed, error)) return true;
                std::fprintf(stderr, "[netplay] %s\n", error.c_str());
                return false;
            };
            ps2::g_options.netplay_check = [&netplay](auto frame, auto digest) {
                std::string error;
                if (netplay.check(frame, digest, error)) return true;
                std::fprintf(stderr, "[netplay] %s\n", error.c_str());
                return false;
            };
            ps2::g_options.netplay_frame = [&netplay](std::uint64_t frame, bool replay, ps2::NetplayPad &local,
                                                       ps2::NetplayPad &remote, std::uint64_t &rollback_from) {
                std::string error;
                if (netplay.frame(frame, replay, local, remote, rollback_from, error)) return true;
                std::fprintf(stderr, "[netplay] %s\n", error.c_str());
                return false;
            };
            std::fprintf(stderr, "[netplay] you are player %d\n", ps2::g_options.netplay_player);
        }
#endif
        const bool replaying = !ps2::g_options.replay_path.empty();
        ps2::g_options.auto_record = !netplay_requested && window && !no_record && !replaying && ps2::os::env("PS2_RECORD") == "1";
        ps2::disc::wait_for_drive(!window || replaying || netplay_requested || ps2::g_options.auto_record || !ps2::g_options.record_path.empty());
        if (replaying) {
            if (!ps2::replay_begin()) return 5;
        } else if (!netplay_requested) {
            ps2::record_begin_run();
        }
#ifdef PS2_PROFILE
        const char *profile = std::getenv("PS2_PROFILE");
        const char *profile_from = std::getenv("PS2_PROFILE_FROM");
        if (profile) start_profile(profile_from ? std::strtoull(profile_from, nullptr, 10) : 0);
        const int result = ps2::run();
        ps2::g_options.netplay_frame = {};
        ps2::g_options.netplay_confirm = {};
        ps2::g_options.netplay_check = {};
        if (profile) write_profile(profile);
        ps2::flush_memory_card();
        if (ps2::replay_active()) return ps2::replay_status();
        return result;
#else
        const int result = ps2::run();
        ps2::g_options.netplay_frame = {};
        ps2::g_options.netplay_confirm = {};
        ps2::g_options.netplay_check = {};
        ps2::flush_memory_card();
        if (ps2::replay_active()) return ps2::replay_status();
        return result;
#endif
    };
#ifdef PS2_WINDOW
    if (window) {
        log_machine();
        return ps2::os::end_of_run(run_window(emulate));
    }
#endif
    if (!ps2::g_options.run_ahead && ps2::os::env("PS2_THREADS") == "1") {
        log_machine();
        return run_threads_headless(emulate);
    }
    const int result = emulate();
#ifdef PS2_GS_PCSX2
    ps2::gs::close_backend();
#endif
    if (ps2::os::env("PS2_EE_LIVE_DRAIN") == "1") ps2::ee::live::drain_misses();
    return ps2::os::end_of_run(result);
}
