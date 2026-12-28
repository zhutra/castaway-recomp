#if defined(__x86_64__) && !defined(__EMSCRIPTEN__)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

#if defined(__AVX2__) || defined(__AVX__)
#error "cpu_check.cpp must be compiled without AVX (CMakeLists.txt)"
#endif

extern "C" const int ps2run_compiled_for_avx2, ps2run_compiled_for_fma;

namespace {

const char *missing() {
    __builtin_cpu_init();
    const char *test = getenv("PS2_TEST_NO_AVX2");
    const bool without = test && strcmp(test, "1") == 0;
    if (ps2run_compiled_for_avx2 && (without || !__builtin_cpu_supports("avx2"))) return "AVX2";
    if (ps2run_compiled_for_fma && (without || !__builtin_cpu_supports("fma"))) return "FMA";
    return nullptr;
}

__attribute__((constructor(101))) void check_processor() {
    const char *what = missing();
    if (!what) return;
    char text[512];
    snprintf(text, sizeof text,
             "This game was built for processors with %s, and this PC's processor does not have it. It was most likely built on another PC. "
             "Build the game again on this PC, then it runs here too.",
             what);
#ifdef _WIN32
    char line[600];
    const int length = snprintf(line, sizeof line, "[cpu] %s\n", text);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if ((!err || err == INVALID_HANDLE_VALUE || GetFileType(err) == FILE_TYPE_UNKNOWN) && AttachConsole(ATTACH_PARENT_PROCESS))
        err = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD written = 0;
    if (err && err != INVALID_HANDLE_VALUE) WriteFile(err, line, static_cast<DWORD>(length), &written, nullptr);
    const char *command = GetCommandLineA();
    const char *rest = *command == '"' ? strchr(command + 1, '"') : strchr(command, ' ');
    if (rest && *rest == '"') ++rest;
    while (rest && *rest == ' ') ++rest;
    if (!rest || !*rest || strstr(rest, "--window")) MessageBoxA(nullptr, text, "The game cannot start", MB_OK | MB_ICONERROR);
    ExitProcess(0xC000001Du);
#else
    fprintf(stderr, "[cpu] %s\n", text);
    _exit(132);
#endif
}

}

#endif
