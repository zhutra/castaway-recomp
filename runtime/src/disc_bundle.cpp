#include "ps2/disc_bundle.hpp"

#include "ps2/disc.hpp"
#include "ps2/inflate.hpp"
#include "ps2/os.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace ps2::disc {

namespace {

struct AssetSlice {
    std::uint64_t bundle_offset = 0;
    std::uint64_t byte_length = 0;
    bool packed = false;
};

struct BundleSpan {
    std::uint64_t disk_offset = 0;
    std::uint64_t length = 0;
    std::uint64_t bundle_offset = 0;
    bool packed = false;
};

bool pack_stats_on() {
    static const bool on = !os::env("PS2_PACK_STATS").empty();
    return on;
}

struct LoadedBundle {
    SelfBundleInfo info;
    std::unordered_map<std::string, AssetSlice> assets;
    std::vector<std::string> asset_order;
    std::vector<BundleSpan> spans;
    std::uint64_t toc_hash = 0;
    std::uint64_t base = 0;

    std::uint64_t stream_size = 0;
    std::uint32_t block_size = 0;
    std::vector<Ps2BundleBlock> blocks;
    static constexpr int kCacheSlots = 16;
    struct Slot {
        std::uint64_t block = ~0ull;
        std::uint64_t used = 0;
        std::vector<std::uint8_t> data;
    };
    Slot cache[kCacheSlots];
    std::uint64_t tick = 0;
    std::vector<std::uint8_t> scratch;
    std::vector<std::uint64_t> reported;
    struct Stats {
        std::uint64_t hits = 0, stored = 0, inflated = 0, read_ns = 0, inflate_ns = 0, in_bytes = 0;
    } stats;

    std::mutex io_mutex;
    std::FILE *fp = nullptr;

    ~LoadedBundle() {
        if (fp) {
            std::fclose(fp);
            fp = nullptr;
        }
    }

    bool file_read_locked(std::uint64_t offset, void *out, std::size_t bytes) {
        if (bytes == 0) return true;
        if (!fp) {
            fp = os::open(info.exe_path, "rb");
            if (!fp) return false;
        }
        if (offset < base) return false;
        offset -= base;
#if defined(_WIN32)
        if (_fseeki64(fp, static_cast<long long>(offset), SEEK_SET) != 0) return false;
#else
        if (fseeko(fp, static_cast<off_t>(offset), SEEK_SET) != 0) return false;
#endif
        return std::fread(out, 1, bytes, fp) == bytes;
    }

    bool seek_and_read(std::uint64_t offset, void *out, std::size_t bytes) {
        if (bytes == 0) return true;
        std::lock_guard<std::mutex> lock(io_mutex);
        return file_read_locked(offset, out, bytes);
    }

