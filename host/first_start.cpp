// First start of The Sims 2: Castaway: the player selects their disc image, and this window shows how castaway/first_start.sh builds the
// game from it. "The Sims 2 Castaway.sh" opens it when there is no built game yet. From s2pets-recomp (tools/s2pets_setup.cpp, GPL-3.0,
// github.com/zhutra/s2pets-recomp), here with SDL2 and the look of this game's settings panel (host/settings_panel.cpp).
//   first_start <first_start.sh> <log file>
// Exit code: 0 the game is ready, 2 closed by the player, 1 the window could not be opened.
// On Windows this program is "The Sims 2 Castaway.exe" itself: it does what the two .sh files do, with castaway/first_start_windows.py for
// the building, and starts the game.
#include "file_browser.hpp"
#include "pad_kind.hpp"
#include "settings_panel.hpp"

#include <SDL.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <shellapi.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace settings_panel;

constexpr const char *kTitle = "The Sims 2: Castaway";

#ifdef _WIN32
// One argument as CommandLineToArgvW and the C runtime read it.
std::wstring quoted(const std::wstring &a) {
    std::wstring out = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t c : a) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}
std::wstring command_line(const std::vector<std::string> &command) {
    std::wstring line;
    for (const std::string &a : command) line += (line.empty() ? L"" : L" ") + quoted(ps2::os::path(a).wstring());
    return line;
}

// The build script. Its output is read line by line without waiting. It and all it starts end with this program (a job object).
class Child {
public:
    ~Child() { stop(); }
    bool start(const std::vector<std::string> &command) {
        SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
        HANDLE write = nullptr;
        if (!CreatePipe(&from_, &write, &inherit, 0)) return false;
        SetHandleInformation(from_, HANDLE_FLAG_INHERIT, 0);
        const HANDLE none = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limits, sizeof limits);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = none, si.hStdOutput = si.hStdError = write;
        PROCESS_INFORMATION pi{};
        std::wstring line = command_line(command);
        const bool ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);
        const DWORD error = GetLastError();
        CloseHandle(write);
        if (none != INVALID_HANDLE_VALUE) CloseHandle(none);
        if (!ok) {
            close();
            SetLastError(error);
            return false;
        }
        AssignProcessToJobObject(job_, pi.hProcess);
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        process_ = pi.hProcess;
        return true;
    }
    // Calls line(text) for everything new; gives the exit code once the script has ended.
    template <class F> std::optional<int> poll(F &&line) {
        if (!process_) return std::nullopt;
        const bool ended = WaitForSingleObject(process_, 0) == WAIT_OBJECT_0;
        char buffer[4096];
        for (DWORD there = 0, n = 0; PeekNamedPipe(from_, nullptr, 0, nullptr, &there, nullptr) && there > 0 && ReadFile(from_, buffer, sizeof buffer, &n, nullptr) && n > 0;) {
            partial_.append(buffer, n);
            for (std::size_t end; (end = partial_.find('\n')) != std::string::npos;) {
                std::string text = partial_.substr(0, end);
                if (!text.empty() && text.back() == '\r') text.pop_back();
                line(text);
                partial_.erase(0, end + 1);
            }
        }
        if (!ended) return std::nullopt;
        if (!partial_.empty()) line(std::exchange(partial_, {}));
        DWORD code = 1;
        GetExitCodeProcess(process_, &code);
        close();
        return static_cast<int>(code);
    }
    void stop() {
        if (!process_) return;
        TerminateJobObject(job_, 1);
        WaitForSingleObject(process_, 5000);
        close();
    }

