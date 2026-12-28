#include "window.hpp"
#include "big_stack_thread.hpp"
#include "stick_map.hpp"

#include "ps2/memory.hpp"
#include "ps2/system.hpp"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#endif
#include <SDL.h>
#include <SDL_syswm.h>
// On Linux that brings in X11's headers, which define these everyday words as macros. Nothing below uses X11's meaning of them, and
// our own names must stay free (PadBindKind::None). tests/linux_names.py checks it on every system.
#undef None
#undef Always
#undef Success
#undef Status
#undef Bool
#undef True
#undef False
#undef Above
#undef Below
#undef Complex
#undef Convex
#undef Expose
#undef Opposite
#undef Unsorted
#undef KeyPress
#undef KeyRelease
#undef ButtonPress
#undef ButtonRelease
#undef Button1
#undef Button2
#undef Button3
#undef Button4
#undef Button5
#undef AnyKey
#undef AnyButton
#undef FocusIn
#undef FocusOut
#undef CurrentTime
#undef CursorShape
#undef InputFocus
#ifdef __APPLE__
#include <SDL_metal.h>
#include <mach/mach.h>
#endif
#ifndef _WIN32
#include <sys/resource.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <csignal>
#include <cerrno>
#include <cstring>
#include <sys/prctl.h>
#include <sys/syscall.h>
#ifdef __GLIBC__
#include <execinfo.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <deque>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "game_screen.hpp"
#include "keymap.hpp"
#include "mic.hpp"
#include "pad_kind.hpp"
#include "settings_panel.hpp"
#include "lobby.hpp"
#include "slow_hint.hpp"
#include "ps2/card_wait.hpp"
#include "ps2/crash.hpp"
#include "ps2/hitch.hpp"
#include "ps2/os.hpp"
#include "ps2/video.hpp"
#include "sound_out.hpp"
#include "stretch.hpp"
#include "../runtime/src/gs/backend.hpp"
namespace ps2::gs {
bool backend_automatic();  // gs.cpp: PCSX2's renderer was chosen at the start because the classic one has no real graphics chip here
}
#ifdef PS2_GPU
#include "../runtime/src/gs/gpu/overlay.hpp"  // the settings panel in the WebGPU present pass
#endif

namespace {

enum Button : std::uint16_t {
    kSelect = 1u << 0, kL3 = 1u << 1, kR3 = 1u << 2, kStart = 1u << 3,
    kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7,
    kL2 = 1u << 8, kR2 = 1u << 9, kL1 = 1u << 10, kR1 = 1u << 11,
    kTriangle = 1u << 12, kCircle = 1u << 13, kCross = 1u << 14, kSquare = 1u << 15,
};

SDL_Window *g_window = nullptr;
#ifdef __APPLE__
SDL_MetalView g_metal_view = nullptr;
#endif
SDL_Renderer *g_renderer = nullptr;
SDL_Texture *g_texture = nullptr;
std::atomic<SDL_AudioDeviceID> g_audio{0};  // opened and closed on the window's thread, looked at by the emulation's (pace)
ps2sound::SoundPipe *g_pipe = nullptr;  // the game's sound: pushed by the emulation thread, played (and stretched) by the device thread, host/stretch.hpp
ps2sound::Gain g_gain;  // the player's volume and mute, the last step before the device (host/sound_out.hpp)
// the keyboard drives the first controller port along with the first game controller, a second one is player 2; with
// PS2_MULTITAP=1 the first four controllers fill the first port's four multitap slots
SDL_GameController *g_pads[4] = {};
// PS2_PAD_LOG=1 prints every change of what the controller ports send to the game, and every rumble request
bool g_pad_log = false;
std::uint32_t g_tex_w = 0, g_tex_h = 0;
std::uint64_t g_last = 0;
std::vector<std::uint32_t> g_pixels;
bool g_gpu_present = false;

// Where the window thread is in its own loop ("asking the system for events", "drawing") and since when. Always on: two stores per
// step. The Linux watchdog prints it when no frame comes, so a window thread that is stuck in one call names the call (docs/linux.md,
// "The window freeze").
std::atomic<const char *> g_window_stage{nullptr};
std::atomic<std::int64_t> g_window_stage_since_ns{0};
void window_stage(const char *name) {
    g_window_stage_since_ns.store(ps2::hitch::now_ns(), std::memory_order_relaxed);
    g_window_stage.store(name, std::memory_order_release);
}

// --- keyboard and mouse (host/keymap.cpp, docs/keys.md) ---
//
// Which key works which button comes from keys.ini (written with the defaults on the first start, read again when the window
// gets the focus back after the file changed). The arrow keys are the D-pad only: they used to push the left stick as well, and
// a menu that reads both moved two entries for one press.
keymap::Config g_keys = keymap::defaults();
std::string g_keys_path;
std::filesystem::file_time_type g_keys_time{};
int g_mouse_sum_x = 0, g_mouse_sum_y = 0;  // mouse counts since the last sample (only while the mouse pushes a stick)
Uint32 g_mouse_sample = 0;
double g_mouse_vx = 0.0, g_mouse_vy = 0.0;  // counts per millisecond, smoothed
Uint32 g_wheel_up_until = 0, g_wheel_down_until = 0;
bool g_camera_drag = false;  // the middle button is held: the mouse turns the camera
int g_last_dx = 0, g_last_dy = -1;  // the last direction the walk keys gave, for a roll without one

// The picture look (F2): how the picture is enlarged and smoothed for the window (display only, the game and the saved pictures do not
// change). The choice sits in keys.ini ('look = ...'); PS2_LOOK=0..5 or a look word overrides it for a run and is not written.
int g_look = keymap::kDefaultLook;
bool g_look_forced = false;
constexpr int kOverscanCount = 5;  // 0=off, 1=3%, 2=5%, 3=7%, 4=10%
int g_overscan = 0;

// the Bilinear filter works on the soft and crisp looks only: the sharp ones (bit 2) enlarge with their own cubic
bool look_filters() { return !(g_look & 4); }

void apply_video_options() {
    ps2::set_video_options(static_cast<std::uint32_t>(g_look) |
                           (static_cast<std::uint32_t>(g_overscan) << 8) |
                           (static_cast<std::uint32_t>(look_filters() ? g_keys.bilinear + 1 : 0) << 12));
}

// The title shows the speed; for a few seconds after F5, F8 or F9 a message is put in front of it.
std::string g_speed_title = "ps2-native-recomp";
std::string g_game_title;  // optional PS2_WINDOW_TITLE, supplied by the launcher
std::string g_notice_text;
const char *const kStartNotice = "F1 = settings";  // the title for the first 30 s
Uint32 g_notice_until = 0;
// A short tone mixed into the game's sound says that a key worked, which the title cannot do in full screen. 0 none, else the kind of
// the message (1 saved, 2 loaded, 3 report written, 4 trouble). PS2_NO_BEEP=1 turns it off.
std::atomic<int> g_beep_request{0};
bool g_beep_on = true;

// The settings panel (F1, the extra menu key of keys.ini (none by default), hold Select then press Start or the Guide button on a controller;
// host/settings_panel.cpp). While it is open the
// emulation thread waits at the end of its frame (on_vblank), so the game stands still and makes no sound, and the window thread keeps
// drawing the last picture with the panel over it. The game's controller ports get nothing while it is open, and after it a port gets
// nothing until its buttons are all let go (the Enter or Cross that chose "Resume" must not reach the game).
settings_panel::Panel g_menu;
std::atomic<bool> g_window_closing{false};
std::atomic<bool> g_menu_hold{false};
// The sound's settings are g_keys' (keys.ini); the panel has none: the player's own device sets the volume.
std::vector<std::string> g_sound_devices;  // the PC's output devices, as SDL names them
std::string g_sound_open;     // the device that plays, as keys.ini writes it; "" is the system's default
std::string g_sound_wanted;   // the one that was asked for when it was opened
std::string g_sound_note;     // the page's message about the device
bool g_device_locked = false, g_slow_locked = false;  // SDL_AUDIO_DEVICE_NAME / PS2_AUDIO_STRETCH is set: keys.ini does not count
bool g_sound_played = false;  // a device was open at some time in this run
bool g_menu_redraw = false;  // show the picture again: the panel changed while the game sends none
settings_panel::Picture g_menu_picture;
SDL_Texture *g_menu_texture = nullptr;  // the panel for the SDL renderer (PS2_SDL_RENDERER=1)
int g_menu_texture_w = 0, g_menu_texture_h = 0;
Uint32 g_menu_opened_ticks = 0;
// What was down when the settings closed is not for the game: the key or button that closed them, or one that was still held. Only that one
// is left out, until it is let go or pressed anew; all others work at once. (A rule that waited until nothing at all was down left the whole
// keyboard dead when one release never came, as with the keys that Steam's desktop layout makes of a handheld's controls.)
bool g_key_ignored[SDL_NUM_SCANCODES] = {};
bool g_pad_ignore_now[4] = {};              // take what is down at the next look
std::uint16_t g_pad_ignored[4] = {};
Uint32 g_stick_ignored_until[4] = {};       // a stick that is still pushed: half a second at most
bool g_keyboard_last = false;   // the keyboard or the mouse was used last, not a controller: the panel names keys instead of buttons
SDL_JoystickID g_last_pad = -1;  // the controller that was used last, for the "Auto" controller style
bool g_settings_not_saved = false;
// The inner resolution (PS2_SCALE): the one of this run, and the one keys.ini holds for the next start (the menu changes that one).
int g_scale_now = 1, g_scale_next = 1;
bool g_other_renderer = false;  // PCSX2's renderer drew when the scale was last looked at
bool g_scale_locked = false;  // PS2_SCALE was set before the start: keys.ini does not count
// The filter of upscaled 2D art (PS2_SHARP_2D: 0 soft, 1 sharp, 2 sharpest), the same way: this run's and keys.ini's for the next start.
int g_sharp_now = 1, g_sharp_next = 1;
bool g_sharp_locked = false;
// A short note drawn over the picture for a moment after the menu is closed ("Saved", "Loaded"): the menu asked for a quick save or load
std::string g_note_text;  // not empty while the note is up
Uint32 g_note_until = 0;
slowhint::Watch g_slow_watch;  // the classic renderer is too slow for the resolution (show_speed looks once a second, the window's thread)
std::string g_slow_text;       // its line, waiting for show_notice
bool g_overlay_on = false;  // g_menu_picture is laid over the game's picture (the menu, or the note)
std::uint64_t g_script_extra = 0;  // the pad script's clock goes on while the menu is open (the game's frames stand still)

void refresh_title() {
    std::string title = g_speed_title;
    if (!g_notice_text.empty()) title = g_notice_text + "   |   " + title;
    if (!g_game_title.empty()) title = g_game_title + "   |   " + title;
    SDL_SetWindowTitle(g_window, title.c_str());
}

bool create_renderer() {
    g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_ACCELERATED);
    if (!g_renderer) g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
    if (!g_renderer) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

#ifdef __APPLE__
void destroy_metal_view() {
    if (!g_metal_view) return;
    SDL_Metal_DestroyView(g_metal_view);
    g_metal_view = nullptr;
}
#endif

bool attach_gpu() {
    if (std::getenv("PS2_SDL_RENDERER")) return false;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(g_window, &info)) return false;
    ps2::WindowTarget target;
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    target.width = static_cast<std::uint32_t>(w);
    target.height = static_cast<std::uint32_t>(h);
    switch (info.subsystem) {
#if defined(__APPLE__) && defined(SDL_VIDEO_DRIVER_COCOA)
    case SDL_SYSWM_COCOA:
        g_metal_view = SDL_Metal_CreateView(g_window);
        if (!g_metal_view) return false;
        target.kind = ps2::WindowTarget::Metal;
        target.surface = SDL_Metal_GetLayer(g_metal_view);
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_X11)
    case SDL_SYSWM_X11:
        target.kind = ps2::WindowTarget::X11;
        target.display = info.info.x11.display;
        target.window = static_cast<std::uint64_t>(info.info.x11.window);
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WAYLAND)
    case SDL_SYSWM_WAYLAND:
        target.kind = ps2::WindowTarget::Wayland;
        target.display = info.info.wl.display;
        target.surface = info.info.wl.surface;
        break;
#endif
#if defined(SDL_VIDEO_DRIVER_WINDOWS)
    case SDL_SYSWM_WINDOWS:
        target.kind = ps2::WindowTarget::Win32;
        target.display = info.info.win.hinstance;
        target.surface = info.info.win.window;
        break;
#endif
    default: return false;
    }
    const bool attached = ps2::attach_window(target);
#ifdef __APPLE__
    if (!attached) destroy_metal_view();
#endif
    return attached;
}

// A controller's stick, stretched from the pad's round gate to the console's square one (host/stick_map.hpp). An axis the keyboard
// or the mouse already pushed (not 0x80) is left alone; the keyboard's own diagonal is shorter on purpose (push_stick).
void stick(SDL_GameController *pad, SDL_GameControllerAxis ax, SDL_GameControllerAxis ay, std::uint8_t &x, std::uint8_t &y) {
    std::uint8_t px, py;
    stick_map::to_bytes(SDL_GameControllerGetAxis(pad, ax), SDL_GameControllerGetAxis(pad, ay), px, py);
    if (x == 0x80) x = px;
    if (y == 0x80) y = py;
}

void rumble(int port) {
    static double last_strong[4] = {};
    static bool last_weak[4] = {};
    static Uint32 sent[4] = {};
    SDL_GameController *pad = g_pads[port];
    if (!pad) return;
    const std::uint16_t motors = ps2::pad_rumble(port);
    const double strong = (motors >> 8) < 16 ? 0.0 : std::sqrt((motors >> 8) / 255.0);
    const bool weak = motors & 1u;
    const Uint32 now = SDL_GetTicks();
    if (std::fabs(strong - last_strong[port]) <= 0.08 && weak == last_weak[port] && (!(strong > 0.0 || weak) || now - sent[port] < 100)) return;
    if (g_pad_log && (strong != last_strong[port] || weak != last_weak[port]))
        std::fprintf(stderr, "[pad] frame %llu port %d rumble: large motor %u, small motor %s\n", static_cast<unsigned long long>(ps2::frames_run()), port + 1,
                     motors >> 8, weak ? "on" : "off");
    last_strong[port] = strong;
    last_weak[port] = weak;
    sent[port] = now;
    SDL_GameControllerRumble(pad, static_cast<Uint16>(strong * 65535.0), weak ? 0xFFFF : 0, strong > 0.0 || weak ? 200 : 0);
}

const char *pad_kind(SDL_GameController *pad) {
    switch (SDL_GameControllerGetType(pad)) {
    case SDL_CONTROLLER_TYPE_XBOX360: return "Xbox 360";
    case SDL_CONTROLLER_TYPE_XBOXONE: return "Xbox One/Series";
    case SDL_CONTROLLER_TYPE_PS3: return "DualShock 3";
    case SDL_CONTROLLER_TYPE_PS4: return "DualShock 4";
    case SDL_CONTROLLER_TYPE_PS5: return "DualSense";
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return "Switch Pro";
    case SDL_CONTROLLER_TYPE_VIRTUAL: return "virtual";
    default: return "generic";
    }
}

const char *or_unknown(const char *name) { return name ? name : "a controller"; }

struct ControllerDevice {
    int device_index = -1;
    SDL_JoystickID instance_id = -1;
    std::string guid;
    std::string name;
};

std::vector<ControllerDevice> g_controllers;

bool pad_no_hardware() {
    static const bool no_hardware = [] {
        const std::string value = ps2::os::env("PS2_PAD_NO_HARDWARE");
        return !value.empty() && value != "0";
    }();
    return no_hardware;
}

std::string joystick_guid_string(int device_index) {
    char buf[64] = {};
    SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(device_index), buf, sizeof buf);
    return std::string(buf);
}

void refresh_controllers() {
    g_controllers.clear();
    const bool no_hw = pad_no_hardware();
    const int n = SDL_NumJoysticks();
    for (int i = 0; i < n; ++i) {
        if (!SDL_IsGameController(i)) continue;
        if (no_hw && !SDL_JoystickIsVirtual(i)) continue;
        g_controllers.push_back(ControllerDevice{
            i,
            SDL_JoystickGetDeviceInstanceID(i),
            joystick_guid_string(i),
            or_unknown(SDL_GameControllerNameForIndex(i)),
        });
    }
}

int active_port1_controller_index() {
    if (!g_pads[0]) return -1;
    const SDL_JoystickID id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[0]));
    for (int i = 0; i < static_cast<int>(g_controllers.size()); ++i)
        if (g_controllers[i].instance_id == id) return i;
    return -1;
}

void rewrite_keys_file(const std::function<std::string(const std::string &)> &change, const char *what);

// Bind g_controllers[controller_idx] to Port 1 (g_pads[0]) without disturbing g_pads[1..3].
void bind_port1_controller(int controller_idx, bool persist) {
    if (controller_idx < 0 || controller_idx >= static_cast<int>(g_controllers.size())) return;
    const ControllerDevice &dev = g_controllers[controller_idx];
    const SDL_JoystickID cur_id = g_pads[0] ? SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[0])) : -1;
    if (cur_id != dev.instance_id) {
        int other_port = -1;
        for (int p = 1; p < ps2::pad_count(); ++p) {
            if (g_pads[p] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[p])) == dev.instance_id) {
                other_port = p;
                break;
            }
        }
        if (other_port > 0) {
            std::swap(g_pads[0], g_pads[other_port]);
            std::fprintf(stderr, "[pad] %s switched to port 1 (swapped with port %d)\n", dev.name.c_str(), other_port + 1);
        } else {
            if (g_pads[0]) {
                SDL_GameControllerClose(g_pads[0]);
                g_pads[0] = nullptr;
            }
            g_pads[0] = SDL_GameControllerOpen(dev.device_index);
            if (g_pads[0])
                std::fprintf(stderr, "[pad] %s (%s) selected for port 1\n", or_unknown(SDL_GameControllerName(g_pads[0])), pad_kind(g_pads[0]));
            else
                std::fprintf(stderr, "[pad] cannot open controller %d: %s\n", dev.device_index, SDL_GetError());
        }
    }
    g_keys.controller_port1_guid = dev.guid;
    g_keys.controller_port1_name = dev.name;
    if (persist) {
        rewrite_keys_file(
            [](const std::string &t) { return keymap::with_controller_port1(t, g_keys.controller_port1_guid, g_keys.controller_port1_name); },
            "controller");
    }
}

void match_port1_controller() {
    refresh_controllers();
    if (g_controllers.empty()) return;
    if (!g_keys.controller_port1_guid.empty()) {
        if (g_pads[0]) {
            const SDL_JoystickID cur_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[0]));
            for (const auto &dev : g_controllers) {
                if (dev.instance_id == cur_id && dev.guid == g_keys.controller_port1_guid) return;
            }
        }
        for (int i = 0; i < static_cast<int>(g_controllers.size()); ++i) {
            if (g_controllers[i].guid == g_keys.controller_port1_guid) {
                bind_port1_controller(i, false);
                return;
            }
        }
    }
    if (!g_pads[0]) {
        for (int i = 0; i < static_cast<int>(g_controllers.size()); ++i) {
            bool in_other = false;
            for (int p = 1; p < ps2::pad_count(); ++p)
                if (g_pads[p] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[p])) == g_controllers[i].instance_id)
                    in_other = true;
            if (!in_other) {
                bind_port1_controller(i, false);
                return;
            }
        }
    }
}