    const std::uint8_t *block_locked(std::uint64_t i) {
        Slot *victim = &cache[0];
        for (Slot &s : cache) {
            if (s.block == i) {
                s.used = ++tick;
                ++stats.hits;
                return s.data.data();
            }
            if (s.used < victim->used) victim = &s;
        }
        const Ps2BundleBlock &b = blocks[static_cast<std::size_t>(i)];
        const std::size_t raw = static_cast<std::size_t>(std::min<std::uint64_t>(block_size, stream_size - i * block_size));
        victim->block = ~0ull;
        victim->data.resize(block_size);
        const bool timing = pack_stats_on();
        const auto t0 = timing ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const char *why = nullptr;
        bool ok;
        if (b.codec == 0) {
            ok = file_read_locked(b.offset, victim->data.data(), raw);
            if (!ok) why = "the file could not be read there";
        } else {
            scratch.resize(b.stored);
            ok = file_read_locked(b.offset, scratch.data(), b.stored);
            if (!ok) why = "the file could not be read there";
            const auto t1 = timing ? std::chrono::steady_clock::now() : t0;
            if (timing) stats.read_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            std::size_t got = 0;
            if (ok && !inflate_raw(scratch.data(), b.stored, victim->data.data(), raw, &got, &why)) ok = false;
            if (ok && got != raw) {
                ok = false;
                why = "a block came out with the wrong size";
            }
            if (timing) stats.inflate_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t1).count());
        }
        if (!ok) {
            if (std::find(reported.begin(), reported.end(), i) == reported.end() && reported.size() < 64) {
                reported.push_back(i);
                std::fprintf(stderr, "[disc-bundle] the game's data in %s is damaged at block %llu (%s): the sectors there read as zeros. "
                             "Copy the file again from where the game was made.\n",
                             info.exe_path.c_str(), static_cast<unsigned long long>(i), why ? why : "unknown");
            }
            return nullptr;
        }
        victim->block = i;
        victim->used = ++tick;
        if (timing) {
            if (b.codec == 0) {
                ++stats.stored;
                stats.read_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            } else {
                ++stats.inflated;
            }
            stats.in_bytes += b.stored;
            if ((stats.stored + stats.inflated) % 20 == 0)
                std::fprintf(stderr, "[disc-bundle] blocks: %llu loaded (%llu stored, %llu inflated), %llu cache hits, read %.1f ms, inflate %.1f ms, %.1f MB from the file\n",
                             static_cast<unsigned long long>(stats.stored + stats.inflated), static_cast<unsigned long long>(stats.stored),
                             static_cast<unsigned long long>(stats.inflated), static_cast<unsigned long long>(stats.hits), stats.read_ns / 1e6,
                             stats.inflate_ns / 1e6, stats.in_bytes / 1e6);
        }
        return victim->data.data();
    }

    bool stream_read(std::uint64_t pos, void *out, std::size_t bytes) {
        if (bytes == 0) return true;
        if (pos > stream_size || bytes > stream_size - pos) return false;
        std::lock_guard<std::mutex> lock(io_mutex);
        std::uint8_t *dst = static_cast<std::uint8_t *>(out);
        bool ok = true;
        while (bytes > 0) {
            const std::uint64_t i = pos / block_size;
            const std::size_t within = static_cast<std::size_t>(pos - i * block_size);
            const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(bytes, block_size - within));
            if (const std::uint8_t *data = block_locked(i)) {
                std::memcpy(dst, data + within, n);
            } else {
                std::memset(dst, 0, n);
                ok = false;
            }
            dst += n;
            pos += n;
            bytes -= n;
        }
        return ok;
    }

    bool read_entry(bool packed, std::uint64_t offset, void *out, std::size_t bytes) {
        return packed ? stream_read(offset, out, bytes) : seek_and_read(offset, out, bytes);
    }

    std::size_t read_disc_bytes(std::uint64_t offset, void *out, std::size_t bytes) {
        const std::uint64_t total_bytes = info.total_sectors * kSector;
        if (offset >= total_bytes || bytes == 0) return 0;
        const std::size_t clamped = static_cast<std::size_t>(std::min<std::uint64_t>(bytes, total_bytes - offset));
        std::uint8_t *dst = static_cast<std::uint8_t *>(out);
        std::memset(dst, 0, clamped);

        const std::uint64_t req_start = offset;
        const std::uint64_t req_end = offset + clamped;

        auto it = std::upper_bound(spans.begin(), spans.end(), req_start, [](std::uint64_t pos, const BundleSpan &s) {
            return pos < s.disk_offset + s.length;
        });

        for (; it != spans.end() && it->disk_offset < req_end; ++it) {
            const std::uint64_t ov_start = std::max(req_start, it->disk_offset);
            const std::uint64_t ov_end = std::min(req_end, it->disk_offset + it->length);
            if (ov_end <= ov_start) continue;

            const std::uint64_t file_pos = it->bundle_offset + (ov_start - it->disk_offset);
            const std::size_t chunk_len = static_cast<std::size_t>(ov_end - ov_start);
            std::uint8_t *chunk_dst = dst + (ov_start - req_start);
            (void)read_entry(it->packed, file_pos, chunk_dst, chunk_len);
        }
        return clamped;
    }
};

