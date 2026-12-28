#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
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

namespace ps2::os {

inline std::filesystem::path path(const std::string &text) {
    try {
        return std::filesystem::path(std::u8string(text.begin(), text.end()));
    } catch (const std::exception &) {
        return std::filesystem::path(text);
    }
}

inline std::string utf8(const std::filesystem::path &p) {
    const std::u8string text = p.u8string();
    return std::string(text.begin(), text.end());
}

inline std::FILE *open(const std::string &text, const char *mode) {
#ifdef _WIN32
    return _wfopen(path(text).c_str(), std::wstring(mode, mode + std::strlen(mode)).c_str());
#else
    return std::fopen(text.c_str(), mode);
#endif
}

inline std::string env(const char *name) {
#ifdef _WIN32
    const wchar_t *value = _wgetenv(std::wstring(name, name + std::strlen(name)).c_str());
    return value ? utf8(value) : std::string();
#else
    const char *value = std::getenv(name);
    return value ? value : std::string();
#endif
}

namespace exit_detail {
struct Work {
    std::mutex lock;
    std::vector<void (*)()> early;
    std::vector<void (*)()> late;
    std::vector<bool (*)()> background;
    bool ending = false;
};
inline Work &work() {
    static Work *w = new Work;
    return *w;
}
inline void run_all(std::vector<void (*)()> &list) {
    for (;;) {
        void (*fn)() = nullptr;
        {
            std::lock_guard<std::mutex> hold(work().lock);
            if (list.empty()) return;
            fn = list.back();
            list.pop_back();
        }
        fn();
    }
}
}

inline void at_exit(void (*fn)()) {
    std::atexit(fn);
    exit_detail::Work &w = exit_detail::work();
    std::lock_guard<std::mutex> hold(w.lock);
    (w.ending ? w.late : w.early).push_back(fn);
}

inline void at_run_end(bool (*stop)()) {
    exit_detail::Work &w = exit_detail::work();
    std::lock_guard<std::mutex> hold(w.lock);
    w.background.push_back(stop);
}

inline int end_of_run(int status, int limit_ms = 3000) {
    exit_detail::Work &w = exit_detail::work();
    std::vector<bool (*)()> background;
    {
        std::lock_guard<std::mutex> hold(w.lock);
        background = w.background;
    }
    const auto began = std::chrono::steady_clock::now();
    for (;;) {
        bool idle = true;
        for (bool (*stop)() : background) idle = stop() && idle;
        if (idle) return status;
        if (std::chrono::steady_clock::now() - began >= std::chrono::milliseconds(limit_ms)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    exit_detail::run_all(w.late);
    exit_detail::run_all(w.early);
    std::fflush(nullptr);
    std::_Exit(status);
}

inline void end_before_driver_teardown() {
#if defined(__linux__) && defined(__GLIBC__)
    exit_detail::Work &w = exit_detail::work();
    {
        std::lock_guard<std::mutex> hold(w.lock);
        w.early.insert(w.early.end(), w.late.begin(), w.late.end());
        w.late.clear();
        w.ending = true;
    }
    on_exit([](int status, void *) {
        exit_detail::run_all(exit_detail::work().early);
        std::fflush(nullptr);
        _exit(status);
    }, nullptr);
#endif
}

inline bool set_env(const char *name, const std::string &value) {
#ifdef _WIN32
    return _wputenv_s(std::wstring(name, name + std::strlen(name)).c_str(), path(value).c_str()) == 0;
#else
    return setenv(name, value.c_str(), 1) == 0;
#endif
}

bool move_replacing(const std::string &from, const std::string &to, std::string *why = nullptr);

class FileLock {
public:
    FileLock() = default;
    FileLock(const FileLock &) = delete;
    FileLock &operator=(const FileLock &) = delete;
    ~FileLock() { release(); }
    bool take(const std::string &file, bool &busy, std::string &why);
    void release();
    bool held() const { return handle_ != -1; }

private:
    std::intptr_t handle_ = -1;
};

inline bool replace_file(const std::string &target, const void *data, std::size_t size, std::string *why = nullptr) {
    const std::string temp = target + ".tmp";
    std::FILE *f = open(temp, "wb");
    if (!f) {
        if (why) *why = "cannot create " + temp;
        return false;
    }
    bool ok = size == 0 || std::fwrite(data, 1, size, f) == size;
    ok = std::fflush(f) == 0 && ok;
#ifdef _WIN32
    ok = _commit(_fileno(f)) == 0 && ok;
#elif !defined(__EMSCRIPTEN__)
    ok = fsync(fileno(f)) == 0 && ok;
#endif
    ok = std::fclose(f) == 0 && ok;
    std::error_code error;
    if (!ok) {
        if (why) *why = "cannot write " + temp + " (is the disk full?)";
        std::filesystem::remove(path(temp), error);
        return false;
    }
    static const bool cut = !env("PS2_TEST_CUT_BEFORE_RENAME").empty();
    if (cut) std::_Exit(3);
    std::string failed;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (attempt) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (move_replacing(temp, target, &failed)) return true;
    }
    if (why) *why = "cannot replace " + target + ": " + failed;
    std::filesystem::remove(path(temp), error);
    return false;
}

}