// a new controller takes the first free port, the second one plugs in player 2; with a multitap there are four
void open_pad(int device) {
    // The pad test (host/pad_test.cpp) plugs virtual controllers in and expects them in the first ports: with PS2_PAD_NO_HARDWARE=1
    // a real controller that is plugged in stays out, so it cannot take a port from the test's own pads.
    if (pad_no_hardware() && !SDL_JoystickIsVirtual(device)) return;
    const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(device);
    for (SDL_GameController *pad : g_pads)
        if (pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id) return;
    for (int port = 0; port < ps2::pad_count(); ++port)
        if (!g_pads[port]) {
            g_pads[port] = SDL_GameControllerOpen(device);
            if (g_pads[port]) std::fprintf(stderr, "[pad] %s (%s) in port %d\n", or_unknown(SDL_GameControllerName(g_pads[port])), pad_kind(g_pads[port]), port + 1);
            else std::fprintf(stderr, "[pad] cannot open controller %d: %s\n", device, SDL_GetError());
            return;
        }
    std::fprintf(stderr, "[pad] %s is not used: %s have a controller\n", or_unknown(SDL_GameControllerNameForIndex(device)),
                 ps2::pad_count() == 4 ? "the four ports" : "both ports");
}

void close_pad(SDL_JoystickID id) {
    for (int port = 0; port < ps2::pad_count(); ++port) {
        SDL_GameController *&pad = g_pads[port];
        if (!pad || SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) != id) continue;
        std::fprintf(stderr, "[pad] %s unplugged from port %d\n", or_unknown(SDL_GameControllerName(pad)), port + 1);
        SDL_GameControllerClose(pad);
        pad = nullptr;
    }
}

// --- PS2_PAD_SCRIPT: virtual controllers, to test without hardware ---
//
// PS2_PAD_SCRIPT=<file> plugs in virtual game controllers (SDL's virtual joysticks, which go through the same game controller
// code as a real pad) and plays a sequence on them, one step per line, at a video frame of the game:
//   <frame> plug <n> [sony]                   plugs in virtual controller n (0 to 3), as one of Sony's with "sony"
//   <frame> unplug <n>                        pulls it out again
//   <frame> button <n> <name> <frames>        holds a button: a b x y back guide start leftstick rightstick leftshoulder
//                                             rightshoulder dpup dpdown dpleft dpright
//   <frame> axis <n> <name> <value> <frames>  holds a stick or a trigger: leftx lefty rightx righty from -32768 to 32767 (0 is
//                                             the middle, negative is left or up), lefttrigger righttrigger from 0 to 32767
// Lines starting with # are comments. Controller input then counts while the window is in the background too, so a test
// does not depend on which window has the focus.
struct Step {
    enum Kind { kPlug, kUnplug, kButton, kAxis };
    std::uint64_t frame = 0, frames = 0;
    Kind kind = kPlug;
    int pad = 0, control = 0, value = 0;
};

struct Hold {
    std::uint64_t until = 0;
    int pad = 0, control = 0;
    bool axis = false;
};

struct VirtualPad {
    SDL_Joystick *joystick = nullptr;
    Uint16 low = 0, high = 0;
};

std::vector<Step> g_script;
std::size_t g_next_step = 0;
std::vector<Hold> g_holds;
VirtualPad g_virtual[4];

int SDLCALL virtual_rumble(void *user, Uint16 low, Uint16 high) {
    const int n = static_cast<int>(reinterpret_cast<std::intptr_t>(user));
    VirtualPad &v = g_virtual[n];
    if (low != v.low || high != v.high)
        std::fprintf(stderr, "[pad] frame %llu virtual controller %d rumbles: low %u high %u\n", static_cast<unsigned long long>(ps2::frames_run()), n, low, high);
    v.low = low;
    v.high = high;
    return 0;
}

Sint16 raw_axis(int control, int value) {
    // the game controller layer maps a trigger's whole joystick range onto 0..32767, so a trigger at rest is the joystick minimum
    if (control == SDL_CONTROLLER_AXIS_TRIGGERLEFT || control == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)
        return static_cast<Sint16>(std::clamp(value * 2 - 32768, -32768, 32767));
    return static_cast<Sint16>(std::clamp(value, -32768, 32767));
}

void load_pad_script(const std::string &path) {
    std::FILE *f = ps2::os::open(path, "r");
    if (!f) {
        std::fprintf(stderr, "[pad] cannot read %s\n", path.c_str());
        return;
    }
    char line[256];
    int number = 0;
    while (std::fgets(line, sizeof line, f)) {
        ++number;
        char what[32] = {}, name[32] = {};
        unsigned long long frame = 0, frames = 0;
        int pad = 0, value = 0;
        if (line[0] == '#') continue;
        const int fields = std::sscanf(line, "%llu %31s %d %31s", &frame, what, &pad, name);
        if (fields <= 0) continue;
        Step step;
        step.frame = frame;
        step.pad = pad;
        const std::string w = what;
        bool ok = fields >= 3 && pad >= 0 && pad < 4;
        if (ok && (w == "plug" || w == "unplug")) {
            step.kind = w == "plug" ? Step::kPlug : Step::kUnplug;
            step.value = std::string(name) == "sony";
        }
        else if (ok && w == "button" && std::sscanf(line, "%*u %*s %*d %*s %llu", &frames) == 1) {
            step.kind = Step::kButton;
            step.control = SDL_GameControllerGetButtonFromString(name);
            ok = step.control != SDL_CONTROLLER_BUTTON_INVALID;
        } else if (ok && w == "axis" && std::sscanf(line, "%*u %*s %*d %*s %d %llu", &value, &frames) == 2) {
            step.kind = Step::kAxis;
            step.control = SDL_GameControllerGetAxisFromString(name);
            step.value = value;
            ok = step.control != SDL_CONTROLLER_AXIS_INVALID;
        } else ok = false;
        if (!ok) {
            std::fprintf(stderr, "[pad] %s line %d is not a step: %s", path.c_str(), number, line);
            continue;
        }
        step.frames = frames;
        g_script.push_back(step);
    }
    std::fclose(f);
    std::stable_sort(g_script.begin(), g_script.end(), [](const Step &a, const Step &b) { return a.frame < b.frame; });
    std::fprintf(stderr, "[pad] playing %zu steps from %s on virtual controllers\n", g_script.size(), path.c_str());
}

void plug_virtual(int n, bool on, bool sony = false) {
    VirtualPad &v = g_virtual[n];
    if (on == (v.joystick != nullptr)) return;
    if (!on) {
        const SDL_JoystickID id = SDL_JoystickInstanceID(v.joystick);
        SDL_JoystickClose(v.joystick);
        v.joystick = nullptr;
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
            if (SDL_JoystickGetDeviceInstanceID(i) == id) {
                SDL_JoystickDetachVirtual(i);
                break;
            }
        return;
    }
    static const char *const kNames[4] = {"ps2run virtual controller 0", "ps2run virtual controller 1", "ps2run virtual controller 2",
                                          "ps2run virtual controller 3"};
    SDL_VirtualJoystickDesc desc;
    SDL_zero(desc);
    desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    desc.naxes = SDL_CONTROLLER_AXIS_MAX;
    desc.nbuttons = SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1;
    desc.name = kNames[n];
    if (sony) desc.vendor_id = 0x054C, desc.product_id = 0x0CE6;
    desc.userdata = reinterpret_cast<void *>(static_cast<std::intptr_t>(n));
    desc.Rumble = virtual_rumble;
    const int device = SDL_JoystickAttachVirtualEx(&desc);
    v.joystick = device >= 0 ? SDL_JoystickOpen(device) : nullptr;
    if (!v.joystick) {
        std::fprintf(stderr, "[pad] cannot attach virtual controller %d: %s\n", n, SDL_GetError());
        return;
    }
    SDL_JoystickSetVirtualAxis(v.joystick, SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_JOYSTICK_AXIS_MIN);
    SDL_JoystickSetVirtualAxis(v.joystick, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, SDL_JOYSTICK_AXIS_MIN);
}

// runs before SDL reads its events, which apply the values set here (and bring the plug and unplug events)
void play_pad_script() {
    static Uint32 last_ticks = SDL_GetTicks(), menu_ms = 0;
    const Uint32 ticks = SDL_GetTicks();
    if (g_menu.is_open()) {
        menu_ms += ticks - last_ticks;
        g_script_extra += menu_ms / 17;  // about one frame of the script per 1/60 s while the game waits
        menu_ms %= 17;
    }
    last_ticks = ticks;
    const std::uint64_t now = ps2::frames_run() + g_script_extra;
    for (auto h = g_holds.begin(); h != g_holds.end();) {
        if (now < h->until) {
            ++h;
            continue;
        }
        if (SDL_Joystick *j = g_virtual[h->pad].joystick) {
            if (h->axis) SDL_JoystickSetVirtualAxis(j, h->control, raw_axis(h->control, 0));
            else SDL_JoystickSetVirtualButton(j, h->control, SDL_RELEASED);
        }
        h = g_holds.erase(h);
    }
    for (; g_next_step < g_script.size() && g_script[g_next_step].frame <= now; ++g_next_step) {
        const Step &s = g_script[g_next_step];
        if (s.kind == Step::kPlug || s.kind == Step::kUnplug) {
            plug_virtual(s.pad, s.kind == Step::kPlug, s.value != 0);
            continue;
        }
        SDL_Joystick *j = g_virtual[s.pad].joystick;
        if (!j) {
            std::fprintf(stderr, "[pad] frame %llu: virtual controller %d is not plugged in\n", static_cast<unsigned long long>(now), s.pad);
            continue;
        }
        if (s.kind == Step::kAxis) SDL_JoystickSetVirtualAxis(j, s.control, raw_axis(s.control, s.value));
        else SDL_JoystickSetVirtualButton(j, s.control, SDL_PRESSED);
        g_holds.push_back(Hold{now + s.frames, s.pad, s.control, s.kind == Step::kAxis});
    }
}

// --- the key file ---

void apply_mouse_mode() {
    // a mouse that pushes a stick needs the pointer locked in the window, else it runs into the window's edge ("Controller" mode has no mouse)
    const bool want = g_window && (g_keys.mouse_stick != 0 || g_camera_drag) && g_keys.input_mode == keymap::InputMode::KeyboardMouse && !g_menu.is_open() && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS);
    if ((SDL_GetRelativeMouseMode() == SDL_TRUE) != want) SDL_SetRelativeMouseMode(want ? SDL_TRUE : SDL_FALSE);
    g_mouse_sum_x = g_mouse_sum_y = 0;
    g_mouse_vx = g_mouse_vy = 0.0;
}

void remember_keys_time() {
    std::error_code error;
    const auto t = std::filesystem::last_write_time(ps2::os::path(g_keys_path), error);
    if (!error) g_keys_time = t;
}

void sound_settings_changed();

// Reads keys.ini; writes it with the defaults when it is missing. A line that cannot be read is logged and ignored.
void load_keys() {
    std::string text;
    bool have = false;
    if (std::FILE *f = ps2::os::open(g_keys_path, "rb")) {
        char buffer[4096];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0) text.append(buffer, n);
        std::fclose(f);
        have = true;
    } else if (std::FILE *out = ps2::os::open(g_keys_path, "w")) {
        std::string defaults = keymap::default_file_text();
        // PS2_FIRST_KEYS=<file>: lines this game's start script wants in the first settings file (renderer, resolution, ...)
        if (std::FILE *f = ps2::os::open(ps2::os::env("PS2_FIRST_KEYS"), "rb")) {
            char buffer[4096];
            std::size_t n;
            while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0) defaults.append(buffer, n);
            std::fclose(f);
            text = defaults;
            have = true;
        }
        std::fwrite(defaults.data(), 1, defaults.size(), out);
        std::fclose(out);
        std::fprintf(stderr, "[keys] wrote %s with the default keys\n", g_keys_path.c_str());
    } else {
        std::fprintf(stderr, "[keys] cannot write %s: the default keys are used and cannot be changed\n", g_keys_path.c_str());
    }
    keymap::Config config = keymap::defaults();
    std::vector<std::string> problems;
    // A file of the first version whose keys nobody changed gets the keys of now; one with keys of the player's own stays as it is.
    if (have && keymap::upgrade(text)) {
        if (std::FILE *out = ps2::os::open(g_keys_path, "wb")) {
            std::fwrite(text.data(), 1, text.size(), out);
            std::fclose(out);
        }
        std::fprintf(stderr, "[keys] %s had the first version's default keys: they are the new ones now\n", g_keys_path.c_str());
    }
    if (have && keymap::rename_layout(text)) {
        if (std::FILE *out = ps2::os::open(g_keys_path, "wb")) {
            std::fwrite(text.data(), 1, text.size(), out);
            std::fclose(out);
        }
    }
    if (have) keymap::parse(text, config, problems);
    // The settings have no sound page: the player's own device sets the volume, so nothing an older file says may make the game quiet.
    config.volume = 100;
    config.mute = config.mute_background = false;
    config.sound_device.clear();
    // The app may write its choice of the renderer before the game's first start: then the file becomes the full one with that choice.
    if (have && text.starts_with(keymap::kAppMark)) {
        if (std::FILE *out = ps2::os::open(g_keys_path, "w")) {
            const std::string full = keymap::with_renderer(keymap::default_file_text(), config.renderer == 1);
            std::fwrite(full.data(), 1, full.size(), out);
            std::fclose(out);
        }
    }
    for (const std::string &p : problems) std::fprintf(stderr, "[keys] %s, %s\n", g_keys_path.c_str(), p.c_str());
    g_keys = config;
    ps2::set_deinterlace_mode(config.deinterlace);
    if (!g_look_forced && config.look >= 0) g_look = config.look;
    g_keys.look = g_look;
    apply_video_options();
    remember_keys_time();
    std::fprintf(stderr, "[keys] %s: %s%zu problem%s; mouse stick %s\n", g_keys_path.c_str(), have ? "read, " : "defaults, ", problems.size(),
                 problems.size() == 1 ? "" : "s", g_keys.mouse_stick == 0 ? "off" : g_keys.mouse_stick == 1 ? "left" : "right");
    apply_mouse_mode();
    sound_settings_changed();
}

// when the window gets the focus back, and when the panel opens: pick up changes the player made to keys.ini
void reload_keys_if_changed() {
    if (g_keys_path.empty()) return;
    std::error_code error;
    const auto t = std::filesystem::last_write_time(ps2::os::path(g_keys_path), error);
    if (error || t != g_keys_time) load_keys();  // missing: written again with the defaults
}

// A stick pushed by keys: all the way in a direction; two keys make a diagonal that is as far from the middle as a straight push
// (not 1.4 times as far, which the game would take as a push past the stick's circle).
void push_stick(int dx, int dy, std::uint8_t &x, std::uint8_t &y) {
    const bool diagonal = dx != 0 && dy != 0;
    if (dx) x = diagonal ? static_cast<std::uint8_t>(0x80 + dx * 90) : (dx < 0 ? 0x00 : 0xFF);
    if (dy) y = diagonal ? static_cast<std::uint8_t>(0x80 + dy * 90) : (dy < 0 ? 0x00 : 0xFF);
}

// the mouse as a stick: how fast it moves, sampled every 16 ms (the window thread runs more often than the game's frames)
void mouse_stick_value(std::uint8_t &x, std::uint8_t &y) {
    const Uint32 now = SDL_GetTicks();
    const Uint32 dt = now - g_mouse_sample;
    if (dt >= 16) {
        g_mouse_vx = g_mouse_vx * 0.5 + 0.5 * g_mouse_sum_x / dt;
        g_mouse_vy = g_mouse_vy * 0.5 + 0.5 * g_mouse_sum_y / dt;
        g_mouse_sum_x = g_mouse_sum_y = 0;
        g_mouse_sample = now;
    }
    const auto level = [&](double v) {
        double d = v * 60.0 * g_keys.mouse_speed;
        // past the game's own dead zone at once, so slow mouse moves still turn the camera
        if (std::abs(d) > 2.0) d += std::copysign(g_keys.mouse_deadzone * 127.0, d);
        return static_cast<std::uint8_t>(std::clamp(128.0 + d, 0.0, 255.0));
    };
    x = level(g_keys.mouse_invert & 1 ? -g_mouse_vx : g_mouse_vx);
    y = level(g_keys.mouse_invert & 2 ? -g_mouse_vy : g_mouse_vy);
}

// The camera with the middle button. The game does not turn it until the stick is pushed four fifths of the way, slowly there (0xE8) and at
// most about 80 degrees a second. So the mouse's way is kept, and the stick stays pushed until the camera has gone it.
void camera_drag_value(std::uint8_t &x, std::uint8_t &y) {
    static double left[2] = {};
    static Uint32 last = 0;
    const Uint32 now = SDL_GetTicks();
    const double dt = std::min<Uint32>(now - last, 50);
    if (now - last > 200) left[0] = left[1] = 0;
    last = now;
    int w = 0, h = 0;
    SDL_GetWindowSize(g_window, &w, &h);
    const double scale = 720.0 / std::max(h, 1) * g_keys.mouse_speed;
    const int moved[2] = {g_mouse_sum_x, g_mouse_sum_y};
    g_mouse_sum_x = g_mouse_sum_y = 0;
    std::uint8_t *const out[2] = {&x, &y};
    for (int i = 0; i < 2; ++i) {
        // (a third of a second at most: the camera stops soon after the hand)
        left[i] = std::clamp(left[i] + moved[i] * scale * (g_keys.mouse_invert >> i & 1 ? -1 : 1), -270.0, 270.0);
        const double way = std::abs(left[i]);
        if (way < 4) continue;
        const bool fast = way > 40;
        const int push = fast ? 127 : 104;
        *out[i] = static_cast<std::uint8_t>(left[i] < 0 ? 128 - push : 128 + push);
        left[i] -= std::copysign(std::min(way, dt * (fast ? 0.8 : 0.4)), left[i]);
    }
}

// When each key and mouse button went down, from the window's events. A tap can be over before the next look at the keyboard, or between two
// looks of the game, which reads the controller 30 times a second in its menus: every press counts for at least kShortestPress.
constexpr Uint32 kShortestPress = 70;
Uint32 g_key_down_at[SDL_NUM_SCANCODES] = {};
Uint32 g_mouse_down_at[8] = {};
bool g_mouse_down[8] = {};
Uint32 g_focus_at = 0;  // when the window came to the front: the click that did it is not one for the game

// A key that is held repeats many times a second. After a pause a "repeat" is a new press, only the release before it never came (Steam's
// overlay or its desktop layout can lose one): without this, F1 or View + Menu could stay dead.
void lost_release(SDL_Event &e) {
    static Uint32 last[SDL_NUM_SCANCODES] = {};
    if (e.type != SDL_KEYDOWN || e.key.keysym.scancode >= SDL_NUM_SCANCODES) return;
    const Uint32 now = std::max<Uint32>(SDL_GetTicks(), 1);
    Uint32 &at = last[e.key.keysym.scancode];
    if (e.key.repeat && now - at > 1200) e.key.repeat = 0;
    at = now;
}

