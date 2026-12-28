#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <span>
#include <utility>
#include <vector>

namespace recomp {

bool no_file_code(std::span<const std::uint8_t> elf, std::uint32_t offset, std::uint32_t filesz);

bool is_code_window_phdr(std::span<const std::uint8_t> elf, std::uint32_t phoff, std::uint16_t phentsize, std::uint16_t phnum, std::uint32_t index);

struct Segment {
    std::uint32_t address{};
    std::vector<std::uint8_t> bytes;
    bool executable{};
    std::uint32_t initialized_size{};
};

struct InitTable {
    std::uint32_t address{};
    std::uint32_t size{};
    std::string source;
};

class Image {
public:
    static Image load(const std::string &path);
    static Image load(std::span<const std::uint8_t> data);
    static Image raw(std::uint32_t address, std::vector<std::uint8_t> bytes, std::pair<std::uint32_t, std::uint32_t> text);

    std::uint32_t entry() const { return entry_; }
    const std::vector<Segment> &segments() const { return segments_; }
    const std::map<std::uint32_t, std::string> &symbols() const { return symbols_; }
    std::pair<std::uint32_t, std::uint32_t> text() const { return text_; }
    const std::vector<InitTable> &init_tables() const { return init_tables_; }
    bool from_file() const { return from_file_; }

    std::optional<std::uint32_t> word(std::uint32_t address) const;
    bool executable(std::uint32_t address) const;
    void add_symbol(std::uint32_t address, std::string name) { symbols_[address] = std::move(name); }

private:
    std::uint32_t entry_{};
    std::vector<Segment> segments_;
    std::map<std::uint32_t, std::string> symbols_;
    std::pair<std::uint32_t, std::uint32_t> text_{};
    std::vector<InitTable> init_tables_;
    bool from_file_ = false;
};

}
