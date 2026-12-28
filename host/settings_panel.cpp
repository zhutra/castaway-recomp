// Part of this file (the rows, the layout and the wording) comes from the settings menu of s2pets-recomp
// (lib/ModernGekko/src/menu/settings_menu.cpp, GPL-3.0, github.com/zhutra/s2pets-recomp).
#include "settings_panel.hpp"

#include "karla_font.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "../third_party/stb/stb_truetype.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace settings_panel {
namespace {

struct Color {
    int r, g, b, a = 255;
};
// The colors of the game's own menus, read from pictures of its pause menu, Game Options and Save/Quit window.
constexpr Color kPanel{172, 204, 206}, kShade{108, 146, 148}, kRim{190, 222, 222, 150}, kField{243, 243, 243}, kPale{224, 248, 248}, kRow{224, 220, 203}, kRowEdge{176, 173, 158},
    kLit{192, 240, 170}, kGreen{144, 215, 92}, kInk{0, 0, 104}, kArrow{82, 95, 171}, kText{64, 64, 64}, kWhite{255, 255, 255};

struct Choice {
    int value;
    const char *name;
};
struct RowInfo {
    Row row;
    const char *name;
    std::vector<Choice> choices;
};

std::vector<RowInfo> rows(const Values &v) {
    std::vector<RowInfo> out = {{Row::display, "Display mode", {{0, "Windowed"}, {1, "Borderless"}, {2, "Fullscreen"}}}, {Row::resolution, "Resolution", {}}};
    for (const Choice c : {Choice{1, "Original"}, {2, "720p"}, {3, "1080p"}, {4, "1440p"}, {6, "4K"}})
        if (c.value <= v.max_resolution) out[1].choices.push_back(c);
    if (v.has_aspect) out.push_back({Row::aspect, "Aspect ratio", {{1, "16:9"}, {0, "4:3"}}});
    if (v.has_fps) out.push_back({Row::frame_rate, "Frame rate", {{60, "60 FPS"}, {30, "30 FPS"}}});
    if (v.has_style) {
        out.push_back({Row::style, "Controller style", {{0, "Auto"}, {1, "Xbox"}, {2, "PlayStation"}}});
        out.push_back({Row::layout, "Button layout", {{0, "Auto"}, {1, "Xbox"}, {2, "DualShock"}}});
    }
    out.push_back({Row::controls, "Controls", {}});
    out.push_back({Row::quit, "Quit game", {}});
    return out;
}

int value_of(Row row, const Values &v) {
    switch (row) {
    case Row::display: return v.display;
    case Row::resolution: return v.resolution;
    case Row::aspect: return v.wide;
    case Row::frame_rate: return v.fps;
    case Row::style: return v.style;
    case Row::layout: return v.layout;
    default: return 0;
    }
}

const char *help(Row row, const Values &v) {
    switch (row) {
    case Row::display:
        if (v.gaming_mode) return "In Gaming Mode the game always fills the screen. This choice is for the desktop.";
#ifdef _WIN32
        return "Alt+Enter switches between the window and the full screen.";
#else
        return "Alt+Enter switches between the window and the full screen. On Linux, Borderless and Fullscreen are the same.";
#endif
    case Row::resolution: return "How sharp the game is drawn. Lower it if the game slows down.";
    case Row::aspect: return "16:9 shows more of the world on both sides. 4:3 is the original picture. It changes when you close this window.";
    case Row::frame_rate: return "60 FPS is smoother. 30 FPS is how the game ran on the PlayStation 2.";
    case Row::style: return "The buttons shown in the game. Auto shows Xbox buttons with an Xbox controller, and PlayStation buttons otherwise.";
    case Row::layout:
        if (v.layout == 0) {
            if (v.ps2_layout)
                return v.playstation ? "Auto is Xbox with an Xbox controller, and DualShock otherwise. Now DualShock: Triangle goes back and Circle opens the inventory."
                                     : "Auto is Xbox with an Xbox controller, and DualShock otherwise. Now DualShock: Y goes back and B opens the inventory.";
            return v.playstation ? "Auto is Xbox with an Xbox controller, and DualShock otherwise. Now Xbox: Circle goes back and Triangle opens the inventory."
                                 : "Auto is Xbox with an Xbox controller, and DualShock otherwise. Now Xbox: B goes back and Y opens the inventory.";
        }
        if (v.ps2_layout) return v.playstation ? "Triangle goes back and Circle opens the inventory." : "Y goes back and B opens the inventory.";
        return v.playstation ? "Circle goes back and Triangle opens the inventory." : "B goes back and Y opens the inventory.";
    case Row::controls: return "The PS2 controller's buttons on your controller, keyboard and mouse.";
    case Row::quit: return "Save in the game first: anything since your last save is lost.";
    }
    return "";
}

// --- drawing: shapes with smooth edges and the Karla font, on straight RGBA ---

struct Point {
    float x, y;
};

class Canvas {
public:
    explicit Canvas(Picture &p) : p_(p) {}
    // Only the lines from..to are drawn on.
    void clip(int from, int to) { clip_from_ = std::max(0, from), clip_to_ = to; }