void note_key_event(const SDL_Event &e) {
    const Uint32 now = std::max<Uint32>(SDL_GetTicks(), 1);
    if (e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.scancode < SDL_NUM_SCANCODES) g_key_down_at[e.key.keysym.scancode] = now;
    if ((e.type == SDL_KEYUP || (e.type == SDL_KEYDOWN && !e.key.repeat)) && e.key.keysym.scancode < SDL_NUM_SCANCODES) g_key_ignored[e.key.keysym.scancode] = false;
    if (e.type == SDL_MOUSEBUTTONDOWN && e.button.button < 8 && now - g_focus_at > 200 && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS)) {
        g_mouse_down[e.button.button] = true;
        g_mouse_down_at[e.button.button] = now;
    }
    if (e.type == SDL_MOUSEBUTTONUP && e.button.button < 8) g_mouse_down[e.button.button] = false;
    if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) g_focus_at = now;
    if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {  // nothing stays down behind another window
        std::fill(std::begin(g_key_down_at), std::end(g_key_down_at), 0);
        std::fill(std::begin(g_mouse_down_at), std::end(g_mouse_down_at), 0);
        std::fill(std::begin(g_mouse_down), std::end(g_mouse_down), false);
    }
}

// From now on: see g_key_ignored.
void ignore_held() {
    const Uint8 *keys = SDL_GetKeyboardState(nullptr);
    for (int i = 0; i < SDL_NUM_SCANCODES; ++i) g_key_ignored[i] = keys[i] != 0;
    std::fill(std::begin(g_key_down_at), std::end(g_key_down_at), 0);
    std::fill(std::begin(g_mouse_down_at), std::end(g_mouse_down_at), 0);
    std::fill(std::begin(g_mouse_down), std::end(g_mouse_down), false);
    for (int port = 0; port < 4; ++port) g_pad_ignore_now[port] = true, g_stick_ignored_until[port] = SDL_GetTicks() + 500;
}

// --- a name, typed ---
// While the game shows its keyboard on the screen the real one types: letters go into the game's own text, Backspace takes the last one
// away, Enter chooses the game's Enter key, Escape goes back. The arrows still move over the keys on the screen; Enter then presses the
// one they are on, until something is typed again.
std::uint32_t g_name_entry = 0;        // the text of the open keyboard, 0: closed
std::deque<std::uint16_t> g_presses;   // buttons for the game, one after the other
Uint32 g_press_until = 0;
int g_name_row = 0;                    // the row of the key that is selected on the screen
bool g_name_whole = false, g_name_moved = false;  // nothing typed yet: the first letter replaces the name; the arrows chose a key

std::string g_name_wanted;     // what the player typed
bool g_name_dirty = false;     // and it is not in the game yet

void follow_name_entry() {
    const std::uint32_t now = castaway::name_entry();
    if (now == g_name_entry) return;
    if (!g_name_entry) {
        g_name_row = 0;
        g_presses.clear();
        if (!SDL_IsTextInputActive()) SDL_StartTextInput();
    }
    if (!now) ignore_held();  // the Enter that closed it is not one for the page behind it
    g_name_entry = now;
    g_name_dirty = false;
    g_name_whole = true;
    g_name_moved = false;
}

std::string name_text() {
    std::string text;
    for (int i = 0; i <= castaway::kNameLength; ++i) {
        const std::uint16_t c = ps2::ld16(g_name_entry + 2 * i);
        if (!c) break;
        text += static_cast<char>(c);
    }
    return text;
}

void set_name_text(const std::string &text) {
    for (std::size_t i = 0; i <= text.size(); ++i) ps2::st16(g_name_entry + 2 * static_cast<std::uint32_t>(i), i < text.size() ? static_cast<std::uint8_t>(text[i]) : 0);
}

// The game only draws the name again after a key of its own. So the new name goes in with one letter too many, and the game's Backspace
// (Square) takes that one away. kNameCheck: the letter is gone even if the game missed the press.
constexpr std::uint16_t kNameCheck = 0xFFFF;

void want_name(const std::string &name) {
    g_name_wanted = name;
    g_name_dirty = true;
    g_name_whole = g_name_moved = false;
}

void write_wanted_name() {
    if (!g_name_dirty) return;
    g_name_dirty = false;
    set_name_text(g_name_wanted + "x");
    g_presses.push_back(kSquare);
    g_presses.push_back(kNameCheck);
}

std::string name_now() { return g_name_dirty || (!g_presses.empty() && g_presses.back() == kNameCheck) ? g_name_wanted : name_text(); }

void type_name(const char *text) {
    std::string name = g_name_whole ? "" : name_now();
    for (; *text; ++text) {
        const unsigned char c = static_cast<unsigned char>(*text);
        if ((c < 128 && std::isalnum(c)) || std::strchr(" .-'", c))
            if (name.size() + 1 < static_cast<std::size_t>(castaway::kNameLength)) name += static_cast<char>(c);  // (room for the letter too many)
    }
    want_name(name);
}

bool name_event(const SDL_Event &e) {
    if (!g_name_entry) return false;
    if (e.type == SDL_TEXTINPUT) {
        type_name(e.text.text);
        return true;
    }
    if (e.type != SDL_KEYDOWN) return false;
    const auto move = [](std::uint16_t button, int rows) {
        if (g_presses.size() > 6) return;  // a held arrow does not run on after it is let go
        g_presses.push_back(button);
        g_name_row = (g_name_row + rows + castaway::kNameRows) % castaway::kNameRows;
        g_name_moved = true;
    };
    switch (e.key.keysym.scancode) {
    case SDL_SCANCODE_UP: move(kUp, -1); return true;
    case SDL_SCANCODE_DOWN: move(kDown, 1); return true;
    case SDL_SCANCODE_LEFT: move(kLeft, 0); return true;
    case SDL_SCANCODE_RIGHT: move(kRight, 0); return true;
    case SDL_SCANCODE_BACKSPACE: {
        std::string name = name_now();
        if (!name.empty()) name.pop_back();
        want_name(name);
        return true;
    }
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER:
        if (e.key.repeat || (!g_presses.empty() && g_presses.back() != kNameCheck)) return true;
        write_wanted_name();
        if (!g_name_moved) {
            const int last = castaway::kNameRows - 1, down = last - g_name_row, up = g_name_row + 1;
            for (int i = 0; i < std::min(down, up); ++i) g_presses.push_back(down <= up ? kDown : kUp);
            g_name_row = last;
        }
        g_name_whole = false;
        g_presses.push_back(kCross);
        return true;
    case SDL_SCANCODE_ESCAPE:
        if (!e.key.repeat) g_presses.push_back(kTriangle);
        return true;
    default: return false;
    }
}

// the button of the queue that is down now: each for two of the game's looks at the controller, with as long a pause after it
std::uint16_t queued_press() {
    if (g_presses.empty() && g_name_entry) write_wanted_name();
    if (!g_presses.empty() && g_presses.front() == kNameCheck) {
        if (g_name_entry && name_text() == g_name_wanted + "x") set_name_text(g_name_wanted);
        g_presses.pop_front();
    }
    if (g_presses.empty()) return 0;
    const Uint32 now = SDL_GetTicks();
    if (!g_press_until) g_press_until = now + 2 * kShortestPress;
    const Sint32 left = static_cast<Sint32>(g_press_until - now);
    if (left > static_cast<Sint32>(kShortestPress)) return g_presses.front();
    if (left <= 0) {
        g_presses.pop_front();
        g_press_until = 0;
    }
    return 0;
}

// Does the key file give this mouse button, or the wheel, to a button of the game?
bool bound(int input) {
    for (const auto &inputs : g_keys.inputs)
        if (std::find(inputs.begin(), inputs.end(), input) != inputs.end()) return true;
    return false;
}

std::deque<std::uint16_t> g_wheel_presses;  // the wheel's notches, each held and let go long enough for the game to see it once

std::uint16_t wheel_press() {
    static Uint32 since = 0;
    if (g_wheel_presses.empty()) return since = 0, std::uint16_t{0};
    const Uint32 now = std::max<Uint32>(SDL_GetTicks(), 1);
    if (!since) since = now;
    if (now - since < kShortestPress) return g_wheel_presses.front();
    if (now - since >= 2 * kShortestPress) g_wheel_presses.pop_front(), since = 0;
    return 0;
}

// the keyboard and the mouse as the first controller
void read_keyboard(std::uint16_t &pressed, std::uint8_t &lx, std::uint8_t &ly, std::uint8_t &rx, std::uint8_t &ry) {
    using castaway::Screen;
    static const std::uint16_t kDpad[] = {kUp, kDown, kLeft, kRight};
    const Uint8 *keys = SDL_GetKeyboardState(nullptr);
    const Uint32 now = SDL_GetTicks();
    const auto fresh = [&](Uint32 at) { return at && now - at < kShortestPress; };
    const auto button = [&](int b) { return g_mouse_down[b] || fresh(g_mouse_down_at[b]); };
    const auto down = [&](int input) {
        switch (input) {
        case keymap::kMouseLeft: return button(SDL_BUTTON_LEFT);
        case keymap::kMouseMiddle: return button(SDL_BUTTON_MIDDLE);
        case keymap::kMouseRight: return button(SDL_BUTTON_RIGHT);
        case keymap::kMouseX1: return button(SDL_BUTTON_X1);
        case keymap::kMouseX2: return button(SDL_BUTTON_X2);
        case keymap::kWheelUp: return static_cast<Sint32>(g_wheel_up_until - now) > 0;
        case keymap::kWheelDown: return static_cast<Sint32>(g_wheel_down_until - now) > 0;
        default: return !g_name_entry && input > 0 && input < SDL_NUM_SCANCODES && ((keys[input] != 0 && !g_key_ignored[input]) || fresh(g_key_down_at[input]));
        }
    };
    const auto any = [&](int action) {
        for (int input : g_keys.inputs[action])
            if (down(input)) return true;
        return false;
    };
    pressed |= queued_press() | wheel_press();
    // Nobody holds Select for long. Its key (Tab) is also what Steam's desktop layout makes of View, and a release that never comes must not
    // leave it down for ever: after a second it is let go.
    for (const int input : g_keys.inputs[keymap::Select])
        if (input > 0 && input < SDL_NUM_SCANCODES && keys[input] && now - g_key_down_at[input] > 1000) g_key_ignored[input] = true;
    // The keys do what the screen needs. A key that is held while the screen changes belongs to the screen it was pressed on: the Enter
    // that opens the pause menu does not also choose its first entry, and a held walk key does not run through a menu that opens.
    const Screen screen = castaway::screen();
    static Screen pressed_on[keymap::ActionCount] = {};
    static bool was_down[keymap::ActionCount] = {};
    const auto held_from = [&](int action, Screen &from) {
        const bool is = any(action);
        if (is && !was_down[action]) pressed_on[action] = screen;
        was_down[action] = is;
        from = pressed_on[action];
        return is;
    };
    for (int i = 0; i < 4; ++i)
        if (any(keymap::DpadUp + i)) pressed |= kDpad[i];
    static const struct {
        int action;
        std::uint16_t mask;
    } kButtons[] = {
        {keymap::Circle, kCircle}, {keymap::Square, kSquare}, {keymap::Triangle, kTriangle}, {keymap::L1, kL1}, {keymap::R1, kR1},
        {keymap::L2, kL2},         {keymap::R2, kR2},         {keymap::L3, kL3},             {keymap::R3, kR3}, {keymap::Select, kSelect},
    };
    for (const auto &b : kButtons)
        if (any(b.action)) pressed |= b.mask;
    // Confirm and Start: in the menus Start does nothing, so its key confirms there; the first screen only takes Start, so both are Start.
    Screen from{};
    if (held_from(keymap::Cross, from)) pressed |= from == Screen::title ? kCross | kStart : kCross;
    if (held_from(keymap::Start, from)) pressed |= from == Screen::menu ? kCross : kStart;
    if (any(keymap::Rage)) pressed |= kL3 | kR3;
    // the walk keys: the left stick, and the D-pad in the menus, which do not listen to the stick
    bool walk[4] = {};
    for (int i = 0; i < 4; ++i) {
        const bool is = held_from(keymap::LeftUp + i, from);
        if (screen == Screen::play) walk[i] = is;
        else if (is && from != Screen::play) pressed |= kDpad[i];
    }
    // two opposite keys together cancel each other
    const int ldx = (walk[3] ? 1 : 0) - (walk[2] ? 1 : 0);
    const int ldy = (walk[1] ? 1 : 0) - (walk[0] ? 1 : 0);
    const int rdx = (any(keymap::RightRight) ? 1 : 0) - (any(keymap::RightLeft) ? 1 : 0);
    const int rdy = (any(keymap::RightDown) ? 1 : 0) - (any(keymap::RightUp) ? 1 : 0);
    push_stick(ldx, ldy, lx, ly);
    push_stick(rdx, rdy, rx, ry);
    if (ldx || ldy) {
        g_last_dx = ldx;
        g_last_dy = ldy;
    }
    // The roll: God of War's evade is a push of the right stick. While the roll key is held the walk keys push it too (the left
    // stick keeps its push, so Kratos faces the way he rolls); held with no walk key, it rolls the way he was last walking.
    if (any(keymap::Roll)) {
        const bool walking = ldx || ldy;
        push_stick(walking ? ldx : g_last_dx, walking ? ldy : g_last_dy, rx, ry);
    }
    if (g_keys.mouse_stick) {
        std::uint8_t mx = 0x80, my = 0x80;
        mouse_stick_value(mx, my);
        std::uint8_t &sx = g_keys.mouse_stick == 1 ? lx : rx, &sy = g_keys.mouse_stick == 1 ? ly : ry;
        if (sx == 0x80) sx = mx;
        if (sy == 0x80) sy = my;
    } else if (g_camera_drag) {
        std::uint8_t mx = 0x80, my = 0x80;
        camera_drag_value(mx, my);
        if (rx == 0x80) rx = mx;
        if (ry == 0x80) ry = my;
    }
}

// What "Auto" goes by, for the pictures and the layout: the controller that was used last, else the first one. No controller: not Xbox.
bool auto_is_xbox() {
    SDL_GameController *pad = g_last_pad >= 0 ? SDL_GameControllerFromInstanceID(g_last_pad) : nullptr;
    return xbox_pad(pad ? pad : g_pads[0]);
}

// The controller style is only the pictures, the button layout only what the buttons do; each has its own "Auto", by the controller.
bool playstation_style() { return g_keys.button_style > 0 ? g_keys.button_style == 2 : !auto_is_xbox(); }
bool ps2_layout() { return g_keys.button_layout > 0 ? g_keys.button_layout == 2 : !auto_is_xbox(); }

// The game goes back with Triangle and opens the inventory with Circle. In the Xbox layout (button_layout in keys.ini) the controller's two
// buttons change places, whatever kind it is; apply_button_style puts the pictures of the buttons that really do it in the game's texts.
const keymap::PadBind &pad_input(int action) {
    if (!ps2_layout() && ps2::tex_pack_loaded() && (action == keymap::Triangle || action == keymap::Circle))
        action = action == keymap::Triangle ? keymap::Circle : keymap::Triangle;
    return g_keys.pad_inputs[action];
}

bool pad_bind_pressed(SDL_GameController *pad, const keymap::PadBind &bind, std::uint8_t *pressure = nullptr) {
    if (!pad || bind.kind == keymap::PadBindKind::None || bind.code < 0) return false;
    switch (bind.kind) {
    case keymap::PadBindKind::Button:
        return SDL_GameControllerGetButton(pad, static_cast<SDL_GameControllerButton>(bind.code)) != 0;
    case keymap::PadBindKind::AxisPos: {
        const auto axis = static_cast<SDL_GameControllerAxis>(bind.code);
        const int v = SDL_GameControllerGetAxis(pad, axis);
        if (axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
            if (v <= 2000) return false;
            if (pressure) *pressure = static_cast<std::uint8_t>(std::max(1, v * 255 / 32767));
            return true;
        }
        return v > 16384;
    }
    case keymap::PadBindKind::AxisNeg: {
        const auto axis = static_cast<SDL_GameControllerAxis>(bind.code);
        const int v = SDL_GameControllerGetAxis(pad, axis);
        return v < -16384;
    }
    default:
        return false;
    }
}

void poll_port(int port) {
    static bool plugged[4] = {};
    SDL_GameController *pad = g_pads[port];
    if (port > 0 && plugged[port] != (pad != nullptr)) {
        plugged[port] = pad != nullptr;
        ps2::set_pad_connected(port, plugged[port]);
    }
    std::uint16_t pressed = 0;
    std::uint8_t l2 = 0xFF, r2 = 0xFF;
    std::uint8_t lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80;
    const bool use_kb = (port == 0 && g_keys.input_mode == keymap::InputMode::KeyboardMouse);
    const bool use_pad = pad != nullptr;
    static Uint32 select_since[4] = {}, select_tap_until[4] = {};
    static bool select_combo[4] = {};
    if (!use_pad) select_since[port] = select_tap_until[port] = 0, select_combo[port] = false;  // pulled out with Select down: not for the next one
    if (use_kb) read_keyboard(pressed, lx, ly, rx, ry);
    const std::uint16_t by_keys = pressed;
    const bool stick_by_keys = lx != 0x80 || ly != 0x80, camera_by_keys = rx != 0x80 || ry != 0x80;
    pressed = 0;
    if (use_pad) {
        static const struct {
            int action;
            std::uint16_t mask;
        } kDynamicPadButtons[] = {
            {keymap::Cross, kCross},       {keymap::Circle, kCircle},     {keymap::Square, kSquare},     {keymap::Triangle, kTriangle},
            {keymap::L1, kL1},             {keymap::R1, kR1},             {keymap::L3, kL3},             {keymap::R3, kR3},
            {keymap::Start, kStart},       {keymap::DpadUp, kUp},         {keymap::DpadDown, kDown},     {keymap::DpadLeft, kLeft},
            {keymap::DpadRight, kRight},
        };
        for (const auto &b : kDynamicPadButtons)
            if (pad_bind_pressed(pad, pad_input(b.action))) pressed |= b.mask;
        if (pad_bind_pressed(pad, g_keys.pad_inputs[keymap::Rage])) pressed |= kL3 | kR3;
        // Select, then Start opens the settings, and the game must get neither. So the game gets this Select late: once it has been
        // held for 300 ms without Start, or as a short press when it is let go without Start. (Start first and then Select would
        // already have reached the game: the way is Select first.) A Select of the keyboard (Tab) is not held back.
        const bool sel = pad_bind_pressed(pad, g_keys.pad_inputs[keymap::Select]);
        const bool st = pad_bind_pressed(pad, g_keys.pad_inputs[keymap::Start]);
        const Uint32 now = SDL_GetTicks();
        if (ps2::g_options.netplay_enabled) {
            if (sel) pressed |= kSelect;
            select_since[port] = select_tap_until[port] = 0;
            select_combo[port] = false;
        } else {
            bool select_to_game = false;
            if (sel) {
                if (!select_since[port]) select_since[port] = now ? now : 1;
                if (st) select_combo[port] = true;
                select_to_game = !select_combo[port] && now - select_since[port] >= 300;
            } else {
                if (select_since[port] && !select_combo[port]) select_tap_until[port] = now + 80;
                select_since[port] = 0;
                select_combo[port] = false;
            }
            if (select_to_game || static_cast<Sint32>(select_tap_until[port] - now) > 0) pressed |= kSelect;
            if (sel && st) pressed &= ~kStart;
        }
        std::uint8_t l2_p = 0xFF, r2_p = 0xFF;
        if (!(pressed & kL2) && pad_bind_pressed(pad, g_keys.pad_inputs[keymap::L2], &l2_p)) {
            pressed |= kL2;
            l2 = l2_p;
        }
        if (!(pressed & kR2) && pad_bind_pressed(pad, g_keys.pad_inputs[keymap::R2], &r2_p)) {
            pressed |= kR2;
            r2 = r2_p;
        }
        stick(pad, SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY, lx, ly);
        stick(pad, SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY, rx, ry);
    }
    // (the keyboard's part of this is in read_keyboard)
    if (g_menu.is_open()) g_pad_ignored[port] = 0;
    else if (std::exchange(g_pad_ignore_now[port], false)) g_pad_ignored[port] = pressed;
    g_pad_ignored[port] &= pressed;
    pressed &= static_cast<std::uint16_t>(~g_pad_ignored[port]);
    if (g_pad_ignored[port] & kL2) l2 = 0xFF;
    if (g_pad_ignored[port] & kR2) r2 = 0xFF;
    if (g_stick_ignored_until[port]) {
        const auto rests = [](int v) { return std::abs(v - 0x80) < 40; };
        const bool left = stick_by_keys || (rests(lx) && rests(ly)), right = camera_by_keys || (rests(rx) && rests(ry));
        if ((left && right) || static_cast<Sint32>(SDL_GetTicks() - g_stick_ignored_until[port]) >= 0) g_stick_ignored_until[port] = 0;
        if (!left) lx = ly = 0x80;
        if (!right) rx = ry = 0x80;
    }
    pressed |= by_keys;
    if (g_menu.is_open()) {
        pressed = 0;
        lx = ly = rx = ry = 0x80;
        l2 = r2 = 0xFF;
    } else {
        rumble(port);  // while the game waits its rumble is not sent again, so it stops after 200 ms
    }
    static std::uint64_t last[4] = {~0ull, ~0ull, ~0ull, ~0ull};
    const std::uint64_t state = pressed | (static_cast<std::uint64_t>(rx) << 16) | (static_cast<std::uint64_t>(ry) << 24) | (static_cast<std::uint64_t>(lx) << 32) |
                                (static_cast<std::uint64_t>(ly) << 40) | (static_cast<std::uint64_t>(l2) << 48) | (static_cast<std::uint64_t>(r2) << 56);
    if (state == last[port]) return;
    last[port] = state;
    if (g_pad_log) {
        static const char *const kNames[16] = {"select", "l3", "r3", "start", "up", "right", "down", "left",
                                               "l2", "r2", "l1", "r1", "triangle", "circle", "cross", "square"};
        std::string names;
        for (int i = 0; i < 16; ++i)
            if (pressed & (1u << i)) names += std::string(" ") + kNames[i];
        std::fprintf(stderr, "[pad] frame %llu port %d buttons %04X%s, left stick %u %u, right stick %u %u, l2 %u r2 %u\n",
                     static_cast<unsigned long long>(ps2::frames_run()), port + 1, pressed, names.empty() ? " none" : names.c_str(), lx, ly, rx, ry,
                     pressed & kL2 ? l2 : 0, pressed & kR2 ? r2 : 0);
    }
    ps2::set_pad_pressure(8, l2, port);
    ps2::set_pad_pressure(9, r2, port);
    ps2::set_pad_buttons(pressed, port);
    ps2::set_pad_axis(0, rx, port);
    ps2::set_pad_axis(1, ry, port);
    ps2::set_pad_axis(2, lx, port);
    ps2::set_pad_axis(3, ly, port);
}

