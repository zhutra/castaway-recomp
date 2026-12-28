#pragma once

#ifndef __EMSCRIPTEN__

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/types.h>
#endif

namespace ps2::live {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point t);
std::uint64_t fnv(std::uint64_t h, const void *data, std::size_t size);
std::string hex(std::uint64_t v, int digits);
fs::path exe_directory();
bool is_file(const fs::path &p);

fs::path find_compiler();

extern const char *const kLibraryExtension;
void *open_library(const fs::path &path);
void *find_symbol(void *library, const char *name);

struct Process {
#ifdef _WIN32
    HANDLE handle = nullptr;
#else
    pid_t pid = -1;
#endif
};

struct Toolchain {
    std::mutex mutex;
    std::vector<Process> alive;
    bool stopping = false;
    std::atomic<bool> normal_priority{false};
    double starve_s = 5.0;
};
Toolchain &toolchain();
void stop_all();
void use_environment();

struct Job {
    std::vector<fs::path> sources;
    fs::path include_dir;
    fs::path work;
    fs::path library;
    fs::path compiler;
    std::vector<std::string> flags;
    std::size_t jobs = 2;
    std::size_t jobs_urgent = 0;
    bool below_normal = true;
    bool starve = true;
    const std::atomic<bool> *cancel = nullptr;
    const std::atomic<int> *hold = nullptr;
    const std::atomic<bool> *urgent = nullptr;
    std::function<void(const std::string &)> say;
};
struct Timing {
    double generate = 0, compile = 0, link = 0;
    double cpu = 0;
    double longest = 0;
};
bool compile_and_link(const Job &job, Timing &timing);

std::vector<std::string> compile_flags(const std::string &optimisation);

struct HeaderFile {
    const char *name;
    const char *text;
};
bool write_headers(const fs::path &include_dir, const std::vector<HeaderFile> &files);

}

#endif
