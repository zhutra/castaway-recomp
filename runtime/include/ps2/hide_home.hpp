#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace ps2::os {

struct HomeNames {
    static constexpr int kMax = 4;
    char prefix[kMax][520] = {};
    std::size_t length[kMax] = {};
    int count = 0;
    bool windows = false;
};

namespace hide_detail {

inline bool separator(char c, bool windows) { return c == '/' || (windows && c == '\\'); }

inline char fold(char c, bool windows) {
    if (!windows) return c;
    if (c == '/') return '\\';
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool name_char(char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == '~' ||
           c == '$' || u >= 0x80;
}

}

inline bool add_home(HomeNames &h, std::string_view home, bool windows) {
    using namespace hide_detail;
    h.windows = windows;
    while (!home.empty() && separator(home.back(), windows)) home.remove_suffix(1);
    if (home.size() < 3 || home.size() >= sizeof h.prefix[0]) return false;
    if (windows && home.size() == 2 && home[1] == ':') return false;
    bool has_separator = false;
    for (char c : home) has_separator = has_separator || separator(c, windows);
    if (!has_separator || h.count >= HomeNames::kMax) return false;
    char folded[sizeof h.prefix[0]];
    for (std::size_t i = 0; i < home.size(); ++i) folded[i] = fold(home[i], windows);
    for (int i = 0; i < h.count; ++i)
        if (h.length[i] == home.size() && std::char_traits<char>::compare(h.prefix[i], folded, home.size()) == 0) return false;
    std::char_traits<char>::copy(h.prefix[h.count], folded, home.size());
    h.length[h.count++] = home.size();
    return true;
}

struct Hidden {
    std::size_t out = 0, used = 0;
};

inline Hidden hide_home(char *text, std::size_t size, const HomeNames &h, bool final, char &prev) {
    using namespace hide_detail;
    Hidden r;
    if (h.count == 0) {
        if (size) prev = text[size - 1];
        r.out = r.used = size;
        return r;
    }
    const bool win = h.windows;
    std::size_t w = 0, i = 0;
    while (i < size) {
        const char c = text[i];
        bool replaced = false;
        if (!name_char(prev) && !separator(prev, true)) {
            for (int k = 0; k < h.count && !replaced; ++k) {
                const char *p = h.prefix[k];
                const std::size_t n = h.length[k];
                if (fold(c, win) != p[0]) continue;
                std::size_t m = 1;
                while (m < n && i + m < size && fold(text[i + m], win) == p[m]) ++m;
                if (m < n) {
                    if (i + m == size && !final) {
                        r.out = w;
                        r.used = i;
                        return r;
                    }
                    continue;
                }
                const std::size_t e = i + n;
                bool ends;
                if (e == size) {
                    if (!final) { r.out = w; r.used = i; return r; }
                    ends = true;
                } else if (text[e] == '.') {
                    if (e + 1 == size) {
                        if (!final) { r.out = w; r.used = i; return r; }
                        ends = true;
                    } else {
                        ends = !name_char(text[e + 1]) && !separator(text[e + 1], true);
                    }
                } else {
                    ends = separator(text[e], win) || (!name_char(text[e]) && text[e] != '\\');
                }
                if (!ends) continue;
                text[w++] = '~';
                prev = text[e - 1];
                i = e;
                replaced = true;
            }
        }
        if (replaced) continue;
        text[w++] = c;
        prev = c;
        ++i;
    }
    r.out = w;
    r.used = size;
    return r;
}

inline std::string hide_home(std::string text, const HomeNames &h) {
    char prev = 0;
    const Hidden r = hide_home(text.data(), text.size(), h, true, prev);
    text.resize(r.out);
    return text;
}

const HomeNames &home_names();

inline std::string hide_home(std::string text) { return hide_home(std::move(text), home_names()); }

}