    void dot(int x, int y, Color c, float cover) {
        if (x < 0 || y < clip_from_ || x >= p_.width || y >= std::min(p_.height, clip_to_) || cover <= 0.0f) return;
        std::uint32_t &d = p_.rgba[static_cast<std::size_t>(y) * p_.width + x];
        const float a = std::min(cover, 1.0f) * static_cast<float>(c.a) / 255.0f, below = static_cast<float>(d >> 24) / 255.0f;
        if (a >= 1.0f) {
            d = static_cast<std::uint32_t>(c.r | c.g << 8 | c.b << 16) | 0xFF000000u;
            return;
        }
        const float sum = a + below * (1.0f - a);
        const auto mix = [&](int top, int shift) {
            const float under = static_cast<float>(d >> shift & 255u);
            return static_cast<std::uint32_t>(std::lround((static_cast<float>(top) * a + under * below * (1.0f - a)) / sum)) << shift;
        };
        d = mix(c.r, 0) | mix(c.g, 8) | mix(c.b, 16) | static_cast<std::uint32_t>(std::lround(sum * 255.0f)) << 24;
    }
    // `inside` gives how far a point is outside the shape's edge (negative: inside)
    template <class Distance> void shape(float x0, float y0, float x1, float y1, Color c, Distance outside) {
        for (int y = std::max(0, static_cast<int>(y0) - 1); y <= std::min(p_.height - 1, static_cast<int>(y1) + 1); ++y)
            for (int x = std::max(0, static_cast<int>(x0) - 1); x <= std::min(p_.width - 1, static_cast<int>(x1) + 1); ++x)
                dot(x, y, c, 0.5f - outside(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f));
    }
    static float box(float x, float y, float x0, float y0, float x1, float y1, float r) {
        const float qx = std::fabs(x - (x0 + x1) / 2) - (x1 - x0) / 2 + r, qy = std::fabs(y - (y0 + y1) / 2) - (y1 - y0) / 2 + r;
        return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
    }
    void fill(float x0, float y0, float x1, float y1, float r, Color c) {
        fill(x0, y0, x1, y1, r, 1.0f, [c](float) { return c; });
    }
    // The same with a color that depends on how deep a point is under the edge, as far as `deep`; from there on it is one color.
    template <class At> void fill(float x0, float y0, float x1, float y1, float r, float deep, At color) {
        const float edge = std::max(r, deep) + 1.0f;
        const Color middle = color(deep);
        const std::uint32_t flat = static_cast<std::uint32_t>(middle.r | middle.g << 8 | middle.b << 16) | 0xFF000000u;
        for (int y = std::max(0, static_cast<int>(y0) - 1); y <= std::min(p_.height - 1, static_cast<int>(y1) + 1); ++y) {
            const bool inside = y >= clip_from_ && y < clip_to_ && middle.a == 255 && static_cast<float>(y) > y0 + edge && static_cast<float>(y) < y1 - edge;
            const int from = static_cast<int>(x0 + deep + 2.0f), to = std::min(p_.width, static_cast<int>(x1 - deep - 2.0f));
            for (int x = std::max(0, static_cast<int>(x0) - 1); x <= std::min(p_.width - 1, static_cast<int>(x1) + 1); ++x) {
                if (inside && x >= from && x < to) {
                    std::uint32_t *row = p_.rgba.data() + static_cast<std::size_t>(y) * p_.width;
                    std::fill(row + x, row + to, flat);
                    x = to;
                }
                const float out = box(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, x0, y0, x1, y1, r);
                dot(x, y, color(std::clamp(-out, 0.0f, deep)), 0.5f - out);
            }
        }
    }
    void frame(float x0, float y0, float x1, float y1, float r, float thick, Color c) {
        const float edge = std::max(r, thick) + 1.0f;
        const int from = static_cast<int>(x0 + thick + 2.0f), to = static_cast<int>(x1 - thick - 2.0f);
        for (int y = std::max(0, static_cast<int>(y0) - 1); y <= std::min(p_.height - 1, static_cast<int>(y1) + 1); ++y) {
            const bool sides = static_cast<float>(y) > y0 + edge && static_cast<float>(y) < y1 - edge;  // nothing between the two sides
            for (int x = std::max(0, static_cast<int>(x0) - 1); x <= std::min(p_.width - 1, static_cast<int>(x1) + 1); ++x) {
                if (sides && x >= from && x < to) x = to;
                dot(x, y, c, 0.5f - std::fabs(box(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, x0, y0, x1, y1, r) + thick / 2) + thick / 2);
            }
        }
    }
    void line(Point a, Point b, float thick, Color c) {
        const float r = thick / 2, dx = b.x - a.x, dy = b.y - a.y, len = dx * dx + dy * dy;
        shape(std::min(a.x, b.x) - r, std::min(a.y, b.y) - r, std::max(a.x, b.x) + r, std::max(a.y, b.y) + r, c, [=](float x, float y) {
            const float t = std::clamp(((x - a.x) * dx + (y - a.y) * dy) / len, 0.0f, 1.0f);
            return std::hypot(x - a.x - t * dx, y - a.y - t * dy) - r;
        });
    }
    void triangle(Point a, Point b, Point c, Color color) {
        const auto side = [](Point p, Point q, float x, float y) { return ((x - p.x) * (q.y - p.y) - (y - p.y) * (q.x - p.x)) / std::hypot(q.x - p.x, q.y - p.y); };
        const float out = side(a, b, c.x, c.y) > 0 ? -1.0f : 1.0f;
        shape(std::min({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}), std::max({a.x, b.x, c.x}), std::max({a.y, b.y, c.y}), color,
              [=](float x, float y) { return std::max({out * side(a, b, x, y), out * side(b, c, x, y), out * side(c, a, x, y)}); });
    }

