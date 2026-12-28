#pragma once

// The layout and wording come from the settings menu of s2pets-recomp (settings_menu.cpp, GPL-3.0, github.com/zhutra/s2pets-recomp).

#include <cstdint>
#include <string>
#include <vector>

namespace settings_panel {

enum class Row { display, resolution, aspect, frame_rate, style, layout, controls, quit };
enum class Key { up, down, left, right, accept, back };

struct Values {
    int display = 1;
    int resolution = 3;
    bool wide = true;
    int fps = 60;
    int style = 0;
    int layout = 0;
    bool has_aspect = true, has_fps = true, has_style = true;
    int max_resolution = 8;
    bool playstation = false;
    bool ps2_layout = false;
    bool keyboard = false;
    bool gaming_mode = false;
    bool save_failed = false;
};

struct Control {
    std::vector<std::string> inputs;
    std::string what;
};

struct Mapping {
    std::string name;
    std::vector<std::string> ps2;
    std::vector<std::string> pad;
    std::vector<std::string> keys;
    std::vector<std::string> menu_keys;
};

struct Picture {
    std::vector<std::uint32_t> rgba;
    int width = 0, height = 0, x = 0, y = 0;
};

struct Box {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool has(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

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
    Change pointer(int x, int y, bool pressed, const Values &v);
    Row row(const Values &v) const;
    void draw(int width, int height, const Values &v, const std::vector<Mapping> &controls, Picture &out);

private:
    struct Hit {
        Box row, left;
    };
    bool open_ = false, controls_ = false, quit_armed_ = false, mouse_ = false;
    int selected_ = 0;
    int scroll_ = 0;
    int mouse_x_ = -1, mouse_y_ = -1;
    std::vector<Hit> hits_;
    Box close_;
};

struct Page {
    std::string title, heading, text, note;
    int percent = -1;
    std::string button;
    std::string legal;
};
struct PageHits {
    Box close, button;
};
struct File {
    enum Kind { up, folder, image } kind = folder;
    std::string name;
};
struct Files {
    std::string title, where, empty;
    std::vector<File> list;
    int selected = 0, first = 0;
};
constexpr int kFileRows = 9;
struct FileHits {
    Box close, rows;
    float row = 1;
};
PageHits draw_page(int width, int height, const Page &page, float mouse_x, float mouse_y, const std::vector<Control> &hints, bool playstation, Picture &out);
FileHits draw_files(int width, int height, const Files &files, float mouse_x, float mouse_y, const std::vector<Control> &hints, bool playstation, Picture &out);

void draw_note(int width, int height, const std::string &text, Picture &out);

}