// keys.ini with some lines changed (`change` maps the file's text to the new text, e.g. with keymap::with_look), the other lines as they are
void rewrite_keys_file(const std::function<std::string(const std::string &)> &change, const char *what) {
    if (g_keys_path.empty()) return;
    std::string text;
    if (std::FILE *f = ps2::os::open(g_keys_path, "rb")) {
        char buffer[4096];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0) text.append(buffer, n);
        std::fclose(f);
    } else {
        text = keymap::default_file_text();
    }
    text = change(text);
    if (std::FILE *out = ps2::os::open(g_keys_path, "wb")) {
        std::fwrite(text.data(), 1, text.size(), out);
        std::fclose(out);
        remember_keys_time();
        g_settings_not_saved = false;
    } else {
        std::fprintf(stderr, "[keys] cannot write %s: the %s is kept until the game closes\n", g_keys_path.c_str(), what);
        g_settings_not_saved = true;
    }
}

// --- the settings panel ---

// 0 a window, 1 borderless, 2 fullscreen. On Linux the last two are the same: the compositor owns the screen's mode.
int display_now() {
    if (!(SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN)) return 0;
    return g_keys.display == 2 ? 2 : 1;
}

void set_display(int mode, bool keep = true) {
    Uint32 flags = mode ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0;
#ifdef _WIN32
    if (mode == 2) {
        SDL_DisplayMode desktop;
        if (SDL_GetDesktopDisplayMode(std::max(0, SDL_GetWindowDisplayIndex(g_window)), &desktop) == 0) SDL_SetWindowDisplayMode(g_window, &desktop);
        flags = SDL_WINDOW_FULLSCREEN;
        if (SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN) SDL_SetWindowFullscreen(g_window, 0);  // from borderless
    }
#endif
    if (SDL_SetWindowFullscreen(g_window, flags) != 0) std::fprintf(stderr, "[video] display mode %s: %s\n", keymap::display_word(mode), SDL_GetError());
    if (!keep) return;
    g_keys.display = mode;
    rewrite_keys_file([mode](const std::string &t) { return keymap::with_display(t, mode); }, "display mode");
    std::fprintf(stderr, "[menu] display mode %s\n", keymap::display_word(mode));
}

// Alt+Enter and F11: between the window and the kind of full screen that was used last
void toggle_fullscreen() {
    static int full = 1;
    if (g_keys.display > 0) full = g_keys.display;
    set_display(display_now() ? 0 : full);
}

void menu_paint(bool show_again = true);

// The pictures of the style and the layout: a texture pack laid over the game's own, which are PlayStation's in the PS2's layout. It is
// switched when one of the two, or the controller, is another one.
void apply_button_style() {
    static int now = -1;
    const bool playstation = playstation_style(), original = ps2_layout();
    const int wanted = (playstation ? 1 : 0) | (original ? 2 : 0);
    if (now == wanted) return;
    now = wanted;
    if (!playstation || !original) ps2::set_tex_pack_set(original ? 0 : playstation ? 2 : 1);
    ps2::set_tex_pack_on(!playstation || !original);
    std::fprintf(stderr, "[menu] controller style: %s%s, button layout: %s%s\n", playstation ? "PlayStation" : "Xbox", g_keys.button_style > 0 ? "" : " (auto)",
                 original ? "DualShock" : "Xbox", g_keys.button_layout > 0 ? "" : " (auto)");
    if (g_menu.is_open()) menu_paint();
}

void window_pixels(int &w, int &h) {
    w = h = 0;
    if (g_renderer) SDL_GetRendererOutputSize(g_renderer, &w, &h);
    else SDL_GetWindowSizeInPixels(g_window, &w, &h);
}

// How far the panel's resolution goes: the painter's memory for more than 4x would be too large, PCSX2's renderer takes 8.
int max_scale() {
    const ps2::gs::Backend *b = ps2::gs::backend_on() ? ps2::gs::g_backend.load() : nullptr;
    return b ? static_cast<int>(b->max_scale) : 4;
}

// The resolution of now into keys.ini for the next start.
void keep_scale(int scale) {
    g_keys.scale = scale;
    rewrite_keys_file([scale](const std::string &t) { return keymap::with_scale(t, scale); }, "resolution");
}

// The panel to the one who draws the window, nullptr: none.
void show_panel(const settings_panel::Picture *p) {
    const std::uint32_t *rgba = p ? p->rgba.data() : nullptr;
    const std::uint32_t w = p ? static_cast<std::uint32_t>(p->width) : 0, h = p ? static_cast<std::uint32_t>(p->height) : 0;
    const std::uint32_t x = p ? static_cast<std::uint32_t>(p->x) : 0, y = p ? static_cast<std::uint32_t>(p->y) : 0;
    if (const ps2::gs::Backend *b = ps2::gs::backend()) {
        b->overlay(rgba, w, h, x, y);
        return;
    }
#ifdef PS2_GPU
    ps2::gs::gpu::set_overlay(rgba, w, h, x, y);
#endif
}

// Makes the panel (the menu, or the note after it) for the window's size and hands it to the one who draws (or takes it away).
settings_panel::Values panel_values() {
    settings_panel::Values v;
    v.display = display_now();
    v.resolution = static_cast<int>(ps2::video_scale());
    v.max_resolution = max_scale();
    v.wide = ps2::widescreen_wanted();
    v.has_aspect = !ps2::g_options.widescreen_built;
    v.fps = ps2::switched_code() ? 60 : 30;
    v.has_fps = ps2::g_has_switched_code;
    v.style = std::max(0, g_keys.button_style);
    v.layout = std::max(0, g_keys.button_layout);
    v.ps2_layout = ps2_layout();
    v.has_style = ps2::tex_pack_loaded();
    v.playstation = playstation_style();
    v.keyboard = g_keyboard_last;
    static const bool gaming_mode = !ps2::os::env("GAMESCOPE_WAYLAND_DISPLAY").empty();
    v.gaming_mode = gaming_mode;
    v.save_failed = g_settings_not_saved;
    return v;
}

// The Controls page: each control of the PS2 controller, and what works it here: the controller with the button layout in force, the keys of
// keys.ini, and what the program adds itself (the wheel, the middle button, other keys in the menus: read_keyboard). host/pad_test.cpp
// presses everything this table names and looks at what the game gets.
std::vector<settings_panel::Mapping> controls_table() {
    using Inputs = std::vector<std::string>;
    using namespace keymap;
    const auto key = [](int input) -> std::string {
        switch (input) {
        case kMouseLeft: return "Left click";
        case kMouseRight: return "Right click";
        case kMouseMiddle: return "Middle click";
        case SDL_SCANCODE_SLASH: return "Slash";  // ("/" stands between two keys)
        case SDL_SCANCODE_UP: return "key-up";
        case SDL_SCANCODE_DOWN: return "key-down";
        case SDL_SCANCODE_LEFT: return "key-left";
        case SDL_SCANCODE_RIGHT: return "key-right";
        default: return input_name(input);
        }
    };
    const auto button = [](int action) -> std::string {
        const PadBind b = pad_input(action);
        if (b.kind == PadBindKind::Button) {
            switch (b.code) {
            case SDL_CONTROLLER_BUTTON_A: return "a";
            case SDL_CONTROLLER_BUTTON_B: return "b";
            case SDL_CONTROLLER_BUTTON_X: return "x";
            case SDL_CONTROLLER_BUTTON_Y: return "y";
            case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return "lb";
            case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return "rb";
            case SDL_CONTROLLER_BUTTON_LEFTSTICK: return "l3";
            case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return "r3";
            case SDL_CONTROLLER_BUTTON_BACK: return "view";
            case SDL_CONTROLLER_BUTTON_START: return "menu";
            default: break;
            }
        }
        if (b.kind == PadBindKind::AxisPos && b.code == SDL_CONTROLLER_AXIS_TRIGGERLEFT) return "lt";
        if (b.kind == PadBindKind::AxisPos && b.code == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) return "rt";
        return pad_bind_name(b);
    };
    const auto add = [](Inputs &to, const Inputs &more) {
        if (!to.empty() && !more.empty()) to.push_back("/");
        to.insert(to.end(), more.begin(), more.end());
    };
    const auto keys = [&](int action) {
        Inputs out;
        for (const int i : g_keys.inputs[action]) add(out, {key(i)});
        return out;
    };
    // the keys of four directions, set by set: up, left, down, right
    const auto four = [&](int first) {
        Inputs out;
        std::size_t most = 0;
        for (int i = 0; i < 4; ++i) most = std::max(most, g_keys.inputs[first + i].size());
        for (std::size_t n = 0; n < most; ++n) {
            Inputs set;
            for (const int i : {0, 2, 1, 3})
                if (n < g_keys.inputs[first + i].size()) set.push_back(key(g_keys.inputs[first + i][n]));
            add(out, set);
        }
        return out;
    };
    const auto pad_dpad = [&]() -> Inputs {
        constexpr int own[4] = {SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_DOWN, SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT};
        bool same = true;
        for (int i = 0; i < 4; ++i) same = same && g_keys.pad_inputs[DpadUp + i].kind == PadBindKind::Button && g_keys.pad_inputs[DpadUp + i].code == own[i];
        if (same) return {"dpad"};
        return {button(DpadUp), button(DpadLeft), button(DpadDown), button(DpadRight)};
    };
    Inputs left = four(LeftUp), right = four(RightUp), dpad = four(DpadUp), settings{"F1"};
    if (g_keys.mouse_stick) add(g_keys.mouse_stick == 1 ? left : right, {"Mouse"});
    else if (!bound(kMouseMiddle)) add(right, {"Middle click", "+", "Mouse"});
    if (!bound(kWheelUp) && !bound(kWheelDown)) add(dpad, {"Wheel"});
    add(settings, keys(Menu));
    std::vector<settings_panel::Mapping> all = {
        {"Left stick", {"ls"}, {"ls"}, left, {}},
        {"Right stick", {"rs"}, {"rs"}, right, {}},
        {"D-pad", {"dpad"}, pad_dpad(), dpad, four(LeftUp)},
        {"Cross", {"a"}, {button(Cross)}, keys(Cross), keys(Start)},
        {"Circle", {"b"}, {button(Circle)}, keys(Circle), {}},
        {"Square", {"x"}, {button(Square)}, keys(Square), {}},
        {"Triangle", {"y"}, {button(Triangle)}, keys(Triangle), {}},
        {"L1", {"lb"}, {button(L1)}, keys(L1), {}},
        {"R1", {"rb"}, {button(R1)}, keys(R1), {}},
        {"L2", {"lt"}, {button(L2)}, keys(L2), {}},
        {"R2", {"rt"}, {button(R2)}, keys(R2), {}},
        {"L3", {"l3"}, {button(L3)}, keys(L3), {}},
        {"R3", {"r3"}, {button(R3)}, keys(R3), {}},
        {"Start", {"menu"}, {button(Start)}, keys(Start), {}},
        {"Select", {"view"}, {button(Select)}, keys(Select), {}},
        {"Settings", {}, {button(Select), "+", button(Start)}, settings, {}},
        {"Full screen", {}, {}, {"Alt", "+", "Enter"}, {}},
    };
    return all;
}

void menu_paint(bool show_again) {
    if (show_again) g_menu_redraw = true;
    g_overlay_on = g_menu.is_open() || !g_note_text.empty();
    if (!g_overlay_on) {
        if (g_gpu_present) show_panel(nullptr);
        return;
    }
    int w = 0, h = 0;
    window_pixels(w, h);
    if (g_menu.is_open()) {
        g_menu.draw(w, h, panel_values(), g_menu.on_controls() ? controls_table() : std::vector<settings_panel::Mapping>{}, g_menu_picture);
    } else {
        settings_panel::draw_note(w, h, g_note_text, g_menu_picture);
    }
    const settings_panel::Picture &p = g_menu_picture;
    if (g_gpu_present) {
        show_panel(&p);
        return;
    }
    if (!g_renderer) return;
    if (!g_menu_texture || g_menu_texture_w != p.width || g_menu_texture_h != p.height) {
        if (g_menu_texture) SDL_DestroyTexture(g_menu_texture);
        // ABGR8888 is a packed format: red in the low byte of the 32-bit value, as the panel is made
        g_menu_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, p.width, p.height);
        if (g_menu_texture) SDL_SetTextureBlendMode(g_menu_texture, SDL_BLENDMODE_BLEND);
        g_menu_texture_w = p.width;
        g_menu_texture_h = p.height;
    }
    if (g_menu_texture) SDL_UpdateTexture(g_menu_texture, nullptr, p.rgba.data(), p.width * 4);
}

// the SDL renderer: the panel on top of the game's picture, in window pixels (the game's picture is drawn with a logical size)
void draw_menu_sdl() {
    if (!g_overlay_on || !g_menu_texture) return;
    int lw = 0, lh = 0;
    SDL_RenderGetLogicalSize(g_renderer, &lw, &lh);
    SDL_RenderSetLogicalSize(g_renderer, 0, 0);
    const SDL_Rect place{g_menu_picture.x, g_menu_picture.y, g_menu_picture.width, g_menu_picture.height};
    SDL_RenderCopy(g_renderer, g_menu_texture, nullptr, &place);
    if (lw && lh) SDL_RenderSetLogicalSize(g_renderer, lw, lh);
}

// the last picture once more, with the panel as it is now: the game sends no new ones while it waits
void menu_show_again() {
    g_menu_redraw = false;
#ifdef PS2_GPU
    if (g_gpu_present) {
        if (const ps2::gs::Backend *b = ps2::gs::backend()) b->present_again();
        else ps2::gs::gpu::present_again();
        return;
    }
#endif
    if (!g_renderer || !g_texture) return;
    SDL_RenderClear(g_renderer);
    SDL_RenderCopy(g_renderer, g_texture, nullptr, nullptr);
    draw_menu_sdl();
    SDL_RenderPresent(g_renderer);
}

void open_menu(const char *why) {
    if (ps2::g_options.netplay_enabled || g_menu.is_open()) return;
    reload_keys_if_changed();
    g_note_text.clear();
    g_menu.open();
    refresh_controllers();
    g_menu_hold.store(true, std::memory_order_release);
    g_menu_opened_ticks = SDL_GetTicks();
    SDL_SetRelativeMouseMode(SDL_FALSE);
    SDL_ShowCursor(g_keyboard_last ? SDL_ENABLE : SDL_DISABLE);  // no pointer for a player with a controller; it comes back when the mouse moves
    if (g_notice_text == kStartNotice) {
        g_notice_text.clear();
        refresh_title();
    }
    std::fprintf(stderr, "[menu] the settings open (%s) at frame %llu; the game waits\n", why, static_cast<unsigned long long>(ps2::frames_run()));
    menu_paint();
}

void close_menu(const char *why) {
    if (!g_menu.is_open()) return;
    g_menu.close();
    g_slow_watch.reset();
    ignore_held();
    g_wheel_presses.clear();
    menu_paint();  // takes the panel away (shown at once, before the game's next picture)
    SDL_ShowCursor(SDL_DISABLE);
    apply_mouse_mode();
    std::fprintf(stderr, "[menu] the settings close (%s) after %.1f s; the game goes on\n", why, (SDL_GetTicks() - g_menu_opened_ticks) / 1000.0);
    g_menu_hold.store(false, std::memory_order_release);
}

// --- the sound's settings; all of this on the window's thread ---

void audio_callback(void *, Uint8 *stream, int length);

// How loud it should be now. Silence is still sound that the device takes, so the game's speed does not notice a mute.
float wanted_gain() {
    const bool away = g_keys.mute_background && !(g_window && (SDL_GetWindowFlags(g_window) & SDL_WINDOW_INPUT_FOCUS));
    return g_keys.mute || away ? 0.0f : ps2sound::volume_gain(g_keys.volume);
}

void list_sound_devices() {
    g_sound_devices.clear();
    for (int i = 0, n = SDL_GetNumAudioDevices(0); i < n; ++i)
        if (const char *name = SDL_GetAudioDeviceName(i, 0)) g_sound_devices.push_back(name);
}

bool open_sound_device(const char *name) {
    SDL_AudioSpec want{}, have{};
    want.freq = 48000;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = audio_callback;
    const SDL_AudioDeviceID id = SDL_OpenAudioDevice(name, 0, &want, &have, 0);  // SDL converts to whatever the device itself runs at
    g_audio = id;
    return id != 0;
}

