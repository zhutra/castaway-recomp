#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::iop::romdir {

struct File {
    std::string name;
    std::uint32_t offset = 0, size = 0;
    bool module = false;
};

struct Image {
    bool ok = false;
    std::string problem;
    std::vector<File> files;
    bool has_boot_list = false;
    std::vector<std::string> boot;
};

Image parse(const std::uint8_t *data, std::size_t size);

bool stood_in(const std::string &name);

std::string describe(const Image &image, const std::string &path);

}
