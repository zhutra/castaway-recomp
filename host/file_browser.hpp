#pragma once
// The file browser of the first start (host/first_start.cpp), for controller, mouse and keyboard alike: folders and disc images (.iso)
// only. Nothing is ever changed on the disk. From s2pets-recomp (tools/s2pets_browser.hpp, GPL-3.0, github.com/zhutra/s2pets-recomp);
// the drawing is host/settings_panel.cpp's.

#include "ps2/os.hpp"
#include "settings_panel.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <strings.h>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

class FileBrowser {
public:
    using path = std::filesystem::path;
    using File = settings_panel::File;

    bool is_open() const { return open_; }
    // Where the player was last, or the list of places.
    void open() {
        open_ = true;
        const path was = current_;
        if (folder_.empty()) show_places({});
        else show(folder_, was);
    }
    void move(int by) {
        if (entries_.empty()) return;
        selected_ = std::clamp(selected_ + by, 0, static_cast<int>(entries_.size()) - 1);
        current_ = entries_[static_cast<std::size_t>(selected_)].where;
        first_ = std::clamp(first_, std::max(0, selected_ - settings_panel::kFileRows + 1), selected_);
    }
    void scroll(int by) { first_ = std::clamp(first_ + by, 0, std::max(0, static_cast<int>(entries_.size()) - settings_panel::kFileRows)); }
    // Opens the selected line. Gives the disc image if it was one.
    path accept() {
        if (entries_.empty()) return {};
        const Entry entry = entries_[static_cast<std::size_t>(selected_)];
        if (entry.kind == File::up) back();
        else if (entry.kind == File::folder) show(entry.where, {});
        else return open_ = false, entry.where;
        return {};
    }
    // One folder up; from the top of a place to the list of places; from there back to the first page.
    void back() {
        if (folder_.empty()) {
            open_ = false;
            return;
        }
        const path left = folder_;
        const bool top = std::any_of(places_.begin(), places_.end(), [&](const Entry &p) { return p.where == left; });
        if (top || left.parent_path() == left) show_places(left);
        else show(left.parent_path(), left);
    }
    // A click at x, y; gives the disc image if one was clicked.
    path click(float x, float y, const settings_panel::FileHits &at) {
        if (at.close.has(x, y)) return open_ = false, path();
        if (!at.rows.has(x, y)) return {};
        const int line = first_ + static_cast<int>((y - at.rows.y0) / at.row);
        if (line >= static_cast<int>(entries_.size())) return {};
        selected_ = line;
        current_ = entries_[static_cast<std::size_t>(line)].where;
        return accept();
    }
    settings_panel::Files view() const {
        settings_panel::Files v;
        v.title = "Select your disc image";
        v.where = folder_.empty() ? "Choose where to look." : ps2::os::utf8(folder_);
        v.empty = unreadable_ ? "This folder can't be opened." : "There are no folders or disc images here.";
        for (const Entry &e : entries_) v.list.push_back({e.kind, e.name});
        v.selected = selected_;
        v.first = first_;
        return v;
    }

private:
    struct Entry {
        std::string name;
        path where;
        File::Kind kind = File::folder;
    };
    static std::vector<Entry> list(const path &folder, bool *unreadable) {
        std::vector<Entry> result;
        std::error_code ec;
        std::filesystem::directory_iterator it(folder, ec);
        *unreadable = static_cast<bool>(ec);
        for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            std::error_code type;
            const std::string name = ps2::os::utf8(it->path().filename());
            const bool is_folder = it->is_directory(type);
            if (name.rfind(".", 0) == 0) continue;
#ifdef _WIN32
            const DWORD about = GetFileAttributesW(it->path().c_str());
            if (about != INVALID_FILE_ATTRIBUTES && (about & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
#endif
            if (is_folder) result.push_back({name, it->path(), File::folder});
            else if (it->is_regular_file(type) && strcasecmp(ps2::os::utf8(it->path().extension()).c_str(), ".iso") == 0) result.push_back({name, it->path(), File::image});
        }
        std::sort(result.begin(), result.end(), [](const Entry &x, const Entry &y) {
            if (x.kind != y.kind) return x.kind < y.kind;
            const int order = strcasecmp(x.name.c_str(), y.name.c_str());
            return order != 0 ? order < 0 : x.name < y.name;
        });
        return result;
    }
    void select(const path &wanted) {
        selected_ = first_ = 0;
        int at = entries_.size() > 1 && entries_[0].kind == File::up ? 1 : 0;  // the line for going up is not what somebody opening a folder wants
        for (std::size_t i = 0; i < entries_.size(); ++i)
            if (!wanted.empty() && entries_[i].kind != File::up && entries_[i].where == wanted) at = static_cast<int>(i);
        move(at);
    }
    void show(const path &folder, const path &wanted) {
        folder_ = folder;
        entries_ = list(folder, &unreadable_);
        entries_.insert(entries_.begin(), {"Back", folder, File::up});
        select(wanted);
    }
    void show_places(const path &wanted) {
        folder_.clear();
        unreadable_ = false;
        places_ = entries_ = places();
        select(wanted);
    }
    // Home, downloads, desktop, drives and memory cards.
    static std::vector<Entry> places() {
        std::vector<Entry> result;
        const auto add = [&](const std::string &name, const path &where) {
            std::error_code ec;
            if (!where.empty() && std::filesystem::is_directory(where, ec) &&
                std::none_of(result.begin(), result.end(), [&](const Entry &e) { return e.where == where; }))
                result.push_back({name, where, File::folder});
        };
#ifdef _WIN32
        const path home = ps2::os::path(ps2::os::env("USERPROFILE"));
#else
        const path home = ps2::os::path(ps2::os::env("HOME"));
#endif
        add("Home", home);
        if (!home.empty()) add("Downloads", home / "Downloads"), add("Desktop", home / "Desktop");
#ifdef _WIN32
        const DWORD drives = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            const std::string drive = std::string(1, static_cast<char>('A' + i)) + ":\\";
            if ((drives >> i & 1) && GetDriveTypeA(drive.c_str()) != DRIVE_NO_ROOT_DIR) add("Drive " + drive.substr(0, 2), drive);
        }
#else
        // drives and cards are at /run/media/<player>/<name> or /run/media/<name>
        bool unreadable = false;
        for (const char *media : {"/run/media", "/media", "/mnt"})
            for (const Entry &e : list(media, &unreadable)) {
                if (e.kind != File::folder) continue;
                if (e.where.filename() != home.filename()) add("Drive or card: " + e.name, e.where);
                else
                    for (const Entry &drive : list(e.where, &unreadable))
                        if (drive.kind == File::folder) add("Drive or card: " + drive.name, drive.where);
            }
        add("Whole computer", "/");
#endif
        return result;
    }

    bool open_ = false, unreadable_ = false;
    path folder_, current_;  // no folder: the list of places
    std::vector<Entry> places_, entries_;
    int selected_ = 0, first_ = 0;
};