std::mutex g_bundle_mutex;
std::shared_ptr<LoadedBundle> g_active_bundle;
std::string g_bundle_problem;
bool g_probed_self = false;

std::uint64_t fnv1a_bytes(const void *data, std::size_t len, std::uint64_t h = 0xCBF29CE484222325ull) {
    const auto *p = static_cast<const std::uint8_t *>(data);
    for (std::size_t i = 0; i < len; ++i) {
        h = (h ^ p[i]) * 0x100000001B3ull;
    }
    return h;
}

std::shared_ptr<LoadedBundle> parse_bundle_file(const std::string &exe_path) {
    if (exe_path.empty()) return nullptr;
    const auto opened_at = std::chrono::steady_clock::now();
    std::FILE *fp = os::open(exe_path, "rb");
    if (!fp) return nullptr;

#if defined(_WIN32)
    if (_fseeki64(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return nullptr;
    }
    const long long file_size_s = _ftelli64(fp);
#else
    if (fseeko(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return nullptr;
    }
    const long long file_size_s = static_cast<long long>(ftello(fp));
#endif
    if (file_size_s < static_cast<long long>(sizeof(Ps2BundleFooter))) {
        std::fclose(fp);
        return nullptr;
    }
    const std::uint64_t real_size = static_cast<std::uint64_t>(file_size_s);

#if defined(_WIN32)
    if (_fseeki64(fp, static_cast<long long>(real_size - sizeof(Ps2BundleFooter)), SEEK_SET) != 0) {
        std::fclose(fp);
        return nullptr;
    }
#else
    if (fseeko(fp, static_cast<off_t>(real_size - sizeof(Ps2BundleFooter)), SEEK_SET) != 0) {
        std::fclose(fp);
        return nullptr;
    }
#endif
    Ps2BundleFooter footer{};
    if (std::fread(&footer, 1, sizeof(footer), fp) != sizeof(footer)) {
        std::fclose(fp);
        return nullptr;
    }
    const int version = std::memcmp(footer.magic, kBundleMagicV1, 8) == 0 ? 1 : std::memcmp(footer.magic, kBundleMagicV2, 8) == 0 ? 2 : 0;
    if (version == 0) {
        std::fclose(fp);
        return nullptr;
    }
    std::uint64_t base = 0;
    if (footer.toc_offset >= footer.bundle_start && footer.bundle_start > 0 &&
        footer.toc_offset - footer.bundle_start + footer.toc_size + sizeof(Ps2BundleFooter) == real_size) {
        base = footer.bundle_start;
    }
    const std::uint64_t file_size = real_size + base;
    if (footer.toc_offset >= file_size || footer.toc_offset < base ||
        footer.toc_size > file_size - sizeof(Ps2BundleFooter) - footer.toc_offset ||
        footer.toc_size > (64u << 20)) {
        std::fprintf(stderr, "[disc-bundle] damaged PS2PACK%d TOC bounds in %s\n", version, exe_path.c_str());
        std::fclose(fp);
        return nullptr;
    }

    std::vector<std::uint8_t> toc_buf(static_cast<std::size_t>(footer.toc_size));
#if defined(_WIN32)
    if (_fseeki64(fp, static_cast<long long>(footer.toc_offset - base), SEEK_SET) != 0) {
        std::fclose(fp);
        return nullptr;
    }
#else
    if (fseeko(fp, static_cast<off_t>(footer.toc_offset - base), SEEK_SET) != 0) {
        std::fclose(fp);
        return nullptr;
    }
#endif
    if (footer.toc_size > 0 && std::fread(toc_buf.data(), 1, toc_buf.size(), fp) != toc_buf.size()) {
        std::fclose(fp);
        return nullptr;
    }

    auto bundle = std::make_shared<LoadedBundle>();
    bundle->fp = fp;
    bundle->base = base;
    bundle->info.exe_path = exe_path;
    bundle->info.bundle_start = footer.bundle_start;
    bundle->info.toc_offset = footer.toc_offset;
    bundle->info.total_sectors = footer.total_sectors;
    bundle->info.layer1_start = footer.layer1_start;
    bundle->info.version = version;
    footer.game_id[sizeof(footer.game_id) - 1] = '\0';
    bundle->info.game_id = footer.game_id[0] ? std::string(footer.game_id) : std::string("ps2game");
    bundle->toc_hash = fnv1a_bytes(toc_buf.data(), toc_buf.size(), fnv1a_bytes(&footer, sizeof(footer)));

    std::vector<std::pair<Ps2BundleTocEntryHeader, std::string>> entries;
    std::size_t pos = 0;
    for (std::uint32_t i = 0; i < footer.entry_count; ++i) {
        if (pos + sizeof(Ps2BundleTocEntryHeader) > toc_buf.size()) break;
        Ps2BundleTocEntryHeader hdr{};
        std::memcpy(&hdr, toc_buf.data() + pos, sizeof(hdr));
        pos += sizeof(hdr);
        if (pos + hdr.path_len > toc_buf.size()) break;
        entries.emplace_back(hdr, std::string(reinterpret_cast<const char *>(toc_buf.data() + pos), hdr.path_len));
        pos += hdr.path_len;
    }

    if (version == 2) {
        const auto damaged = [&](const char *why) -> std::shared_ptr<LoadedBundle> {
            std::fprintf(stderr, "[disc-bundle] damaged PS2PACK2 block index in %s (%s)\n", exe_path.c_str(), why);
            return nullptr;
        };
        const Ps2BundleTocEntryHeader *index = nullptr;
        for (const auto &e : entries) {
            if (e.first.kind != kBundleBlockIndex) continue;
            if (index) return damaged("two block indexes");
            index = &e.first;
        }
        if (!index) return damaged("no block index");
        Ps2BundleBlockIndexHeader ih{};
        if (index->bundle_offset < base || index->bundle_offset > file_size || index->byte_length > file_size - index->bundle_offset ||
            index->byte_length < sizeof(ih) || !bundle->seek_and_read(index->bundle_offset, &ih, sizeof(ih)) ||
            std::memcmp(ih.magic, "BLK1", 4) != 0)
            return damaged("the index is not where the table says");
        if (ih.block_size < 256 || ih.block_size > (16u << 20)) return damaged("bad block size");
        bundle->stream_size = index->disk_offset;
        bundle->block_size = ih.block_size;
        const std::uint64_t want = (bundle->stream_size + ih.block_size - 1) / ih.block_size;
        if (ih.block_count != want || index->byte_length != sizeof(ih) + static_cast<std::uint64_t>(ih.block_count) * sizeof(Ps2BundleBlock))
            return damaged("the block count does not match the stream");
        bundle->blocks.resize(ih.block_count);
        if (ih.block_count && !bundle->seek_and_read(index->bundle_offset + sizeof(ih), bundle->blocks.data(), ih.block_count * sizeof(Ps2BundleBlock)))
            return damaged("the index cannot be read");
        for (std::uint32_t i = 0; i < ih.block_count; ++i) {
            const Ps2BundleBlock &b = bundle->blocks[i];
            const std::uint64_t raw = std::min<std::uint64_t>(ih.block_size, bundle->stream_size - static_cast<std::uint64_t>(i) * ih.block_size);
            const bool fits = b.offset >= base && b.offset <= file_size && b.stored <= file_size - b.offset;
            const bool sized = b.codec == 0 ? b.stored == raw : b.codec == 1 && b.stored > 0 && b.stored <= 2 * static_cast<std::uint64_t>(ih.block_size);
            if (!fits || !sized) return damaged("a block lies outside the file or has a bad size");
        }
    }

    for (const auto &[hdr, vpath] : entries) {
        const bool packed = (hdr.flags & kBundleFlagPacked) != 0;
        if (packed && version != 2) continue;
        const std::uint64_t end = packed ? bundle->stream_size : file_size;
        if (hdr.bundle_offset > end || hdr.byte_length > end - hdr.bundle_offset) {
            continue;
        }
        if (hdr.kind == kBundleKindAsset) {
            bundle->assets[vpath] = AssetSlice{hdr.bundle_offset, hdr.byte_length, packed};
            bundle->asset_order.push_back(vpath);
        } else if (hdr.kind == kBundleKindSpan && hdr.byte_length > 0) {
            bundle->spans.push_back(BundleSpan{hdr.disk_offset, hdr.byte_length, hdr.bundle_offset, packed});
        }
    }

    std::sort(bundle->spans.begin(), bundle->spans.end(), [](const BundleSpan &a, const BundleSpan &b) {
        if (a.disk_offset != b.disk_offset) return a.disk_offset < b.disk_offset;
        return a.length > b.length;
    });

    std::vector<BundleSpan> unique_spans;
    unique_spans.reserve(bundle->spans.size());
    for (const BundleSpan &s : bundle->spans) {
        if (!unique_spans.empty()) {
            const BundleSpan &prev = unique_spans.back();
            if (s.disk_offset < prev.disk_offset + prev.length) continue;
        }
        unique_spans.push_back(s);
    }
    bundle->spans = std::move(unique_spans);

    auto it_boot = bundle->assets.find("boot_name.txt");
    if (it_boot != bundle->assets.end() && it_boot->second.byte_length > 0 && it_boot->second.byte_length < 256) {
        std::string boot_name(static_cast<std::size_t>(it_boot->second.byte_length), '\0');
        if (bundle->read_entry(it_boot->second.packed, it_boot->second.bundle_offset, boot_name.data(), boot_name.size())) {
            while (!boot_name.empty() && (boot_name.back() == '\n' || boot_name.back() == '\r' || boot_name.back() == ' ')) {
                boot_name.pop_back();
            }
            bundle->info.boot_elf_arg = boot_name;
        }
    }
    if (bundle->info.boot_elf_arg.empty()) {
        bundle->info.boot_elf_arg = "cdrom0:\\BOOT.ELF;1";
    }
    if (pack_stats_on())
        std::fprintf(stderr, "[disc-bundle] PS2PACK%d opened in %.2f ms (%zu TOC entries, %zu blocks in the index)\n", version,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - opened_at).count(), entries.size(),
                     bundle->blocks.size());

    return bundle;
}

std::string split_data_path(const std::string &program) {
    std::FILE *fp = os::open(program, "rb");
    if (!fp) return {};
    std::string result;
#if defined(_WIN32)
    const bool at_end = _fseeki64(fp, 0, SEEK_END) == 0;
    const long long size = at_end ? _ftelli64(fp) : -1;
#else
    const bool at_end = fseeko(fp, 0, SEEK_END) == 0;
    const long long size = at_end ? static_cast<long long>(ftello(fp)) : -1;
#endif
    char tail[12];
    if (size >= 12 && std::fseek(fp, -12, SEEK_END) == 0 && std::fread(tail, 1, 12, fp) == 12 && std::memcmp(tail + 4, "PS2PACKS", 8) == 0) {
        std::uint32_t len = 0;
        std::memcpy(&len, tail, 4);
        if (len > 0 && len < 1024 && static_cast<long long>(len) + 12 <= size && std::fseek(fp, -12 - static_cast<long>(len), SEEK_END) == 0) {
            std::string name(len, '\0');
            if (std::fread(name.data(), 1, len, fp) == len && name.find_first_of("/\\:") == std::string::npos) {
                result = os::utf8(os::path(program).parent_path() / os::path(name));
            }
        }
    }
    std::fclose(fp);
    return result;
}

std::shared_ptr<LoadedBundle> load_program_bundle(const std::string &program) {
    if (program.empty()) return nullptr;
    if (auto self = parse_bundle_file(program)) return self;
    const std::string data = split_data_path(program);
    if (data.empty()) return nullptr;
    auto bundle = parse_bundle_file(data);
    if (!bundle) {
        const std::string name = os::utf8(os::path(data).filename());
        const std::string exe = os::utf8(os::path(program).filename());
        std::error_code ec;
        g_bundle_problem = std::filesystem::exists(os::path(data), ec)
            ? "The game's data file '" + name + "' is damaged or incomplete. Copy it again from where the game was made."
            : "The game's data file '" + name + "' is missing. It belongs in the same folder as '" + exe + "': copy both files together.";
        std::fprintf(stderr, "[disc-bundle] %s\n", g_bundle_problem.c_str());
    }
    return bundle;
}

}