// Opens the device keys.ini asks for, or the system's default when that one is not there or does not open (keys.ini keeps the name, so it is
// taken again when it comes back). The device that plays now is closed first.
void choose_sound_device(bool wanted_is_gone = false) {
    if (const SDL_AudioDeviceID old = g_audio.exchange(0)) {
        SDL_CloseAudioDevice(old);  // its thread has ended after this: the pipe has one reader at any time
        g_pipe->flush();            // what waited is old by the time the next one starts
    }
    list_sound_devices();
    g_sound_wanted = g_keys.sound_device;
    const std::string wanted = g_device_locked ? std::string() : g_keys.sound_device;
    int at = ps2sound::find_device(g_sound_devices, wanted);
    if (wanted_is_gone && at >= 0) {
        g_sound_devices.erase(g_sound_devices.begin() + at);
        at = -1;
    }
    bool failed = false;
    g_sound_open.clear();
    g_sound_note.clear();
    if (at >= 0) {
        if (open_sound_device(g_sound_devices[static_cast<std::size_t>(at)].c_str())) g_sound_open = wanted;
        else failed = true;
        if (failed) std::fprintf(stderr, "[audio] %s does not open: %s\n", wanted.c_str(), SDL_GetError());
    }
    if (!g_audio) open_sound_device(nullptr);
    if (!g_audio) {
        std::fprintf(stderr, "[audio] no sound device: %s\n", SDL_GetError());
        g_sound_note = "No sound device was found.";
        return;
    }
    if (!wanted.empty() && g_sound_open.empty()) {
        g_sound_note = std::string(failed ? "Your device does not open" : "Your device is not there") + ": the default one plays.";
        std::fprintf(stderr, "[audio] the sound device of keys.ini (%s) %s: the system's default plays\n", wanted.c_str(), failed ? "does not open" : "is not there");
    }
    g_sound_played = true;
}

// While the game runs or waits: another device, playing from here on.
void switch_sound_device(bool wanted_is_gone = false) {
    choose_sound_device(wanted_is_gone);
    if (!g_audio) return;
    SDL_PauseAudioDevice(g_audio, 0);
    std::fprintf(stderr, "[audio] the sound now plays on %s\n", g_sound_open.empty() ? "the system's default device" : g_sound_open.c_str());
}

// keys.ini was read (again)
void sound_settings_changed() {
    if (!g_pipe) return;  // open_window has not got there yet
    if (!g_slow_locked) g_pipe->set_stretch(!g_keys.sound_as_it_comes);
    if (!g_device_locked && g_keys.sound_device != g_sound_wanted) switch_sound_device();
}

// A device was plugged in or out. The one that plays is gone: the default takes over. The chosen one is back: it plays again. (When the
// system's default changes, SDL follows by itself.)
void sound_device_event(const SDL_AudioDeviceEvent &e) {
    if (e.iscapture || !g_pipe) return;
    if (e.type == SDL_AUDIODEVICEREMOVED) {
        if (g_audio && e.which == g_audio) {
            std::fprintf(stderr, "[audio] the sound device is gone (unplugged?)\n");
            switch_sound_device(true);
        } else {
            list_sound_devices();
        }
    } else {
        const bool was_there = ps2sound::find_device(g_sound_devices, g_keys.sound_device) >= 0;  // (then it would not open: not tried again)
        list_sound_devices();
        const bool back = !was_there && !g_device_locked && g_sound_open.empty() && ps2sound::find_device(g_sound_devices, g_keys.sound_device) >= 0;
        if (!g_audio || back) switch_sound_device();
    }
}

// what a change in the panel does: at once, and for the next start in keys.ini
void menu_change(const settings_panel::Change &c) {
    using settings_panel::Change;
    using settings_panel::Row;
    if (c.kind == Change::close) return close_menu("back");
    if (c.kind == Change::quit) {
        std::fprintf(stderr, "[menu] Quit game: the memory card is written, the game ends\n");
        ps2::flush_memory_card();  // right away, as when the window is closed
        ps2::halt("quit from the settings");
        return close_menu("Quit game");  // a game that waits for the panel must go on to see the halt
    }
    if (c.kind == Change::set) {
        const int value = c.value;
        switch (c.row) {
        case Row::display: set_display(value); break;
        case Row::resolution:
            g_scale_now = g_scale_next = value;
            ps2::set_video_scale(static_cast<std::uint32_t>(value));
            keep_scale(value);
            std::fprintf(stderr, "[menu] resolution %dx\n", value);
            break;
        case Row::aspect:
            // The words that make the game show more and the picture's shape change together with the game's next frame.
            ps2::set_widescreen(value != 0);
            g_keys.widescreen = value != 0;
            rewrite_keys_file([value](const std::string &t) { return keymap::with_widescreen(t, value != 0); }, "aspect ratio");
            std::fprintf(stderr, "[menu] aspect ratio %s\n", value ? "16:9" : "4:3");
            break;
        case Row::frame_rate:
            ps2::g_switched_code.store(value == 60);
            g_keys.sixty = value == 60;
            rewrite_keys_file([value](const std::string &t) { return keymap::with_frame_rate(t, value == 60); }, "frame rate");
            std::fprintf(stderr, "[menu] frame rate %d\n", value);
            break;
        case Row::layout:
            g_keys.button_layout = value;
            rewrite_keys_file([value](const std::string &t) { return keymap::with_button_layout(t, value); }, "button layout");
            std::fprintf(stderr, "[menu] button layout chosen: %s\n", keymap::button_layout_word(value));
            apply_button_style();
            break;
        case Row::style:
            g_keys.button_style = value;
            rewrite_keys_file([value](const std::string &t) { return keymap::with_button_style(t, value); }, "controller style");
            std::fprintf(stderr, "[menu] controller style chosen: %s\n", keymap::button_style_word(value));
            apply_button_style();
            break;
        default: break;
        }
    }
    menu_paint();
}

bool is_menu_key(SDL_Scancode k) {
    const std::vector<int> &keys = g_keys.inputs[keymap::Menu];
    return k == SDL_SCANCODE_F1 || std::find(keys.begin(), keys.end(), static_cast<int>(k)) != keys.end();
}

// the pointer in window pixels (events can be in the SDL renderer's logical units; the mouse state is not)
void menu_pointer(int &x, int &y) {
    int ww = 1, wh = 1, pw = 0, ph = 0;
    SDL_GetMouseState(&x, &y);
    SDL_GetWindowSize(g_window, &ww, &wh);
    window_pixels(pw, ph);
    x = x * pw / std::max(ww, 1);
    y = y * ph / std::max(wh, 1);
}


void menu_key(settings_panel::Key key) { menu_change(g_menu.key(key, panel_values())); }

// Up, down, left and right of every controller (the D-pad and the left stick), once per pass of poll(): a held direction repeats.
void menu_directions() {
    using settings_panel::Key;
    static int held = -1;
    static Uint32 again = 0;
    int now = -1;
    for (SDL_GameController *pad : g_pads) {
        if (!pad || now >= 0) continue;
        const int x = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX), y = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        const int limit = held >= 0 ? 12000 : 18000;  // a stick near the limit does not flicker
        const auto down = [&](SDL_GameControllerButton b) { return SDL_GameControllerGetButton(pad, b) != 0; };
        const bool upright = std::abs(y) >= std::abs(x);
        if (down(SDL_CONTROLLER_BUTTON_DPAD_UP) || (upright && y < -limit)) now = 0;
        else if (down(SDL_CONTROLLER_BUTTON_DPAD_DOWN) || (upright && y > limit)) now = 1;
        else if (down(SDL_CONTROLLER_BUTTON_DPAD_LEFT) || (!upright && x < -limit)) now = 2;
        else if (down(SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || (!upright && x > limit)) now = 3;
    }
    static bool was_open = false;
    const bool open = g_menu.is_open();
    const Uint32 ticks = SDL_GetTicks();
    if (open && now >= 0) {
        if (!was_open) again = ticks + 1000000;  // held since before the panel opened: not meant for it
        else if (now != held) again = ticks;
        if (static_cast<Sint32>(ticks - again) >= 0) {
            again = ticks + (now != held ? 400 : 120);
            constexpr Key kKeys[4] = {Key::up, Key::down, Key::left, Key::right};
            menu_key(kKeys[now]);
        }
    }
    held = now;
    was_open = open;
}

// Steam's own controller can be a copy of one that is plugged in too: then one press comes twice, and Select + Start would open the settings
// and close them again. True for the second of two such presses. After three of them Steam's copy is put away; the real one stays, whose
// kind is known.
bool copied_press(const SDL_Event &e) {
    static struct {
        SDL_JoystickID pad = -1;
        int control = -1, side = 0;
        Uint32 at = 0;
    } last;
    static int copies = 0;
    SDL_JoystickID pad = -1;
    int control = 0, side = 0;
    if (e.type == SDL_CONTROLLERBUTTONDOWN) pad = e.cbutton.which, control = e.cbutton.button;
    else if (e.type == SDL_CONTROLLERAXISMOTION && std::abs(e.caxis.value) > 16000) pad = e.caxis.which, control = 100 + e.caxis.axis, side = e.caxis.value < 0;
    else return false;
    const auto port_of = [](SDL_JoystickID id) {
        for (int i = 0; i < ps2::pad_count(); ++i)
            if (g_pads[i] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[i])) == id) return i;
        return -1;
    };
    const auto steams = [](SDL_GameController *p) { return SDL_GameControllerGetVendor(p) == 0x28de && SDL_GameControllerGetProduct(p) == 0x11ff; };
    const Uint32 now = std::max<Uint32>(SDL_GetTicks(), 1);
    if (last.pad >= 0 && last.pad != pad && last.control == control && last.side == side && now - last.at < 80) {
        const int a = port_of(last.pad), b = port_of(pad);
        if (a >= 0 && b >= 0 && steams(g_pads[a]) != steams(g_pads[b])) {
            if (e.type == SDL_CONTROLLERBUTTONDOWN && ++copies >= 3) {
                copies = 0;
                const int copy = steams(g_pads[a]) ? a : b, real = copy == a ? b : a;
                std::fprintf(stderr, "[pad] Steam's controller in port %d is a copy of the one in port %d: not used\n", copy + 1, real + 1);
                if (copy < real) std::swap(g_pads[copy], g_pads[real]);
                SDL_GameController *&gone = g_pads[std::max(copy, real)];
                g_last_pad = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[std::min(copy, real)]));
                SDL_GameControllerClose(gone);
                gone = nullptr;
            }
            return true;
        }
    }
    last.pad = pad, last.control = control, last.side = side, last.at = now;
    return false;
}

// Which device the player used last: the settings name its keys or buttons. Only what a hand did counts: a key or a mouse button that goes
// down, a controller's button that goes down, or a stick or trigger that is pushed most of the way from its rest. Not the mouse's way, a
// stick that does not rest quite in the middle, a controller that comes or goes (SDL then tells its state, a trigger as half pulled too),
// or the window coming to the front (the system then tells the keys that are down again).
void note_device_used(const SDL_Event &e) {
    struct Pad {
        Uint32 added = 0;
        unsigned rested = 0;  // the sticks' directions and triggers that were at rest since it came, or since their last push
    };
    static std::map<SDL_JoystickID, Pad> pads;
    const Uint32 now = SDL_GetTicks();
    bool keyboard = g_keyboard_last;
    switch (e.type) {
    case SDL_CONTROLLERDEVICEADDED: {
        const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(e.cdevice.which);  // (`which` is an index here)
        if (id >= 0) pads.try_emplace(id, Pad{now, 0});
        return;
    }
    case SDL_CONTROLLERDEVICEREMOVED: pads.erase(e.cdevice.which); return;
    case SDL_KEYDOWN:
        if (e.key.repeat || now - g_focus_at <= 200) return;
        keyboard = true;
        break;
    case SDL_MOUSEBUTTONDOWN:
        if (now - g_focus_at <= 200) return;
        keyboard = true;
        break;
    case SDL_CONTROLLERBUTTONDOWN:
        keyboard = false, g_last_pad = e.cbutton.which;
        break;
    case SDL_CONTROLLERAXISMOTION: {
        Pad &pad = pads[e.caxis.which];
        const unsigned axis = 1u << e.caxis.axis;
        const int way = std::abs(e.caxis.value);
        if (way < 8000) pad.rested |= axis;
        if (way < 24000 || !(pad.rested & axis) || now - pad.added <= 200) return;
        pad.rested &= ~axis;
        keyboard = false, g_last_pad = e.caxis.which;
        break;
    }
    default: return;
    }
    if (keyboard == g_keyboard_last) return;
    g_keyboard_last = keyboard;
    if (keyboard) std::fprintf(stderr, "[input] %u ms: in use now: the %s\n", now, e.type == SDL_KEYDOWN ? "keyboard" : "mouse");
    else std::fprintf(stderr, "[input] %u ms: in use now: %s\n", now, or_unknown(SDL_GameControllerName(SDL_GameControllerFromInstanceID(g_last_pad))));
    if (g_menu.is_open()) menu_paint();  // the panel's keys or buttons
}

// View and Menu as keys. Outside a game that Steam knows, its desktop layout makes a keyboard of a handheld's controls: View is Tab and Menu
// is Esc. So these two together are Select + Start for the settings too, in either order; a quick tap of one after the other counts as well,
// and one whose release never came does not count for ever. True for the press that completes the pair.
bool view_menu_keys(const SDL_Event &e) {
    struct Key {
        bool down = false, spent = false;  // spent: this press closed the settings or was half of a pair already
        Uint32 down_at = 0, up_at = 0;
    };
    static Key keys[2];  // Tab, Esc
    if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) keys[0] = keys[1] = Key{};
    if (e.type != SDL_KEYDOWN && e.type != SDL_KEYUP) return false;
    const SDL_Scancode code = e.key.keysym.scancode;
    if ((code != SDL_SCANCODE_TAB && code != SDL_SCANCODE_ESCAPE) || e.key.repeat) return false;
    const Uint32 now = std::max<Uint32>(SDL_GetTicks(), 1);
    Key &key = keys[code == SDL_SCANCODE_ESCAPE], &other = keys[code != SDL_SCANCODE_ESCAPE];
    if (e.type == SDL_KEYUP) {
        key.down = false, key.up_at = now;
        return false;
    }
    key = Key{true, false, now, 0};
    const bool with = other.down ? now - other.down_at < 5000 : other.up_at && now - other.up_at < 250;
    // Esc alone closes the settings (menu_event): a Tab that comes after it must not open them again
    if (!with && code == SDL_SCANCODE_ESCAPE && g_menu.is_open()) key.spent = true;
    if (with && other.spent && code == SDL_SCANCODE_TAB) {  // the second half of the pair whose Esc closed them already: not for the game either
        g_key_ignored[code] = true;
        g_key_down_at[code] = 0;
        return false;
    }
    if (!with) return false;
    key.spent = other.spent = true;
    return true;
}

// PS2_INPUT_TRACE=1: every key of the game, button of a controller and change of the window's focus goes into the log, to see what a
// handheld's controls really send. Other keys are not written.
void trace_input(const SDL_Event &e) {
    if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || e.window.event == SDL_WINDOWEVENT_FOCUS_LOST))
        std::fprintf(stderr, "[input] %u ms: the window %s\n", SDL_GetTicks(), e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED ? "is in front" : "is behind another one");
    static const bool on = std::getenv("PS2_INPUT_TRACE") != nullptr;
    if (!on) return;
    if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
        const int code = e.key.keysym.scancode;
        bool ours = code == SDL_SCANCODE_F1 || code == SDL_SCANCODE_TAB || code == SDL_SCANCODE_ESCAPE;
        for (const std::vector<int> &keys : g_keys.inputs) ours = ours || std::find(keys.begin(), keys.end(), code) != keys.end();
        if (ours) std::fprintf(stderr, "[input] %u ms: key %s %s%s\n", SDL_GetTicks(), SDL_GetScancodeName(e.key.keysym.scancode), e.type == SDL_KEYDOWN ? "down" : "up", e.key.repeat ? " (repeat)" : "");
    } else if (e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP) {
        std::fprintf(stderr, "[input] %u ms: controller %d button %s %s\n", SDL_GetTicks(), static_cast<int>(e.cbutton.which),
                     or_unknown(SDL_GameControllerGetStringForButton(static_cast<SDL_GameControllerButton>(e.cbutton.button))), e.type == SDL_CONTROLLERBUTTONDOWN ? "down" : "up");
    } else if (e.type == SDL_CONTROLLERDEVICEADDED || e.type == SDL_CONTROLLERDEVICEREMOVED) {
        std::fprintf(stderr, "[input] %u ms: a controller %s\n", SDL_GetTicks(), e.type == SDL_CONTROLLERDEVICEADDED ? "came" : "is gone");
    }
}

// Keys, buttons and the mouse for the panel. True when the event was the panel's (while it is open every key and button is).
bool menu_event(const SDL_Event &e) {
    using settings_panel::Key;
    note_device_used(e);
    if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_RETURN && (e.key.keysym.mod & KMOD_ALT)) {
        if (!e.key.repeat) toggle_fullscreen();
        ignore_held();  // Enter is also the game's Start
        if (g_menu.is_open()) menu_paint();
        return true;
    }
    if (ps2::g_options.netplay_enabled) return false;
    if (view_menu_keys(e)) {
        if (g_menu.is_open()) close_menu("Tab + Esc, View + Menu of a handheld");
        else open_menu("Tab + Esc, View + Menu of a handheld");
        return true;
    }
    if (e.type == SDL_KEYDOWN && !e.key.repeat && is_menu_key(e.key.keysym.scancode)) {
        if (g_menu.is_open()) close_menu("its key");
        else open_menu((std::string("key ") + SDL_GetScancodeName(e.key.keysym.scancode)).c_str());
        return true;
    }
    if (e.type == SDL_CONTROLLERBUTTONDOWN) {
        SDL_GameController *pad = SDL_GameControllerFromInstanceID(e.cbutton.which);
        const bool guide = e.cbutton.button == SDL_CONTROLLER_BUTTON_GUIDE;
        const auto start = g_keys.pad_inputs[keymap::Start], select = g_keys.pad_inputs[keymap::Select];
        const bool one = (start.kind == keymap::PadBindKind::Button && start.code == e.cbutton.button) || (select.kind == keymap::PadBindKind::Button && select.code == e.cbutton.button);
        if (guide || (one && pad && pad_bind_pressed(pad, select) && pad_bind_pressed(pad, start))) {
            const char *why = guide ? "the controller's Guide button" : "Select + Start on the controller";
            if (g_menu.is_open()) close_menu(why);
            else open_menu(why);
            return true;
        }
    }
    if (!g_menu.is_open()) return false;
    switch (e.type) {
    case SDL_KEYDOWN:
        switch (e.key.keysym.scancode) {
        case SDL_SCANCODE_UP: case SDL_SCANCODE_W: menu_key(Key::up); break;
        case SDL_SCANCODE_DOWN: case SDL_SCANCODE_S: menu_key(Key::down); break;
        case SDL_SCANCODE_LEFT: case SDL_SCANCODE_A: menu_key(Key::left); break;
        case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_D: menu_key(Key::right); break;
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE:
            if (!e.key.repeat) menu_key(Key::accept);
            break;
        case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_BACKSPACE:
            if (!e.key.repeat) menu_key(Key::back);
            break;
        case SDL_SCANCODE_F11:
            if (!e.key.repeat) toggle_fullscreen(), menu_paint();
            break;
        default: break;
        }
        return true;
    case SDL_CONTROLLERBUTTONDOWN:
        // (the directions: menu_directions)
        if (e.cbutton.button == SDL_CONTROLLER_BUTTON_A) menu_key(Key::accept);
        else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_B) menu_key(Key::back);
        return true;
    case SDL_KEYUP: case SDL_CONTROLLERBUTTONUP: case SDL_CONTROLLERAXISMOTION: case SDL_MOUSEBUTTONUP: return true;
    case SDL_MOUSEWHEEL:
        if (g_menu.on_controls() && e.wheel.y) menu_key(e.wheel.y > 0 ? Key::up : Key::down);
        return true;
    case SDL_MOUSEMOTION:
        if (e.motion.xrel || e.motion.yrel) {  // a pointer that moved, not one that the window moved under
            int x = 0, y = 0;
            menu_pointer(x, y);
            SDL_ShowCursor(SDL_ENABLE);
            const settings_panel::Row was = g_menu.row(panel_values());
            g_menu.pointer(x, y, false, panel_values());
            if (was != g_menu.row(panel_values())) menu_paint();
        }
        return true;
    case SDL_MOUSEBUTTONDOWN:
        if (e.button.button == SDL_BUTTON_LEFT) {
            int x = 0, y = 0;
            menu_pointer(x, y);
            menu_change(g_menu.pointer(x, y, true, panel_values()));
        } else if (e.button.button == SDL_BUTTON_RIGHT) {
            menu_key(Key::back);
        }
        return true;
    default: return false;
    }
}

