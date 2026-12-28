#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace keymap {

enum Action {
    DpadUp, DpadDown, DpadLeft, DpadRight,
    LeftUp, LeftDown, LeftLeft, LeftRight,
    RightUp, RightDown, RightLeft, RightRight,
    Cross, Circle, Square, Triangle,
    L1, R1, L2, R2, L3, R3,
    Start, Select,
    Roll,
    Rage,
    Help,
    Menu,
    ActionCount
};

constexpr int kMouseLeft = 1000, kMouseMiddle = 1001, kMouseRight = 1002, kMouseX1 = 1003, kMouseX2 = 1004;
constexpr int kWheelUp = 1010, kWheelDown = 1011;

enum class InputMode : int {
    KeyboardMouse = 0,
    Controller    = 1,
};

enum class PadBindKind : std::uint8_t {
    None    = 0,
    Button  = 1,
    AxisPos = 2,
    AxisNeg = 3,
};

struct PadBind {
    PadBindKind kind = PadBindKind::None;
    int code = -1;
    bool operator==(const PadBind &) const = default;
};

struct Config {
    std::vector<int> inputs[ActionCount];
    InputMode input_mode = InputMode::KeyboardMouse;
    std::string controller_port1_guid;
    std::string controller_port1_name;
    PadBind pad_inputs[ActionCount];
    int mouse_stick = 0;
    double mouse_speed = 1.0;
    int mouse_invert = 0;
    double mouse_deadzone = 0;
    int look = -1;
    int scale = 0;
    int renderer = -1;
    int sharp_2d = -1;
    std::string pace;
    int button_style = -1;
    int button_layout = -1;
    int display = -1;
    int sixty = -1;
    int widescreen = -1;
    int deinterlace = 0;
    int bilinear = -1;
    int volume = 100;
    bool mute = false;
    bool mute_background = false;
    std::string sound_device;
    bool sound_as_it_comes = false;
};

constexpr int kLookCount = 6;
constexpr int kDefaultLook = 5;
const char *look_name(int look);
const char *look_word(int look);
std::string with_look(const std::string &file_text, int look);
std::string with_scale(const std::string &file_text, int scale);
inline constexpr const char *kAppMark = "# written by the app before the first start";
std::string with_renderer(const std::string &file_text, int renderer);
const char *renderer_word(int renderer);
std::string with_sharp_2d(const std::string &file_text, int sharp);
const char *sharp_2d_word(int sharp);
std::string with_widescreen(const std::string &file_text, bool on);
const char *button_style_word(int style);
std::string with_button_style(const std::string &file_text, int style);
const char *button_layout_word(int layout);
std::string with_button_layout(const std::string &file_text, int layout);
bool rename_layout(std::string &file_text);
const char *display_word(int mode);
std::string with_display(const std::string &file_text, int mode);
std::string with_frame_rate(const std::string &file_text, bool sixty);
const char *deinterlace_word(int mode);
std::string with_deinterlace(const std::string &file_text, int mode);
const char *bilinear_word(int mode);
std::string with_bilinear(const std::string &file_text, int mode);

std::string with_volume(const std::string &file_text, int percent);
std::string with_mute(const std::string &file_text, bool on);
std::string with_mute_background(const std::string &file_text, bool on);
std::string with_sound_device(const std::string &file_text, const std::string &name);
std::string with_sound_when_slow(const std::string &file_text, bool as_it_comes);

const char *input_mode_word(InputMode mode);
const char *input_mode_name(InputMode mode);
bool parse_input_mode(const std::string &text, InputMode &out);
std::string with_input_mode(const std::string &file_text, InputMode mode);
std::string with_controller_port1(const std::string &file_text, const std::string &guid, const std::string &name);

std::string pad_bind_word(PadBind bind);
std::string pad_bind_name(PadBind bind);
bool parse_pad_bind(const std::string &text, PadBind &out);
std::string with_pad_input(const std::string &file_text, int action, PadBind bind);
std::string pad_row_refusal(int action);
bool assign_pad_input(Config &config, int action, PadBind bind, std::vector<int> &changed, std::string &message);
void restore_default_pad_inputs(Config &config, std::vector<int> &changed);

const char *action_name(int action);

constexpr int kChangeableCount = Rage + 1;
const char *action_label(int action);
std::string keys_text(const Config &config, int action);
std::string with_inputs(const std::string &file_text, int action, const std::vector<int> &inputs);
bool assign_input(Config &config, int action, int input, std::vector<int> &changed, std::string &message);
void restore_default_inputs(Config &config, std::vector<int> &changed);
Config defaults();

void parse(const std::string &text, Config &config, std::vector<std::string> &problems);

std::string input_name(int input);
std::string default_file_text();
bool upgrade(std::string &file_text);
bool is_reserved(int input);

}