std::string bundle_problem() {
    std::lock_guard<std::mutex> lock(g_bundle_mutex);
    return g_bundle_problem;
}

std::string current_executable_path() {
#ifdef _WIN32
    std::wstring buf(4096, L'\0');
    DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) return {};
    buf.resize(len);
    return os::utf8(std::filesystem::path(buf));
#elif !defined(__EMSCRIPTEN__)
    std::error_code ec;
    std::filesystem::path p = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !p.empty()) return os::utf8(p);
    return {};
#else
    return {};
#endif
}

bool detect_self_bundle(SelfBundleInfo *out_info, const std::string &exe_path) {
    std::lock_guard<std::mutex> lock(g_bundle_mutex);
    if (!exe_path.empty()) {
        auto custom = load_program_bundle(exe_path);
        if (!custom) return false;
        g_active_bundle = custom;
        g_probed_self = true;
    } else if (!g_probed_self) {
        g_probed_self = true;
        g_active_bundle = load_program_bundle(current_executable_path());
    }
    if (!g_active_bundle) return false;
    if (out_info) *out_info = g_active_bundle->info;
    return true;
}

bool open_bundle(const std::string &path) {
    const std::string target = (path == kBundleSentinel) ? std::string() : path;
    if (!detect_self_bundle(nullptr, target)) return false;

    std::shared_ptr<LoadedBundle> bundle;
    {
        std::lock_guard<std::mutex> lock(g_bundle_mutex);
        bundle = g_active_bundle;
    }
    if (!bundle || bundle->info.total_sectors == 0 || bundle->spans.empty()) return false;

    const std::uint64_t total_bytes = bundle->info.total_sectors * kSector;
    std::fprintf(stderr,
                 "[disc-bundle] mounted embedded PS2PACK%d virtual disc from %s (%zu spans, %llu virtual sectors%s)\n",
                 bundle->info.version,
                 bundle->info.exe_path.c_str(),
                 bundle->spans.size(),
                 static_cast<unsigned long long>(bundle->info.total_sectors),
                 bundle->info.version == 2 ? (", " + std::to_string(bundle->blocks.size()) + " compressed blocks").c_str() : "");

    return open(bundle->info.exe_path, total_bytes, [bundle](std::uint64_t offset, void *out, std::size_t bytes) -> std::size_t {
        return bundle->read_disc_bytes(offset, out, bytes);
    });
}