void show_notice() {
    ps2::QuickNotice n;
    if (ps2::quick_notice(n)) {
        g_notice_text = n.text;
        g_notice_until = SDL_GetTicks() + (n.kind == 0 ? 5000u : 6000u);
        if (n.kind == 2) g_slow_watch.reset();
        if (n.kind == 2 && g_pipe) g_pipe->flush();  // the sound from before the load (the tone comes on top of the game's sound, so it stays)
        if (g_beep_on && n.kind > 0 && n.kind < 5) g_beep_request = n.kind;
        refresh_title();
    } else if (!g_notice_text.empty() && static_cast<Sint32>(SDL_GetTicks() - g_notice_until) >= 0) {
        g_notice_text.clear();
        refresh_title();
    }
    if (!g_note_text.empty() && static_cast<Sint32>(SDL_GetTicks() - g_note_until) >= 0) {
        g_note_text.clear();
        if (!g_menu.is_open()) menu_paint(false);
    }
    if (!g_slow_text.empty() && g_note_text.empty() && !g_menu.is_open()) {
        g_note_text = std::move(g_slow_text);
        g_slow_text.clear();
        g_note_until = SDL_GetTicks() + 10000;
        menu_paint(false);
    }
}

// PS2_HITCH_LOG=<ms>: SDL_PollEvent also pumps the system's messages and looks for controllers; say when it, or the handling of
// one event, took long (docs/hitches.md).
bool timed_poll_event(SDL_Event &e) {
    window_stage("asking the system for window events (SDL_PollEvent)");
    if (!ps2::hitch::on()) return SDL_PollEvent(&e) != 0;
    const auto t0 = ps2::hitch::Clock::now();
    const bool got = SDL_PollEvent(&e) != 0;
    const double ms = ps2::hitch::ms_since(t0);
    if (ms > ps2::hitch::threshold_ms() / 3)
        std::fprintf(stderr, "[hitch] SDL_PollEvent took %.1f ms (it returned %s, event type 0x%x)%s", ms, got ? "an event" : "nothing", got ? e.type : 0u, "\n");
    return got;
}

struct EventTimer {
    Uint32 type;
    ps2::hitch::Clock::time_point t0 = ps2::hitch::on() ? ps2::hitch::Clock::now() : ps2::hitch::Clock::time_point{};
    ~EventTimer() {
        if (!ps2::hitch::on()) return;
        const double ms = ps2::hitch::ms_since(t0);
        if (ms > ps2::hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] handling the event of type 0x%x took %.1f ms%s", type, ms, "\n");
    }
};

void poll() {
    window_stage("window thread: starting a pass of poll()");
    if (!g_script.empty()) play_pad_script();
    ps2::quick_watchdog();
    SDL_Event e;
    while (timed_poll_event(e)) {
        window_stage("handling a window event");
        const EventTimer event_timer{e.type};
        lost_release(e);
        note_key_event(e);
        if (e.type == SDL_QUIT) {
            g_window_closing.store(true, std::memory_order_release);
            if (!ps2::g_options.netplay_enabled)
                ps2::flush_memory_card();  // netplay flushes once the emulation thread has stopped, after its final replay
            ps2::halt("window closed");
            close_menu("the window was closed");  // a game that waits for the menu must go on to see the halt
        }
        if (e.type == SDL_AUDIODEVICEADDED || e.type == SDL_AUDIODEVICEREMOVED) {
            if (e.adevice.iscapture) ps2host::mic_device_event(e.type == SDL_AUDIODEVICEADDED, e.adevice.which);
            sound_device_event(e.adevice);
            continue;
        }
        trace_input(e);
        if (copied_press(e)) continue;
        if (menu_event(e)) continue;
        if (name_event(e)) continue;
        if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_F11 && !e.key.repeat) toggle_fullscreen();
        // F1 and Alt+Enter: menu_event. F9: "something is wrong here". The game's own buttons: keys.ini, host/keymap.cpp.
        if (!ps2::g_options.netplay_enabled && e.type == SDL_KEYDOWN && !e.key.repeat && e.key.keysym.scancode == SDL_SCANCODE_F9)
            ps2::quick_request(ps2::QuickKey::report);
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && g_gpu_present) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(g_window, &w, &h);
            ps2::resize_window(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h));
        }
        if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_EXPOSED) && g_overlay_on)
            menu_paint();  // the panel for the new size
        if (e.type == SDL_WINDOWEVENT && (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || e.window.event == SDL_WINDOWEVENT_FOCUS_LOST)) {
            if (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                reload_keys_if_changed();
            }
            apply_mouse_mode();
        }
        const bool drag = g_mouse_down[SDL_BUTTON_MIDDLE] && !g_keys.mouse_stick && !bound(keymap::kMouseMiddle) && g_keys.input_mode == keymap::InputMode::KeyboardMouse;
        if (drag != g_camera_drag) {
            g_camera_drag = drag;
            apply_mouse_mode();
        }
        if (e.type == SDL_MOUSEMOTION && (g_keys.mouse_stick || g_camera_drag) && g_keys.input_mode == keymap::InputMode::KeyboardMouse) {
            g_mouse_sum_x += e.motion.xrel;
            g_mouse_sum_y += e.motion.yrel;
        }
        if (e.type == SDL_MOUSEWHEEL && g_keys.input_mode == keymap::InputMode::KeyboardMouse) {
            // Each notch is one press of the D-pad. A key file that gives the wheel to a button: a press of about a tenth of a second.
            if (!bound(keymap::kWheelUp) && !bound(keymap::kWheelDown)) {
                if (e.wheel.y && g_wheel_presses.size() < 4) g_wheel_presses.push_back(e.wheel.y > 0 ? kUp : kDown);
            } else (e.wheel.y > 0 ? g_wheel_up_until : g_wheel_down_until) = SDL_GetTicks() + 100;
        }
        if (e.type == SDL_CONTROLLERDEVICEADDED) {
            open_pad(e.cdevice.which);
            match_port1_controller();
        }
        if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
            close_pad(e.cdevice.which);
            match_port1_controller();
        }
        if (e.type == SDL_JOYDEVICEADDED && !SDL_IsGameController(e.jdevice.which))
            std::fprintf(stderr, "[pad] %s is not used: SDL knows no button layout for it (docs/sound-pad.md: gamecontrollerdb.txt)\n",
                         or_unknown(SDL_JoystickNameForIndex(e.jdevice.which)));
    }
    menu_directions();
    static std::uint32_t loadings = ~0u;
    if (const std::uint32_t now = castaway::loadings(); now != loadings) {
        loadings = now;
        std::fprintf(stderr, "[game] loading %u at frame %llu\n", now, static_cast<unsigned long long>(ps2::frames_run()));
    }
    follow_name_entry();
    apply_button_style();
    window_stage("reading the controllers");
    const auto after_events = ps2::hitch::on() ? ps2::hitch::Clock::now() : ps2::hitch::Clock::time_point{};
    for (int port = 0; port < ps2::pad_count(); ++port) poll_port(port);
    show_notice();
    g_gain.set(wanted_gain());  // (the window may have come to the front or left it)
    if (g_menu_redraw) menu_show_again();
    if (ps2::hitch::on() && ps2::hitch::ms_since(after_events) > ps2::hitch::threshold_ms() / 3)
        std::fprintf(stderr, "[hitch] reading the controllers and the notice took %.1f ms%s", ps2::hitch::ms_since(after_events), "\n");
}

void show_pixels(const std::uint32_t *rgba, std::uint32_t w, std::uint32_t h) {
    static bool tex_wide = false;
    if (w != g_tex_w || h != g_tex_h || tex_wide != ps2::g_options.widescreen) {
        if (w != g_tex_w || h != g_tex_h) {
            if (g_texture) SDL_DestroyTexture(g_texture);
            g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, static_cast<int>(w), static_cast<int>(h));
        }
        tex_wide = ps2::g_options.widescreen;  // an older version could switch it while the game runs
        SDL_RenderSetLogicalSize(g_renderer, static_cast<int>(w), static_cast<int>(w) * (tex_wide ? 9 : 3) / (tex_wide ? 16 : 4));
        g_tex_w = w;
        g_tex_h = h;
    }
    SDL_UpdateTexture(g_texture, nullptr, rgba, static_cast<int>(w * 4));
    SDL_RenderClear(g_renderer);
    SDL_RenderCopy(g_renderer, g_texture, nullptr, nullptr);
    draw_menu_sdl();
    SDL_RenderPresent(g_renderer);
}

void present() {
    if (g_gpu_present) {
        ps2::present_frame();
        return;
    }
    std::uint32_t w = 0, h = 0;
    if (ps2::display_frame(g_pixels, w, h)) show_pixels(g_pixels.data(), w, h);
}

double audio_seconds() { return static_cast<double>(SDL_GetPerformanceCounter()) / static_cast<double>(SDL_GetPerformanceFrequency()); }

double queued_ms() { return g_pipe ? g_pipe->queued_ms() : 0.0; }  // the game's sound waiting for the device, in milliseconds of game time

void write_audio_dumps();
void note_audio();

// PS2_NO_LIMIT=1 (docs/speed.md): a window run goes as fast as it can, with no wait for the sound device and no wait for the clock, to
// measure what the processor threads and the graphics chip can do. The sound plays out of step (it is dropped when it runs too far
// behind). Off unless set; "0" counts as off.
bool no_limit() {
    static const bool on = [] {
        const std::string value = ps2::os::env("PS2_NO_LIMIT");
        const bool set = !value.empty() && value != "0";
        if (set) std::fprintf(stderr, "[pace] PS2_NO_LIMIT is set: the game runs with no speed limit; the sound plays out of step\n");
        return set;
    }();
    return on;
}

// PS2_PACE=audio: the sound device paces the game (the game waits while more than ~80 ms of sound is waiting), as before. A device
// that takes its sound in large blocks (wireless headsets over WASAPI) then makes the frames uneven: seven of 20 ms, one of 30 ms, one
// of 3 ms, about six times a second (measured with Urban Reign and a Corsair HS80), which shows as judder in every camera pan even
// at a steady 50 fps. By default the clock paces the game instead, one frame every 1/50 or 1/60 s, and the sound only steers that
// clock: frames up to 1% longer while more sound than kSteerMs is waiting, up to 1% shorter while less. The sound stretcher still
// covers a game that runs slow.
bool audio_paced() {
    static const bool on = ps2::os::env("PS2_PACE") == "audio";
    return on;
}

constexpr double kSteerMs = 90.0;  // the sound the clock-paced game keeps waiting for the device: enough that a device taking large blocks does not dip it under the stretcher's gap guard (~45 ms with a 20 ms frame), which would stretch the sound for no reason

// Waits until the performance counter reaches `target`: sleeps while more than 2 ms are left, then spins, for a frame edge within
// a few microseconds (SDL_Delay alone wakes up to a millisecond late, which is the unevenness this is meant to remove).
void wait_until(std::uint64_t target) {
    const std::uint64_t frequency = SDL_GetPerformanceFrequency();
    for (;;) {
        const std::uint64_t now = SDL_GetPerformanceCounter();
        if (now >= target) return;
        const double left_ms = static_cast<double>(target - now) * 1000.0 / static_cast<double>(frequency);
        if (left_ms > 2.0) SDL_Delay(static_cast<Uint32>(left_ms - 1.5));
        else std::this_thread::yield();
    }
}

void pace() {
    if (no_limit()) return;
    static bool stuck = false;  // the device took no sound for a second; the clock paces the game until it takes some again
    if (g_audio && !audio_paced() && !stuck) {
        g_pipe->frame(audio_seconds());
        const double started = audio_seconds();
        const double frequency = static_cast<double>(SDL_GetPerformanceFrequency());
        const double steer = std::clamp((g_pipe->queued_ms() - kSteerMs) / kSteerMs * 0.02, -0.01, 0.01);
        const auto period = static_cast<std::uint64_t>(frequency / (ps2::g_options.pal ? 50.0 : 60000.0 / 1001.0) * (1.0 + steer));
        const std::uint64_t now = SDL_GetPerformanceCounter();
        // more than two frames behind (a load, a hold): start counting again from now rather than rushing to catch up
        if (g_last && now < g_last + 2 * period) {
            g_last += period;
            wait_until(g_last);
        } else {
            g_last = now;
        }
        // a device that takes far less than the game makes (or none at all) must still hold the game: the old wait, as a ceiling
        const double hold = audio_seconds();
        while (g_pipe->queued_ms() > 3.0 * kSteerMs && audio_seconds() - hold < 1.0) SDL_Delay(1);
        const double waited = audio_seconds() - started;
        g_pipe->note_wait(waited);
        note_audio();
        if (audio_seconds() - hold >= 1.0) {
            std::fprintf(stderr, "[audio] the sound device took no sound for a second (unplugged?); the clock paces the game until it does\n");
            stuck = true;
        }
        return;
    }
    if (g_audio && !(stuck && g_pipe->full())) {
        // The audio device clock paces emulation: wait while more than ~80 ms of sound is waiting. The pipe times the game between
        // the frames (how much it slows down decides how much the sound is stretched) and does not count this wait as slowness.
        g_pipe->frame(audio_seconds());
        const double started = audio_seconds();
        while (g_pipe->full() && audio_seconds() - started < 1.0) SDL_Delay(1);  // at most a second: a stopped device must not hold the game
        const double waited = audio_seconds() - started;
        g_pipe->note_wait(waited);
        note_audio();
        if (!stuck && waited >= 1.0) std::fprintf(stderr, "[audio] the sound device took no sound for a second (unplugged?); the clock paces the game until it does\n");
        stuck = waited >= 1.0;
        return;
    }
    const std::uint64_t frequency = SDL_GetPerformanceFrequency();
    const std::uint64_t period = ps2::g_options.pal ? frequency / 50 : frequency * 1001 / 60000;  // NTSC fields are 59.94 a second (system.cpp, frame_cycles)
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (g_last && now - g_last < period) {
        SDL_Delay(static_cast<Uint32>((period - (now - g_last)) * 1000 / frequency));
        g_last += period;
    } else {
        g_last = now;
    }
}

double process_cpu_seconds() {
#ifdef _WIN32
    FILETIME created, exited, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    const auto ticks = [](const FILETIME &t) { return static_cast<double>((static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime); };
    return (ticks(kernel) + ticks(user)) / 1e7;
#else
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
#endif
}

double resident_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS counters{};
    GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters);
    return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0.0;
    return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
#else
    long pages = 0, resident = 0;
    if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return static_cast<double>(resident) * static_cast<double>(sysconf(_SC_PAGESIZE)) / (1024.0 * 1024.0);
#endif
}

// Once a second: is the classic renderer too slow for the chosen resolution? Then a line over the picture says so (slow motion looks like
// a bug), once per resolution. PS2_SLOW_HINT=0 turns it off.
void watch_slow(double seconds, double frames, double card_wait) {
    static const bool off = ps2::os::env("PS2_SLOW_HINT") == "0";
    if (off || !g_gpu_present) return;
    slowhint::Sample s;
    s.seconds = seconds;
    s.frames = frames;
    s.full_rate = ps2::g_options.pal ? 50.0 : 60000.0 / 1001.0;
    s.card_wait = card_wait;
    s.scale = g_scale_now;
    s.classic = !g_other_renderer;
    s.may_show = !no_limit() && !g_menu.is_open() && !(SDL_GetWindowFlags(g_window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN));
    SDL_DisplayMode mode;
    if (const int display = SDL_GetWindowDisplayIndex(g_window); display >= 0 && SDL_GetCurrentDisplayMode(display, &mode) == 0) s.screen_hz = mode.refresh_rate;
    static const bool log = std::getenv("PS2_PRESENT_LOG") != nullptr;
    if (log) std::fprintf(stderr, "[waits] %.1f frames/s at %dx; the drawing thread waited for the graphics card %.0f%% of the time\n", frames / seconds, s.scale, card_wait / seconds * 100.0);
    if (!g_slow_watch.second(s)) return;
    std::fprintf(stderr, "[window] the classic renderer is slow at %dx: %.1f of %.1f frames a second, %.0f%% of the time waiting for the graphics card\n", s.scale,
                 frames / seconds, s.full_rate, card_wait / seconds * 100.0);
    g_slow_text = slowhint::text(s.scale, ps2::gs::offered_backend() != nullptr);
}

void show_speed() {
    static std::uint64_t start = 0, frames = 0;
    static double cpu_start = 0.0, gpu_start = 0.0, card_start = 0.0;
    const std::uint64_t now = SDL_GetPerformanceCounter();
    const int cur_scale = static_cast<int>(ps2::video_scale());
    const bool other = ps2::gs::backend_on();
    if (cur_scale != g_scale_now) {
        g_scale_now = g_scale_next = cur_scale;
        if (other == g_other_renderer) keep_scale(cur_scale);  // else the painter cut it to its 4x for this run, or the other one has its own back
    }
    g_other_renderer = other;
    if (!start) {
        start = now;
        cpu_start = process_cpu_seconds();
        gpu_start = ps2::gpu_busy_ms();
        card_start = ps2::card_wait::total_seconds();
    }
    ++frames;
    const double seconds = static_cast<double>(now - start) / static_cast<double>(SDL_GetPerformanceFrequency());
    if (seconds < 1.0) return;
    const double cpu = process_cpu_seconds(), gpu = ps2::gpu_busy_ms();
    char title[192];
    const double queued = queued_ms();
    char stretched[40] = "";  // "audio 62 ms" is the game's sound waiting; when it is played slower, by how much
    if (g_pipe && g_pipe->tempo() < 0.995) std::snprintf(stretched, sizeof stretched, ", stretched x%.1f", 1.0 / g_pipe->tempo());
    std::snprintf(title, sizeof title, "ps2-native-recomp  %.1f fps  CPU %.0f%%  GPU %.0f%%  RAM %.0f MB  audio %.0f ms%s", static_cast<double>(frames) / seconds,
                  (cpu - cpu_start) / seconds * 100.0, (gpu - gpu_start) / (seconds * 10.0), resident_mb(), queued, stretched);
    g_speed_title = title;
    refresh_title();
    const double card = ps2::card_wait::total_seconds();
    watch_slow(seconds, static_cast<double>(frames), card - card_start);
    card_start = card;
    start = now;
    frames = 0;
    cpu_start = cpu;
    gpu_start = gpu;
}

