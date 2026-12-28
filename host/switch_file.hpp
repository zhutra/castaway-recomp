#pragma once
#include <string>
#include <utility>
#include <vector>

namespace switch_file {

constexpr const char *kName = "switches.txt";

struct Parsed {
    std::vector<std::pair<std::string, std::string>> switches;
    std::vector<std::string> ignored;
};

Parsed parse(const std::string &text);

}