bool read_bundle_asset(const std::string &virtual_path, std::vector<std::uint8_t> &out) {
    if (!detect_self_bundle()) return false;
    std::shared_ptr<LoadedBundle> bundle;
    {
        std::lock_guard<std::mutex> lock(g_bundle_mutex);
        bundle = g_active_bundle;
    }
    if (!bundle) return false;
    auto it = bundle->assets.find(virtual_path);
    if (it == bundle->assets.end()) return false;
    out.resize(static_cast<std::size_t>(it->second.byte_length));
    if (out.empty()) return true;
    return bundle->read_entry(it->second.packed, it->second.bundle_offset, out.data(), out.size());
}

std::vector<std::string> list_bundle_assets(const std::string &prefix) {
    std::vector<std::string> result;
    if (!detect_self_bundle()) return result;
    std::shared_ptr<LoadedBundle> bundle;
    {
        std::lock_guard<std::mutex> lock(g_bundle_mutex);
        bundle = g_active_bundle;
    }
    if (!bundle) return result;
    for (const std::string &k : bundle->asset_order) {
        if (k.rfind(prefix, 0) == 0) {
            result.push_back(k);
        }
    }
    return result;
}

std::string bundle_writable_data_dir() {
    SelfBundleInfo info;
    if (!detect_self_bundle(&info)) return "saves";

    std::error_code ec;
    const std::filesystem::path exe_dir = os::path(info.exe_path).parent_path();
    const std::filesystem::path portable_dir = exe_dir / "saves";
    std::filesystem::create_directories(portable_dir, ec);
    if (!ec) {
        const std::string probe = os::utf8(portable_dir / ".write_probe");
        if (std::FILE *f = os::open(probe, "wb")) {
            std::fclose(f);
            std::filesystem::remove(os::path(probe), ec);
            return os::utf8(portable_dir);
        }
    }

    std::filesystem::path fallback;
#ifdef _WIN32
    const std::string appdata = os::env("APPDATA");
    if (!appdata.empty()) fallback = os::path(appdata) / "ps2recomp" / info.game_id;
#else
    const std::string xdg = os::env("XDG_DATA_HOME");
    if (!xdg.empty()) {
        fallback = os::path(xdg) / "ps2recomp" / info.game_id;
    } else {
        const std::string home = os::env("HOME");
        if (!home.empty()) fallback = os::path(home) / ".local" / "share" / "ps2recomp" / info.game_id;
    }
#endif
    if (fallback.empty()) fallback = std::filesystem::temp_directory_path(ec) / ("ps2recomp_" + info.game_id);
    std::filesystem::create_directories(fallback, ec);
    return os::utf8(fallback);
}