    static const stbtt_fontinfo &font() {
        static const stbtt_fontinfo info = [] {
            stbtt_fontinfo f{};
            stbtt_InitFont(&f, kKarla, 0);
            return f;
        }();
        return info;
    }
    // The letters of UTF-8 text; what the font does not have, or is no valid text, is a question mark (file names can be anything).
    static std::vector<int> letters(const std::string &text) {
        std::vector<int> out;
        for (std::size_t i = 0; i < text.size();) {
            const int c = static_cast<unsigned char>(text[i]);
            const std::size_t more = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 9;
            int letter = more == 0 ? c : more == 1 ? c & 31 : more == 2 ? c & 15 : c & 7;
            bool good = more < 9 && i + more < text.size();
            for (std::size_t k = 1; good && k <= more; ++k) {
                const int next = static_cast<unsigned char>(text[i + k]);
                good = (next & 0xC0) == 0x80;
                letter = letter << 6 | (next & 63);
            }
            if (good && (letter == 0xC7 || letter == 0xE7) && !stbtt_FindGlyphIndex(&font(), letter)) letter = letter == 0xC7 ? 'C' : 'c';  // (Karla has no c with a cedilla)
            out.push_back(good && (letter < 0x80 || stbtt_FindGlyphIndex(&font(), letter)) ? letter : '?');
            i += good ? more + 1 : 1;
        }
        return out;
    }
    static float width(float size, const std::string &words) {
        const std::vector<int> text = letters(words);
        const float scale = stbtt_ScaleForPixelHeight(&font(), size);
        float w = 0;
        for (std::size_t i = 0; i < text.size(); ++i) {
            int advance = 0, left = 0;
            stbtt_GetCodepointHMetrics(&font(), text[i], &advance, &left);
            if (i + 1 < text.size()) advance += stbtt_GetCodepointKernAdvance(&font(), text[i], text[i + 1]);
            w += static_cast<float>(advance) * scale;
        }
        return w;
    }
    // One line; `y` is its top, `align` 0 left, 0.5 middle, 1 right.
    void text(float size, float x, float y, Color c, const std::string &words, float align = 0) {
        const std::vector<int> text = letters(words);
        const float scale = stbtt_ScaleForPixelHeight(&font(), size);
        int ascent = 0, descent = 0, gap = 0;
        stbtt_GetFontVMetrics(&font(), &ascent, &descent, &gap);
        x -= width(size, words) * align;
        const int base = static_cast<int>(std::lround(y + static_cast<float>(ascent) * scale));
        for (std::size_t i = 0; i < text.size(); ++i) {
            const int letter = text[i];
            const float shift = x - std::floor(x);
            int x0, y0, x1, y1, advance = 0, left = 0;
            stbtt_GetCodepointBitmapBoxSubpixel(&font(), letter, scale, scale, shift, 0, &x0, &y0, &x1, &y1);
            const int w = x1 - x0, h = y1 - y0;
            if (w > 0 && h > 0) {
                cover_.assign(static_cast<std::size_t>(w) * h, 0);
                stbtt_MakeCodepointBitmapSubpixel(&font(), cover_.data(), w, h, w, scale, scale, shift, 0, letter);
                for (int gy = 0; gy < h; ++gy)
                    for (int gx = 0; gx < w; ++gx)
                        dot(static_cast<int>(std::floor(x)) + x0 + gx, base + y0 + gy, c, static_cast<float>(cover_[static_cast<std::size_t>(gy) * w + gx]) / 255.0f);
            }
            stbtt_GetCodepointHMetrics(&font(), letter, &advance, &left);
            if (i + 1 < text.size()) advance += stbtt_GetCodepointKernAdvance(&font(), letter, text[i + 1]);
            x += static_cast<float>(advance) * scale;
        }
    }
    // Text broken at spaces into lines no wider than `wrap`; gives the height it took.
    float paragraph(float size, float x, float y, float wrap, Color c, const std::string &words) {
        std::string line;
        const float top = y;
        for (std::size_t at = 0; at < words.size();) {
            const std::size_t end = std::min(words.find(' ', at), words.size());
            const std::string next = line.empty() ? words.substr(at, end - at) : line + " " + words.substr(at, end - at);
            if (!line.empty() && width(size, next) > wrap) {
                text(size, x, y, c, line);
                y += size;
                line = words.substr(at, end - at);
            } else {
                line = next;
            }
            at = end + 1;
        }
        text(size, x, y, c, line);
        return y + size - top;
    }

private:
    Picture &p_;
    int clip_from_ = 0, clip_to_ = 1 << 30;
    std::vector<unsigned char> cover_;
};

// A button of the controller, or a key, `h` high with its left edge at x; gives its width. Own drawings, no pictures of the game.
float draw_input(Canvas *c, const std::string &what, float x, float middle, float h, bool playstation) {
    const float r = h / 2, line = h * 0.075f;
    constexpr Color black{22, 24, 30}, key{250, 252, 255}, gray{150, 158, 176};
    const auto label = [&](const std::string &t, float size, float cx, Color color) { if (c) c->text(size, cx, middle - size / 2, color, t, 0.5f); };
    if (what == "+" || what == "/") {
        const float w = h * 0.45f;
        label(what, h * 0.7f, x + w / 2, kInk);
        return w;
    }
    if (what == "a" || what == "b" || what == "x" || what == "y") {
        if (c) c->fill(x, middle - r, x + h, middle + r, r, black);
        const float cx = x + r, s = h * 0.23f;
        if (!playstation) {
            const Color color = what == "a" ? Color{126, 214, 72} : what == "b" ? Color{255, 92, 84} : what == "x" ? Color{84, 164, 255} : Color{255, 204, 52};
            if (c) c->frame(x, middle - r, x + h, middle + r, r, line, color);
            label(std::string(1, static_cast<char>(what[0] - 32)), h * 0.72f, cx, color);
        } else if (c) {
            if (what == "a") c->line({cx - s, middle - s}, {cx + s, middle + s}, line, {134, 178, 255}), c->line({cx - s, middle + s}, {cx + s, middle - s}, line, {134, 178, 255});
            if (what == "b") c->frame(cx - s * 1.15f, middle - s * 1.15f, cx + s * 1.15f, middle + s * 1.15f, s * 1.15f, line, {255, 112, 112});
            if (what == "x") c->frame(cx - s, middle - s, cx + s, middle + s, line * 0.4f, line, {244, 150, 214});
            if (what == "y") {
                const Point top{cx, middle - s * 1.2f}, left{cx - s * 1.15f, middle + s * 0.8f}, right{cx + s * 1.15f, middle + s * 0.8f};
                for (const auto &[p, q] : {std::pair{top, left}, {left, right}, {right, top}}) c->line(p, q, line, {92, 222, 180});
            }
        }
        return h;
    }
    if (what == "ls" || what == "rs" || what == "l3" || what == "r3") {
        if (c) {
            c->fill(x, middle - r, x + h, middle + r, r, black);
            c->frame(x, middle - r, x + h, middle + r, r, line, gray);
            c->fill(x + h * 0.2f, middle - h * 0.3f, x + h * 0.8f, middle + h * 0.3f, h * 0.3f, {74, 82, 104});
        }
        const std::string side = what[0] == 'l' ? "L" : "R";
        if (what[1] == 's') label(side, h * 0.55f, x + r, kWhite);
        else label(side + (playstation ? "3" : "S"), h * 0.46f, x + r, kWhite);
        return h;
    }
    if (what == "dpad") {
        if (c) {
            const float arm = h * 0.17f, reach = h * 0.48f, cx = x + r;
            c->fill(cx - reach, middle - arm, cx + reach, middle + arm, h * 0.07f, black);
            c->fill(cx - arm, middle - reach, cx + arm, middle + reach, h * 0.07f, black);
            c->fill(cx - arm * 0.6f, middle - arm * 0.6f, cx + arm * 0.6f, middle + arm * 0.6f, arm * 0.6f, {110, 118, 140});
        }
        return h;
    }
    if (what.rfind("key-", 0) == 0) {
        if (c) {
            c->fill(x, middle - r * 0.92f, x + h, middle + r * 0.92f, h * 0.2f, key);
            c->frame(x, middle - r * 0.92f, x + h, middle + r * 0.92f, h * 0.2f, line * 0.8f, kArrow);
            const float cx = x + r, s = h * 0.2f;
            const bool upright = what == "key-up" || what == "key-down";
            const float way = what == "key-up" || what == "key-left" ? -s : s;
            if (upright) c->triangle({cx, middle + way}, {cx - s, middle - way * 0.7f}, {cx + s, middle - way * 0.7f}, kInk);
            else c->triangle({cx + way, middle}, {cx - way * 0.7f, middle - s}, {cx - way * 0.7f, middle + s}, kInk);
        }
        return h;
    }
    std::string word;
    Color face = black, letters = kWhite;
    if (what == "lb") word = playstation ? "L1" : "LB";
    else if (what == "rb") word = playstation ? "R1" : "RB";
    else if (what == "lt") word = playstation ? "L2" : "LT";
    else if (what == "rt") word = playstation ? "R2" : "RT";
    else if (what == "view") word = playstation ? "Select" : "View";
    else if (what == "menu") word = playstation ? "Start" : "Menu";
    else word = what, face = key, letters = kInk;
    const float size = h * 0.6f, w = std::max(h, Canvas::width(size, word) + h * 0.5f);
    if (c) {
        c->fill(x, middle - r * 0.92f, x + w, middle + r * 0.92f, h * 0.2f, face);
        c->frame(x, middle - r * 0.92f, x + w, middle + r * 0.92f, h * 0.2f, line * 0.8f, face.r == black.r ? gray : kArrow);
    }
    label(word, size, x + w / 2, letters);
    return w;
}

float draw_inputs(Canvas *c, const std::vector<std::string> &inputs, float x, float middle, float h, bool playstation) {
    const float from = x, gap = h * 0.18f;
    for (std::size_t i = 0; i < inputs.size(); ++i) x += (i ? gap : 0) + draw_input(c, inputs[i], x + (i ? gap : 0), middle, h, playstation);
    return x - from;
}

// A window like the game's: a pale see-through rim, then the teal box, darker towards its edge.
void window_box(Canvas &c, float x0, float y0, float x1, float y1, float r, float u) {
    const float rim = 14 * u;
    c.frame(x0 - rim, y0 - rim, x1 + rim, y1 + rim, r + rim, rim + 2 * u, kRim);
    const float deep = 14 * u;
    c.fill(x0, y0, x1, y1, r, deep, [&](float in) {
        const auto mix = [&](int a, int b) { return static_cast<int>(std::lround(static_cast<float>(a) + static_cast<float>(b - a) * in / deep)); };
        return Color{mix(kShade.r, kPanel.r), mix(kShade.g, kPanel.g), mix(kShade.b, kPanel.b)};
    });
}

// A white field sunk into it.
void field(Canvas &c, float x0, float y0, float x1, float y1, float r, float u, Color color) {
    c.fill(x0, y0, x1, y1, r, {128, 162, 164});
    c.fill(x0 + 2 * u, y0 + 4 * u, x1 - 2 * u, y1 - 1 * u, r - 2 * u, color);
}

void row_box(Canvas &c, float x0, float y0, float x1, float y1, float u, bool lit) {
    const float r = std::min(26 * u, (y1 - y0) / 2);
    c.fill(x0, y0, x1, y1, r, lit ? kLit : kRow);
    c.frame(x0, y0, x1, y1, r, (lit ? 4 : 2) * u, lit ? kArrow : kRowEdge);
}

// The round button at the top right that closes a window; gives where it is.
Box close_button(Canvas &c, float x1, float y0, float u, float mouse_x, float mouse_y) {
    const Point m{x1 - 66 * u, y0 + 59 * u};
    const Box hit{m.x - 42 * u, m.y - 42 * u, m.x + 42 * u, m.y + 42 * u};
    c.fill(m.x - 32 * u, m.y - 32 * u, m.x + 32 * u, m.y + 32 * u, 32 * u, hit.has(mouse_x, mouse_y) ? kGreen : kPale);
    c.frame(m.x - 32 * u, m.y - 32 * u, m.x + 32 * u, m.y + 32 * u, 32 * u, 3 * u, kArrow);
    c.line({m.x - 11 * u, m.y - 11 * u}, {m.x + 11 * u, m.y + 11 * u}, 5 * u, kInk);
    c.line({m.x - 11 * u, m.y + 11 * u}, {m.x + 11 * u, m.y - 11 * u}, 5 * u, kInk);
    return hit;
}

// The line at the bottom: buttons as pictures, each with its word.
void hint_line(Canvas &c, const std::vector<Control> &list, float center, float middle, float u, bool playstation) {
    const float size = 32 * u, icon = 42 * u, gap = 12 * u, between = 48 * u;
    float total = -between;
    for (const Control &k : list) total += between + draw_inputs(nullptr, k.inputs, 0, 0, icon, playstation) + gap + Canvas::width(size, k.what);
    float x = center - total / 2;
    for (const Control &k : list) {
        x += draw_inputs(&c, k.inputs, x, middle, icon, playstation) + gap;
        c.text(size, x, middle - size / 2, kInk, k.what);
        x += Canvas::width(size, k.what) + between;
    }
}

// A whole window of its own: nothing is behind it.
void clean(int width, int height, Picture &out) {
    out.x = out.y = 0;
    out.width = std::max(width, 1);
    out.height = std::max(height, 1);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, 0xFF000000u | 70u << 16 | 58u << 8 | 22u);  // the sea at night
}