private:
    void close() {
        for (HANDLE *h : {&process_, &from_, &job_}) {
            if (*h) CloseHandle(*h);
            *h = nullptr;
        }
        partial_.clear();
    }
    HANDLE process_ = nullptr, from_ = nullptr, job_ = nullptr;
    std::string partial_;
};
std::string start_error() { return "Windows error " + std::to_string(GetLastError()); }
#else
// The build script. Its output is read line by line without waiting.
class Child {
public:
    ~Child() { stop(); }
    bool start(const std::vector<std::string> &command) {
        int out[2];
        if (pipe2(out, O_CLOEXEC) != 0) return false;
        pid_ = fork();
        if (pid_ == 0) {
            std::vector<char *> args;
            for (const std::string &a : command) args.push_back(const_cast<char *>(a.c_str()));
            args.push_back(nullptr);
            const int none = open("/dev/null", O_RDONLY);
            dup2(none, 0), dup2(out[1], 1), dup2(out[1], 2);
            execvp(args[0], args.data());
            _exit(127);
        }
        close(out[1]);
        if (pid_ < 0) return close(out[0]), false;
        from_ = out[0];
        fcntl(from_, F_SETFL, O_NONBLOCK);
        return true;
    }
    // Calls line(text) for everything new; gives the exit code once the script has ended.
    template <class F> std::optional<int> poll(F &&line) {
        if (pid_ <= 0) return std::nullopt;
        int status = 0;
        const bool ended = waitpid(pid_, &status, WNOHANG) == pid_;
        char buffer[4096];
        for (ssize_t n; (n = read(from_, buffer, sizeof buffer)) > 0;) {
            partial_.append(buffer, static_cast<std::size_t>(n));
            for (std::size_t end; (end = partial_.find('\n')) != std::string::npos;) {
                line(partial_.substr(0, end));
                partial_.erase(0, end + 1);
            }
        }
        if (!ended) return std::nullopt;
        if (!partial_.empty()) line(std::exchange(partial_, {}));
        close(from_);
        pid_ = -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }
    // The script passes this on to the tool it is running.
    void stop() {
        if (pid_ <= 0) return;
        kill(pid_, SIGTERM);
        while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        close(from_);
        pid_ = -1;
    }

private:
    pid_t pid_ = -1;
    int from_ = -1;
    std::string partial_;
};
std::string start_error() { return std::strerror(errno); }
#endif

struct Step {
    int from, to;  // percent of the whole
    const char *heading;
};
// Shares of the time measured on an ASUS ROG Ally.
constexpr Step kSteps[] = {{0, 0, "Checking your disc image"}, {0, 2, "Copying the game's files from your disc image"}, {2, 3, "Translating the game for this computer"}, {3, 100, "Building the game"}};

// For the tests only (PS2_FIRST_START_TEST, a file): "wait <ms>", "until <words in the heading>", "pad <SDL button name>", "stick <value>",
// "key <SDL key name>", "click <x> <y>", "shot <file.bmp>", "quit". The controller is one of SDL's own virtual ones.
class Script {
public:
    void load(const char *file) {
        std::ifstream in(file);
        for (std::string l; std::getline(in, l);) lines_.push_back(l);
        const int at = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 1);
        pad_ = at >= 0 ? SDL_JoystickOpen(at) : nullptr;
    }
    bool on() const { return next_ < lines_.size(); }
    void step(SDL_Window *window, const std::string &heading, const Picture &picture) {
        if (SDL_GetTicks() < at_ || !on()) return;
        std::istringstream in(lines_[next_]);
        std::string what, rest;
        in >> what;
        std::getline(in >> std::ws, rest);
        at_ = SDL_GetTicks() + 120;
        if (down_ >= 0) {
            SDL_JoystickSetVirtualButton(pad_, down_, 0), down_ = -1;
            return;
        }
        if (what == "until" && heading.find(rest) == std::string::npos) return;
        ++next_;
        if (what == "wait") at_ = SDL_GetTicks() + static_cast<Uint32>(std::atoi(rest.c_str()));
        if (what == "pad") SDL_JoystickSetVirtualButton(pad_, down_ = SDL_GameControllerGetButtonFromString(rest.c_str()), 1);
        if (what == "stick") SDL_JoystickSetVirtualAxis(pad_, SDL_CONTROLLER_AXIS_LEFTY, static_cast<Sint16>(std::atoi(rest.c_str())));
        SDL_Event e{};
        if (what == "key") {
            e.type = SDL_KEYDOWN, e.key.keysym.sym = SDL_GetKeyFromName(rest.c_str());
            SDL_PushEvent(&e);
        }
        if (what == "click") {
            e.type = SDL_MOUSEBUTTONDOWN, e.button.button = SDL_BUTTON_LEFT, e.button.windowID = SDL_GetWindowID(window);
            std::sscanf(rest.c_str(), "%d %d", &e.button.x, &e.button.y);
            SDL_PushEvent(&e);
        }
        if (what == "quit") e.type = SDL_QUIT, SDL_PushEvent(&e);
        if (what == "shot") {
            SDL_Surface *const s = SDL_CreateRGBSurfaceWithFormatFrom(const_cast<std::uint32_t *>(picture.rgba.data()), picture.width, picture.height, 32, picture.width * 4, SDL_PIXELFORMAT_ABGR8888);
            SDL_SaveBMP(s, rest.c_str());
            SDL_FreeSurface(s);
        }
    }

