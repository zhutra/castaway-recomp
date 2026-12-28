#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2::iop::mcfs {

constexpr std::uint16_t kModeFile = 0x0010, kModeFolder = 0x0020, kModeExists = 0x8000;

struct Entry {
    std::string name;
    std::uint16_t mode = 0;
    std::uint32_t length = 0;
    std::uint32_t cluster = 0;
    bool folder() const { return (mode & kModeFolder) != 0; }
};

class Card {
public:
    Card(const std::uint8_t *data, std::size_t size);

    bool ok() const { return problem_.empty(); }
    const std::string &problem() const { return problem_; }
    bool spare() const { return stride_ != page_; }
    std::uint32_t cluster_bytes() const { return cluster_; }

    bool read(const std::string &path, std::vector<std::uint8_t> &out, std::string &why) const;
    bool list(const std::string &path, std::vector<Entry> &out, std::string &why) const;
    bool find(const std::string &path, Entry &out, std::string &why) const;

private:
    struct Folder {
        std::uint32_t cluster = 0, count = 0;
        std::string path;
    };
    const std::uint8_t *data_ = nullptr;
    std::string problem_;
    std::uint32_t page_ = 0, stride_ = 0, pages_per_cluster_ = 0, cluster_ = 0, clusters_ = 0;
    std::uint32_t alloc_offset_ = 0, alloc_end_ = 0, root_ = 0;
    std::uint32_t indirect_[32] = {};

    std::uint32_t word(std::uint32_t cluster, std::uint32_t index) const;
    void copy_cluster(std::uint32_t cluster, std::uint8_t *out) const;
    bool fat(std::uint32_t n, std::uint32_t &entry, std::string &why) const;
    bool chain(std::uint32_t first, std::uint64_t bytes, const std::string &what, std::vector<std::uint8_t> &out, std::string &why) const;
    bool entries(const Folder &folder, std::vector<Entry> &out, std::string &why) const;
    bool walk(const std::string &path, Folder &folder, Entry &entry, bool &top, std::string &why) const;
};

}