std::size_t next_letter(const std::string &s, std::size_t at) {
    do ++at;
    while (at < s.size() && (s[at] & 0xC0) == 0x80);
    return at;
}

}  // namespace

PageHits draw_page(int width, int height, const Page &page, float mouse_x, float mouse_y, const std::vector<Control> &hints, bool playstation, Picture &out) {
    clean(width, height, out);
    Canvas c(out);
    const float sw = static_cast<float>(out.width), sh = static_cast<float>(out.height), u = std::min(sh / 990.0f, sw / 1700.0f);
    const float wide = 1300 * u, in = 36 * u, wrap = wide - 56 * u - 2 * in, big = 46 * u, small = 36 * u;
    const auto tall = [&](float size, const std::string &t) { return t.empty() ? 0.0f : c.paragraph(size, 0, 0, wrap, {0, 0, 0, 0}, t); };
    const float heading = tall(big, page.heading), text = tall(small, page.text), note = tall(small, page.note);
    const float box = 28 * u + heading + (page.percent < 0 ? 0 : 80 * u) + (text > 0 ? 20 * u + text : 0) + (note > 0 ? 20 * u + note : 0) + 28 * u;
    const float button = page.button.empty() ? 0 : 100 * u, high = 108 * u + box + 14 * u + button + (hints.empty() ? 14 : 78) * u;
    const float x0 = std::round((sw - wide) / 2), y0 = std::round((sh - high) / 2), x1 = x0 + wide, y1 = y0 + high, left = x0 + 28 * u, right = x1 - 28 * u;
    window_box(c, x0, y0, x1, y1, 44 * u, u);
    field(c, left, y0 + 24 * u, x1 - 116 * u, y0 + 94 * u, 35 * u, u, kField);
    c.text(50 * u, x0 + 62 * u, y0 + 32 * u, kInk, page.title);
    PageHits hits;
    hits.close = close_button(c, x1, y0, u, mouse_x, mouse_y);
    float y = y0 + 108 * u;
    field(c, left, y, right, y + box, 26 * u, u, kField);
    y += 28 * u;
    c.paragraph(big, left + in, y, wrap, kInk, page.heading);
    y += heading;
    if (page.percent >= 0) {
        const float a = left + in, b = right - in - 130 * u, t = y + 24 * u, low = t + 44 * u, full = (b - a) * static_cast<float>(std::min(page.percent, 100)) / 100;
        c.fill(a, t, b, low, 22 * u, kRow);
        if (full > 0) c.fill(a, t, a + std::max(full, 44 * u), low, 22 * u, kGreen);
        c.frame(a, t, b, low, 22 * u, 3 * u, kArrow);
        c.text(big, right - in, (t + low - big) / 2, kInk, std::to_string(page.percent) + "%", 1);
        y += 80 * u;
    }
    if (text > 0) c.paragraph(small, left + in, y + 20 * u, wrap, kText, page.text), y += 20 * u + text;
    if (note > 0) c.paragraph(small, left + in, y + 20 * u, wrap, kText, page.note);
    if (!page.button.empty()) {
        const float t = y0 + 108 * u + box + 14 * u;
        hits.button = {left, t, right, t + 86 * u};
        row_box(c, left, t, right, t + 86 * u, u, true);
        c.text(big, (left + right) / 2, t + 43 * u - big / 2, kInk, page.button, 0.5f);
    }
    hint_line(c, hints, (x0 + x1) / 2, y1 - 40 * u, u, playstation);
    if (!page.legal.empty()) c.text(28 * u, sw / 2, std::min(y1 + 34 * u, sh - 40 * u), Color{172, 204, 206, 179}, page.legal, 0.5f);
    return hits;
}

