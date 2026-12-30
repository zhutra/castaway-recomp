#include "ps2/disc.hpp"
#include "ps2/disc_bundle.hpp"
#include "ps2/hitch.hpp"
#include "ps2/os.hpp"
#include "disc_folder.hpp"
#include "load_stats.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>

namespace ps2::disc {

namespace {

Reader g_reader;
Probe g_probe;
std::uint64_t g_size = 0;
std::uint32_t g_layer1 = 0;
std::map<std::string, Entry> g_index;
std::map<std::string, Entry> g_index1;
bool g_walking_layer1 = false;
bool g_indexed = false;

std::uint32_t u32(const std::uint8_t *p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

std::string upper(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

constexpr std::uint32_t kMaxDirectory = 16u << 20;

void damaged(const std::string &prefix, std::uint32_t sector, const char *why) {
    static int lines = 0;
    if (lines++ < 20) std::fprintf(stderr, "[disc] damaged directory '%s' at sector %u: %s (left out)\n", prefix.c_str(), sector, why);
}

void walk(std::uint32_t base, std::uint32_t lba, std::uint32_t size, const std::string &prefix, int depth, std::set<std::uint64_t> &seen) {
    if (depth > 16) return;
    if (!seen.insert(std::uint64_t{base} + lba).second) return;
    if (size > kMaxDirectory) return damaged(prefix, base + lba, "too large");
    std::vector<std::uint8_t> data((size + kSector - 1) / kSector * kSector);
    if (!read(base + lba, static_cast<std::uint32_t>(data.size() / kSector), data.data())) return;
    std::size_t off = 0;
    while (off < size) {
        const std::uint8_t length = data[off];
        if (!length) {
            off = (off / kSector + 1) * kSector;
            continue;
        }
        if (length < 34 || off + length > data.size()) return damaged(prefix, base + lba, "a record runs past its end");
        const std::uint8_t *rec = &data[off];
        off += length;
        const std::uint8_t name_len = rec[32];
        if (33u + name_len > length) {
            damaged(prefix, base + lba, "a name runs past its record");
            continue;
        }
        std::string name(reinterpret_cast<const char *>(rec + 33), name_len);
        if (name_len == 1 && (name[0] == 0 || name[0] == 1)) continue;
        const auto semi = name.find(';');
        if (semi != std::string::npos) name = name.substr(0, semi);
        const std::string path = prefix + upper(name);
        const bool dir = rec[25] & 2;
        const Entry entry{base + u32(rec + 2), u32(rec + 10), dir};
        if (g_walking_layer1) {
            g_index1[path] = entry;
            g_index.emplace(path, entry);
        } else {
            g_index[path] = entry;
        }
        if (dir) walk(base, u32(rec + 2), u32(rec + 10), path + "/", depth + 1, seen);
    }
}

void index_layer(std::uint32_t pvd_sector, std::uint32_t base) {
    std::uint8_t pvd[kSector];
    if (!read(pvd_sector, 1, pvd) || std::memcmp(pvd, "\x01" "CD001", 6) != 0) return;
    const std::uint32_t root_lba = u32(pvd + 158);
    std::uint32_t root_size = u32(pvd + 166);
    if (root_size < 34) {
        std::uint8_t sec[kSector];
        if (read(base + root_lba, 1, sec) && sec[0] >= 34 && u32(sec + 2) == root_lba)
            root_size = u32(sec + 10);
    }
    std::set<std::uint64_t> seen;
    walk(base, root_lba, root_size, "", 0, seen);
}

void self_check();

std::atomic<bool> g_wait{true};

class Drive {
public:
    Drive(std::FILE *file, std::uint64_t size) : file_(file), size_(size), thread_([this] { loop(); }) {}
    Drive(const Drive &) = delete;
    Drive &operator=(const Drive &) = delete;
    ~Drive() {
        {
            std::lock_guard<std::mutex> hold(m_);
            stop_ = true;
        }
        wake_.notify_all();
        thread_.join();
        std::fclose(file_);
    }

    bool ready(std::uint64_t offset, std::size_t bytes) {
        if (!bytes || offset >= size_) return true;
        std::lock_guard<std::mutex> hold(m_);
        const bool there = ask(offset, bytes);
        for (std::uint64_t b = last_block(offset, bytes) + 1, end = b + kAhead; b < end && b * kBlock < size_; ++b)
            if (blocks_.find(b) == blocks_.end()) {
                blocks_[b].used = ++clock_;
                ahead_.push_back(b);
            }
        wake_.notify_one();
        trim();
        return there;
    }

    std::size_t read(std::uint64_t offset, void *out, std::size_t bytes) {
        if (!bytes || offset >= size_) return 0;
        bytes = static_cast<std::size_t>(std::min<std::uint64_t>(bytes, size_ - offset));
        std::size_t got = 0;
        std::unique_lock<std::mutex> hold(m_);
        if (!ask(offset, bytes)) wake_.notify_one();
        while (got < bytes) {
            const std::uint64_t at = offset + got, b = at / kBlock;
            const std::size_t from = static_cast<std::size_t>(at % kBlock);
            if (!ask(at, 1)) wake_.notify_one();
            done_.wait(hold, [&] {
                const auto it = blocks_.find(b);
                return it == blocks_.end() || it->second.state == State::done;
            });
            const auto it = blocks_.find(b);
            if (it == blocks_.end()) continue;
            const std::vector<std::uint8_t> &data = it->second.data;
            const std::size_t n = data.size() > from ? std::min(data.size() - from, bytes - got) : 0;
            if (n) std::memcpy(static_cast<std::uint8_t *>(out) + got, data.data() + from, n);
            got += n;
            if (it->second.failed) blocks_.erase(it);
            if (!n) break;
        }
        trim();
        return got;
    }

private:
    enum class State { waiting, reading, done };
    struct Block {
        State state = State::waiting;
        bool urgent = false, failed = false;
        std::uint64_t used = 0;
        std::vector<std::uint8_t> data;
    };
    static constexpr std::uint64_t kBlock = 256u << 10, kAhead = 8;
    static constexpr std::size_t kKeep = 512;

    static std::uint64_t last_block(std::uint64_t offset, std::size_t bytes) { return (offset + bytes - 1) / kBlock; }

    bool ask(std::uint64_t offset, std::size_t bytes) {
        bool there = true;
        const std::uint64_t last = std::min(last_block(offset, bytes), (size_ - 1) / kBlock);
        for (std::uint64_t b = offset / kBlock; b <= last; ++b) {
            Block &block = blocks_[b];
            block.used = ++clock_;
            if (block.state == State::done) continue;
            there = false;
            if (block.state == State::waiting && !block.urgent) {
                block.urgent = true;
                urgent_.push_back(b);
            }
        }
        return there;
    }

    void trim() {
        while (blocks_.size() > kKeep) {
            auto oldest = blocks_.end();
            for (auto it = blocks_.begin(); it != blocks_.end(); ++it)
                if (it->second.state == State::done && clock_ - it->second.used > kKeep / 2 && (oldest == blocks_.end() || it->second.used < oldest->second.used)) oldest = it;
            if (oldest == blocks_.end()) return;
            blocks_.erase(oldest);
        }
    }

    void loop() {
        std::unique_lock<std::mutex> hold(m_);
        for (;;) {
            wake_.wait(hold, [this] { return stop_ || !urgent_.empty() || !ahead_.empty(); });
            if (stop_) return;
            std::deque<std::uint64_t> &from = urgent_.empty() ? ahead_ : urgent_;
            const std::uint64_t b = from.front();
            from.pop_front();
            const auto it = blocks_.find(b);
            if (it == blocks_.end() || it->second.state != State::waiting) continue;
            it->second.state = State::reading;
            hold.unlock();
            const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(kBlock, size_ - b * kBlock));
            std::vector<std::uint8_t> data(want);
#if defined(_WIN32)
            const bool there = _fseeki64(file_, static_cast<long long>(b * kBlock), SEEK_SET) == 0;
#else
            const bool there = fseeko(file_, static_cast<off_t>(b * kBlock), SEEK_SET) == 0;
#endif
            data.resize(there ? std::fread(data.data(), 1, want, file_) : 0);
            if (data.size() < want) std::clearerr(file_);
            hold.lock();
            Block &block = blocks_[b];
            block.failed = data.size() < want;
            block.data = std::move(data);
            block.state = State::done;
            done_.notify_all();
        }
    }

    std::FILE *file_;
    const std::uint64_t size_;
    std::mutex m_;
    std::condition_variable wake_, done_;
    std::map<std::uint64_t, Block> blocks_;
    std::deque<std::uint64_t> urgent_, ahead_;
    std::uint64_t clock_ = 0;
    bool stop_ = false;
    std::thread thread_;
};

}

void wait_for_drive(bool wait) { g_wait.store(wait, std::memory_order_relaxed); }

bool open(const std::string &path) {
    if ((path == kBundleSentinel && open_bundle(path)) || open_folder(path) || open_bundle(path)) return true;
    std::FILE *file = os::open(path, "rb");
    if (!file) return false;
#if defined(_WIN32)
    const long long end = _fseeki64(file, 0, SEEK_END) == 0 ? _ftelli64(file) : -1;
#else
    const long long end = fseeko(file, 0, SEEK_END) == 0 ? static_cast<long long>(ftello(file)) : -1;
#endif
    if (end < 0) {
        std::fprintf(stderr, "[disc] %s: cannot find the size of the image\n", path.c_str());
        std::fclose(file);
        return false;
    }
    const auto drive = std::make_shared<Drive>(file, static_cast<std::uint64_t>(end));
    return open(
        path, static_cast<std::uint64_t>(end), [drive](std::uint64_t offset, void *out, std::size_t bytes) { return drive->read(offset, out, bytes); },
        [drive](std::uint64_t offset, std::size_t bytes) { return drive->ready(offset, bytes) || g_wait.load(std::memory_order_relaxed); });
}

bool open(const std::string &name, std::uint64_t size, Reader reader, Probe probe) {
    g_reader = std::move(reader);
    g_probe = std::move(probe);
    g_size = size;
    g_layer1 = 0;
    g_index.clear();
    g_index1.clear();
    g_indexed = false;
    index_layer(16, 0);
    std::uint8_t pvd[kSector];
    read(16, 1, pvd);
    const std::uint32_t layer0 = u32(pvd + 80);
    for (std::uint32_t s = layer0; s < layer0 + 64 && static_cast<std::uint64_t>(s) * kSector < g_size; ++s) {
        std::uint8_t probe[kSector];
        if (read(s, 1, probe) && std::memcmp(probe, "\x01" "CD001", 6) == 0) {
            g_layer1 = s - 16;
            g_walking_layer1 = true;
            index_layer(s, g_layer1);
            g_walking_layer1 = false;
            break;
        }
    }
    std::fprintf(stderr, "[disc] %s: %zu files, %llu sectors, layer 1 at %u\n", name.c_str(), g_index.size(),
                 static_cast<unsigned long long>(g_size / kSector), g_layer1);
    g_indexed = true;
    if (!os::env("PS2_DISC_CHECK").empty()) self_check();
    return true;
}

bool is_open() { return static_cast<bool>(g_reader); }

static std::atomic<std::uint64_t> g_sectors_read{0};
std::uint64_t sectors_read() { return g_sectors_read.load(std::memory_order_relaxed); }

bool read(std::uint32_t sector, std::uint32_t count, void *out) {
    if (!g_reader) return false;
    g_sectors_read.fetch_add(count, std::memory_order_relaxed);
    const cost::Timer time_it(cost::kDisc);
    const std::size_t want = static_cast<std::size_t>(count) * kSector;
    if (cost::on()) cost::g_disc_bytes += want;
    const auto started = hitch::on() ? hitch::Clock::now() : hitch::Clock::time_point{};
    const std::size_t got = g_reader(static_cast<std::uint64_t>(sector) * kSector, out, want);
    if (hitch::on()) {
        const double ms = hitch::ms_since(started);
        if (ms > hitch::threshold_ms() / 3) std::fprintf(stderr, "[hitch] disc read of %u sectors at sector %u (%.1f MB) took %.1f ms\n", count, sector, want / 1048576.0, ms);
    }
    if (got < want) std::memset(static_cast<std::uint8_t *>(out) + got, 0, want - got);
    static const bool trace = !os::env("PS2_TRACE_DISC").empty();
    static std::uint32_t short_reads = 0, layer1_reads = 0;
    if (g_indexed && g_layer1 && count && sector + count > g_layer1 && (!layer1_reads++ || trace))
        std::fprintf(stderr, "[disc] read in layer 1: sector %u count %u (read %u)\n", sector, count, layer1_reads);
    if (got < want && count && short_reads++ < 20)
        std::fprintf(stderr, "[disc] short read: sector %u count %u, %zu of %zu bytes (the rest is zero)\n", sector, count, got, want);
    return got > 0 || !count;
}

namespace {

std::uint64_t checksum(std::uint32_t sector) {
    std::uint8_t data[kSector];
    read(sector, 1, data);
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (const std::uint8_t b : data) h = (h ^ b) * 0x100000001B3ull;
    return h;
}

void self_check() {
    const std::uint32_t last = static_cast<std::uint32_t>(g_size / kSector ? g_size / kSector - 1 : 0);
    for (const std::uint32_t s : {0u, 16u, g_layer1, g_layer1 + 16u, (1u << 21) - 1u, 1u << 21, (1u << 21) + 1u, last})
        if (s <= last) std::fprintf(stderr, "[disc-check] sector %u fnv1a %016llx\n", s, static_cast<unsigned long long>(checksum(s)));
    for (const auto &[path, entry] : g_index)
        if (g_layer1 && !entry.directory && entry.sector >= g_layer1) {
            const std::uint32_t end = entry.sector + (entry.size ? (entry.size - 1) / kSector : 0);
            std::fprintf(stderr, "[disc-check] layer 1 file %s: sectors %u to %u, first %016llx, last %016llx\n", path.c_str(), entry.sector, end,
                         static_cast<unsigned long long>(checksum(entry.sector)), static_cast<unsigned long long>(checksum(end)));
        }
}

}

bool ready(std::uint32_t sector, std::uint32_t count) {
    return !g_probe || g_probe(static_cast<std::uint64_t>(sector) * kSector, static_cast<std::size_t>(count) * kSector);
}

namespace {
std::string index_key(const std::string &raw) {
    std::string path = raw;
    const auto colon = path.find(':');
    if (colon != std::string::npos) path = path.substr(colon + 1);
    std::replace(path.begin(), path.end(), '\\', '/');
    const auto semi = path.find(';');
    if (semi != std::string::npos) path = path.substr(0, semi);
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    return upper(path);
}
}

std::optional<Entry> find(const std::string &raw) {
    const std::string key = index_key(raw);
    auto it = g_index.find(key);
    if (it != g_index.end()) return it->second;
    constexpr std::size_t kCompared = 12;
    const auto slash = key.rfind('/');
    const std::size_t name = slash == std::string::npos ? 0 : slash + 1;
    if (key.size() - name <= kCompared) return std::nullopt;
    it = g_index.find(key.substr(0, name + kCompared));
    if (it == g_index.end() || it->second.directory) return std::nullopt;
    return it->second;
}

std::optional<Entry> find(const std::string &raw, int layer) {
    if (layer != 0) {
        const auto it = g_index1.find(index_key(raw));
        if (it != g_index1.end()) return it->second;
    }
    return find(raw);
}

namespace {

bool read_boot_file(const std::string &path, std::size_t limit, std::vector<std::uint8_t> &out, std::string &why) {
    const auto entry = find(path);
    if (!entry || entry->directory) {
        why = path + ": file not found in the disc image";
        return false;
    }
    const std::uint64_t offset = std::uint64_t{entry->sector} * kSector;
    if (!entry->size || entry->size > limit || offset > g_size || entry->size > g_size - offset) {
        why = path + ": empty, too large or outside the disc image";
        return false;
    }
    out.resize(entry->size);
    if (g_reader(offset, out.data(), out.size()) != out.size()) {
        out.clear();
        why = path + ": short read from the disc image";
        return false;
    }
    return true;
}

std::string_view trim_boot_value(std::string_view text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    return begin == std::string_view::npos ? std::string_view{} : text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

}

bool read_boot_elf(std::string &program, std::vector<std::uint8_t> &elf, std::string &why) {
    program.clear();
    elf.clear();
    why.clear();
    if (!is_open()) {
        why = "no disc image is open";
        return false;
    }
    std::vector<std::uint8_t> cnf;
    if (!read_boot_file("SYSTEM.CNF", 64u << 10, cnf, why)) return false;
    std::string_view text(reinterpret_cast<const char *>(cnf.data()), cnf.size());
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    text = text.substr(0, text.find('\0'));
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        const auto equal = line.find('=');
        if (equal == std::string_view::npos || upper(std::string(trim_boot_value(line.substr(0, equal)))) != "BOOT2") continue;
        const auto value = trim_boot_value(line.substr(equal + 1));
        const auto colon = value.find(':');
        if (value.empty() || (colon != std::string_view::npos && upper(std::string(value.substr(0, colon))) != "CDROM0")) {
            why = "SYSTEM.CNF: BOOT2 must name a file on cdrom0";
            return false;
        }
        const std::string path(value);
        std::vector<std::uint8_t> bytes;
        if (!read_boot_file(path, 128u << 20, bytes, why)) return false;
        if (bytes.size() < 52 || std::memcmp(bytes.data(), "\x7F" "ELF\x01\x01", 6) != 0) {
            why = path + ": not a little endian ELF32 file";
            return false;
        }
        program = path;
        if (colon == std::string_view::npos)
            program = std::string("cdrom0:") + ((path.front() == '\\' || path.front() == '/') ? "" : "\\") + path;
        elf = std::move(bytes);
        return true;
    }
    why = "SYSTEM.CNF does not name a BOOT2 program";
    return false;
}

std::uint32_t layer1_start() { return g_layer1; }
std::uint64_t sector_count() { return g_size / kSector; }

}