std::string ensure_bundle_live_cache(const std::string &subdir) {
    SelfBundleInfo info;
    if (!detect_self_bundle(&info)) return {};

    const std::string prefix = subdir + "/";
    const std::vector<std::string> keys = list_bundle_assets(prefix);
    if (keys.empty()) return {};

    std::uint64_t hash = 0;
    {
        std::lock_guard<std::mutex> lock(g_bundle_mutex);
        if (g_active_bundle) hash = g_active_bundle->toc_hash;
    }
    char hash_hex[20];
    std::snprintf(hash_hex, sizeof(hash_hex), "%016llx", static_cast<unsigned long long>(hash));

    std::error_code ec;
    std::filesystem::path cache_base;
    const std::string saves_dir = bundle_writable_data_dir();
    if (!saves_dir.empty()) {
        cache_base = os::path(saves_dir) / "cache";
    } else {
        cache_base = std::filesystem::temp_directory_path(ec) / "ps2recomp_cache";
    }

    const std::filesystem::path target_dir = cache_base / (info.game_id + "-" + hash_hex) / subdir;
    const std::filesystem::path marker = target_dir / ".extracted_ok";
    if (std::filesystem::is_regular_file(marker, ec)) {
        return os::utf8(target_dir);
    }

    std::filesystem::create_directories(target_dir, ec);
    std::vector<std::uint8_t> buf;
    std::size_t extracted = 0;
    for (const std::string &k : keys) {
        const std::string rel = k.substr(prefix.size());
        if (rel.empty() || rel.find("..") != std::string::npos) continue;
        if (!read_bundle_asset(k, buf)) continue;
        const std::filesystem::path dst = target_dir / os::path(rel);
        std::filesystem::create_directories(dst.parent_path(), ec);
        if (std::FILE *out = os::open(os::utf8(dst), "wb")) {
            if (!buf.empty()) (void)std::fwrite(buf.data(), 1, buf.size(), out);
            std::fclose(out);
            ++extracted;
        }
    }

    if (extracted > 0) {
        if (std::FILE *m = os::open(os::utf8(marker), "wb")) {
            std::fputs("ok\n", m);
            std::fclose(m);
        }
        std::fprintf(stderr, "[disc-bundle] extracted %zu bundled %s file(s) to %s\n",
                     extracted, subdir.c_str(), os::utf8(target_dir).c_str());
        return os::utf8(target_dir);
    }
    return {};
}

}