FileHits draw_files(int width, int height, const Files &files, float mouse_x, float mouse_y, const std::vector<Control> &hints, bool playstation, Picture &out) {
    clean(width, height, out);
    Canvas c(out);
    const float sw = static_cast<float>(out.width), sh = static_cast<float>(out.height), u = std::min(sh / 990.0f, sw / 1700.0f);
    const float x0 = std::round((sw - 1600 * u) / 2), y0 = std::round((sh - 900 * u) / 2), x1 = x0 + 1600 * u, y1 = y0 + 900 * u, left = x0 + 28 * u, right = x1 - 28 * u;
    window_box(c, x0, y0, x1, y1, 44 * u, u);
    field(c, left, y0 + 24 * u, x1 - 116 * u, y0 + 94 * u, 35 * u, u, kField);
    c.text(50 * u, x0 + 62 * u, y0 + 32 * u, kInk, files.title);
    FileHits hits;
    hits.close = close_button(c, x1, y0, u, mouse_x, mouse_y);
    // the end of a long path says more than its start
    std::string where = files.where;
    for (bool cut = false; Canvas::width(34 * u, where) > 1600 * u - 124 * u; cut = true) where = "..." + where.substr(next_letter(where, cut ? 3 : 0));
    c.text(34 * u, x0 + 62 * u, y0 + 108 * u, kInk, where);
    const float top = y0 + 156 * u, bottom = y1 - 78 * u, row = (bottom - top - 16 * u) / kFileRows, size = 40 * u;
    field(c, left, top, right, bottom, 26 * u, u, kField);
    const int all = static_cast<int>(files.list.size());
    const float edge = right - (all > kFileRows ? 44 : 14) * u;
    hits.rows = {left + 14 * u, top + 8 * u, edge, top + 8 * u + row * kFileRows};
    hits.row = row;
    const bool nothing = all == 0 || (all == 1 && files.list[0].kind == File::up);
    if (nothing) c.text(size, left + 50 * u, top + 8 * u + row * (static_cast<float>(all) + 0.5f) - size / 2, kText, files.empty);
    for (int i = files.first; i < std::min(all, files.first + kFileRows); ++i) {
        const File &f = files.list[static_cast<std::size_t>(i)];
        const float t = hits.rows.y0 + row * static_cast<float>(i - files.first), low = t + row - 3 * u, middle = (t + 3 * u + low) / 2, x = left + 60 * u;
        const bool lit = i == files.selected, over = hits.rows.has(mouse_x, mouse_y) && mouse_y >= t && mouse_y < t + row;
        row_box(c, hits.rows.x0, t + 3 * u, edge, low, u, lit);
        if (over && !lit) c.frame(hits.rows.x0, t + 3 * u, edge, low, std::min(26 * u, (low - t - 3 * u) / 2), 4 * u, kArrow);
        if (f.kind == File::up) {
            c.line({x, middle + 15 * u}, {x, middle - 13 * u}, 5 * u, kArrow);
            c.line({x - 12 * u, middle - 2 * u}, {x, middle - 14 * u}, 5 * u, kArrow);
            c.line({x + 12 * u, middle - 2 * u}, {x, middle - 14 * u}, 5 * u, kArrow);
        } else if (f.kind == File::folder) {
            c.fill(x - 20 * u, middle - 17 * u, x - 1 * u, middle, 4 * u, kArrow);
            c.fill(x - 20 * u, middle - 11 * u, x + 20 * u, middle + 17 * u, 4 * u, kArrow);
        } else {
            c.frame(x - 19 * u, middle - 19 * u, x + 19 * u, middle + 19 * u, 19 * u, 12 * u, kArrow);
        }
        std::string name = f.name;
        for (std::size_t end = name.size(); end > 0 && Canvas::width(size, name) > edge - x - 70 * u;) {
            do --end;
            while (end > 0 && (f.name[end] & 0xC0) == 0x80);
            name = f.name.substr(0, end) + "...";
        }
        c.text(size, x + 42 * u, middle - size / 2, kInk, name);
    }
    if (all > kFileRows) {
        const float bx = right - 30 * u, full = row * kFileRows, bar = std::max(full * kFileRows / static_cast<float>(all), 40 * u);
        const float by = hits.rows.y0 + (full - bar) * static_cast<float>(files.first) / static_cast<float>(all - kFileRows);
        c.fill(bx, hits.rows.y0, bx + 14 * u, hits.rows.y0 + full, 7 * u, kRow);
        c.fill(bx, by, bx + 14 * u, by + bar, 7 * u, kArrow);
    }
    hint_line(c, hints, (x0 + x1) / 2, y1 - 40 * u, u, playstation);
    return hits;
}