// PS2_PRESENT_LOG=1: once a second, how long the emulation thread waited per frame for the window thread (post_present: the
// window thread is two pictures behind) and for the sound (pace), and how the window thread's time was spent (docs/speed.md).
struct WaitLog {
    using Clock = std::chrono::steady_clock;
    bool on = std::getenv("PS2_PRESENT_LOG") != nullptr;
    Clock::time_point since = Clock::now();
    double post = 0, sound = 0, seen_working = 0, seen_idle = 0;
    std::atomic<double> working{0}, idle{0};  // written by the window thread, read by the emulation thread
    std::uint32_t frames = 0;
    static double ms(Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); }
    void emulation_frame() {
        if (++frames < 60) return;
        const double seconds = std::chrono::duration<double>(Clock::now() - since).count();
        std::fprintf(stderr, "[waits] %.1f frames/s; emulation thread per frame: waiting for the window thread %.2f ms, for the sound %.2f ms; window thread per second: rendering %.0f ms, no work %.0f ms\n",
                     frames / seconds, post / frames, sound / frames, (working.load() - seen_working) / seconds, (idle.load() - seen_idle) / seconds);
        since = Clock::now();
        post = sound = 0;
        seen_working = working.load();
        seen_idle = idle.load();
        frames = 0;
    }
};
WaitLog &waits() {  // made on first use, not when the program loads, so switches.txt can set PS2_PRESENT_LOG
    static WaitLog log;
    return log;
}

// PS2_FRAME_LOG=<file>: one line per emulated frame, to find what happens when a scene suddenly gets slow (docs/speed.md, the arena).
// Columns: frame number, milliseconds since the previous frame, CPU milliseconds all the threads used meanwhile, milliseconds the emulation
// thread waited for the window thread and for the sound, shapes drawn, vector programs run by the slow interpreter, sound queued (ms).
struct FrameLog {
    std::FILE *file = nullptr;
    std::uint64_t last_counter = 0, last_prims = 0, last_interpreted = 0;
    double last_cpu = 0;
    FrameLog() {
        const std::string path = ps2::os::env("PS2_FRAME_LOG");
        if (!path.empty()) {
            file = ps2::os::open(path, "w");
            if (file) std::fprintf(file, "frame wall_ms cpu_ms wait_window_ms wait_sound_ms shapes interpreted audio_ms\n");
        }
    }
    void frame(double wait_window_ms, double wait_sound_ms, double queued_ms) {
        const std::uint64_t now = SDL_GetPerformanceCounter();
        const double cpu = process_cpu_seconds();
        const std::uint64_t prims = ps2::primitives_drawn(), interpreted = ps2::vu1_interpreted_calls();
        if (last_counter)
            std::fprintf(file, "%llu %.2f %.2f %.2f %.2f %llu %llu %.0f\n", static_cast<unsigned long long>(ps2::frames_run()),
                         static_cast<double>(now - last_counter) * 1000.0 / static_cast<double>(SDL_GetPerformanceFrequency()), (cpu - last_cpu) * 1000.0,
                         wait_window_ms, wait_sound_ms, static_cast<unsigned long long>(prims - last_prims), static_cast<unsigned long long>(interpreted - last_interpreted), queued_ms);
        last_counter = now;
        last_cpu = cpu;
        last_prims = prims;
        last_interpreted = interpreted;
        if (ps2::frames_run() % 60 == 0) std::fflush(file);
    }
};
FrameLog &frame_log() {  // made on first use, so switches.txt can set PS2_FRAME_LOG
    static FrameLog log;
    return log;
}

void on_vblank() {
    show_speed();
    if (!ps2::g_options.before_latch) poll();
    present();
    pace();
    if (frame_log().file) frame_log().frame(0.0, 0.0, queued_ms());
    if (g_menu.is_open()) {  // the settings: this thread is the window's too, so it answers the window while the game waits
        const double since = audio_seconds();
        while (g_menu.is_open()) {
            poll();
            SDL_Delay(10);
        }
        if (g_pipe) g_pipe->note_wait(audio_seconds() - since);  // the wait is no slowness of the game: no stretched sound after it
        g_last = 0;
    }
}

// The settings with threads: the emulation thread waits here, at the end of its frame, until they close.
void hold_for_menu() {
    if (!g_menu_hold.load(std::memory_order_acquire)) return;
    const double since = audio_seconds();
    while (g_menu_hold.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (g_pipe) g_pipe->note_wait(audio_seconds() - since);  // the wait is no slowness of the game: no stretched sound after it
    g_last = 0;
}

// PS2_AUDIO_DUMP=<file.wav>: the sound exactly as the stretcher hands it to the sound device (no silence where it ran short),
// PS2_AUDIO_HEARD=<file.wav>: what the speaker got, silence included. 48000 Hz 16-bit stereo. The header is brought up to date
// about once a second, so a run that is killed keeps a file that plays up to there.
class WavOut {
public:
    ~WavOut() { close(); }
    bool open(const std::string &path) {
        file_ = ps2::os::open(path, "wb");
        if (!file_) std::fprintf(stderr, "[audio] cannot write %s\n", path.c_str());
        path_ = path;
        if (file_) header();
        return file_ != nullptr;
    }
    void write(const std::int16_t *samples, std::size_t frames) {
        if (!file_ || frames_ + frames > (0xFFFFFFFFull - 36) / 4) return;
        std::fwrite(samples, 4, frames, file_);
        frames_ += frames;
        if (frames_ - synced_ >= 48000) header();
    }
    void close() {
        if (!file_) return;
        header();
        std::fclose(file_);
        file_ = nullptr;
        std::fprintf(stderr, "[audio] wrote %llu samples (%.2f s) to %s\n", static_cast<unsigned long long>(frames_), static_cast<double>(frames_) / 48000.0, path_.c_str());
    }

private:
    void header() {
        const std::uint32_t bytes = static_cast<std::uint32_t>(frames_ * 4);
        const std::uint32_t words[] = {0x46464952u, 36 + bytes, 0x45564157u, 0x20746D66u, 16, 0x00020001u, 48000, 48000 * 4, 0x00100004u, 0x61746164u, bytes};
        std::fseek(file_, 0, SEEK_SET);
        std::fwrite(words, 4, sizeof words / 4, file_);
        std::fseek(file_, 0, SEEK_END);
        std::fflush(file_);
        synced_ = frames_;
    }
    std::FILE *file_ = nullptr;
    std::string path_;
    std::uint64_t frames_ = 0, synced_ = 0;
};

WavOut g_dump, g_heard;

// PS2_AUDIO_PUSHLOG=<file>: when the sound chip pushed its sound and when each video frame ended (time in seconds, kind and size, waiting
// ms, frame), written at the end. tests/stretch_test.cpp replay <file> runs the sound pipe on the real timing (docs/sound.md).
struct PushLog {
    struct Row {
        double time;
        int kind, frames;
        float waiting;
        unsigned frame;
    };
    std::vector<Row> rows;
    std::string path = ps2::os::env("PS2_AUDIO_PUSHLOG");
    void add(int kind, int frames, double now) {
        if (!path.empty()) rows.push_back({now, kind, frames, static_cast<float>(queued_ms()), static_cast<unsigned>(ps2::frames_run())});
    }
    void write() {
        if (path.empty()) return;
        if (std::FILE *f = ps2::os::open(path, "w")) {
            for (const Row &r : rows) std::fprintf(f, "%.6f %d %.1f %u\n", r.time, r.kind * 100000 + r.frames, static_cast<double>(r.waiting), r.frame);
            std::fclose(f);
        }
        path.clear();
    }
};
PushLog &pushlog() {  // made on first use, so switches.txt can set PS2_AUDIO_PUSHLOG
    static PushLog log;
    return log;
}

struct Tone {
    int hz, ms;
};
constexpr Tone kBeepSaved[] = {{1047, 90}};
constexpr Tone kBeepLoaded[] = {{784, 80}, {0, 40}, {1047, 80}};
constexpr Tone kBeepReport[] = {{1047, 70}, {0, 40}, {784, 70}, {0, 40}, {523, 110}};
constexpr Tone kBeepTrouble[] = {{196, 300}};
bool g_beep_running = false;

// Adds the tone that was asked for to the game's sound (48000 Hz stereo), in place. Runs on the sound device's thread.
void mix_beep(std::int16_t *samples, std::size_t frames) {
    static const Tone *seq = nullptr;
    static std::size_t count = 0, index = 0;
    static int left = 0, total = 0;
    static double phase = 0.0;
    const int kind = g_beep_request.exchange(0);
    if (kind) {
        seq = kind == 1 ? kBeepSaved : kind == 2 ? kBeepLoaded : kind == 3 ? kBeepReport : kBeepTrouble;
        count = kind == 1 ? std::size(kBeepSaved) : kind == 2 ? std::size(kBeepLoaded) : kind == 3 ? std::size(kBeepReport) : std::size(kBeepTrouble);
        index = 0;
        total = left = seq[0].ms * 48;
        phase = 0.0;
    }
    g_beep_running = seq != nullptr;
    for (std::size_t i = 0; seq && i < frames; ++i) {
        while (left == 0) {
            if (++index >= count) {
                seq = nullptr;
                g_beep_running = false;
                return;
            }
            total = left = seq[index].ms * 48;
            phase = 0.0;
        }
        const int position = total - left--;
        if (!seq[index].hz) continue;
        const double ramp = std::min({1.0, position / 240.0, left / 240.0});  // 5 ms in and out, so the tone does not click
        const int v = static_cast<int>(std::sin(phase) * ramp * 3500.0);
        phase += 2.0 * 3.14159265358979 * seq[index].hz / 48000.0;
        for (int ch = 0; ch < 2; ++ch) samples[i * 2 + ch] = static_cast<std::int16_t>(std::clamp(samples[i * 2 + ch] + v, -32768, 32767));
    }
}

// The sound chip's batches of 32 frames arrive here on the emulation thread.
void queue_audio(const std::int16_t *samples, std::size_t frames) {
    const double now = audio_seconds();
    pushlog().add(0, static_cast<int>(frames), now);
    g_pipe->push(samples, frames, now);
}

// The tone, then the player's volume on both: what comes out of here is what the device gets.
void finish_block(std::int16_t *samples, std::size_t frames) {
    mix_beep(samples, frames);
    g_gain.apply(samples, frames);
}

// The sound device asks for its next block (its own thread): the pipe hands over the game's sound, stretched when the game is slow,
// and the tone for F5, F8 and F9 is mixed on top, and the player's volume comes last.
void audio_callback(void *, Uint8 *stream, int length) {
    static thread_local bool named = false;  // the sound device's own thread
    if (!named) {
        named = true;
        ps2::crash::enter_thread(ps2::crash::Thread::Sound);
    }
    ps2::crash::test_poll(ps2::crash::Thread::Sound);
    g_pipe->render(reinterpret_cast<std::int16_t *>(stream), static_cast<std::size_t>(length) / 4, audio_seconds(), finish_block);
}

void write_audio_dumps() {
    static std::vector<std::int16_t> chunk;
    if (g_pipe->device_tap.on) {
        chunk.clear();
        g_pipe->device_tap.take(chunk);
        g_dump.write(chunk.data(), chunk.size() / 2);
    }
    if (g_pipe->heard_tap.on) {
        chunk.clear();
        g_pipe->heard_tap.take(chunk);
        g_heard.write(chunk.data(), chunk.size() / 2);
    }
}

// once per video frame (from pace): the dump files, and a line when the sound had to stop for lack of sound
void note_audio() {
    static std::uint64_t seen = 0, last_report = 0;
    write_audio_dumps();
    pushlog().add(1, 0, audio_seconds());
    const std::uint64_t dry = g_pipe->stats().dry;
    const std::uint64_t now = SDL_GetPerformanceCounter();
    if (dry > seen && (!last_report || now - last_report > 5 * SDL_GetPerformanceFrequency())) {
        std::fprintf(stderr, "[audio] the sound ran dry at frame %llu (%llu times so far): the game runs slower than real time%s\n", static_cast<unsigned long long>(ps2::frames_run()),
                     static_cast<unsigned long long>(dry), g_pipe->stretch() ? " than the sound can be stretched to" : "");
        last_report = now;
    }
    seen = dry;
}

// at the end of a window run: how much sound the game made, how it was played, and how much silence there was
void finish_audio() {
    ps2host::mic_stop();
    if (g_sound_played && g_pipe) {
        if (const SDL_AudioDeviceID id = g_audio.exchange(0)) SDL_CloseAudioDevice(id);  // the device thread stops here
        write_audio_dumps();
        const ps2sound::PipeStats s = g_pipe->stats();
        const double wall = s.first >= 0.0 ? s.last - s.first : 0.0;
        std::fprintf(stderr, "[audio] the device got %.2f s of sound in %.2f s; the queue ran dry %llu times (about %.2f s of silence in between), %llu samples dropped\n",
                     static_cast<double>(s.pushed) / 48000.0, wall, static_cast<unsigned long long>(s.dry), static_cast<double>(s.silence) / 48000.0,
                     static_cast<unsigned long long>(s.dropped));
        if (g_pipe->stretch())
            std::fprintf(stderr, "[audio] stretching: %.2f s of game sound played as %.2f s, %.2f s of that stretched (slowest tempo x%.2f; %.2f s at the limit of x%.1f, where it runs dry like without stretching)\n",
                         s.consumed / 48000.0, static_cast<double>(s.played) / 48000.0, static_cast<double>(s.stretched) / 48000.0, 1.0 / s.slowest,
                         static_cast<double>(s.at_cap) / 48000.0, g_pipe->config().max_ratio);
        else
            std::fprintf(stderr, "[audio] stretching is off (PS2_AUDIO_STRETCH=0, or 'as_it_comes' in keys.ini)\n");
        pushlog().write();
        g_dump.close();
        g_heard.close();
    }
}

}

void poll_input() { poll(); }
bool keyboard_used_last() { return g_keyboard_last; }
bool settings_open() { return g_menu.is_open(); }
std::vector<settings_panel::Mapping> controls_page() { return controls_table(); }

// Between open_window and run_window the runner loads what earlier runs compiled (the live vector programs and translated code windows,
// main.cpp). That can take long: on one player's PC a single library of the cache took 11 s to load (a virus scanner most likely) and the
// window took no message for about a minute. Windows marks such a window "not responding" after 5 s and ends the program when it is clicked
// (exit code CFFFFFFF, no crash line in the log). So the work runs on a helper thread (with the emulation's big stack)
// while this thread lets SDL take the window's messages. SDL_PumpEvents only queues the events: a close request waits in the queue for
// run_window, which handles it as usual.
void while_window_answers(const std::function<void()> &work) {
    std::atomic<bool> finished{false};
    ps2::host::BigStackThread helper([&] {
        work();
        finished.store(true);
    });
    while (!finished.load()) {
        SDL_PumpEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    helper.join();
}

bool open_window(bool fullscreen) {
    const std::string script = ps2::os::env("PS2_PAD_SCRIPT"), pad_log = ps2::os::env("PS2_PAD_LOG"), no_beep = ps2::os::env("PS2_NO_BEEP");
    g_beep_on = no_beep.empty() || no_beep == "0";
    g_pad_log = !pad_log.empty() && pad_log != "0";
    if (!script.empty()) SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    // While Steam runs it hides a handheld's own controls and offers a controller of its own, which SDL leaves out unless told not to. Steam
    // says so to the games it starts; this is for the others. A value from outside wins.
    // (SDL reads it from the environment alone: a hint does nothing.)
    SDL_setenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1", 0);
#ifdef __linux__
    // Steam knows which game is in front (for its controller layout and its overlay) by X11 windows only, so on a desktop with both an X11
    // window comes first; Wayland is taken where there is no X11. In Gaming Mode there is only X11. SDL_VIDEODRIVER still decides.
    if (!ps2::os::env("DISPLAY").empty() && ps2::os::env("SDL_VIDEODRIVER").empty() && ps2::os::env("SDL_VIDEO_DRIVER").empty()) SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11,wayland");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    {
        const std::string steam = ps2::os::env("SteamGameId"), app = ps2::os::env("SteamAppId");
        const char *driver = SDL_GetCurrentVideoDriver();
        std::fprintf(stderr, "[window] video driver %s; %s\n", driver ? driver : "none", steam.empty() && app.empty() ? "not started by Steam" : ("started by Steam, app " + (app.empty() ? steam : app)).c_str());
    }
    // button layouts for pads SDL does not know by itself: a gamecontrollerdb.txt next to ps2run (SDL_GAMECONTROLLERCONFIG_FILE
    // and SDL_GAMECONTROLLERCONFIG work too)
    if (char *base = SDL_GetBasePath()) {
        const std::string db = std::string(base) + "gamecontrollerdb.txt";
        SDL_free(base);
        if (SDL_RWops *file = SDL_RWFromFile(db.c_str(), "rb")) std::fprintf(stderr, "[pad] %d button layouts from %s\n", SDL_GameControllerAddMappingsFromRW(file, 1), db.c_str());
    }
    if (!script.empty()) load_pad_script(script);
    g_keys_path = ps2::os::env("PS2_KEYS");
    if (g_keys_path.empty()) g_keys_path = ps2::quick_folder("keys.ini");  // next to the memory card, like the quick saves
    if (const std::string word = ps2::os::env("PS2_LOOK"); !word.empty()) {
        for (int i = 0; i < keymap::kLookCount; ++i)
            if (word == keymap::look_word(i) || word == std::to_string(i)) g_look = i, g_look_forced = true;
        if (!g_look_forced) std::fprintf(stderr, "[video] PS2_LOOK=%s is not crisp, crisp_edges, soft, soft_edges, sharp, sharp_edges or 0 to 5, ignored\n", word.c_str());
    }
    load_keys();
    // The frame rate: the 'fps' line of keys.ini, for a game whose translation has switched instructions (its 60 FPS patch).
    if (g_keys.sixty >= 0) ps2::g_switched_code.store(g_keys.sixty != 0);
    // Widescreen: the 'widescreen' line of keys.ini (the settings write it) wins over --widescreen, so the player's last choice stays.
    if (g_keys.widescreen >= 0 && ps2::g_options.widescreen_built) {
        std::fprintf(stderr, "[video] widescreen = %s in %s is ignored: this game's 16:9 patch is built in\n", g_keys.widescreen ? "on" : "off", g_keys_path.c_str());
    } else if (g_keys.widescreen >= 0) {
        ps2::g_options.widescreen = g_keys.widescreen != 0;
        std::fprintf(stderr, "[video] widescreen %s from %s\n", g_keys.widescreen ? "on" : "off", g_keys_path.c_str());
    }
    // The inner resolution: PS2_SCALE when it is set, else the 'scale' line of keys.ini (the settings write it), else 1. It is read
    // when the graphics start (run_window, after this), so setting it here is in time.
    g_scale_locked = !ps2::os::env("PS2_SCALE").empty();
    if (!g_scale_locked && g_keys.scale >= 1) {
        ps2::os::set_env("PS2_SCALE", std::to_string(g_keys.scale));
        std::fprintf(stderr, "[video] resolution %dx from %s (scale = %d)\n", g_keys.scale, g_keys_path.c_str(), g_keys.scale);
    }
    // PCSX2's renderer draws, whatever an old keys.ini says; the classic one only when PS2_GS asks for it.
    if (ps2::os::env("PS2_GS").empty())
        if (const char *name = ps2::gs::offered_backend()) ps2::os::set_env("PS2_GS", name);
    // The picture pace (ps2/pace.hpp): the 'pace' line of keys.ini, unless PS2_PACE is set. The runtime reads it at boot, after this.
    if (!g_keys.pace.empty() && ps2::os::env("PS2_PACE").empty()) {
        ps2::os::set_env("PS2_PACE", g_keys.pace);
        ps2::os::set_env("PS2_PACE_FROM", g_keys_path);
    }
    g_scale_now = std::clamp(std::atoi(ps2::os::env("PS2_SCALE").c_str()), 1, 8);
    g_scale_next = g_scale_now;
    ps2::set_video_scale(static_cast<std::uint32_t>(g_scale_now));
    // the 2D art filter the same way: PS2_SHARP_2D, else the 'sharp_2d' line of keys.ini, else sharp (gpu.cpp reads it at its start)
    g_sharp_locked = !ps2::os::env("PS2_SHARP_2D").empty();
    if (!g_sharp_locked && g_keys.sharp_2d >= 0) ps2::os::set_env("PS2_SHARP_2D", std::to_string(g_keys.sharp_2d));
    g_sharp_now = ps2::os::env("PS2_SHARP_2D").empty() ? 1 : std::clamp(std::atoi(ps2::os::env("PS2_SHARP_2D").c_str()), 0, 2);
    g_sharp_next = g_sharp_locked ? g_sharp_now : (g_keys.sharp_2d >= 0 ? g_keys.sharp_2d : g_sharp_now);
    if (g_keys.display < 0) g_keys.display = 1;
    fullscreen = fullscreen && g_keys.display > 0;  // --fullscreen is how the start file starts it; the player's last choice wins
    Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0u);
