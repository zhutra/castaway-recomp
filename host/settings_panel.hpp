#pragma once

// The settings panel (F1, or View then Menu on a controller): drawn over the game's picture while the game waits. Its layout and
// wording come from the settings menu of s2pets-recomp (settings_menu.cpp, GPL-3.0, github.com/zhutra/s2pets-recomp); it is 16:9 and has the
// colors of this game's own menus. This file knows the
// rows, the highlight and the drawing; host/window.cpp opens it, feeds it the inputs and does what a row says. The panel is a picture made
// on the CPU, so it looks the same with every renderer, and the game, its saves and its pictures never see it.

#include <cstdint>
#include <string>
#include <vector>

namespace settings_panel {

enum class Row { display, resolution, aspect, frame_rate, style, layout, controls, quit };
enum class Key { up, down, left, right, accept, back };

struct Values {
    int display = 1;     // 0 windowed, 1 borderless, 2 fullscreen
    int resolution = 3;  // times the console's own
    bool wide = true;    // 16:9, else the console's 4:3
    int fps = 60;
    int style = 0;       // 0 automatic, 1 Xbox, 2 PlayStation: only the pictures
    int layout = 0;      // 0 automatic, 1 Xbox: B or Circle goes back, 2 DualShock: Y or Triangle does
    bool has_aspect = true, has_fps = true, has_style = true;  // else those rows are not there (style: the layout's row too)
    int max_resolution = 8;
    bool playstation = false;  // the style in force now
    bool ps2_layout = false;   // the layout in force now
    bool keyboard = false;     // the keyboard was used last, not a controller
    bool gaming_mode = false;  // Steam's Gaming Mode
    bool save_failed = false;
};

// `inputs` are pictures to draw: "a" "b" "x" "y" "lb" "rb" "lt" "rt" "ls" "rs" "l3" "r3" "dpad" "view" "menu" (in the Xbox or the PlayStation
// style), "+" and "/" between two, "key-up" "key-down" "key-left" "key-right" for the arrow keys, anything else is the name of a key.
struct Control {
    std::vector<std::string> inputs;
    std::string what;
};

// A row of the Controls page: a control of the PS2 controller, and what works it on this controller and on the keyboard and the mouse.
struct Mapping {
    std::string name;
    std::vector<std::string> ps2;       // always drawn as on the PS2; none for what the console does not have (settings, full screen)
    std::vector<std::string> pad;
    std::vector<std::string> keys;
    std::vector<std::string> menu_keys;  // more keys that do it only in the game's menus
};

// The picture: straight (not premultiplied) RGBA, red in the low byte, placed at x, y in window pixels.
struct Picture {
    std::vector<std::uint32_t> rgba;
    int width = 0, height = 0, x = 0, y = 0;
};

struct Box {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool has(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

// What the window has to do after an input.
struct Change {
    enum Kind { none, set, close, quit } kind = none;
    Row row = Row::display;
    int value = 0;
};

class Panel {
public:
    bool is_open() const { return open_; }
    bool on_controls() const { return controls_; }
    void open();
    void close() { open_ = false; }
    Change key(Key key, const Values &v);
    // The mouse or a finger at x, y in window pixels, as the last drawing put things.
    Change pointer(int x, int y, bool pressed, const Values &v);
    Row row(const Values &v) const;
    void draw(int width, int height, const Values &v, const std::vector<Mapping> &controls, Picture &out);

private:
    struct Hit {
        Box row, left;
    };
    bool open_ = false, controls_ = false, quit_armed_ = false, mouse_ = false;
    int selected_ = 0;
    int scroll_ = 0;  // the Controls page: how many rows are above
    int mouse_x_ = -1, mouse_y_ = -1;
    std::vector<Hit> hits_;
    Box close_;
};

// --- the first start (host/first_start.cpp), in the same look ---

// A page with a heading, a few words, a bar (percent, none if negative) and one button.
struct Page {
    std::string title, heading, text, note;
    int percent = -1;
    std::string button;
    std::string legal;  // small, under everything
};
struct PageHits {
    Box close, button;
};
struct File {
    enum Kind { up, folder, image } kind = folder;
    std::string name;
};
struct Files {
    std::string title, where, empty;  // `empty` is said when there is nothing to choose
    std::vector<File> list;
    int selected = 0, first = 0;
};
constexpr int kFileRows = 9;
struct FileHits {
    Box close, rows;
    float row = 1;  // the height of one
};
PageHits draw_page(int width, int height, const Page &page, float mouse_x, float mouse_y, const std::vector<Control> &hints, bool playstation, Picture &out);
FileHits draw_files(int width, int height, const Files &files, float mouse_x, float mouse_y, const std::vector<Control> &hints, bool playstation, Picture &out);

// A line or a few ('\n') at the top of the window, for a message that goes away by itself.
void draw_note(int width, int height, const std::string &text, Picture &out);

}  // namespace settings_panel