void Panel::open() {
    open_ = true;
    controls_ = quit_armed_ = mouse_ = false;
    selected_ = 0;
}

Row Panel::row(const Values &v) const {
    const std::vector<RowInfo> all = rows(v);
    return all[static_cast<std::size_t>(std::clamp(selected_, 0, static_cast<int>(all.size()) - 1))].row;
}

Change Panel::key(Key key, const Values &v) {
    const std::vector<RowInfo> all = rows(v);
    const int count = static_cast<int>(all.size());
    selected_ = std::clamp(selected_, 0, count - 1);
    mouse_ = false;
    const bool armed = std::exchange(quit_armed_, false);
    if (controls_) {
        if (key == Key::up) scroll_ = std::max(0, scroll_ - 1);
        if (key == Key::down) ++scroll_;  // (draw knows where the end is)
        if (key == Key::back || key == Key::accept) controls_ = false;
        return {};
    }
    switch (key) {
    case Key::up: selected_ = (selected_ + count - 1) % count; return {};
    case Key::down: selected_ = (selected_ + 1) % count; return {};
    case Key::back:
        if (armed) return {};  // only takes the question back
        return {Change::close};
    default: break;
    }
    const RowInfo &r = all[static_cast<std::size_t>(selected_)];
    if (r.row == Row::controls) {
        if (key == Key::accept) controls_ = true, scroll_ = 0;
        return {};
    }
    if (r.row == Row::quit) {
        if (key != Key::accept) return {};
        if (armed) return {Change::quit};
        quit_armed_ = true;
        return {};
    }
    const int n = static_cast<int>(r.choices.size()), now = value_of(r.row, v);
    int at = 0;
    for (int i = 0; i < n; ++i)
        if (r.choices[static_cast<std::size_t>(i)].value == now) at = i;
        else if (r.row == Row::resolution && r.choices[static_cast<std::size_t>(i)].value < now) at = i;  // one the panel does not offer
    at = (at + (key == Key::left ? n - 1 : 1)) % n;
    return {Change::set, r.row, r.choices[static_cast<std::size_t>(at)].value};
}