#ifdef __APPLE__
    if (!std::getenv("PS2_SDL_RENDERER")) flags |= SDL_WINDOW_METAL;
#endif
    const bool hidden = ps2::os::env("PS2_WINDOW_HIDDEN") == "1";  // for tests while somebody works on the PC: the window is never shown
    if (hidden) flags |= SDL_WINDOW_HIDDEN;
    g_game_title = ps2::os::env("PS2_WINDOW_TITLE");
    const std::string initial_title = g_game_title.empty() ? g_speed_title : g_game_title + "   |   " + g_speed_title;
    g_window = SDL_CreateWindow(initial_title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ps2::g_options.widescreen ? 1280 : 960, 720, flags);
    if (!g_window) {
        std::fprintf(stderr, "SDL: %s\n", SDL_GetError());
        return false;
    }
    if (!hidden) {
        SDL_ShowWindow(g_window);
        SDL_RaiseWindow(g_window);
    }
#ifdef _WIN32
    SDL_SysWMinfo wm_info;
    SDL_VERSION(&wm_info.version);
    if (!hidden && SDL_GetWindowWMInfo(g_window, &wm_info) && wm_info.subsystem == SDL_SYSWM_WINDOWS) {
        ShowWindow(static_cast<HWND>(wm_info.info.win.window), SW_SHOWNORMAL);
        SetForegroundWindow(static_cast<HWND>(wm_info.info.win.window));
    }
#endif
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    // PS2_AUDIO_STRETCH=0 plays the sound as it comes (silence where it runs short); PS2_AUDIO_STRETCH_MAX=<ratio> changes the limit.
    // Without the first of them the 'sound_when_slow' line of keys.ini counts (the settings write it).
    static ps2sound::PipeConfig config;
    const std::string stretch = ps2::os::env("PS2_AUDIO_STRETCH"), stretch_max = ps2::os::env("PS2_AUDIO_STRETCH_MAX");
    g_slow_locked = !stretch.empty();
    config.stretch = g_slow_locked ? stretch != "0" : !g_keys.sound_as_it_comes;
    if (const double limit = std::atof(stretch_max.c_str()); limit >= 1.5 && limit <= 20.0) config.max_ratio = limit;
    static ps2sound::SoundPipe pipe(config);
    g_pipe = &pipe;
    const char *named = SDL_getenv("SDL_AUDIO_DEVICE_NAME");  // SDL's own switch: which device "the default" is
    g_device_locked = named && *named;
    g_gain.start(wanted_gain());
    choose_sound_device();
    if (g_keys.volume != 100 || g_keys.mute || g_keys.mute_background)
        std::fprintf(stderr, "[audio] volume %d%%%s%s (%s)\n", g_keys.volume, g_keys.mute ? ", muted" : "", g_keys.mute_background ? ", muted in the background" : "", g_keys_path.c_str());
    if (g_audio) {
        SDL_AudioSpec device{};
        char *name = nullptr;
        if (!g_sound_open.empty())
            std::fprintf(stderr, "[audio] sound device %s (%s), from %s; the game's sound is 48000 Hz stereo\n", g_sound_open.c_str(), SDL_GetCurrentAudioDriver(), g_keys_path.c_str());
        else if (SDL_GetDefaultAudioInfo(&name, &device, 0) == 0)
            std::fprintf(stderr, "[audio] sound device %s (%s): %d Hz, %d channels; the game's sound is 48000 Hz stereo\n", name ? name : "?",
                         SDL_GetCurrentAudioDriver(), device.freq, device.channels);
        SDL_free(name);
        const std::string dump = ps2::os::env("PS2_AUDIO_DUMP");
        if (!dump.empty() && g_dump.open(dump)) {
            g_pipe->device_tap.on = true;
            std::fprintf(stderr, "[audio] writing the sound that goes to the device to %s\n", dump.c_str());
        }
        const std::string heard = ps2::os::env("PS2_AUDIO_HEARD");
        if (!heard.empty() && g_heard.open(heard)) {
            g_pipe->heard_tap.on = true;
            std::fprintf(stderr, "[audio] writing what the speaker plays (silence included) to %s\n", heard.c_str());
        }
        std::fprintf(stderr, "[audio] %s\n", config.stretch ? "when the game runs slower than real time its sound is played slower, with the same pitch (PS2_AUDIO_STRETCH=0 switches that off)"
                                                          : "stretching is off: the sound is played as it comes, with silence where the game was too slow");
        SDL_PauseAudioDevice(g_audio, 0);
    } else {
        std::fprintf(stderr, "[audio] no sound device: %s\n", SDL_GetError());
    }
    ps2::g_options.on_rollback = [] { if (g_pipe) g_pipe->flush(); };
    // Also without a device: one can come later (plugged in, chosen in the menu). Until then the pipe drops what it cannot hold.
    if (g_audio || ps2::os::env("PS2_DUMP_AUDIO").empty()) ps2::set_audio_sink(queue_audio);
    ps2host::mic_start();
    for (int i = 0; i < SDL_NumJoysticks(); ++i)
        if (SDL_IsGameController(i)) open_pad(i);
    match_port1_controller();
    SDL_ShowCursor(SDL_DISABLE);  // no pointer over the game (the title bar and the window's edge still show it)
    if (ps2::g_options.netplay_enabled) {
        g_notice_text = "Rollback netplay: local pause and quick saves are disabled";
        std::fprintf(stderr, "[netplay] settings and local save/load hotkeys are disabled during the session\n");
    } else {
        g_notice_text = kStartNotice;
        std::fprintf(stderr, "[menu] the settings: F1%s on the keyboard, hold Select then press Start (or Guide) on a controller\n",
                     g_keys.inputs[keymap::Menu].empty() ? "" : (" or " + keymap::input_name(g_keys.inputs[keymap::Menu][0])).c_str());
    }
    g_notice_until = SDL_GetTicks() + 30000;
    refresh_title();
    apply_mouse_mode();
    return true;
}

#ifdef __linux__
// A window run whose game stops (no new frame) used to stay silent: the owner closed the window, nothing answered, the compositor's
// "not responding" window killed the process, and the log ended without a word about where the threads were. This watches the frame
// counter; after kWatchdogSeconds without a new frame it writes one line and the stack of every thread (each thread is sent SIGUSR2 and
// writes its own, which is what the unwinder needs), once per stall. Nothing here touches the game.
namespace {
constexpr int kWatchdogSeconds = 10;
std::atomic<int> g_stack_done{0};

void write_number(long long value) {
    char digits[24];
    int n = 0;
    unsigned long long v = value < 0 ? 0ull : static_cast<unsigned long long>(value);
    do digits[n++] = static_cast<char>('0' + v % 10);
    while ((v /= 10) && n < 23);
    char text[24];
    for (int i = 0; i < n; ++i) text[i] = digits[n - 1 - i];
    ssize_t ignored = write(2, text, static_cast<std::size_t>(n));
    (void)ignored;
}

void on_stack_request(int) {
    const int saved = errno;
    char name[32] = {};
    prctl(PR_GET_NAME, name, 0, 0, 0);
    ssize_t ignored = write(2, "[watchdog] thread ", 18);
    write_number(syscall(SYS_gettid));
    ignored = write(2, " (", 2);
    ignored = write(2, name, std::strlen(name));
    ignored = write(2, "):\n", 3);
    (void)ignored;
#ifdef __GLIBC__
    void *frames[48];
    const int count = backtrace(frames, 48);
    backtrace_symbols_fd(frames, count, 2);
#endif
    g_stack_done.fetch_add(1);
    errno = saved;
}

void report_threads(std::uint64_t frame, int stalled_seconds) {
    std::fprintf(stderr, "[watchdog] no new frame for %d s (stuck at frame %llu); the stack of every thread, as addresses in ps2run (addr2line -f -C -e ps2run <address>):\n", stalled_seconds,
                 static_cast<unsigned long long>(frame));
    {
        const ps2::hitch::PresentStage &stage = ps2::hitch::present_stage();
        const char *where = stage.name.load(std::memory_order_acquire);
        if (where)
            std::fprintf(stderr, "[watchdog] the window thread has been in \"%s\" for %.1f s\n", where,
                         static_cast<double>(ps2::hitch::now_ns() - stage.since_ns.load(std::memory_order_relaxed)) / 1e9);
        else
            std::fprintf(stderr, "[watchdog] the window thread is not in the hand-over of a picture to the screen\n");
        const char *loop = g_window_stage.load(std::memory_order_acquire);
        if (loop)
            std::fprintf(stderr, "[watchdog] the window thread's loop has been in \"%s\" for %.1f s\n", loop,
                         static_cast<double>(ps2::hitch::now_ns() - g_window_stage_since_ns.load(std::memory_order_relaxed)) / 1e9);
    }
    std::fflush(stderr);
    const pid_t self = getpid();
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/task", error)) {
        const long tid = std::strtol(entry.path().filename().string().c_str(), nullptr, 10);
        if (tid <= 0 || tid == syscall(SYS_gettid)) continue;
        const int before = g_stack_done.load();
        if (syscall(SYS_tgkill, self, tid, SIGUSR2) != 0) continue;
        for (int waited = 0; g_stack_done.load() == before && waited < 500; ++waited) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (g_stack_done.load() == before) std::fprintf(stderr, "[watchdog] thread %ld did not answer in 1 s (blocked inside the kernel)\n", tid);
    }
}

void watchdog() {
    ps2::crash::enter_thread(ps2::crash::Thread::Watchdog);
    std::signal(SIGUSR2, on_stack_request);
#ifdef __GLIBC__
    void *warm[2];
    backtrace(warm, 2);  // loads the unwinder now, not inside the handler
#endif
    std::uint64_t seen = ps2::frames_run();
    auto since = std::chrono::steady_clock::now();
    bool reported = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const std::uint64_t frame = ps2::frames_run();
        const auto now = std::chrono::steady_clock::now();
        const int stalled = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - since).count());
        if (g_menu_hold.load()) since = now;  // the game waits for the settings: no stall
        if (frame != seen) {
            if (reported) std::fprintf(stderr, "[watchdog] the game runs again at frame %llu after %d s\n", static_cast<unsigned long long>(frame), stalled);
            seen = frame;
            since = now;
            reported = false;
        } else if (!reported && stalled >= kWatchdogSeconds) {
            reported = true;
            report_threads(frame, stalled);
        }
    }
}
}  // namespace
#endif

#ifdef PS2_NETPLAY
bool approve_netplay(const std::string &message) {
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 0, "Decline"},
        {0, 1, "Allow"},
    };
    SDL_MessageBoxData box{};
    box.window = g_window;
    box.title = "Netplay";
    box.message = message.c_str();
    box.buttons = buttons;
    box.numbuttons = 2;
    int choice = 0;
    return SDL_ShowMessageBox(&box, &choice) == 0 && choice == 1;
}
#endif

int run_window(const std::function<int()> &emulate) {
    g_window_closing.store(false, std::memory_order_release);
    ps2::g_options.netplay_cancel_wait = [] { return !g_window_closing.load(std::memory_order_acquire); };
#ifdef _WIN32
    // The graphics start compiles the shaders: about 4 s with DXC on the test laptop (7 s without an answer from the window), 37 s with FXC
    // on a weak PC (Tekken 5's log). Windows marks a window "not responding" after 5 s, so it runs as the cache loading does
    // (while_window_answers). The live resolution switch, the same kind of work, gets the same through while_busy (system.hpp). wgpu's
    // device, queue and pipelines may be made on any thread; the surface is made and set up below (attach_gpu), on this thread as before.
    // Only on Windows: the other systems keep their path as it was.
    while_window_answers([] { ps2::init_graphics(); });
    ps2::g_options.while_busy = while_window_answers;
#else
    ps2::init_graphics();
#endif
    g_gpu_present = attach_gpu();
    g_other_renderer = ps2::gs::backend_on();
    if (g_other_renderer) g_scale_now = g_scale_next = static_cast<int>(ps2::video_scale());  // PS2_SCALE can say more than the painter's 4
    std::fprintf(stderr, "[window] %s\n", !g_gpu_present ? "presenting through SDL" : ps2::gs::backend_on() ? "presented by PCSX2's renderer" : "presenting through WebGPU");
    if (g_other_renderer && ps2::gs::backend_automatic()) {  // said once, in the title bar, for as long as the start note
        g_notice_text = "No graphics chip for the classic renderer here: PCSX2's draws. F1 = settings";
        g_notice_until = SDL_GetTicks() + 30000;
        refresh_title();
    }
    if (!g_gpu_present && !create_renderer()) return 1;
    const bool threads = !ps2::g_options.netplay_enabled && !ps2::g_options.run_ahead && !std::getenv("PS2_ONE_THREAD") && !std::getenv("PS2_TIME") && ps2::g_options.frames_dir.empty();
    if (!threads) {
        ps2::g_options.on_vblank = on_vblank;
        if (ps2::g_options.run_ahead) ps2::g_options.before_latch = poll;
        // The game runs on this thread, so while it waits for a live translation (15 to 35 s) it must still take the window's messages, or
        // Windows marks the window "not responding" and ends the program when it is clicked (ee_live.cpp, while_pumping).
        ps2::g_options.keep_alive = [] { poll(); };
        const int result = emulate();
        ps2::gs::close_backend();  // before its window and the libraries under it go, as in the branch with threads below
        finish_audio();
#ifdef __APPLE__
        destroy_metal_view();
#endif
        return result;
    }
    ps2::g_options.on_vblank = [] {
        const auto t0 = WaitLog::Clock::now();
        ps2::post_present();
        const auto t1 = WaitLog::Clock::now();
        pace();
        hold_for_menu();
        if (ps2::hitch::on()) {  // PS2_HITCH_LOG=<ms>: a frame of the emulation thread that took long, and what it waited for (docs/hitches.md)
            static auto last = WaitLog::Clock::now();
            static double last_cpu = ps2::hitch::thread_cpu_ms();
            const auto now = WaitLog::Clock::now();
            const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count(), cpu = ps2::hitch::thread_cpu_ms();
            if (frame_ms > ps2::hitch::threshold_ms())
                std::fprintf(stderr, "[hitch] frame %llu took %.1f ms: waited for the window thread %.1f ms, for the sound %.1f ms; the emulation thread itself used %.1f ms of CPU; sound queued %.0f ms\n",
                             static_cast<unsigned long long>(ps2::frames_run()), frame_ms, std::chrono::duration<double, std::milli>(t1 - t0).count(), WaitLog::ms(t1), cpu - last_cpu, queued_ms());
            last = now;
            last_cpu = cpu;
        }
        if (frame_log().file)
            frame_log().frame(std::chrono::duration<double, std::milli>(t1 - t0).count(), WaitLog::ms(t1), queued_ms());
        if (waits().on) {
            waits().post += std::chrono::duration<double, std::milli>(t1 - t0).count();
            waits().sound += WaitLog::ms(t1);
            waits().emulation_frame();
        }
    };
    ps2::start_render_thread();
    if (!std::getenv("PS2_NO_VU_THREAD")) {
        ps2::start_vu_thread();
        std::thread(ps2::run_vu_thread).detach();
    }
#ifdef __linux__
    if (!std::getenv("PS2_NO_WATCHDOG")) std::thread(watchdog).detach();
#endif
    std::atomic<bool> done{false};
    int result = 0;
    ps2::host::BigStackThread emulation([&] {
        result = emulate();
        done.store(true);
        ps2::wake_render_thread();
    });
    const std::function<void(const std::uint32_t *, std::uint32_t, std::uint32_t)> copy = show_pixels, none;
    while (!done.load()) {
        if (ps2::hitch::on()) {  // PS2_HITCH_LOG=<ms>: the window's own event handling
            const auto p0 = WaitLog::Clock::now();
            poll();
            const double p_ms = WaitLog::ms(p0);
            if (p_ms > ps2::hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] window event polling took %.1f ms (around frame %llu)\n", p_ms, static_cast<unsigned long long>(ps2::frames_run()));
        } else {
            poll();
        }
        window_stage("drawing the pictures of the emulation (render_pending)");
        if (!waits().on) {
            if (ps2::render_pending(g_gpu_present, g_gpu_present ? none : copy, show_speed, 8.0) == ps2::Rendered::idle) {
                window_stage("waiting for the emulation to post work (wait_render_work)");
                ps2::wait_render_work(4);
            }
            continue;
        }
        const auto t0 = WaitLog::Clock::now();
        const bool idle = ps2::render_pending(g_gpu_present, g_gpu_present ? none : copy, show_speed, 8.0) == ps2::Rendered::idle;
        const auto t1 = WaitLog::Clock::now();
        if (idle) {
            window_stage("waiting for the emulation to post work (wait_render_work)");
            ps2::wait_render_work(4);
        }
        waits().working.store(waits().working.load() + std::chrono::duration<double, std::milli>(t1 - t0).count());
        if (idle) waits().idle.store(waits().idle.load() + WaitLog::ms(t1));
    }
    emulation.join();
    ps2::gs::close_backend();
    ps2::flush_memory_card();
    finish_audio();
#ifdef __APPLE__
    destroy_metal_view();
#endif
    SDL_Quit();
    if (ps2::g_options.on_exit) ps2::g_options.on_exit();  // the host's log copy hands over the last lines before the process ends
    std::fflush(nullptr);
    std::_Exit(result);
}
