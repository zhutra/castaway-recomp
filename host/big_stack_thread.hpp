#pragma once
#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <utility>

namespace ps2::host {

inline void reserve_crash_stack() {
#ifdef _WIN32
    ULONG bytes = 128 * 1024;
    SetThreadStackGuarantee(&bytes);
#endif
}

constexpr std::size_t kEmulationStackBytes = std::size_t{64} << 20;

class BigStackThread {
public:
#ifdef _WIN32
    explicit BigStackThread(std::function<void()> body) : body_(std::move(body)) {
        std::size_t size = kEmulationStackBytes;
#ifdef PS2_SMALL_STACK
        size = 0;
#endif
        for (;; size = size > (std::size_t{16} << 20) ? (std::size_t{16} << 20) : 0) {
            thread_ = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, static_cast<unsigned>(size), &BigStackThread::enter_win, this,
                                                              size ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0, nullptr));
            if (thread_) break;
            if (size == 0) {
                std::fprintf(stderr, "[thread] cannot start the emulation thread (error %lu)\n", static_cast<unsigned long>(GetLastError()));
                std::abort();
            }
        }
        started_ = true;
    }
    void join() {
        if (started_) {
            WaitForSingleObject(thread_, INFINITE);
            CloseHandle(thread_);
        }
        started_ = false;
    }
#else
    explicit BigStackThread(std::function<void()> body) : body_(std::move(body)) {
        pthread_attr_t attr;
        const bool have_attr = pthread_attr_init(&attr) == 0;
#ifndef PS2_SMALL_STACK
        if (have_attr) pthread_attr_setstacksize(&attr, kEmulationStackBytes);
#endif
        started_ = pthread_create(&thread_, have_attr ? &attr : nullptr, &BigStackThread::enter, this) == 0;
        if (have_attr) pthread_attr_destroy(&attr);
        if (!started_) {
            std::fprintf(stderr, "[thread] cannot start the emulation thread\n");
            std::abort();
        }
    }
    BigStackThread(const BigStackThread &) = delete;
    BigStackThread &operator=(const BigStackThread &) = delete;
    void join() {
        if (started_) pthread_join(thread_, nullptr);
        started_ = false;
    }
#endif
    ~BigStackThread() { join(); }

private:
#ifdef _WIN32
    static unsigned __stdcall enter_win(void *self) {
        enter(self);
        return 0;
    }
#endif
    static void *enter(void *self) {
        reserve_crash_stack();
        auto *me = static_cast<BigStackThread *>(self);
        if (const char *eat = std::getenv("PS2_STACK_EAT_KB")) me->run_with_used_stack(static_cast<std::size_t>(std::strtoul(eat, nullptr, 10)) << 10);
        else me->body_();
#if defined(__linux__) || defined(_WIN32)
        if (std::getenv("PS2_STACK_REPORT")) report();
#endif
        return nullptr;
    }
#ifdef _WIN32
    static void report() {
        const NT_TIB *tib = reinterpret_cast<const NT_TIB *>(NtCurrentTeb());
        const auto used = static_cast<std::size_t>(static_cast<const char *>(tib->StackBase) - static_cast<const char *>(tib->StackLimit));
        std::fprintf(stderr, "[stack] the emulation thread used at most %zu KB of its stack (committed)\n", used >> 10);
    }
#endif
#ifdef __linux__
    static void report() {
        pthread_attr_t attr;
        void *low = nullptr;
        std::size_t size = 0;
        if (pthread_getattr_np(pthread_self(), &attr) != 0) return;
        pthread_attr_getstack(&attr, &low, &size);
        pthread_attr_destroy(&attr);
        const auto *words = static_cast<const unsigned long *>(low);
        std::size_t zero = 0;
        while (zero < size / sizeof(unsigned long) && words[zero] == 0) ++zero;
        std::fprintf(stderr, "[stack] the emulation thread used at most %zu KB of its %zu KB\n", (size - zero * sizeof(unsigned long)) >> 10, size >> 10);
    }
#endif
    __attribute__((noinline)) void run_with_used_stack(std::size_t bytes) {
        std::fprintf(stderr, "[thread] PS2_STACK_EAT_KB: %zu KB of the emulation thread's stack are used up front (a test aid)\n", bytes >> 10);
        volatile char *used = static_cast<volatile char *>(__builtin_alloca(bytes + 1));
        for (std::size_t i = bytes; i >= 4096; i -= 4096) used[i] = 1;
        used[0] = 1;
        body_();
    }
    std::function<void()> body_;
#ifdef _WIN32
    HANDLE thread_ = nullptr;
#else
    pthread_t thread_{};
#endif
    bool started_ = false;
};

}