Change Panel::pointer(int x, int y, bool pressed, const Values &v) {
    mouse_ = true;
    mouse_x_ = x;
    mouse_y_ = y;
    if (pressed && close_.has(x, y)) {
        if (controls_) {
            controls_ = false;
            return {};
        }
        return {Change::close};
    }
    if (controls_) return {};
    for (std::size_t i = 0; i < hits_.size(); ++i) {
        if (!hits_[i].row.has(x, y)) continue;
        if (selected_ != static_cast<int>(i)) quit_armed_ = false;
        selected_ = static_cast<int>(i);
        if (!pressed) return {};
        const Row r = row(v);
        const Change c = key(hits_[i].left.has(x, y) && r != Row::controls && r != Row::quit ? Key::left : r == Row::controls || r == Row::quit ? Key::accept : Key::right, v);
        mouse_ = true;
        return c;
    }
    return {};
}

void Panel::draw(int width, int height, const Values &v, const std::vector<Mapping> &controls, Picture &out) {
    out.x = out.y = 0;
    out.width = std::max(width, 1);
    out.height = std::max(height, 1);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, 130u << 24);  // the game behind it, darker
    Canvas c(out);
    const std::vector<RowInfo> all = rows(v);
    selected_ = std::clamp(selected_, 0, static_cast<int>(all.size()) - 1);
    const float sw = static_cast<float>(out.width), sh = static_cast<float>(out.height);
    // Always 16:9, about nine tenths of the window: one unit is a pixel of a 1600x900 panel.
    const float u = std::min(sh / 990.0f, sw / 1700.0f), x0 = std::round((sw - 1600 * u) / 2), y0 = std::round((sh - 900 * u) / 2), x1 = x0 + 1600 * u, y1 = y0 + 900 * u;
    window_box(c, x0, y0, x1, y1, 44 * u, u);

    field(c, x0 + 28 * u, y0 + 24 * u, x1 - 116 * u, y0 + 94 * u, 35 * u, u, kField);
    c.text(50 * u, x0 + 62 * u, y0 + 32 * u, kInk, controls_ ? "Controls" : "Settings");
    close_ = close_button(c, x1, y0, u, mouse_ ? static_cast<float>(mouse_x_) : -1, mouse_ ? static_cast<float>(mouse_y_) : -1);

    const auto hints = [&](const std::vector<Control> &list) { hint_line(c, list, (x0 + x1) / 2, y1 - 40 * u, u, v.playstation); };

    const float left = x0 + 28 * u, right = x1 - 28 * u, top = y0 + 108 * u;
    if (controls_) {
        // a table: the PS2 controller, this controller, the keyboard and the mouse; the head stays, the rows scroll under it
        const float bottom = y1 - 78 * u, size = 38 * u, icon = 50 * u, high = 74 * u, l = left + 14 * u, edge = right - 44 * u;
        const float at[3] = {l + 30 * u, l + 420 * u, l + 690 * u}, from = top + 66 * u, view = bottom - 12 * u - from;
        field(c, left, top, right, bottom, 26 * u, u, kField);
        const std::string heads[3] = {"PS2 controller", v.playstation ? "PlayStation" : "Xbox", "Keyboard and mouse"};
        for (int i = 0; i < 3; ++i) c.text(size, at[i], top + 16 * u, kArrow, heads[i]);
        const auto tall = [&](const Mapping &m) { return (m.menu_keys.empty() ? high : high + 62 * u) + (m.ps2.empty() && &m != controls.data() && !(&m)[-1].ps2.empty() ? 22 * u : 0); };
        float all_rows = 0;
        for (const Mapping &m : controls) all_rows += tall(m);
        const float most = std::max(0.0f, all_rows - view);
        float above = 0;
        int scroll = 0;
        while (scroll < scroll_ && above < most) above += tall(controls[static_cast<std::size_t>(scroll++)]);
        scroll_ = scroll;
        above = std::min(above, most);
        c.clip(static_cast<int>(std::ceil(from)), static_cast<int>(std::floor(from + view)));
        float y = from - above;
        for (const Mapping &m : controls) {
            const float low = y + tall(m);
            y = low - (m.menu_keys.empty() ? high : high + 62 * u);  // a gap before what the console does not have
            if (low > from && y < from + view) {
                row_box(c, l, y + 4 * u, edge, low - 4 * u, u, false);
                const float middle = y + high / 2;
                // a list that is wider than its column gets smaller
                const auto put = [&](const std::vector<std::string> &inputs, float x, float mid, float room, bool playstation) {
                    const float wide = draw_inputs(nullptr, inputs, 0, 0, icon, playstation), h = wide > room ? icon * room / wide : icon;
                    draw_inputs(&c, inputs, x, mid, h, playstation);
                };
                if (!m.ps2.empty()) put(m.ps2, at[0], middle, 90 * u, true);
                c.text(size, at[0] + (m.ps2.empty() ? 0 : 106 * u), middle - size / 2, kInk, m.name);
                put(m.pad, at[1], middle, 250 * u, v.playstation);
                put(m.keys, at[2], middle, edge - at[2] - 24 * u, v.playstation);
                if (!m.menu_keys.empty()) {
                    const float second = middle + 62 * u, word = Canvas::width(size, "In menus") + 20 * u;
                    c.text(size, at[2], second - size / 2, kText, "In menus");
                    put(m.menu_keys, at[2] + word, second, edge - at[2] - word - 24 * u, v.playstation);
                }
            }
            y = low;
        }
        c.clip(0, 1 << 30);
        if (most > 0) {
            const float bx = right - 30 * u, bar = view * view / all_rows, by = from + (view - bar) * above / most;
            c.fill(bx, from, bx + 14 * u, from + view, 7 * u, kRow);
            c.fill(bx, by, bx + 14 * u, by + bar, 7 * u, kArrow);
        }
        hits_.clear();
        if (v.keyboard) hints({{{"Up", "/", "Down"}, "Scroll"}, {{"Esc"}, "Back"}});
        else hints({{{"dpad"}, "Scroll"}, {{"b"}, "Back"}});
        return;
    }

    const float bottom = y1 - 160 * u, line = std::min((bottom - top - 16 * u) / static_cast<float>(all.size()), 92 * u);
    field(c, left, top, right, bottom, 26 * u, u, kField);
    hits_.assign(all.size(), {});
    for (std::size_t i = 0; i < all.size(); ++i) {
        const float l = left + 14 * u, r = right - 14 * u, t = top + 8 * u + line * static_cast<float>(i), low = t + line - 4 * u, middle = (t + 4 * u + low) / 2, size = 42 * u;
        const bool lit = static_cast<int>(i) == selected_;
        row_box(c, l, t + 4 * u, r, low, u, lit);
        const bool question = all[i].row == Row::quit && quit_armed_;
        c.text(size, l + 34 * u, middle - size / 2, kInk, question ? "Quit now?" : all[i].name);
        hits_[i].row = {l, t, r, t + line};
        const float a = r - 600 * u, b = r - 46 * u, d = 15 * u;
        if (all[i].choices.empty()) {
            if (question) {
                const std::string yes = "Yes";
                const float icon = 48 * u, text = Canvas::width(size, yes);
                const std::vector<std::string> press{v.keyboard ? "Enter" : "a"};
                const float wide = draw_inputs(nullptr, press, 0, 0, icon, v.playstation);
                draw_inputs(&c, press, b + d - text - 14 * u - wide, middle, icon, v.playstation);
                c.text(size, b + d, middle - size / 2, kInk, yes, 1);
            } else if (all[i].row == Row::controls) {
                c.line({b - d * 0.4f, middle - d}, {b + d * 0.6f, middle}, 6 * u, kArrow);
                c.line({b - d * 0.4f, middle + d}, {b + d * 0.6f, middle}, 6 * u, kArrow);
            }
            continue;
        }
        std::string value = std::to_string(value_of(all[i].row, v)) + "x";
        for (const Choice &choice : all[i].choices)
            if (choice.value == value_of(all[i].row, v)) value = choice.name;
        c.text(size, (a + b) / 2, middle - size / 2, kInk, value, 0.5f);
        c.triangle({a - d, middle}, {a + d, middle - d}, {a + d, middle + d}, lit ? kInk : kArrow);
        c.triangle({b + d, middle}, {b - d, middle + d}, {b - d, middle - d}, lit ? kInk : kArrow);
        hits_[i].left = {a - 60 * u, t, a + 60 * u, t + line};
    }
    // what the row does, on one line or two
    const float under = y1 - 150 * u, end = y1 - 74 * u, size = 32 * u;
    field(c, left, under, right, end, 26 * u, u, kPale);
    const std::string words = v.save_failed ? "These settings could not be saved." : help(row(v), v);
    const float wrap = right - left - 72 * u, tall = c.paragraph(size, 0, 0, wrap, {0, 0, 0, 0}, words);
    c.paragraph(size, left + 36 * u, (under + end - tall) / 2, wrap, kText, words);
    if (v.keyboard) hints({{{"Up", "/", "Down"}, "Choose"}, {{"Left", "/", "Right"}, "Change"}, {{"Esc"}, "Close"}});
    else hints({{{"dpad"}, "Choose and change"}, {{"b"}, "Close"}});
}

