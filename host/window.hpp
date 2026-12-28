#pragma once

#include "settings_panel.hpp"

#include <functional>
#include <string>
#include <vector>

#ifdef PS2_NETPLAY
bool approve_netplay(const std::string &message);
#endif

bool open_window(bool fullscreen);
int run_window(const std::function<int()> &emulate);
void while_window_answers(const std::function<void()> &work);
void poll_input();
bool settings_open();
std::vector<settings_panel::Mapping> controls_page();
bool keyboard_used_last();