private:
    std::vector<std::string> lines_;
    std::size_t next_ = 0;
    Uint32 at_ = 0;
    int down_ = -1;
    SDL_Joystick *pad_ = nullptr;
};

// builder: the command that builds the game; a disc image is added as its last argument.
int first_start(const std::vector<std::string> &builder, const std::string &log_path) {
    const auto env = ps2::os::env;
    // like the game's window (host/window.cpp)
    if (!env("DISPLAY").empty() && env("SDL_VIDEODRIVER").empty() && env("SDL_VIDEO_DRIVER").empty()) SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11,wayland");
    SDL_setenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1", 0);
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    const std::string test = env("PS2_FIRST_START_TEST");
    if (!test.empty()) SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0) return std::fprintf(stderr, "%s\n", SDL_GetError()), 1;
    // Gaming Mode (gamescope sets this) shows everything full screen. On a desktop this is a normal window, as building the game takes a while.
    const bool gaming_mode = !env("GAMESCOPE_WAYLAND_DISPLAY").empty();
    SDL_Window *const window = SDL_CreateWindow(kTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720,
                                                static_cast<Uint32>(SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (gaming_mode ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0)));
    SDL_Renderer *renderer = window ? SDL_CreateRenderer(window, -1, 0) : nullptr;
    if (window && !renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer) return std::fprintf(stderr, "%s\n", SDL_GetError()), 1;
    SDL_SetWindowMinimumSize(window, 640, 360);

    Script tester;
    if (!test.empty()) tester.load(test.c_str());
    std::ofstream log(ps2::os::path(log_path), std::ios::trunc);
    Child child;
    FileBrowser browser;
    Page page;
    page.title = kTitle;
    page.legal = "Free software, GPL-3.0, no warranty. See the licenses folder.";
    std::string error;
    bool building = false, ready = false, quit = false;
    std::size_t step = 0;

    const auto ask = [&](const std::string &heading, const std::string &text = "Your own disc image (.iso) of The Sims 2: Castaway for PlayStation 2, USA version.",
                         const std::string &note = "It is only read and stays where it is. Once the game has started, you don't need it anymore.") {
        page.heading = heading, page.text = text, page.note = note, page.percent = -1, page.button = "Select disc";
    };
    const auto build = [&](const std::string &image) {
        step = 0;
        page.heading = kSteps[0].heading;
        page.text = "This happens only the first time. You can keep using the computer.";
        page.note = "The game starts by itself when this is done.";
        page.percent = 0;
        page.button.clear();
        std::vector<std::string> command = builder;
        if (!image.empty()) command.push_back(image);
        building = child.start(command);
        if (!building) error = "The build could not be started: " + start_error() + ".";
    };
    // 0 is all there but the build, so no disc image is needed (the script says so with this argument)
    const auto is_copied = [&] {
        Child ask;
        std::vector<std::string> command = builder;
        command.push_back("--is-copied");
        if (!ask.start(command)) return false;
        for (;; SDL_Delay(5))
            if (const auto code = ask.poll([](const std::string &) {})) return *code == 0;
    };
    const auto picked = [&](const std::filesystem::path &image) {
        if (!image.empty()) build(ps2::os::utf8(image));
    };
    const auto press = [&] {
        if (building || browser.is_open() || page.button.empty()) return;
        if (is_copied()) build("");
        else browser.open();
    };
    if (is_copied()) build("");
    else ask("Select your disc image");

    SDL_JoystickID pad_used = -1;  // the controller used last; -1: keyboard and mouse
    int held = 0, stick = 0;       // the direction held on the controller
    Uint32 repeat_at = 0;
    const auto hold = [&](int to) {
        held = to;
        repeat_at = SDL_GetTicks() + 400;
        if (to != 0 && browser.is_open()) browser.move(to);
    };
    const auto accept = [&] {
        if (browser.is_open()) picked(browser.accept());
        else press();
    };
    const auto back = [&] {
        if (browser.is_open()) browser.back();
        else if (!building) quit = true;  // (not while it builds, so that no slip of the finger stops it)
    };

    SDL_Texture *texture = nullptr;
    int tex_w = 0, tex_h = 0, frames = 0;
    float mouse_x = -1, mouse_y = -1;
    PageHits hits;
    FileHits file_hits;
    Picture picture;
    std::string drawn;
    // a controller that is there already is what most will use here
    bool pads_seen = false;
    while (!quit && !ready) {
        const auto ended = child.poll([&](const std::string &line) {
            if (line.rfind("::step ", 0) == 0) {
                step = static_cast<std::size_t>(std::clamp(std::atoi(line.c_str() + 7), 1, static_cast<int>(std::size(kSteps))) - 1);
                page.heading = kSteps[step].heading;
                page.percent = std::max(page.percent, kSteps[step].from);
            } else if (line.rfind("::progress ", 0) == 0) {
                const int part = std::clamp(std::atoi(line.c_str() + 11), 0, 100);
                page.percent = std::max(page.percent, kSteps[step].from + (kSteps[step].to - kSteps[step].from) * part / 100);
            } else if (line.rfind("::error ", 0) == 0) {
                error = line.substr(8);
            }
            if (line.rfind("::progress", 0) != 0) log << line << std::endl;
        });
        if (ended) {
            building = false;
            ready = *ended == 0;
            if (!ready && error.empty()) error = "The game could not be built.";
        }
        if (!building && !ready && !error.empty()) {
            const bool copied = is_copied();
            // about the disc image: say again which one it has to be; about the build: where the details are
            if (step <= 1 && !copied) ask(std::exchange(error, {}));
            else ask(std::exchange(error, {}), "Details: " + log_path, "");
            if (copied) page.button = "Try again";
        }

        int w = 0, h = 0, ww = 0, wh = 0;
        SDL_GetRendererOutputSize(renderer, &w, &h);
        SDL_GetWindowSize(window, &ww, &wh);
        const float scale = ww > 0 ? static_cast<float>(w) / static_cast<float>(ww) : 1;
        if (SDL_GetMouseFocus() == window) {
            int x = 0, y = 0;
            SDL_GetMouseState(&x, &y);
            mouse_x = static_cast<float>(x) * scale, mouse_y = static_cast<float>(y) * scale;
        } else {
            mouse_x = mouse_y = -1;
        }
        const bool keyboard = pad_used < 0, playstation = !keyboard && !xbox_pad(SDL_GameControllerFromInstanceID(pad_used));
        std::vector<Control> hints;
        const std::vector<std::string> yes{keyboard ? "Enter" : "a"}, no{keyboard ? (browser.is_open() ? "Backspace" : "Esc") : "b"};
        if (browser.is_open()) hints = {{keyboard ? std::vector<std::string>{"key-up", "key-down"} : std::vector<std::string>{"dpad"}, "Choose"}, {yes, "Open"}, {no, "Back"}};
        else if (!page.button.empty()) hints = {{yes, page.button}, {no, "Close"}};

        // drawn again only when something is another
        std::ostringstream now;
        now << w << ' ' << h << ' ' << mouse_x << ' ' << mouse_y << ' ' << keyboard << playstation << page.heading << page.text << page.percent << page.button << browser.is_open();
        const Files files = browser.is_open() ? browser.view() : Files{};
        now << files.where << files.selected << ' ' << files.first << files.list.size();
        if (now.str() != drawn) {
            drawn = now.str();
            if (browser.is_open()) file_hits = draw_files(w, h, files, mouse_x, mouse_y, hints, playstation, picture);
            else hits = draw_page(w, h, page, mouse_x, mouse_y, hints, playstation, picture);
            if (!texture || tex_w != w || tex_h != h) {
                if (texture) SDL_DestroyTexture(texture);
                texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, tex_w = w, tex_h = h);
            }
            if (texture) SDL_UpdateTexture(texture, nullptr, picture.rgba.data(), w * 4);
        }
        SDL_RenderClear(renderer);
        if (texture) SDL_RenderCopy(renderer, texture, nullptr, nullptr);
        SDL_RenderPresent(renderer);
        tester.step(window, browser.is_open() ? "Files" : page.heading, picture);

        if (held != 0 && browser.is_open() && SDL_TICKS_PASSED(SDL_GetTicks(), repeat_at)) {  // a direction that is held goes on by itself
            browser.move(held);
            repeat_at = SDL_GetTicks() + 70;
        }
        SDL_Event e;
        if (!SDL_WaitEventTimeout(&e, ++frames < 5 || tester.on() ? 15 : held != 0 ? 20 : 200)) continue;
        do {
            switch (e.type) {
            case SDL_QUIT: quit = true; break;
            case SDL_CONTROLLERDEVICEADDED: {
                SDL_GameController *const pad = SDL_GameControllerOpen(e.cdevice.which);
                if (pad && !std::exchange(pads_seen, true)) pad_used = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad));
                break;
            }
            case SDL_CONTROLLERDEVICEREMOVED:
                held = 0;
                if (SDL_GameController *const pad = SDL_GameControllerFromInstanceID(e.cdevice.which)) SDL_GameControllerClose(pad);
                if (e.cdevice.which == pad_used) pad_used = -1;
                break;
            case SDL_MOUSEBUTTONDOWN: {
                if (e.button.button != SDL_BUTTON_LEFT) break;
                pad_used = -1;
                const float x = static_cast<float>(e.button.x) * scale, y = static_cast<float>(e.button.y) * scale;
                if (browser.is_open()) picked(browser.click(x, y, file_hits));
                else if (hits.close.has(x, y)) quit = true;
                else if (hits.button.has(x, y)) press();
                break;
            }
            case SDL_MOUSEWHEEL:
                if (browser.is_open() && e.wheel.y != 0) browser.scroll(e.wheel.y > 0 ? -3 : 3);
                break;
            case SDL_KEYDOWN: {
                pad_used = -1;
                const int by = e.key.keysym.sym == SDLK_UP ? -1 : e.key.keysym.sym == SDLK_DOWN ? 1 : e.key.keysym.sym == SDLK_PAGEUP ? -8 : e.key.keysym.sym == SDLK_PAGEDOWN ? 8 : 0;
                if (by != 0 && browser.is_open()) browser.move(by);
                if (e.key.repeat) break;
                if (e.key.keysym.sym == SDLK_RETURN || e.key.keysym.sym == SDLK_KP_ENTER || e.key.keysym.sym == SDLK_SPACE) accept();
                else if (e.key.keysym.sym == SDLK_ESCAPE || (e.key.keysym.sym == SDLK_BACKSPACE && browser.is_open())) back();
                break;
            }
            case SDL_CONTROLLERBUTTONDOWN: {
                // Steam can show one controller twice, as itself and as its own virtual one
                static SDL_ControllerButtonEvent last{};
                const bool twice = last.button == e.cbutton.button && last.which != e.cbutton.which && e.cbutton.timestamp - last.timestamp < 50;
                last = e.cbutton;
                if (twice) break;
                pad_used = e.cbutton.which;
                if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP) hold(-1);
                else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN) hold(1);
                else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_A) accept();
                else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_B) back();
                break;
            }
            case SDL_CONTROLLERBUTTONUP:
                if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_UP || e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN) held = 0;
                break;
            case SDL_CONTROLLERAXISMOTION: {
                if (e.caxis.axis != SDL_CONTROLLER_AXIS_LEFTY) break;
                const int to = e.caxis.value < -18000 ? -1 : e.caxis.value > 18000 ? 1 : 0;
                if (to == stick) break;
                stick = to;
                if (to != 0) pad_used = e.caxis.which;
                hold(to);
                break;
            }
            default: break;
            }
        } while (SDL_PollEvent(&e));
    }
    child.stop();
    SDL_Quit();
    return ready ? 0 : 2;
}
}  // namespace