void draw_note(int width, int height, const std::string &text, Picture &out) {
    std::vector<std::string> rows(1);
    for (const char ch : text) {
        if (ch == '\n') rows.emplace_back();
        else rows.back() += ch;
    }
    const float u = std::min(static_cast<float>(height) / 1080.0f, static_cast<float>(width) / 1200.0f);
    const float size = std::max(34 * u, 12.0f), pad = size * 0.7f;
    float longest = 0;
    for (const std::string &r : rows) longest = std::max(longest, Canvas::width(size, r));
    out.width = std::min(width, static_cast<int>(longest + 2 * pad) + 1);
    out.height = std::min(height, static_cast<int>(size * static_cast<float>(rows.size()) + 2 * pad) + 1);
    out.x = (width - out.width) / 2;
    out.y = std::min(height / 20, height - out.height);
    out.rgba.assign(static_cast<std::size_t>(out.width) * out.height, 0);
    Canvas c(out);
    const float w = static_cast<float>(out.width), h = static_cast<float>(out.height);
    c.fill(0, 0, w, h, size * 0.6f, kPanel);
    c.frame(0, 0, w, h, size * 0.6f, std::max(4 * u, 1.0f), kShade);
    for (std::size_t i = 0; i < rows.size(); ++i) c.text(size, w / 2, pad + size * static_cast<float>(i), kInk, rows[i], 0.5f);
}

}  // namespace settings_panel