#ifdef _WIN32
namespace {
void say(const std::string &text) { MessageBoxW(nullptr, ps2::os::path(text).c_str(), L"The Sims 2: Castaway", MB_OK | MB_ICONINFORMATION); }

// Runs a program without a window and waits for it.
int run(const std::vector<std::string> &command) {
    Child child;
    if (!child.start(command)) return -1;
    for (;; Sleep(5))
        if (const auto code = child.poll([](const std::string &) {})) return *code;
}

std::string first_line(const std::filesystem::path &file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    return line;
}
}  // namespace

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    std::vector<std::string> options;
    int count = 0;
    if (wchar_t **const wide = CommandLineToArgvW(GetCommandLineW(), &count)) {
        for (int i = 1; i < count; ++i) options.push_back(ps2::os::utf8(std::filesystem::path(wide[i])));
        LocalFree(wide);
    }
    // Steam on Linux sets this for its own programs; under Proton no window would open with it.
    SetEnvironmentVariableW(L"SDL_VIDEODRIVER", nullptr);
    SDL_SetHintWithPriority(SDL_HINT_VIDEODRIVER, "windows", SDL_HINT_OVERRIDE);
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    const std::filesystem::path top = std::filesystem::path(self).parent_path(), root = top / "program";
    const auto variable = [](const wchar_t *name) {
        std::wstring value(32768, L'\0');
        value.resize(GetEnvironmentVariableW(name, value.data(), static_cast<DWORD>(value.size())));
        return value;
    };
    std::filesystem::path given = variable(L"RECOMPLAUNCHER_DATA");
    if (given.empty() && variable(L"RECOMPLAUNCHER") == L"1") given = top / "recompdata";
    if (!given.empty()) given = std::filesystem::absolute(given);
    const std::filesystem::path data = given.empty() ? root : given, game = data / "games" / "castaway", play = (given.empty() ? top : data) / "play";
    const std::filesystem::path runner = data / "build" / "native-castaway" / "ps2run.exe";
    const auto text = [](const std::filesystem::path &p) { return ps2::os::utf8(p); };
    std::error_code ec;
    SetEnvironmentVariableW(L"CASTAWAY_DATA", data.c_str());
    std::filesystem::create_directories(play, ec);
    if (!std::filesystem::is_directory(play, ec)) return say("This folder can't be written to. Move the whole folder somewhere else, for example to Documents:\n" + text(given.empty() ? top : data)), 1;
    const std::vector<std::string> python{text(root / "tools" / "castaway" / "python" / "python.exe"), "-X", "utf8", "-B"};
    const auto with = [&](std::initializer_list<std::string> more) {
        std::vector<std::string> command = python;
        command.insert(command.end(), more);
        return command;
    };
    if (!std::filesystem::exists(ps2::os::path(python[0]), ec)) return say("A part of this program is missing: " + python[0] + "\nUnpack the whole download first."), 1;
    const std::string version = first_line(root / "castaway" / "version");
    const bool old = !version.empty() && first_line(runner.parent_path() / "ps2run.exe.version") != version;
    if (old || !std::filesystem::exists(runner, ec) || !std::filesystem::exists(game / "disc.iso", ec)) {
        const int code = first_start(with({text(root / "castaway" / "first_start_windows.py")}), text(play / "setup.log"));
        if (code == 2) return 0;
        if (code != 0) return say("The window for the first start could not be opened."), 1;
    }
    if (!std::filesystem::exists(play / "castaway.ps2", ec)) run(with({text(root / "scripts" / "mcformat.py"), text(play / "castaway.ps2")}));

    if (std::filesystem::exists(play / "input-trace", ec)) SetEnvironmentVariableW(L"PS2_INPUT_TRACE", L"1");
    SetEnvironmentVariableW(L"PS2_WINDOW_TITLE", L"The Sims 2: Castaway");
    SetEnvironmentVariableW(L"PS2_KEYS", (play / "keys.ini").c_str());
    SetEnvironmentVariableW(L"PS2_FIRST_KEYS", (root / "castaway" / "first_keys.ini").c_str());
    // for graphics programs it meets for the first time
    SetEnvironmentVariableW(L"PS2_VU_CXX", (root / "tools" / "castaway" / "compiler" / "bin" / "clang++.exe").c_str());
    SetEnvironmentVariableW(L"PS2_TEX_PACK", (game / "buttons").c_str());
    if (!given.empty()) {
        SetEnvironmentVariableW(L"PS2_GS_CACHE", (data / "cache" / "gs-cache").c_str());
        SetEnvironmentVariableW(L"PS2_VU_LIVE", (data / "cache" / "vu1-live").c_str());
        SetEnvironmentVariableW(L"PS2_IOP_LIVE", (data / "cache" / "iop-live").c_str());
    }
    // shaderc_shared.dll, for Vulkan
    SetEnvironmentVariableW(L"PATH", ((root / "tools" / "castaway" / "lib").wstring() + L";" + variable(L"PATH")).c_str());
    std::vector<std::string> command{text(runner), text(game / "patched" / "SLUS_216.64"), "--disc", text(game / "disc.iso")};
    if (std::find(options.begin(), options.end(), "--window") == options.end()) command.insert(command.end(), {"--window", "--fullscreen"});
    command.insert(command.end(), {"--game-dir", text(game), "--memcard", text(play / "castaway.ps2"), "--widescreen", "--patches", text(game / "patches.txt"),
                                   "--widescreen-patches", text(game / "wide.txt")});
    command.insert(command.end(), options.begin(), options.end());
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring line = command_line(command);
    if (!CreateProcessW(runner.c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, root.c_str(), &si, &pi)) return say("The game could not be started: " + start_error() + "."), 1;
    // Steam and the taskbar see the game as long as this program runs
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    return static_cast<int>(code);
}
#else
int main(int argc, char **argv) {
    if (argc < 3) return std::fprintf(stderr, "usage: first_start <first_start.sh> <log file>\n"), 1;
    return first_start({"bash", argv[1]}, argv[2]);
}
#endif
