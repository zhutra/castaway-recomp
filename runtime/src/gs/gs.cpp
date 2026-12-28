#include "gs.hpp"

#include "backend.hpp"
#include "gif.hpp"
#include "queue.hpp"
#include "raster.hpp"
#include "../hw.hpp"
#include "../kernel.hpp"
#ifdef PS2_GPU
#include "gpu/gpu.hpp"
#endif

#include "ps2/hitch.hpp"
#include "ps2/memory.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/state.hpp"
#include "ps2/system.hpp"
#include "ps2/video.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <functional>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

namespace ps2::vu { extern std::uint32_t g_trace_vu1_pc; void trace_dump(const char *path); }

namespace ps2::gs {

namespace trace {
extern std::uint64_t g_frame, g_number;
extern int g_path;
bool traced(std::uint64_t frame);
void offset_set(int ctx, std::uint64_t value);
bool any();
}

State g_state;
std::uint32_t g_setup_generation = 0;

void serve_state(const void *payload);

namespace {

alignas(4096) std::uint8_t g_memory[kMemorySize];

std::uint64_t g_pmode, g_smode1, g_smode2, g_srfsh, g_synch1, g_synch2, g_syncv;
std::uint64_t g_dispfb[2], g_display[2], g_extbuf, g_extdata, g_extwrite, g_bgcolor;
std::uint64_t g_csr = 0x551B4000ull, g_imr = 0x7F00ull, g_busdir, g_siglblid;
std::uint32_t g_finish_pending = 0;
bool g_path1_drawing = false;
std::uint32_t g_finish_queued = 0;
std::uint64_t g_primitives = 0;
constexpr std::uint64_t kFinishDelay = 1000;

#ifdef PS2_GPU
bool gpu_on() { return gpu::mode() != gpu::Mode::off; }
bool cpu_raster() { return gpu::mode() != gpu::Mode::primary; }
#else
constexpr bool gpu_on() { return false; }
constexpr bool cpu_raster() { return true; }
#endif

bool trace_display() {
    static const bool enabled = std::getenv("PS2_TRACE_DISPLAY") != nullptr;
    return enabled && !snapshot::speculating();
}
std::uint32_t shown_lines(std::uint32_t dh, std::uint32_t dy, std::uint64_t smode2) {
    const std::uint32_t mode = hw::crt_mode();
    if (mode != 0u && mode != 2u && mode != 3u) return dh;
    const std::uint32_t scale = (smode2 & 1u) ? 2u : 1u;
    const std::uint32_t lines = (ps2::g_options.pal ? 288u : 240u) * scale;
    const std::uint32_t top = (ps2::g_options.pal ? 36u : 25u) * scale, span = (ps2::g_options.pal ? 256u : 224u) * scale;
    const std::uint32_t below = dy > top ? std::min(dy - top, span) : 0u;
    return std::min({dh, lines, below ? span - below : lines});
}
std::uint32_t display_height(std::uint64_t disp, std::uint64_t smode2, bool crop = true) {
    const std::uint32_t magv = (static_cast<std::uint32_t>(disp >> 27) & 3u) + 1;
    std::uint32_t dh = (static_cast<std::uint32_t>(disp >> 44) & 0x7FFu) + 1;
    if ((smode2 & 3u) == 1u && dh / magv > 576) dh /= 2;
    return shown_lines(dh, crop ? static_cast<std::uint32_t>(disp >> 12) & 0x7FFu : 0u, smode2) / magv;
}
DisplayOverlay display_overlay(std::uint64_t pmode, std::uint64_t smode2, std::uint64_t fb1, std::uint64_t disp1, std::uint64_t disp2) {
    DisplayOverlay o;
    if ((pmode & 3u) != 3u || !(pmode & 0x20u) || (pmode & 0x80u) || ((pmode >> 8) & 0xFFu) != 0xFFu) return o;
    const std::uint32_t magh1 = (static_cast<std::uint32_t>(disp1 >> 23) & 0xFu) + 1, magh2 = (static_cast<std::uint32_t>(disp2 >> 23) & 0xFu) + 1;
    const std::uint32_t magv1 = (static_cast<std::uint32_t>(disp1 >> 27) & 3u) + 1, magv2 = (static_cast<std::uint32_t>(disp2 >> 27) & 3u) + 1;
    if (magh1 != magh2 || magv1 != magv2) return o;
    o.width = ((static_cast<std::uint32_t>(disp1 >> 32) & 0xFFFu) + 1) / magh1;
    o.height = display_height(disp1, smode2, false);
    if (!o.width || !o.height || o.width > 2048 || o.height > 2048) return o;
    o.x = (static_cast<std::int32_t>(disp1 & 0xFFFu) - static_cast<std::int32_t>(disp2 & 0xFFFu)) / static_cast<std::int32_t>(magh2);
    o.y = (static_cast<std::int32_t>((disp1 >> 12) & 0x7FFu) - static_cast<std::int32_t>((disp2 >> 12) & 0x7FFu)) / static_cast<std::int32_t>(magv2);
    o.fbp = (static_cast<std::uint32_t>(fb1) & 0x1FFu) * 32;
    o.fbw = static_cast<std::uint32_t>(fb1 >> 9) & 0x3Fu;
    o.psm = static_cast<std::uint32_t>(fb1 >> 15) & 0x1Fu;
    o.dbx = static_cast<std::uint32_t>(fb1 >> 32) & 0x7FFu;
    o.dby = static_cast<std::uint32_t>(fb1 >> 43) & 0x7FFu;
    o.active = true;
    return o;
}
std::uint64_t g_writes[128];
std::vector<std::uint32_t> g_gpu_frame;
bool g_odd_field = false;
std::uint64_t g_vblank_at = 0;
bool g_field_read_early = false;

struct Transfer {
    bool active = false;
    std::uint8_t reserved[3]{};
    std::uint32_t x = 0, y = 0;
    std::uint32_t cbp = 0, mark = 0;
} g_transfer;
static_assert(sizeof(Transfer) == 20);

constexpr std::uint32_t kMarked = 0x67730000u, kMarkClut = 1, kMarkEarly = 2;
std::uint32_t g_clut_cbp[2] = {~0u, ~0u};

std::uint32_t g_off32[32][64], g_offz32[32][64];
std::uint32_t g_off16[64][64], g_off16s[64][64], g_offz16[64][64], g_offz16s[64][64];
std::uint32_t g_off8[64][128], g_off4[128][128];

const int kBlock32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
const int kBlockZ32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
const int kColumn32[2][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}};
const int kBlock16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
const int kBlock16S[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
const int kBlockZ16[8][4] = {{24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}, {8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}};
const int kBlockZ16S[8][4] = {{24, 26, 8, 10}, {25, 27, 9, 11}, {16, 18, 0, 2}, {17, 19, 1, 3}, {28, 30, 12, 14}, {29, 31, 13, 15}, {20, 22, 4, 6}, {21, 23, 5, 7}};
const int kColumn16[2][16] = {{0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31}};
const int kColumnWord[2][2][8] = {{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}}, {{8, 9, 12, 13, 0, 1, 4, 5}, {10, 11, 14, 15, 2, 3, 6, 7}}};

void build_tables() {
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 64; ++x) {
            const int column = (y & 7) / 2, cy = y & 1, cx = x & 7;
            g_off32[y][x] = static_cast<std::uint32_t>(kBlock32[y / 8][x / 8] * 256 + column * 64 + kColumn32[cy][cx] * 4);
            g_offz32[y][x] = static_cast<std::uint32_t>(kBlockZ32[y / 8][x / 8] * 256 + column * 64 + kColumn32[cy][cx] * 4);
        }
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const int column = (y & 7) / 2, cy = y & 1, cx = x & 15;
            const int inner = column * 64 + kColumn16[cy][cx] * 2;
            g_off16[y][x] = static_cast<std::uint32_t>(kBlock16[y / 8][x / 16] * 256 + inner);
            g_off16s[y][x] = static_cast<std::uint32_t>(kBlock16S[y / 8][x / 16] * 256 + inner);
            g_offz16[y][x] = static_cast<std::uint32_t>(kBlockZ16[y / 8][x / 16] * 256 + inner);
            g_offz16s[y][x] = static_cast<std::uint32_t>(kBlockZ16S[y / 8][x / 16] * 256 + inner);
        }
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 128; ++x) {
            const int block = kBlock32[(y / 16) & 3][(x / 16) & 7];
            int wx = x % 16, wy = y % 16;
            const int column = wy / 4;
            wy %= 4;
            std::uint32_t table = static_cast<std::uint32_t>((wy & 2) >> 1);
            const std::uint32_t byte = static_cast<std::uint32_t>(((wx & 8) >> 2) + ((wy & 2) >> 1));
            table ^= static_cast<std::uint32_t>((y / 4) & 1);
            g_off8[y][x] = static_cast<std::uint32_t>(block * 256 + column * 64 + kColumnWord[table][wy & 1][wx & 7] * 4) + byte;
        }
    for (int y = 0; y < 128; ++y)
        for (int x = 0; x < 128; ++x) {
            const int block = kBlock16[(y / 16) & 7][(x / 32) & 3];
            int wx = x % 32, wy = y % 16;
            const int column = wy / 4;
            wy %= 4;
            const std::uint32_t shift = static_cast<std::uint32_t>((wx & 0x18) + ((wy & 2) << 1));
            const std::uint32_t nibble = shift / 4;
            std::uint32_t table = static_cast<std::uint32_t>((wy & 2) >> 1);
            table ^= static_cast<std::uint32_t>(column & 1);
            g_off4[y][x] = static_cast<std::uint32_t>((column * 64 + block * 256 + kColumnWord[table][wy & 1][wx & 7] * 4) * 2) + nibble;
        }
}

std::uint32_t wrap(std::uint32_t a) { return a & (kMemorySize - 1); }

template <typename T>
T get(std::uint32_t a) {
    T v;
    std::memcpy(&v, g_memory + wrap(a), sizeof v);
    return v;
}

template <typename T>
void put(std::uint32_t a, T v) { std::memcpy(g_memory + wrap(a), &v, sizeof v); }

std::uint32_t page_address(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t pw, std::uint32_t ph) {
    const std::uint32_t per_row = std::max<std::uint32_t>(1, bw * 64 / pw);
    return bp * 256 + ((x / pw) + (y / ph) * per_row) * 8192;
}

void raise(std::uint32_t bit) {
    g_csr |= bit;
    if (!(g_imr & (bit << 8))) hw::intc_raise(0);
}

std::uint32_t bits_per_pixel(std::uint32_t psm) {
    switch (psm) {
    case PSMCT24: case PSMZ24: return 24;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return 16;
    case PSMT8: return 8;
    case PSMT4: return 4;
    case PSMT8H: return 8;
    case PSMT4HL: case PSMT4HH: return 4;
    default: return 32;
    }
}

struct DownloadKey {
    std::uint64_t buf, pos, reg;
    std::uint32_t offset, qwords;
    bool operator==(const DownloadKey &) const = default;
};

struct CachedDownload {
    DownloadKey key;
    std::vector<std::uint8_t> data;
    std::uint64_t used;
    std::uint64_t frame = 0;
    std::uint32_t vram_lo = 0, vram_hi = 0;
};

std::pair<std::uint32_t, std::uint32_t> transfer_vram_range(std::uint64_t buf, std::uint64_t pos, std::uint64_t reg, bool src) {
    const std::uint32_t shift = src ? 0u : 32u;
    const std::uint32_t bp = static_cast<std::uint32_t>(buf >> shift) & 0x3FFFu;
    const std::uint32_t bw = static_cast<std::uint32_t>(buf >> (shift + 16u)) & 0x3Fu;
    const std::uint32_t psm = static_cast<std::uint32_t>(buf >> (shift + 24u)) & 0x3Fu;
    const std::uint32_t x = static_cast<std::uint32_t>(pos >> shift) & 0x7FFu;
    const std::uint32_t y = static_cast<std::uint32_t>(pos >> (shift + 16u)) & 0x7FFu;
    const std::uint32_t w = static_cast<std::uint32_t>(reg) & 0xFFFu;
    const std::uint32_t h = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!w || !h) return {0, kMemorySize};
    const bool half = bits_per_pixel(psm) == 16;
    const std::uint32_t pw = psm == PSMT8 || psm == PSMT4 ? 128 : 64;
    const std::uint32_t ph = psm == PSMT4 ? 128 : psm == PSMT8 || half ? 64 : 32;
    const std::uint32_t lo = page_address(bp, bw, x, y, pw, ph);
    const std::uint32_t hi = page_address(bp, bw, x + w - 1, y + h - 1, pw, ph) + 8192;
    if (lo >= hi || hi > kMemorySize) return {0, kMemorySize};
    return {lo, hi};
}

constexpr std::uint64_t kCacheFrames = 2;

std::mutex g_cache_mutex;
std::vector<CachedDownload> g_download_cache;
std::atomic<std::uint32_t> g_download_cache_count{0};
std::uint64_t g_cache_clock = 0;
DownloadKey g_shadow{};
struct ShadowDownload {
    bool active = false;
    std::uint32_t w = 0, h = 0, psm = 0;
    std::uint64_t qwords = 0;
    std::uint32_t reads = 0;
};
ShadowDownload g_shadow_download{};

void remember(const DownloadKey &key, const std::uint8_t *data, std::size_t bytes, bool refresh = false) {
    std::lock_guard lock(g_cache_mutex);
    auto it = std::find_if(g_download_cache.begin(), g_download_cache.end(), [&](const CachedDownload &c) { return c.key == key; });
    if (refresh) {
        if (it == g_download_cache.end()) return;
        it->data.assign(data, data + bytes);
        return;
    }
    if (it == g_download_cache.end()) {
        if (g_download_cache.size() >= 16)
            g_download_cache.erase(std::min_element(g_download_cache.begin(), g_download_cache.end(),
                                                    [](const CachedDownload &a, const CachedDownload &b) { return a.used < b.used; }));
        it = g_download_cache.insert(g_download_cache.end(), CachedDownload{key, {}, 0});
    }
    const auto [lo, hi] = transfer_vram_range(key.buf, key.pos, key.reg, true);
    it->data.assign(data, data + bytes);
    it->used = ++g_cache_clock;
    it->frame = frames_run();
    it->vram_lo = lo;
    it->vram_hi = hi;
    g_download_cache_count.store(static_cast<std::uint32_t>(g_download_cache.size()), std::memory_order_relaxed);
}

void forget(const DownloadKey &key) {
    std::lock_guard lock(g_cache_mutex);
    std::erase_if(g_download_cache, [&](const CachedDownload &c) { return c.key == key; });
    g_download_cache_count.store(static_cast<std::uint32_t>(g_download_cache.size()), std::memory_order_relaxed);
}

void invalidate_download_cache(std::uint32_t lo, std::uint32_t hi) {
    if (!g_download_cache_count.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_cache_mutex);
    std::erase_if(g_download_cache, [&](const CachedDownload &c) { return c.vram_lo < hi && lo < c.vram_hi; });
    g_download_cache_count.store(static_cast<std::uint32_t>(g_download_cache.size()), std::memory_order_relaxed);
}

#ifdef PS2_GPU
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_seen_ranges;
std::uint32_t g_transfer_serial = 0, g_stale_first = 0, g_stale_bytes = 0;
bool g_transfer_stale = false;

void download_source(const State &s) {
    const std::uint32_t sbp = static_cast<std::uint32_t>(s.bitbltbuf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(s.bitbltbuf >> 16) & 0x3Fu;
    const std::uint32_t spsm = static_cast<std::uint32_t>(s.bitbltbuf >> 24) & 0x3Fu;
    const std::uint32_t x = static_cast<std::uint32_t>(s.trxpos) & 0x7FFu, y = static_cast<std::uint32_t>(s.trxpos >> 16) & 0x7FFu;
    const std::uint32_t w = static_cast<std::uint32_t>(s.trxreg) & 0xFFFu, h = static_cast<std::uint32_t>(s.trxreg >> 32) & 0xFFFu;
    const bool half = bits_per_pixel(spsm) == 16;
    const std::uint32_t pw = spsm == PSMT8 || spsm == PSMT4 ? 128 : 64, ph = spsm == PSMT4 ? 128 : spsm == PSMT8 || half ? 64 : 32;
    const std::uint32_t first = page_address(sbp, sbw, x, y, pw, ph);
    const std::uint32_t end = page_address(sbp, sbw, x + w - 1, y + h - 1, pw, ph) + 8192;
    ++g_transfer_serial;
    g_transfer_stale = false;
    if (!w || !h || x + w > 2048 || y + h > 2048 || end > kMemorySize) {
        gpu::download(g_memory);
        return;
    }
    const std::pair<std::uint32_t, std::uint32_t> range{first, end - first};
    const bool seen = std::find(g_seen_ranges.begin(), g_seen_ranges.end(), range) != g_seen_ranges.end();
    if (queue::active() && seen && gpu::download_async(g_memory, first, end - first, g_transfer_serial)) {
        g_transfer_stale = true;
        g_stale_first = first;
        g_stale_bytes = end - first;
        return;
    }
    gpu::download(g_memory, first, end - first);
    if (seen) return;
    g_seen_ranges.push_back(range);
    if (g_seen_ranges.size() > 8) g_seen_ranges.erase(g_seen_ranges.begin());
}
#endif

void exact_download() {
#ifdef PS2_GPU
    if (!g_transfer_stale) return;
    g_transfer_stale = false;
    if (!gpu::finish_download(g_transfer_serial)) gpu::download(g_memory, g_stale_first, g_stale_bytes);
#endif
}

void transfer_pixel(std::uint32_t value) {
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu;
    const std::uint32_t dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu;
    const std::uint32_t dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu;
    const std::uint32_t dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
    const std::uint32_t rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (!g_transfer.active || !rrw) return;
    write_pixel(dpsm, dbp, dbw, (dsax + g_transfer.x) & 0x7FFu, (dsay + g_transfer.y) & 0x7FFu, value);
    if (++g_transfer.x >= rrw) {
        g_transfer.x = 0;
        if (++g_transfer.y >= rrh) g_transfer.active = false;
    }
}

std::uint8_t g_carry[4];
std::size_t g_carried = 0;

void feed_image(const std::uint8_t *data, std::size_t bytes) {
#ifdef PS2_GPU
    if (gpu_on() && (g_state.trxdir & 3u) == 0) gpu::image_data(data, bytes);
#endif
    if (!cpu_raster()) return;
    if (!g_transfer.active || (g_state.trxdir & 3u) != 0) return;
    const std::uint32_t psm = static_cast<std::uint32_t>(g_state.bitbltbuf >> 56) & 0x3Fu;
    const std::uint32_t bits = bits_per_pixel(psm);
    if (bits == 24) {
        for (std::size_t i = 0; i < bytes && g_transfer.active; ++i) {
            g_carry[g_carried++] = data[i];
            if (g_carried == 3) {
                transfer_pixel(g_carry[0] | (g_carry[1] << 8) | (g_carry[2] << 16));
                g_carried = 0;
            }
        }
        return;
    }
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_transfer.active; bit += bits) {
        std::uint32_t v = 0;
        if (bits == 4) v = (data[bit / 8] >> (bit & 4)) & 15u;
        else std::memcpy(&v, data + bit / 8, bits / 8);
        transfer_pixel(v);
    }
}

void local_copy() {
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t sbp = static_cast<std::uint32_t>(buf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(buf >> 16) & 0x3Fu, spsm = static_cast<std::uint32_t>(buf >> 24) & 0x3Fu;
    const std::uint32_t dbp = static_cast<std::uint32_t>(buf >> 32) & 0x3FFFu, dbw = static_cast<std::uint32_t>(buf >> 48) & 0x3Fu, dpsm = static_cast<std::uint32_t>(buf >> 56) & 0x3Fu;
    const std::uint32_t ssax = static_cast<std::uint32_t>(pos) & 0x7FFu, ssay = static_cast<std::uint32_t>(pos >> 16) & 0x7FFu;
    const std::uint32_t dsax = static_cast<std::uint32_t>(pos >> 32) & 0x7FFu, dsay = static_cast<std::uint32_t>(pos >> 48) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(rrw) * rrh);
    for (std::uint32_t y = 0; y < rrh; ++y)
        for (std::uint32_t x = 0; x < rrw; ++x)
            pixels[y * rrw + x] = read_pixel(spsm, sbp, sbw, (ssax + x) & 0x7FFu, (ssay + y) & 0x7FFu);
    for (std::uint32_t y = 0; y < rrh; ++y)
        for (std::uint32_t x = 0; x < rrw; ++x)
            write_pixel(dpsm, dbp, dbw, (dsax + x) & 0x7FFu, (dsay + y) & 0x7FFu, pixels[y * rrw + x]);
}

void read_clut(std::uint64_t tex0) {
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu;
    const std::uint32_t psm = static_cast<std::uint32_t>(tex0 >> 20) & 0x3Fu;
    const std::uint32_t cpsm_raw = static_cast<std::uint32_t>(tex0 >> 51) & 0xFu;
    const std::uint32_t cpsm = (cpsm_raw == 0 || cpsm_raw == PSMCT24) ? PSMCT32 : cpsm_raw;
    const std::uint32_t csm = static_cast<std::uint32_t>(tex0 >> 55) & 1u;
    const std::uint32_t csa = static_cast<std::uint32_t>(tex0 >> 56) & 0x1Fu;
    const bool eight = psm == PSMT8 || psm == PSMT8H;
    const std::uint32_t entries = eight ? 256u : 16u;
    const std::uint32_t texclut = static_cast<std::uint32_t>(g_state.texclut);
    for (std::uint32_t i = 0; i < entries; ++i) {
        std::uint32_t x, y;
        if (csm) {
            const std::uint32_t cbw = texclut & 0x3Fu, cou = (texclut >> 6) & 0x3Fu, cov = (texclut >> 12) & 0x3FFu;
            x = cou * 16 + i;
            y = cov;
            const std::uint32_t c = read_pixel(cpsm == 0 ? PSMCT32 : cpsm, cbp, cbw, x, y);
            const std::uint32_t slot = (csa * 16 + i) & 511u;
            g_state.clut[slot] = c;
            continue;
        }
        if (eight) {
            const std::uint32_t j = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
            x = j & 15u;
            y = j >> 4;
        } else {
            x = i & 7u;
            y = i >> 3;
        }
        const std::uint32_t c = read_pixel(cpsm == 0 ? PSMCT32 : cpsm, cbp, 1, x, y);
        const std::uint32_t slot = eight ? i : ((csa & 15u) * 16u + i) & 255u;
        g_state.clut[slot] = c;
    }
}

void load_clut(std::uint64_t tex0) {
    const std::uint32_t cld = static_cast<std::uint32_t>(tex0 >> 61) & 7u;
    std::uint32_t &cbp0 = g_clut_cbp[0], &cbp1 = g_clut_cbp[1];
    const std::uint32_t cbp = static_cast<std::uint32_t>(tex0 >> 37) & 0x3FFFu;
    const std::uint32_t before0 = cbp0, before1 = cbp1;
    bool skipped = false;
    switch (cld) {
    case 0: skipped = true; break;
    case 1: break;
    case 2: cbp0 = cbp; break;
    case 3: cbp1 = cbp; break;
    case 4: if (cbp0 == cbp) skipped = true; cbp0 = cbp; break;
    case 5: if (cbp1 == cbp) skipped = true; cbp1 = cbp; break;
    default: skipped = true; break;
    }
    if (trace::traced(trace::g_frame))
        std::fprintf(stderr, "[gs-clut] f%llu after #%llu tex0 %016llX cld %u cbp %X csa %llu csm %llu cpsm %llX psm %llX | cbp0 %X cbp1 %X | %s\n", static_cast<unsigned long long>(trace::g_frame),
                     static_cast<unsigned long long>(trace::g_number), static_cast<unsigned long long>(tex0), cld, cbp, static_cast<unsigned long long>((tex0 >> 56) & 0x1Fu),
                     static_cast<unsigned long long>((tex0 >> 55) & 1u), static_cast<unsigned long long>((tex0 >> 51) & 0xFu), static_cast<unsigned long long>((tex0 >> 20) & 0x3Fu), before0, before1,
                     skipped ? "skipped" : "loaded");
    if (skipped) return;
#ifdef PS2_GPU
    if (gpu_on()) gpu::load_clut(tex0, g_state.texclut);
#endif
    if (cpu_raster()) read_clut(tex0);
}

}

std::uint8_t *memory() { return g_memory; }

void swizzle_tables(std::vector<std::uint32_t> &out) {
    out.clear();
    for (auto &row : g_off32) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz32) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off16) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off16s) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz16) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_offz16s) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off8) out.insert(out.end(), std::begin(row), std::end(row));
    for (auto &row : g_off4) out.insert(out.end(), std::begin(row), std::end(row));
}

void mip_levels(const Context &c, std::uint32_t bp[7], std::uint32_t bw[7]) {
    bp[0] = static_cast<std::uint32_t>(c.tex0) & 0x3FFFu;
    bw[0] = static_cast<std::uint32_t>(c.tex0 >> 14) & 0x3Fu;
    for (int n = 1; n <= 6; ++n) {
        const std::uint64_t r = n <= 3 ? c.miptbp1 : c.miptbp2;
        const int shift = ((n - 1) % 3) * 20;
        bp[n] = static_cast<std::uint32_t>(r >> shift) & 0x3FFFu;
        bw[n] = static_cast<std::uint32_t>(r >> (shift + 14)) & 0x3Fu;
    }
    if (!((c.tex1 >> 9) & 1u)) return;
    const std::uint32_t psm = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
    const std::uint32_t tw = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 26) & 0xFu, 10u), th = std::min<std::uint32_t>(static_cast<std::uint32_t>(c.tex0 >> 30) & 0xFu, 10u);
    for (std::uint32_t n = 1; n <= 3; ++n) {
        const std::uint32_t w = 1u << (tw > n - 1 ? tw - (n - 1) : 0u), h = 1u << (th > n - 1 ? th - (n - 1) : 0u);
        const std::uint32_t bytes = w * h * bits_per_pixel(psm) / 8u;
        bp[n] = (bp[n - 1] + std::max(1u, (bytes + 255u) / 256u)) & 0x3FFFu;
        bw[n] = std::max(1u, bw[n - 1] / 2u);
    }
}

std::uint32_t address32(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    return wrap(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
}

std::uint32_t address_z32(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    return wrap(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63]);
}

std::uint32_t address32_page_row(std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, const std::uint32_t *&offsets) {
    offsets = g_off32[y & 31];
    return page_address(bp, bw, x, y, 64, 32);
}

std::uint32_t read_pixel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y) {
    switch (psm) {
    case PSMCT32: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
    case PSMCT24: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) & 0xFFFFFFu;
    case PSMZ32: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63]);
    case PSMZ24: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63]) & 0xFFFFFFu;
    case PSMCT16: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16[y & 63][x & 63]);
    case PSMCT16S: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16s[y & 63][x & 63]);
    case PSMZ16: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16[y & 63][x & 63]);
    case PSMZ16S: return get<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16s[y & 63][x & 63]);
    case PSMT8: return get<std::uint8_t>(page_address(bp, bw, x, y, 128, 64) + g_off8[y & 63][x & 127]);
    case PSMT4: {
        const std::uint32_t n = g_off4[y & 127][x & 127];
        const std::uint8_t b = get<std::uint8_t>(page_address(bp, bw, x, y, 128, 128) + n / 2);
        return (n & 1u) ? b >> 4 : b & 15u;
    }
    case PSMT8H: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 24;
    case PSMT4HL: return (get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 24) & 15u;
    case PSMT4HH: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]) >> 28;
    default: return get<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63]);
    }
}

void write_pixel(std::uint32_t psm, std::uint32_t bp, std::uint32_t bw, std::uint32_t x, std::uint32_t y, std::uint32_t value) {
    switch (psm) {
    case PSMCT32: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63], value); break;
    case PSMZ32: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63], value); break;
    case PSMCT24: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xFF000000u) | (value & 0xFFFFFFu));
        break;
    }
    case PSMZ24: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_offz32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xFF000000u) | (value & 0xFFFFFFu));
        break;
    }
    case PSMCT16: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMCT16S: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_off16s[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMZ16: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMZ16S: put<std::uint16_t>(page_address(bp, bw, x, y, 64, 64) + g_offz16s[y & 63][x & 63], static_cast<std::uint16_t>(value)); break;
    case PSMT8: put<std::uint8_t>(page_address(bp, bw, x, y, 128, 64) + g_off8[y & 63][x & 127], static_cast<std::uint8_t>(value)); break;
    case PSMT4: {
        const std::uint32_t n = g_off4[y & 127][x & 127];
        const std::uint32_t a = page_address(bp, bw, x, y, 128, 128) + n / 2;
        std::uint8_t b = get<std::uint8_t>(a);
        b = (n & 1u) ? static_cast<std::uint8_t>((b & 0x0Fu) | ((value & 15u) << 4)) : static_cast<std::uint8_t>((b & 0xF0u) | (value & 15u));
        put<std::uint8_t>(a, b);
        break;
    }
    case PSMT8H: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0x00FFFFFFu) | (value << 24));
        break;
    }
    case PSMT4HL: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0xF0FFFFFFu) | ((value & 15u) << 24));
        break;
    }
    case PSMT4HH: {
        const std::uint32_t a = page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63];
        put<std::uint32_t>(a, (get<std::uint32_t>(a) & 0x0FFFFFFFu) | ((value & 15u) << 28));
        break;
    }
    default: put<std::uint32_t>(page_address(bp, bw, x, y, 64, 32) + g_off32[y & 31][x & 63], value); break;
    }
}

std::atomic<const Backend *> g_backend{nullptr};
bool g_backend_open = false;
static const Backend *g_offered = nullptr;
static std::uint32_t g_backend_scale = 1;
static std::uint32_t g_scale_beyond = 0;

void offer(const Backend &backend) { g_offered = &backend; }
const char *offered_backend() { return g_offered ? g_offered->name : nullptr; }

static std::string g_automatic_api;
bool backend_automatic() { return !g_automatic_api.empty(); }

static std::atomic<bool> g_backend_lost{false};
static std::atomic<void (*)(const char *)> g_backend_stays{nullptr};

static void backend_lost(const char *why, void (*stays)(const char *why)) {
    std::fprintf(stderr, "[gs] the classic renderer takes over: %s\n", why);
    g_backend_stays.store(stays);
    g_backend_lost.store(true);
}

bool backend_is_lost() { return g_backend_lost.load(std::memory_order_relaxed); }

bool leave_lost_backend(std::string &why) {
    if (!g_backend_lost.exchange(false) || !backend_on()) return true;
    if (use_backend(false, why)) return true;
    if (void (*stays)(const char *) = g_backend_stays.load()) stays(("The graphics device is lost and the classic renderer could not take over: " + why).c_str());
    return false;
}

static bool backend_stats() {
    static const bool on = !os::env("PS2_GS_STATS").empty();
    return on;
}

static bool open_offered(std::uint32_t scale) {
    const Backend *b = g_offered;
    BackendOptions options;
    options.api = os::env("PS2_GS_API");
    if (options.api.empty()) options.api = g_automatic_api.empty() ? "auto" : g_automatic_api;
    options.cache_folder = os::env("PS2_GS_CACHE");
    if (options.cache_folder.empty()) options.cache_folder = quick_folder("gs-cache");
    if (!options.cache_folder.empty()) {
        std::error_code error;
        std::filesystem::create_directories(os::path(options.cache_folder), error);
        if (error) options.cache_folder.clear();
    }
    g_backend_scale = std::clamp<std::uint32_t>(scale, 1u, b->max_scale);
    options.scale = static_cast<float>(g_backend_scale);
    options.widescreen = g_options.widescreen;
    if (const std::string blend = os::env("PS2_GS_BLEND"); !blend.empty()) options.blending = std::clamp(std::atoi(blend.c_str()), 0, 5);
    options.fixes = os::env("PS2_GS_FIXES");
    options.stats = backend_stats();
    options.lost = backend_lost;
    const auto start = std::chrono::steady_clock::now();
    if (b->open(options)) {
        g_backend_open = true;
        set_video_scale(g_backend_scale);
        std::fprintf(stderr, "[gs] drawing with %s's renderer (%s, %gx), opened in %.0f ms\n", b->name, options.api.c_str(), static_cast<double>(options.scale),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        return true;
    }
    std::fprintf(stderr, "[gs] %s's renderer (%s) could not start, the painter draws\n", b->name, options.api.c_str());
    return false;
}

const Backend *open_backend() {
    if (open_offered(static_cast<std::uint32_t>(std::max(std::atoi(os::env("PS2_SCALE").c_str()), 1)))) return g_offered;
    g_backend.store(nullptr);
#ifdef PS2_GPU
    if (!gpu::init(gpu::Mode::primary)) std::fprintf(stderr, "[gs] WebGPU unavailable, using the software renderer\n");
#endif
    return nullptr;
}

static PrivRegs priv_regs(bool field) {
    field = field != g_field_read_early;
    PrivRegs r{g_pmode, g_smode1, g_smode2, g_srfsh, g_synch1, g_synch2, g_syncv, g_dispfb[0], g_display[0], g_dispfb[1], g_display[1], g_extbuf, g_extdata, g_extwrite, g_bgcolor, field};
    const std::uint32_t mode = hw::crt_mode();
    const bool pal = mode == 3u || (mode < 2u && g_options.pal);
    if (!r.smode1) {
        const std::uint64_t lc = mode == 0x51u || mode == 0x52u ? 22 : 32, cmod = mode >= 0x50u ? 0 : pal ? 3 : 2;
        r.smode1 = 4u | (lc << 3) | (cmod << 13);
    }
    if (!r.syncv) r.syncv = (pal ? 0x00A9000502101400ull : 0x00C7800601A01800ull) | ((r.smode2 & 1u) ? 1u : pal ? 4u : 2u);
    return r;
}

static void frame_stats(const Backend *b) {
    if (!backend_stats()) return;
    static std::uint32_t frames = 0;
    static double cpu = hitch::thread_cpu_ms(), chip = 0;
    static BackendStats last{};
    BackendStats now{};
    if (b) {
        now = b->stats();
        chip += now.chip_ms;
    }
    if (++frames < 60) return;
    const double cpu_now = hitch::thread_cpu_ms();
    if (!b) std::fprintf(stderr, "[gs-stats] frame %llu: drawing thread %.2f ms a frame (painter)\n", static_cast<unsigned long long>(frame_count()), (cpu_now - cpu) / frames);
    else std::fprintf(stderr, "[gs-stats] frame %llu: chip %.2f ms, drawing thread %.2f ms, %.0f draws, %.1f downloads a frame\n", static_cast<unsigned long long>(frame_count()),
                 chip / frames, (cpu_now - cpu) / frames, static_cast<double>(now.draws - last.draws) / frames, static_cast<double>(now.reads - last.reads) / frames);
    frames = 0, chip = 0, cpu = cpu_now, last = now;
}

static bool g_backend_vsynced = false;

static void backend_vsync(const Backend &b, const PrivRegs &r) {
    if (g_backend_vsynced) return;
    g_backend_vsynced = true;
    if (trace_display()) [[unlikely]] {
        static PrivRegs shown{};
        PrivRegs now = r;
        now.field = 0;
        if (std::memcmp(&now, &shown, sizeof now))
            std::fprintf(stderr, "[gs] display pmode %llX smode1 %llX smode2 %llX syncv %llX fb1 %llX disp1 %llX fb2 %llX disp2 %llX extwrite %llX bgcolor %llX\n",
                         static_cast<unsigned long long>(r.pmode), static_cast<unsigned long long>(r.smode1), static_cast<unsigned long long>(r.smode2),
                         static_cast<unsigned long long>(r.syncv), static_cast<unsigned long long>(r.dispfb1), static_cast<unsigned long long>(r.display1),
                         static_cast<unsigned long long>(r.dispfb2), static_cast<unsigned long long>(r.display2), static_cast<unsigned long long>(r.extwrite),
                         static_cast<unsigned long long>(r.bgcolor));
        shown = now;
    }
    b.set_widescreen(g_options.widescreen);
    b.vsync(r);
    frame_stats(&b);
    static const std::uint32_t every = static_cast<std::uint32_t>(std::max(std::atoi(os::env("PS2_GS_SCALE_EVERY").c_str()), 0));
    if (every) [[unlikely]] {
        static std::uint32_t pictures = 0, seed = 1;
        if (++pictures % every == 0) {
            seed = seed * 1103515245u + 12345u;
            const std::uint32_t pick = seed >> 16;
            set_video_scale(pick & 1u ? 1u : 1u + (pick >> 1) % b.max_scale);
        }
    }
    if (const std::uint32_t wanted = std::clamp<std::uint32_t>(video_scale(), 1u, b.max_scale); wanted != g_backend_scale) {
        g_backend_scale = b.set_scale(wanted);
        set_video_scale(g_backend_scale);
        std::fprintf(stderr, "[gs] resolution switched to %ux\n", g_backend_scale);
    }
}

void init() {
    static bool built = false;
    if (built) return;
    build_tables();
    built = true;
    if (g_options.run_ahead || g_options.netplay_enabled) return;
    const std::string chosen = os::env("PS2_GS");
    if (const int scale = std::atoi(os::env("PS2_SCALE").c_str()); scale > 4) g_scale_beyond = static_cast<std::uint32_t>(scale);
    if (g_offered && chosen == g_offered->name) {
        g_backend.store(g_offered);
        return;
    }
    if (chosen == "pcsx2") std::fprintf(stderr, "[gs] PS2_GS=pcsx2: this program was built without that renderer, the painter draws\n");
#ifdef PS2_GPU
    const char *backend = std::getenv("PS2_GS");
    const gpu::Mode wanted = !backend || std::strcmp(backend, "gpu") == 0 || chosen == "classic" || chosen == "pcsx2" ? gpu::Mode::primary
                             : std::strcmp(backend, "both") == 0                                                       ? gpu::Mode::mirror
                                                                                                                          : gpu::Mode::off;
#ifdef _WIN32
    if (g_offered && chosen.empty() && wanted == gpu::Mode::primary) {
        if (gpu::init_hardware_only(wanted)) return;
        std::string adapter;
        if (gpu::hardware_d3d11(adapter)) {
            g_automatic_api = "d3d11";
            std::fprintf(stderr, "[gs] the classic renderer has no real graphics chip on this PC (only a software adapter or none on Direct3D 12 and Vulkan): "
                                 "PCSX2's renderer draws instead, with Direct3D 11 on %s (PS2_GS=classic keeps the classic one)\n",
                         adapter.c_str());
            g_backend.store(g_offered);
            return;
        }
        std::fprintf(stderr, "[gs] Direct3D 11 has no real graphics chip either: the classic renderer takes what there is\n");
    }
#endif
    if (wanted != gpu::Mode::off && !gpu::init(wanted)) std::fprintf(stderr, "[gs] WebGPU unavailable, using the software renderer\n");
#endif
}

void render_reset() {
#ifdef PS2_GPU
    g_seen_ranges.clear();
    g_transfer_stale = false;
#endif
    init();
    std::memset(&g_state, 0, sizeof g_state);
    std::memset(g_memory, 0, sizeof g_memory);
    ++g_setup_generation;
    g_transfer = Transfer{};
    g_primitives = 0;
    raster::reset();
    if (const Backend *b = backend()) b->reset(true);
}

void soft_reset() {
    std::uint32_t clut[512];
    std::memcpy(clut, g_state.clut, sizeof clut);
    std::memset(&g_state, 0, sizeof g_state);
    std::memcpy(g_state.clut, clut, sizeof clut);
    ++g_setup_generation;
    if (const Backend *b = backend()) b->reset(false);
}

void reset() {
    g_shadow = DownloadKey{};
    g_shadow_download = ShadowDownload{};
    {
        std::lock_guard lock(g_cache_mutex);
        g_download_cache.clear();
        g_download_cache_count.store(0, std::memory_order_relaxed);
    }
    g_csr = 0x551B4000ull;
    g_imr = 0x7F00ull;
    g_finish_pending = 0;
    g_finish_queued = 0;
    if (queue::active()) queue::post(queue::kReset, 0, 0, nullptr, 0);
    else render_reset();
}

namespace trace {

const char *spec() {
    static const char *value = std::getenv("PS2_TRACE_DRAWS");
    return value;
}

bool any() {
    static const bool on = spec() != nullptr;
    return on;
}

std::uint64_t g_frame = 0;
int g_path = 0;
std::uint64_t g_number = 0;
std::string g_state;
std::uint64_t g_first = 0, g_count = 0, g_line_frame = 0;
int g_x0, g_y0, g_x1, g_y1;
std::string g_vertices;

bool traced(std::uint64_t frame) {
    if (!spec()) [[likely]] return false;
    static const std::uint64_t from = std::strtoull(spec(), nullptr, 10);
    static const std::uint64_t count = std::strchr(spec(), ',') ? std::strtoull(std::strchr(spec(), ',') + 1, nullptr, 10) : 1;
    return frame >= from && frame < from + count;
}

void flush() {
    if (!g_count) return;
    std::fprintf(stderr, "[gs-draw] f%llu #%llu-%llu n%llu box %d,%d-%d,%d | %s| %s\n", static_cast<unsigned long long>(g_line_frame),
                 static_cast<unsigned long long>(g_first), static_cast<unsigned long long>(g_first + g_count - 1), static_cast<unsigned long long>(g_count), g_x0, g_y0,
                 g_x1, g_y1, g_vertices.c_str(), g_state.c_str());
    g_count = 0;
}

void offset_set(int ctx, std::uint64_t value) {
    if (!traced(g_frame) || snapshot::speculating()) return;
    flush();
    std::fprintf(stderr, "[gs-ofs] f%llu after #%llu ctx%d path %d ofs %.4g,%.4g\n", static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(g_number), ctx,
                 g_path, static_cast<double>(value & 0xFFFFu) / 16.0, static_cast<double>((value >> 32) & 0xFFFFu) / 16.0);
}

void frame_start(std::uint64_t frame) {
    if (spec() && !snapshot::speculating()) flush();
    g_frame = frame;
    g_number = 0;
    raster::g_probe.on = false;
}

std::string registers(const State &s, std::uint64_t attr) {
    const Context &c = s.ctx[(attr >> 9) & 1u];
    const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    char line[1024];
    std::snprintf(line, sizeof line,
                  "prim %llu%s%s%s%s%s%s ctx%llu | FRAME fbp %llX fbw %llu psm %02llX fbmsk %08llX | ZBUF zbp %llX psm %02llX zmsk %llu | TEST ate %llu atst %llu aref %02llX"
                  " afail %llu date %llu datm %llu zte %llu ztst %llu | ALPHA a%llu b%llu c%llu d%llu fix %02llX pabe %llu fba %llu colclamp %llu | TEX0 tbp %llX tbw %llu"
                  " psm %02llX %llux%llu tcc %llu tfx %llu cbp %llX cpsm %02llX csm %llu csa %llu | TEX1 lcm %llu mxl %llu mmag %llu mmin %llu l %llu k %llu | CLAMP wms %llu"
                  " wmt %llu u %llu-%llu v %llu-%llu | TEXA ta0 %02llX aem %llu ta1 %02llX | dthe %llu dimx %016llX | scissor %llu,%llu-%llu,%llu scanmsk %llu ",
                  u(s.prim & 7u), (attr & 0x8u) ? " IIP" : "", (attr & 0x10u) ? " TME" : "", (attr & 0x20u) ? " FGE" : "", (attr & 0x40u) ? " ABE" : "",
                  (attr & 0x80u) ? " AA1" : "", (attr & 0x100u) ? " FST" : "", u((attr >> 9) & 1u), u(c.frame & 0x1FFu) * 32, u((c.frame >> 16) & 0x3Fu),
                  u((c.frame >> 24) & 0x3Fu), u(c.frame >> 32), u(c.zbuf & 0x1FFu) * 32, u(0x30u | ((c.zbuf >> 24) & 0xFu)), u((c.zbuf >> 32) & 1u), u(c.test & 1u),
                  u((c.test >> 1) & 7u), u((c.test >> 4) & 0xFFu), u((c.test >> 12) & 3u), u((c.test >> 14) & 1u), u((c.test >> 15) & 1u), u((c.test >> 16) & 1u),
                  u((c.test >> 17) & 3u), u(c.alpha & 3u), u((c.alpha >> 2) & 3u), u((c.alpha >> 4) & 3u), u((c.alpha >> 6) & 3u), u((c.alpha >> 32) & 0xFFu),
                  u(s.pabe & 1u), u(c.fba & 1u), u(s.colclamp & 1u), u(c.tex0 & 0x3FFFu), u((c.tex0 >> 14) & 0x3Fu), u((c.tex0 >> 20) & 0x3Fu),
                  1ull << ((c.tex0 >> 26) & 0xFu), 1ull << ((c.tex0 >> 30) & 0xFu), u((c.tex0 >> 34) & 1u), u((c.tex0 >> 35) & 3u), u((c.tex0 >> 37) & 0x3FFFu),
                  u((c.tex0 >> 51) & 0xFu), u((c.tex0 >> 55) & 1u), u((c.tex0 >> 56) & 0x1Fu), u(c.tex1 & 1u), u((c.tex1 >> 2) & 7u), u((c.tex1 >> 5) & 1u),
                  u((c.tex1 >> 6) & 7u), u((c.tex1 >> 19) & 3u), u((c.tex1 >> 32) & 0xFFFu), u(c.clamp & 3u), u((c.clamp >> 2) & 3u), u((c.clamp >> 4) & 0x3FFu),
                  u((c.clamp >> 14) & 0x3FFu), u((c.clamp >> 24) & 0x3FFu), u((c.clamp >> 34) & 0x3FFu), u(s.texa & 0xFFu), u((s.texa >> 15) & 1u),
                  u((s.texa >> 32) & 0xFFu), u(s.dthe & 1u), u(s.dimx), u(c.scissor & 0x7FFu), u((c.scissor >> 32) & 0x7FFu), u((c.scissor >> 16) & 0x7FFu),
                  u((c.scissor >> 48) & 0x7FFu), u(s.scanmsk & 3u));
    return line;
}

void dump_texture(const State &s, std::uint64_t attr, const char *spec) {
    const Context &c = s.ctx[(attr >> 9) & 1u];
    const char *comma = std::strchr(spec, ',');
    if (!comma) return;
    const std::string prefix = comma + 1;
    const std::uint32_t tbp = static_cast<std::uint32_t>(c.tex0 & 0x3FFFu), tbw = static_cast<std::uint32_t>((c.tex0 >> 14) & 0x3Fu), psm = static_cast<std::uint32_t>((c.tex0 >> 20) & 0x3Fu);
    const std::uint32_t w = 1u << ((c.tex0 >> 26) & 0xFu), h = 1u << ((c.tex0 >> 30) & 0xFu);
    const bool indexed = psm == PSMT8 || psm == PSMT4;
    std::FILE *f = os::open((prefix + (indexed ? "_tex.pgm" : "_tex.ppm")).c_str(), "wb");
    if (f) {
        std::fprintf(f, indexed ? "P5\n%u %u\n255\n" : "P6\n%u %u\n255\n", w, h);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::uint32_t v = read_pixel(psm, tbp, tbw, x, y);
                const std::uint8_t px[3] = {static_cast<std::uint8_t>(v), static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v >> 16)};
                std::fwrite(px, 1, indexed ? 1 : 3, f);
            }
        std::fclose(f);
    }
    f = os::open((prefix + "_clut.txt").c_str(), "wb");
    if (f) {
        for (int i = 0; i < 256; ++i) std::fprintf(f, "%02X %08X\n", i, s.clut[i]);
        std::fclose(f);
    }
}

bool draw(const State &s, int needed) {
    if (!traced(g_frame)) [[likely]] return true;
    static const char *range = std::getenv("PS2_DRAW_RANGE");
    static const std::uint64_t first = range ? std::strtoull(range, nullptr, 10) : 0;
    static const std::uint64_t last = range && std::strchr(range, ',') ? std::strtoull(std::strchr(range, ',') + 1, nullptr, 10) : ~0ull;
    static const char *skip = std::getenv("PS2_DRAW_SKIP");
    static const std::uint64_t skip_first = skip ? std::strtoull(skip, nullptr, 10) : 1;
    static const std::uint64_t skip_last = skip && std::strchr(skip, ',') ? std::strtoull(std::strchr(skip, ',') + 1, nullptr, 10) : skip_first;
    const std::uint64_t n = g_number++;
    const bool show = n >= first && n <= last && !(skip && n >= skip_first && n <= skip_last);
    if (snapshot::speculating()) {
        raster::g_probe.on = false;
        return show;
    }
    if (static const char *vd = std::getenv("PS2_DUMP_VU1AT"); vd && std::strchr(vd, ',') && n == std::strtoull(vd, nullptr, 10)) ps2::vu::trace_dump(std::strchr(vd, ',') + 1);
    static const char *dump_at = std::getenv("PS2_DUMP_TEXAT");
    if (dump_at && n == std::strtoull(dump_at, nullptr, 10)) dump_texture(s, s.prmodecont & 1u ? s.prim : (s.prim & 7u) | (s.prmode & ~7ull), dump_at);
    raster::g_probe = raster::Probe{std::getenv("PS2_TRACE_PIXEL") != nullptr, g_frame, n};
    std::uint64_t attr = s.prim;
    if (!(s.prmodecont & 1u)) attr = (s.prim & 7u) | (s.prmode & ~7ull);
    const Context &c = s.ctx[(attr >> 9) & 1u];
    const int ofx = static_cast<int>(c.xyoffset & 0xFFFFu), ofy = static_cast<int>((c.xyoffset >> 32) & 0xFFFFu);
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
    for (int i = 0; i < needed; ++i) {
        const int x = (static_cast<int>(s.queue[i].x) - ofx) >> 4, y = (static_cast<int>(s.queue[i].y) - ofy) >> 4;
        x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    }
    if (static const char *tv = std::getenv("PS2_TRACE_VERTS"); tv && n >= std::strtoull(tv, nullptr, 10) && n <= (std::strchr(tv, ',') ? std::strtoull(std::strchr(tv, ',') + 1, nullptr, 10) : ~0ull)) {
        std::fprintf(stderr, "[gs-vert] f%llu #%llu", static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(n));
        for (int i = 0; i < needed; ++i) {
            const Vertex &v = s.queue[i];
            std::fprintf(stderr, " | %.3f %.3f %u %.5f %.5f %.5f", (static_cast<int>(v.x) - ofx) / 16.0, (static_cast<int>(v.y) - ofy) / 16.0, v.z, v.s, v.t, v.q);
        }
        std::fprintf(stderr, "\n");
    }
    std::string state = registers(s, attr);
    {
        char tail[80];
        std::snprintf(tail, sizeof tail, "| ofs %.4g,%.4g | path %d | vu1pc %X ", ofx / 16.0, ofy / 16.0, g_path, ps2::vu::g_trace_vu1_pc);
        state += tail;
    }
    if (g_count && state == g_state && n == g_first + g_count) {
        ++g_count;
        g_x0 = std::min(g_x0, x0), g_y0 = std::min(g_y0, y0), g_x1 = std::max(g_x1, x1), g_y1 = std::max(g_y1, y1);
    } else {
        flush();
        g_state.swap(state);
        g_first = n, g_count = 1, g_line_frame = g_frame;
        g_x0 = x0, g_y0 = y0, g_x1 = x1, g_y1 = y1;
        g_vertices.clear();
        for (int i = 0; i < needed; ++i) {
            const Vertex &v = s.queue[i];
            char text[192];
            std::snprintf(text, sizeof text, "v%d %.4g,%.4g z %X rgba %02X%02X%02X%02X stq %.4g,%.4g,%.4g uv %.4g,%.4g ", i, (static_cast<int>(v.x) - ofx) / 16.0,
                          (static_cast<int>(v.y) - ofy) / 16.0, v.z, v.r, v.g, v.b, v.a, v.s, v.t, v.q, v.u / 16.0, v.v / 16.0);
            g_vertices += text;
        }
    }
    return show;
}

void transfer(const State &s, std::uint64_t dir) {
    if (!traced(g_frame) || snapshot::speculating()) [[likely]] return;
    flush();
    const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
    const std::uint64_t b = s.bitbltbuf;
    std::fprintf(stderr, "[gs-xfer] f%llu after #%llu dir %llu | src bp %llX bw %llu psm %02llX at %llu,%llu | dst bp %llX bw %llu psm %02llX at %llu,%llu | %llux%llu\n",
                 u(g_frame), u(g_number), u(dir & 3u), u(b & 0x3FFFu), u((b >> 16) & 0x3Fu), u((b >> 24) & 0x3Fu), u(s.trxpos & 0x7FFu), u((s.trxpos >> 16) & 0x7FFu),
                 u((b >> 32) & 0x3FFFu), u((b >> 48) & 0x3Fu), u((b >> 56) & 0x3Fu), u((s.trxpos >> 32) & 0x7FFu), u((s.trxpos >> 48) & 0x7FFu), u(s.trxreg & 0xFFFu),
                 u((s.trxreg >> 32) & 0xFFFu));
}

}

[[gnu::always_inline]] static inline void kick(bool draw) {
    State &s = g_state;
    const std::uint32_t prim = static_cast<std::uint32_t>(s.prim) & 7u;
    const int needed = prim == 0 ? 1 : (prim == 1 || prim == 2 || prim == 6) ? 2 : prim == 7 ? 1 : 3;
    if (s.count < needed) return;
    if (draw) {
        if (!trace::any() || trace::draw(s, needed)) {
            if (cpu_raster()) raster::draw(s, s.queue, needed);
#ifdef PS2_GPU
            if (gpu_on()) gpu::draw(s, s.queue, needed);
#endif
        }
        ++g_primitives;
    }
    switch (prim) {
    case 2:
        s.queue[0] = s.queue[1];
        s.count = 1;
        break;
    case 4:
        s.queue[0] = s.queue[1];
        s.queue[1] = s.queue[2];
        s.count = 2;
        break;
    case 5:
        s.queue[1] = s.queue[2];
        s.count = 2;
        break;
    default:
        s.count = 0;
        break;
    }
}

[[gnu::always_inline]] static inline void vertex(std::uint32_t x, std::uint32_t y, std::uint32_t z, std::uint8_t f, bool draw) {
    State &s = g_state;
    if (s.count >= 3) s.count = 2;
    Vertex &v = s.queue[s.count++];
    v.x = x;
    v.y = y;
    v.z = z;
    v.f = f;
    v.r = static_cast<std::uint8_t>(s.rgbaq);
    v.g = static_cast<std::uint8_t>(s.rgbaq >> 8);
    v.b = static_cast<std::uint8_t>(s.rgbaq >> 16);
    v.a = static_cast<std::uint8_t>(s.rgbaq >> 24);
    std::uint32_t qbits = static_cast<std::uint32_t>(s.rgbaq >> 32), sbits = static_cast<std::uint32_t>(s.st), tbits = static_cast<std::uint32_t>(s.st >> 32);
    std::memcpy(&v.q, &qbits, 4);
    std::memcpy(&v.s, &sbits, 4);
    std::memcpy(&v.t, &tbits, 4);
    v.u = static_cast<std::uint32_t>(s.uv) & 0x3FFFu;
    v.v = static_cast<std::uint32_t>(s.uv >> 16) & 0x3FFFu;
    kick(draw);
}

static const char *gsseq() {
    static const char *const value = std::getenv("PS2_TRACE_GSSEQ");
    return value;
}

void write(std::uint32_t reg, std::uint64_t value) {
    State &s = g_state;
    ++g_writes[reg & 127u];
    constexpr std::uint64_t kVertexRegs = (1ull << 0x01) | (1ull << 0x02) | (1ull << 0x03) | (1ull << 0x04) | (1ull << 0x05) | (1ull << 0x0A) | (1ull << 0x0C) | (1ull << 0x0D);
    if (reg >= 64 || !((kVertexRegs >> reg) & 1u)) ++g_setup_generation;
    if (gsseq() && !snapshot::speculating()) [[unlikely]] {
        static std::uint64_t n = 0, start = std::strtoull(gsseq(), nullptr, 10);
        if (++n >= start && n < start + 100000) std::fprintf(stderr, "[gs] w %02X %016llX\n", reg, static_cast<unsigned long long>(value));
    }
    if (reg >= 0x50 && reg <= 0x53 && !queue::active()) note_transfer(reg, value);
    switch (reg) {
    case 0x00:
        s.prim = value;
        s.count = 0;
        break;
    case 0x01: s.rgbaq = value; break;
    case 0x02: s.st = value; break;
    case 0x03: s.uv = value; break;
    case 0x04: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32) & 0xFFFFFFu, static_cast<std::uint8_t>(value >> 56), true); break;
    case 0x05: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32), static_cast<std::uint8_t>(s.fog >> 56), true); break;
    case 0x06: case 0x07:
        s.ctx[reg - 6].tex0 = value;
        load_clut(value);
        break;
    case 0x08: case 0x09: s.ctx[reg - 8].clamp = value; break;
    case 0x0A: s.fog = value; break;
    case 0x0C: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32) & 0xFFFFFFu, static_cast<std::uint8_t>(value >> 56), false); break;
    case 0x0D: vertex(static_cast<std::uint32_t>(value) & 0xFFFFu, static_cast<std::uint32_t>(value >> 16) & 0xFFFFu,
                      static_cast<std::uint32_t>(value >> 32), static_cast<std::uint8_t>(s.fog >> 56), false); break;
    case 0x14: case 0x15: s.ctx[reg - 0x14].tex1 = value; break;
    case 0x16: case 0x17: {
        Context &c = s.ctx[reg - 0x16];
        const std::uint64_t mask = 0xFFFFFFE0'03F00000ull;
        c.tex0 = (c.tex0 & ~mask) | (value & mask);
        load_clut(c.tex0);
        break;
    }
    case 0x18: case 0x19:
        s.ctx[reg - 0x18].xyoffset = value;
        if (trace::any()) [[unlikely]] trace::offset_set(static_cast<int>(reg - 0x18), value);
        break;
    case 0x1A: s.prmodecont = value; break;
    case 0x1B: s.prmode = value; break;
    case 0x1C: s.texclut = value; break;
    case 0x22: s.scanmsk = value; break;
    case 0x34: case 0x35: s.ctx[reg - 0x34].miptbp1 = value; break;
    case 0x36: case 0x37: s.ctx[reg - 0x36].miptbp2 = value; break;
    case 0x3B: s.texa = value; break;
    case 0x3D: s.fogcol = value; break;
    case 0x3F:
#ifdef PS2_GPU
        if (gpu_on()) gpu::texflush();
#endif
        break;
    case 0x40: case 0x41: s.ctx[reg - 0x40].scissor = value; break;
    case 0x42: case 0x43: s.ctx[reg - 0x42].alpha = value; break;
    case 0x44: s.dimx = value; break;
    case 0x45: s.dthe = value; break;
    case 0x46: s.colclamp = value; break;
    case 0x47: case 0x48: s.ctx[reg - 0x47].test = value; break;
    case 0x49: s.pabe = value; break;
    case 0x4A: case 0x4B: s.ctx[reg - 0x4A].fba = value; break;
    case 0x4C: case 0x4D:
        s.ctx[reg - 0x4C].frame = value;
        if (!queue::active() && !g_path1_drawing) frame_set(trace::g_path, value);
        break;
    case 0x4E: case 0x4F: s.ctx[reg - 0x4E].zbuf = value; break;
    case 0x50: s.bitbltbuf = value; break;
    case 0x51: s.trxpos = value; break;
    case 0x52: s.trxreg = value; break;
    case 0x53:
        if (trace_display()) {
            std::fprintf(stderr, "[gs] trx dir %llu buf 0x%016llX pos 0x%016llX reg 0x%016llX\n", static_cast<unsigned long long>(value & 3u),
                         static_cast<unsigned long long>(s.bitbltbuf), static_cast<unsigned long long>(s.trxpos), static_cast<unsigned long long>(s.trxreg));
        }
        trace::transfer(s, value);
        s.trxdir = value;
        g_transfer = Transfer{};
        g_carried = 0;
#ifdef PS2_GPU
        if (gpu_on()) {
            if ((value & 3u) == 0) gpu::image_begin(s);
            else if ((value & 3u) == 2) gpu::local_copy(s);
            else if ((value & 3u) == 1 && !cpu_raster()) download_source(s);
        }
#endif
        if ((value & 3u) == 0) g_transfer.active = true;
        else if ((value & 3u) == 2) { if (cpu_raster()) local_copy(); }
        else if ((value & 3u) == 1) g_transfer.active = true;
        break;
    case 0x54:
        feed_image(reinterpret_cast<const std::uint8_t *>(&value), 8);
        break;
    case 0x60: case 0x61: case 0x62:
        if (!queue::active() && !g_path1_drawing) signal(reg, value);
        break;
    default:
        break;
    }
}

static bool trace_finish() {
    static const bool on = !ps2::os::env("PS2_TRACE_FINISH").empty();
    return on && !snapshot::speculating();
}

void raise_finish() {
    if (trace_finish()) std::fprintf(stderr, "[gs] FINISH event f%llu csr %llX imr %llX pending %u\n", static_cast<unsigned long long>(frame_count()),
                                     static_cast<unsigned long long>(g_csr), static_cast<unsigned long long>(g_imr), g_finish_pending);
    if (g_csr & 2u) ++g_finish_pending;
    else raise(2);
    if (g_finish_queued) {
        --g_finish_queued;
        schedule(hw::kEventGsFinish, now() + kFinishDelay, raise_finish);
    }
}

void path1_drawing(bool on) { g_path1_drawing = on; }

bool path1_may_interrupt() { return (g_imr & 0x300u) != 0x300u; }

void signal(std::uint32_t reg, std::uint64_t value) {
    const std::uint32_t mask = static_cast<std::uint32_t>(value >> 32), id = static_cast<std::uint32_t>(value);
    switch (reg) {
    case 0x60:
        g_siglblid = (g_siglblid & ~static_cast<std::uint64_t>(mask)) | (id & mask);
        raise(1);
        break;
    case 0x61:
        if (!snapshot::speculating()) queue::note_finish();
        if (scheduled_at(hw::kEventGsFinish) != UINT64_MAX) {
            ++g_finish_queued;
            if (trace_finish()) std::fprintf(stderr, "[gs] FINISH write f%llu queued behind an earlier one (%u waiting)\n",
                                             static_cast<unsigned long long>(frame_count()), g_finish_queued);
        } else schedule(hw::kEventGsFinish, now() + kFinishDelay, raise_finish);
        break;
    case 0x62: {
        const std::uint64_t label = (g_siglblid >> 32 & ~static_cast<std::uint64_t>(mask)) | (id & mask);
        g_siglblid = (g_siglblid & 0xFFFFFFFFull) | (label << 32);
        break;
    }
    default: break;
    }
}

void frame_set(int path, std::uint64_t value) {
    if (!pace::into_shown(value, g_pmode, g_dispfb[0], g_dispfb[1])) return;
    if (trace_display())
        std::fprintf(stderr, "[gs] frame 0x%llX into the shown buffer (path %d) f%llu\n", static_cast<unsigned long long>(value), path,
                     static_cast<unsigned long long>(frame_count()));
    kernel::pace_copy();
}

static void write_packed_generic(std::uint32_t reg, const Reg128 &q);

[[gnu::always_inline]] static inline void packed_one(std::uint32_t reg, const Reg128 &q) {
    State &s = g_state;
    switch (reg) {
    case 0x1: {
        std::uint32_t qbits;
        std::memcpy(&qbits, &s.q, 4);
        s.rgbaq = (q.w[0] & 0xFFu) | ((q.w[1] & 0xFFu) << 8) | ((q.w[2] & 0xFFu) << 16) | ((q.w[3] & 0xFFu) << 24) |
                  (static_cast<std::uint64_t>(qbits) << 32);
        break;
    }
    case 0x2:
        s.st = q.d[0];
        std::memcpy(&s.q, &q.w[2], 4);
        break;
    case 0x3: s.uv = (q.w[0] & 0x3FFFu) | ((q.w[1] & 0x3FFFu) << 16); break;
    case 0x4: {
        const bool adc = (q.d[1] >> 47) & 1u;
        ++g_writes[adc ? 0x0C : 0x04];
        vertex(q.w[0] & 0xFFFFu, q.w[1] & 0xFFFFu, (q.w[2] >> 4) & 0xFFFFFFu, static_cast<std::uint8_t>((q.w[3] >> 4) & 0xFFu), !adc);
        break;
    }
    case 0x5: {
        const bool adc = (q.d[1] >> 47) & 1u;
        ++g_writes[adc ? 0x0D : 0x05];
        vertex(q.w[0] & 0xFFFFu, q.w[1] & 0xFFFFu, q.w[2], static_cast<std::uint8_t>(s.fog >> 56), !adc);
        break;
    }
    default: write_packed_generic(reg, q); break;
    }
}

void write_packed(std::uint32_t reg, const Reg128 &q) {
    if (gsseq()) [[unlikely]] {
        write_packed_generic(reg, q);
        return;
    }
    packed_one(reg, q);
}

template <bool Xyzf>
[[gnu::always_inline]] static inline std::uint32_t packed_run_st_rgbaq_xyz(const std::uint8_t *data, std::uint32_t count) {
    State &s = g_state;
    const std::uint32_t triplets = count / 3u;
    const std::uint8_t *p = data;
    const std::uint32_t prim = static_cast<std::uint32_t>(s.prim) & 7u;
    const std::uint32_t uv_u = static_cast<std::uint32_t>(s.uv) & 0x3FFFu;
    const std::uint32_t uv_v = static_cast<std::uint32_t>(s.uv >> 16) & 0x3FFFu;
    const std::uint8_t fixed_fog = static_cast<std::uint8_t>(s.fog >> 56);
#ifdef PS2_GPU
    if (prim == 4u && gpu_on() && !cpu_raster() && !trace::any()) [[likely]] {
        static_assert(offsetof(Vertex, g) == offsetof(Vertex, r) + 1 && offsetof(Vertex, b) == offsetof(Vertex, r) + 2 &&
                      offsetof(Vertex, a) == offsetof(Vertex, r) + 3);
        constexpr std::uint32_t kChunk = 64u;
        Vertex strip[kChunk + 2u];
        std::uint32_t n = static_cast<std::uint32_t>(std::min(s.count, 2));
        for (std::uint32_t i = 0; i < n; ++i) strip[i] = s.queue[i];
        std::uint64_t draw_mask = 0;
        std::uint64_t w_draw = 0, w_adc = 0, prims_drawn = 0;
        std::uint64_t last_st = 0;
        std::uint32_t last_qbits = 0, last_rgba = 0;
        for (std::uint32_t t = 0; t < triplets; ++t, p += 48) {
            if (t + 4u < triplets) __builtin_prefetch(p + 192, 0, 1);
            if (n == kChunk + 2u) [[unlikely]] {
                if (draw_mask) gpu::draw_strip(s, strip, static_cast<int>(n), draw_mask);
                draw_mask = 0;
                strip[0] = strip[kChunk];
                strip[1] = strip[kChunk + 1u];
                n = 2u;
            }
            Reg128 q0, q1, q2;
            std::memcpy(&q0, p, 16);
            std::memcpy(&q1, p + 16, 16);
            std::memcpy(&q2, p + 32, 16);
            last_st = q0.d[0];
            last_qbits = q0.w[2];
            last_rgba = (q1.w[0] & 0xFFu) | ((q1.w[1] & 0xFFu) << 8) | ((q1.w[2] & 0xFFu) << 16) | ((q1.w[3] & 0xFFu) << 24);
            const bool adc = (q2.d[1] >> 47) & 1u;
            if (adc) ++w_adc; else ++w_draw;
            Vertex &v = strip[n++];
            v.x = q2.w[0] & 0xFFFFu;
            v.y = q2.w[1] & 0xFFFFu;
            v.z = Xyzf ? ((q2.w[2] >> 4) & 0xFFFFFFu) : q2.w[2];
            v.f = Xyzf ? static_cast<std::uint8_t>((q2.w[3] >> 4) & 0xFFu) : fixed_fog;
            std::memcpy(&v.r, &last_rgba, 4);
            const std::uint32_t sbits = static_cast<std::uint32_t>(last_st), tbits = static_cast<std::uint32_t>(last_st >> 32);
            std::memcpy(&v.q, &last_qbits, 4);
            std::memcpy(&v.s, &sbits, 4);
            std::memcpy(&v.t, &tbits, 4);
            v.u = uv_u;
            v.v = uv_v;
            if (n >= 3u && !adc) {
                draw_mask |= 1ull << (n - 3u);
                ++prims_drawn;
            }
        }
        if (draw_mask) gpu::draw_strip(s, strip, static_cast<int>(n), draw_mask);
        s.st = last_st;
        std::memcpy(&s.q, &last_qbits, 4);
        s.rgbaq = static_cast<std::uint64_t>(last_rgba) | (static_cast<std::uint64_t>(last_qbits) << 32);
        g_writes[Xyzf ? 0x04 : 0x05] += w_draw;
        g_writes[Xyzf ? 0x0C : 0x0D] += w_adc;
        g_primitives += prims_drawn;
        const auto keep = [&s](int slot, const Vertex &from) { std::memcpy(&s.queue[slot], &from, offsetof(Vertex, f) + sizeof from.f); };
        if (n >= 2u) {
            keep(0, strip[n - 2u]);
            keep(1, strip[n - 1u]);
            if (n >= 3u) keep(2, strip[n - 1u]);
            s.count = 2;
        } else {
            for (std::uint32_t i = 0; i < n; ++i) keep(static_cast<int>(i), strip[i]);
            s.count = static_cast<int>(n);
        }
        return triplets * 3u;
    }
#endif
    for (std::uint32_t t = 0; t < triplets; ++t, p += 48) {
        if (t + 4u < triplets) __builtin_prefetch(p + 192, 0, 1);
        Reg128 q0, q1, q2;
        std::memcpy(&q0, p, 16);
        std::memcpy(&q1, p + 16, 16);
        std::memcpy(&q2, p + 32, 16);
        const std::uint64_t st = q0.d[0];
        const std::uint32_t qbits = q0.w[2];
        s.st = st;
        std::memcpy(&s.q, &qbits, 4);
        const std::uint32_t rgba = (q1.w[0] & 0xFFu) | ((q1.w[1] & 0xFFu) << 8) | ((q1.w[2] & 0xFFu) << 16) | ((q1.w[3] & 0xFFu) << 24);
        s.rgbaq = static_cast<std::uint64_t>(rgba) | (static_cast<std::uint64_t>(qbits) << 32);
        const bool adc = (q2.d[1] >> 47) & 1u;
        ++g_writes[Xyzf ? (adc ? 0x0C : 0x04) : (adc ? 0x0D : 0x05)];
        if (s.count >= 3) s.count = 2;
        Vertex &v = s.queue[s.count++];
        v.x = q2.w[0] & 0xFFFFu;
        v.y = q2.w[1] & 0xFFFFu;
        v.z = Xyzf ? ((q2.w[2] >> 4) & 0xFFFFFFu) : q2.w[2];
        v.f = Xyzf ? static_cast<std::uint8_t>((q2.w[3] >> 4) & 0xFFu) : fixed_fog;
        std::memcpy(&v.r, &rgba, 4);
        const std::uint32_t sbits = static_cast<std::uint32_t>(st), tbits = static_cast<std::uint32_t>(st >> 32);
        std::memcpy(&v.q, &qbits, 4);
        std::memcpy(&v.s, &sbits, 4);
        std::memcpy(&v.t, &tbits, 4);
        v.u = uv_u;
        v.v = uv_v;
        kick(!adc);
    }
    return triplets * 3u;
}

void write_packed_run(const std::uint8_t *data, std::uint32_t count, std::uint64_t regs, std::uint32_t nreg, std::uint32_t reg) {
    if (gsseq()) [[unlikely]] {
        for (std::uint32_t k = 0; k < count; ++k) {
            Reg128 q;
            std::memcpy(&q, data + static_cast<std::size_t>(k) * 16, 16);
            const std::uint32_t r = static_cast<std::uint32_t>(regs >> (reg * 4)) & 0xFu;
            write_packed_generic(r, q);
            if (++reg >= nreg) reg = 0;
        }
        return;
    }
    std::uint32_t k = 0;
    if (nreg == 3 && reg == 0 && count >= 3) {
        const std::uint32_t pat = static_cast<std::uint32_t>(regs) & 0xFFFu;
        if (pat == 0x412u) k = packed_run_st_rgbaq_xyz<true>(data, count);
        else if (pat == 0x512u) k = packed_run_st_rgbaq_xyz<false>(data, count);
    }
    for (; k < count; ++k) {
        Reg128 q;
        std::memcpy(&q, data + static_cast<std::size_t>(k) * 16, 16);
        const std::uint32_t r = static_cast<std::uint32_t>(regs >> (reg * 4)) & 0xFu;
        packed_one(r, q);
        if (++reg >= nreg) reg = 0;
    }
}

static void write_packed_generic(std::uint32_t reg, const Reg128 &q) {
    State &s = g_state;
    static const char *const seq = std::getenv("PS2_TRACE_GSSEQ");
    if (seq && !snapshot::speculating()) [[unlikely]] {
        static std::uint64_t n = 0, start = std::strtoull(seq, nullptr, 10);
        if (++n >= start && n < start + 100000) std::fprintf(stderr, "[gs] w %02X %016llX\n", reg, static_cast<unsigned long long>(q.d[0]));
    }
    switch (reg) {
    case 0x0: write(0x00, q.d[0] & 0x7FFu); break;
    case 0x1: {
        std::uint32_t qbits;
        std::memcpy(&qbits, &s.q, 4);
        s.rgbaq = (q.w[0] & 0xFFu) | ((q.w[1] & 0xFFu) << 8) | ((q.w[2] & 0xFFu) << 16) | ((q.w[3] & 0xFFu) << 24) |
                  (static_cast<std::uint64_t>(qbits) << 32);
        break;
    }
    case 0x2:
        s.st = q.d[0];
        std::memcpy(&s.q, &q.w[2], 4);
        break;
    case 0x3: s.uv = (q.w[0] & 0x3FFFu) | ((q.w[1] & 0x3FFFu) << 16); break;
    case 0x4: {
        const std::uint64_t v = (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) |
                                (static_cast<std::uint64_t>((q.w[2] >> 4) & 0xFFFFFFu) << 32) |
                                (static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56);
        write(((q.d[1] >> 47) & 1u) ? 0x0C : 0x04, v);
        break;
    }
    case 0x5: {
        const std::uint64_t v = (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) | (static_cast<std::uint64_t>(q.w[2]) << 32);
        write(((q.d[1] >> 47) & 1u) ? 0x0D : 0x05, v);
        break;
    }
    case 0xA: s.fog = static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56; break;
    case 0xC: write(0x0C, (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) |
                              (static_cast<std::uint64_t>((q.w[2] >> 4) & 0xFFFFFFu) << 32) |
                              (static_cast<std::uint64_t>((q.w[3] >> 4) & 0xFFu) << 56)); break;
    case 0xD: write(0x0D, (q.w[0] & 0xFFFFu) | (static_cast<std::uint64_t>(q.w[1] & 0xFFFFu) << 16) | (static_cast<std::uint64_t>(q.w[2]) << 32)); break;
    case 0xE: write(static_cast<std::uint32_t>(q.d[1] & 0xFFu), q.d[0]); break;
    case 0xF: break;
    default: write(reg, q.d[0]); break;
    }
}

void write_image(const std::uint8_t *data, std::uint32_t qwords) { feed_image(data, static_cast<std::size_t>(qwords) * 16); }

std::atomic<std::uint32_t> g_downloads{0};

namespace {
namespace trip {
#ifdef PS2_GPU
constexpr std::uint32_t kSlots = gpu::kTripSlots;

bool enabled() {
    if (g_options.run_ahead || g_options.netplay_enabled) return false;
    static const bool on = [] {
        const char *v = std::getenv("PS2_DEPTH_TRIP");
        if (!v || !*v) {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
            return true;
#else
            return false;
#endif
        }
        return std::atoi(v) != 0;
    }();
    return on;
}

bool supported() {
    const Backend *b = g_backend.load();
    return b ? b->trip_save != nullptr : gpu::trip_supported();
}

bool log_on() {
    static const bool on = [] {
        const char *v = std::getenv("PS2_DEPTH_TRIP_LOG");
        return v && std::atoi(v) != 0;
    }();
    return on;
}

bool shape(std::uint64_t buf, std::uint64_t pos, std::uint64_t reg, std::uint32_t &first, std::uint32_t &bytes) {
    const std::uint32_t sbp = static_cast<std::uint32_t>(buf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(buf >> 16) & 0x3Fu;
    const std::uint32_t spsm = static_cast<std::uint32_t>(buf >> 24) & 0x3Fu;
    const std::uint32_t ssax = static_cast<std::uint32_t>(pos) & 0x7FFu, ssay = static_cast<std::uint32_t>(pos >> 16) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    if (spsm != PSMZ32 && spsm != PSMZ16 && spsm != PSMZ16S) return false;
    const std::uint32_t ph = spsm == PSMZ32 ? 32u : 64u;
    if (!sbw || sbp % 32u || ssax || rrw != sbw * 64u || rrw > 2048 || !rrh || ssay % ph || rrh % ph || ssay + rrh > 2048) return false;
    const std::uint64_t at = static_cast<std::uint64_t>(sbp) * 256 + static_cast<std::uint64_t>(ssay / ph) * sbw * 8192;
    const std::uint64_t size = static_cast<std::uint64_t>(rrh / ph) * sbw * 8192;
    if (at + size > kMemorySize) return false;
    first = static_cast<std::uint32_t>(at);
    bytes = static_cast<std::uint32_t>(size);
    return true;
}

void decode_rect(std::uint64_t buf, std::uint64_t pos, std::uint64_t reg, std::uint8_t *out, std::uint32_t bytes) {
    const std::uint32_t sbp = static_cast<std::uint32_t>(buf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(buf >> 16) & 0x3Fu;
    const std::uint32_t spsm = static_cast<std::uint32_t>(buf >> 24) & 0x3Fu;
    const std::uint32_t ssax = static_cast<std::uint32_t>(pos) & 0x7FFu, ssay = static_cast<std::uint32_t>(pos >> 16) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu;
    const std::uint32_t step = bits_per_pixel(spsm) / 8;
    for (std::uint32_t i = 0; (i + 1) * step <= bytes; ++i) {
        const std::uint32_t v = read_pixel(spsm, sbp, sbw, (ssax + i % rrw) & 0x7FFu, (ssay + i / rrw) & 0x7FFu);
        std::memcpy(out + static_cast<std::size_t>(i) * step, &v, step);
    }
}

struct Payload {
    std::uint64_t buf, pos, reg;
    std::uint32_t slot, id;
};

struct Slot {
    std::uint32_t id = 0;
    bool saved = false, have_real = false;
    std::uint64_t buf = 0, pos = 0, reg = 0;
    std::uint32_t first = 0, bytes = 0;
    std::vector<std::uint8_t> real;
    std::atomic<std::uint32_t> wanted{0}, ready{0};
};
Slot g_slots[kSlots];
std::atomic<std::uint32_t> g_wants{0};
std::uint32_t g_served = 0;

constexpr std::uint32_t kFree = 0, kArmed = 1, kResolving = 2;
struct Armed {
    std::atomic<std::uint32_t> state{kFree}, id{0};
    std::atomic<std::uint8_t *> lo{nullptr}, hi{nullptr};
    std::uint8_t *page_lo = nullptr, *page_hi = nullptr;
    std::atomic<std::uint32_t> freed{0};
};
std::recursive_mutex g_mutex;
Armed g_armed[kSlots];
std::atomic<std::uint32_t> g_armed_count{0};
std::uint32_t g_next_id = 0;

struct Counts {
    std::atomic<std::uint32_t> kept{0}, restored{0}, uploaded{0}, resolved{0}, touches{0};
} g_counts;

bool log_every() {
    static const bool on = [] {
        const char *v = std::getenv("PS2_DEPTH_TRIP_LOG");
        return v && std::atoi(v) >= 2;
    }();
    return on;
}

void report() {
    if (!log_on()) return;
    static std::atomic<std::uint32_t> last{0};
    const std::uint32_t kept = g_counts.kept.load();
    if (kept - last.load() < 300 && kept != 1 && !log_every()) return;
    last = kept;
    std::fprintf(stderr, "[depth-trip] frame %llu: %u depth downloads not waited for, %u uploads put back from the copy, %u uploads from its bytes, %u times the game touched them first (%u guard stops)\n",
                 static_cast<unsigned long long>(frame_count()), kept, g_counts.restored.load(), g_counts.uploaded.load(), g_counts.resolved.load(), g_counts.touches.load());
}

void decode(std::uint32_t k) {
    Slot &s = g_slots[k];
    if (const Backend *b = backend()) {
        s.real.assign(s.bytes, 0);
        if (!b->trip_read(k, s.real.data(), s.bytes)) std::fprintf(stderr, "[depth-trip] the renderer lost its copy of a depth download\n");
        s.have_real = true;
        return;
    }
    std::vector<std::uint8_t> pages(s.bytes), keep(g_memory + s.first, g_memory + s.first + s.bytes);
    gpu::trip_read(k, s.bytes, pages.data());
    std::memcpy(g_memory + s.first, pages.data(), s.bytes);
    s.real.assign(s.bytes, 0);
    decode_rect(s.buf, s.pos, s.reg, s.real.data(), s.bytes);
    std::memcpy(g_memory + s.first, keep.data(), s.bytes);
    s.have_real = true;
}

void serve(std::uint32_t k) {
    Slot &s = g_slots[k];
    const std::uint32_t want = s.wanted.load(std::memory_order_acquire);
    if (!want || want != s.id || s.ready.load(std::memory_order_acquire) == want || !(s.saved || s.have_real)) return;
    if (!s.have_real) decode(k);
    s.ready.store(want, std::memory_order_release);
    queue::notify(s.ready);
}

void serve_all() {
    const std::uint32_t w = g_wants.load(std::memory_order_acquire);
    if (w == g_served) return;
    g_served = w;
    for (std::uint32_t k = 0; k < kSlots; ++k) serve(k);
}

void on_download(const Payload &p, std::uint32_t qwords) {
    Slot &s = g_slots[p.slot % kSlots];
    s.id = p.id;
    s.saved = s.have_real = false;
    s.buf = p.buf, s.pos = p.pos, s.reg = p.reg;
    if (!shape(p.buf, p.pos, p.reg, s.first, s.bytes)) s.bytes = qwords * 16;
    const Backend *b = backend();
    const bool same = !b && g_transfer.active && (g_state.trxdir & 3u) == 1 && g_state.bitbltbuf == p.buf && g_state.trxpos == p.pos && g_state.trxreg == p.reg &&
                      g_transfer.x == 0 && g_transfer.y == 0 && s.bytes == qwords * 16;
    if (b && s.bytes == qwords * 16 && b->trip_save(p.slot % kSlots, p.buf, p.pos, p.reg, s.bytes)) {
        s.saved = true;
    } else if (same && gpu_on() && !cpu_raster() && gpu::trip_supported()) {
        g_transfer_stale = false;
        gpu::trip_save(p.slot % kSlots, s.first, s.bytes);
        s.saved = true;
        g_transfer.active = false;
    } else {
        exact_download();
        s.real.assign(static_cast<std::size_t>(qwords) * 16, 0);
        render_read_image(s.real.data(), qwords);
        s.have_real = true;
    }
    serve(p.slot % kSlots);
}

std::vector<std::uint8_t> fetch(std::uint32_t k, std::uint32_t id) {
    Slot &s = g_slots[k];
    if (queue::role() == queue::Role::Render) {
        if (s.id == id && (s.saved || s.have_real)) {
            if (!s.have_real) decode(k);
            return s.real;
        }
        std::fprintf(stderr, "[depth-trip] the drawing thread touched a download it has not reached yet\n");
        return {};
    }
    if (queue::role() == queue::Role::Vu) queue::outbox().flush();
    s.wanted.store(id, std::memory_order_release);
    g_wants.fetch_add(1, std::memory_order_acq_rel);
    queue::render().wake();
    for (std::uint32_t r = s.ready.load(std::memory_order_acquire); r != id; r = s.ready.load(std::memory_order_acquire)) queue::wait(s.ready, r, queue::Wait::Download);
    return s.real;
}

bool share_pages(const Armed &a, const Armed &b) { return a.page_lo < b.page_hi && b.page_lo < a.page_hi; }

template <class Pick>
void resolve(Pick pick) {
    for (;;) {
        std::uint32_t mine[kSlots], ids[kSlots], n = 0, theirs = kSlots, seen = 0;
        {
            std::lock_guard lock(g_mutex);
            bool in[kSlots] = {};
            for (std::uint32_t k = 0; k < kSlots; ++k) in[k] = g_armed[k].state.load() != kFree && pick(g_armed[k]);
            for (bool grew = true; grew;) {
                grew = false;
                for (std::uint32_t k = 0; k < kSlots; ++k) {
                    if (in[k] || g_armed[k].state.load() == kFree) continue;
                    for (std::uint32_t j = 0; j < kSlots && !in[k]; ++j) in[k] = in[j] && share_pages(g_armed[j], g_armed[k]);
                    grew = grew || in[k];
                }
            }
            for (std::uint32_t k = 0; k < kSlots && theirs == kSlots; ++k)
                if (in[k] && g_armed[k].state.load() == kResolving) {
                    theirs = k;
                    seen = g_armed[k].freed.load();
                }
            for (std::uint32_t k = 0; k < kSlots && theirs == kSlots; ++k) {
                Armed &a = g_armed[k];
                if (!in[k]) continue;
                a.state.store(kResolving);
                ids[n] = a.id.load();
                mine[n++] = k;
            }
        }
        if (!n && theirs == kSlots) return;
        if (n) {
            std::vector<std::uint8_t> real[kSlots];
            for (std::uint32_t i = 0; i < n; ++i) real[i] = fetch(mine[i], ids[i]);
            std::lock_guard lock(g_mutex);
            for (std::uint32_t i = 0; i < n; ++i) {
                const Armed &a = g_armed[mine[i]];
                queue::guard(a.page_lo, static_cast<std::size_t>(a.page_hi - a.page_lo), false);
            }
            for (std::uint32_t i = 0; i < n; ++i) {
                Armed &a = g_armed[mine[i]];
                std::uint8_t *lo = a.lo.load(), *hi = a.hi.load();
                if (real[i].size() == static_cast<std::size_t>(hi - lo)) std::memcpy(lo, real[i].data(), real[i].size());
                a.state.store(kFree);
                g_armed_count.fetch_sub(1);
                g_counts.resolved.fetch_add(1);
                a.freed.fetch_add(1);
                queue::notify(a.freed);
            }
        } else {
            if (queue::role() == queue::Role::Vu) queue::outbox().flush();
            Armed &a = g_armed[theirs];
            for (std::uint32_t f = a.freed.load(); f == seen; f = a.freed.load()) queue::wait(a.freed, f, queue::Wait::Download);
        }
        report();
    }
}

std::uint8_t *page_down(std::uint8_t *p) { return reinterpret_cast<std::uint8_t *>(reinterpret_cast<std::uintptr_t>(p) & ~(queue::guard_page() - 1)); }
std::uint8_t *page_up(std::uint8_t *p) { return page_down(p + queue::guard_page() - 1); }

bool on_fault(std::uintptr_t address) {
    const std::uintptr_t ram = reinterpret_cast<std::uintptr_t>(g_ram);
    if (address < ram || address >= ram + kRamSize) return false;
    g_counts.touches.fetch_add(1);
    const auto covers = [&](const Armed &a) { return address >= reinterpret_cast<std::uintptr_t>(a.page_lo) && address < reinterpret_cast<std::uintptr_t>(a.page_hi); };
    for (;;) {
        resolve(covers);
        std::lock_guard lock(g_mutex);
        bool held = false;
        for (const Armed &a : g_armed) held = held || (a.state.load() != kFree && covers(a));
        if (held) continue;
        queue::guard(page_down(reinterpret_cast<std::uint8_t *>(address)), queue::guard_page(), false);
        return true;
    }
}

void touch(const std::uint8_t *data, std::size_t bytes) {
    if (!g_armed_count.load(std::memory_order_acquire)) return;
    resolve([&](const Armed &a) { return a.page_lo < data + bytes && data < a.page_hi; });
}

bool arm(const DownloadKey &key, std::uint8_t *data, std::uint32_t qwords) {
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    std::uint32_t first = 0, size = 0;
    if (!enabled() || key.offset || !shape(key.buf, key.pos, key.reg, first, size) || size != bytes || !supported()) return false;
    std::uint8_t *lo = data, *hi = data + bytes, *page_lo = page_down(lo), *page_hi = page_up(hi);
    if (page_lo < g_ram || page_hi > g_ram + kRamSize) return false;
    static const bool handler = (queue::on_guard_fault(on_fault), true);
    (void)handler;
    const auto meets = [&](const Armed &a) { return a.page_lo < page_hi && page_lo < a.page_hi; };
    const auto same = [&](const Armed &a) { return a.state.load() == kArmed && a.lo.load() == lo && a.hi.load() == hi; };
    const auto in_way = [&](const Armed &a) {
        return meets(a) && !same(a) && ((a.lo.load() < hi && lo < a.hi.load()) || a.state.load() == kResolving);
    };
    for (bool full = false;;) {
        resolve([&](const Armed &a) { return full || in_way(a); });
        std::lock_guard lock(g_mutex);
        std::uint32_t slot = kSlots;
        bool busy = false;
        for (std::uint32_t k = 0; k < kSlots; ++k) {
            const Armed &a = g_armed[k];
            if (same(a)) slot = k;
            else if (a.state.load() != kFree && in_way(a)) busy = true;
        }
        if (busy) continue;
        for (std::uint32_t k = 0; k < kSlots && slot == kSlots; ++k)
            if (g_armed[k].state.load() == kFree) slot = k;
        if (slot == kSlots) {
            full = true;
            continue;
        }
        if (!queue::guard(page_lo, static_cast<std::size_t>(page_hi - page_lo), true)) return false;
        Armed &a = g_armed[slot];
        const bool replaced = a.state.load() == kArmed;
        if (!++g_next_id) ++g_next_id;
        a.id.store(g_next_id);
        a.lo.store(lo);
        a.hi.store(hi);
        a.page_lo = page_lo;
        a.page_hi = page_hi;
        if (!replaced) g_armed_count.fetch_add(1);
        a.state.store(kArmed);
        const Payload p{key.buf, key.pos, key.reg, slot, g_next_id};
        queue::post(queue::kDownloadTrip, qwords, 0, &p, sizeof p);
        g_counts.kept.fetch_add(1);
        report();
        return true;
    }
}
#else
void serve_all() {}
void touch(const std::uint8_t *, std::size_t) {}
bool arm(const DownloadKey &, std::uint8_t *, std::uint32_t) { return false; }
#endif
}
}

bool trip_match(const std::uint8_t *data, std::uint32_t qwc, TripTicket &ticket) {
#ifdef PS2_GPU
    if (!trip::g_armed_count.load(std::memory_order_acquire)) return false;
    const std::uint8_t *end = data + static_cast<std::size_t>(qwc) * 16;
    for (std::uint32_t k = 0; k < trip::kSlots; ++k) {
        const trip::Armed &a = trip::g_armed[k];
        if (a.state.load() != trip::kArmed) continue;
        const std::uint32_t id = a.id.load();
        if (a.lo.load() != data || a.hi.load() != end || a.state.load() != trip::kArmed || a.id.load() != id) continue;
        ticket = TripTicket{k, id};
        return true;
    }
#else
    (void)data, (void)qwc, (void)ticket;
#endif
    return false;
}

TripCounts trip_counts() {
#ifdef PS2_GPU
    const trip::Counts &c = trip::g_counts;
    return TripCounts{c.kept.load(), c.restored.load(), c.uploaded.load(), c.resolved.load(), c.touches.load()};
#else
    return {};
#endif
}

std::vector<std::uint8_t> trip_fetch(const TripTicket &ticket) {
#ifdef PS2_GPU
    return trip::fetch(ticket.slot % trip::kSlots, ticket.id);
#else
    (void)ticket;
    return {};
#endif
}

bool trip_restore(const TripTicket &ticket, std::uint32_t qwc, int path) {
#ifdef PS2_GPU
    trip::Slot &s = trip::g_slots[ticket.slot % trip::kSlots];
    if (s.id != ticket.id || !s.saved || static_cast<std::size_t>(qwc) * 16 != s.bytes) return false;
    if (const Backend *b = backend()) {
        if (!b->trip_restore(ticket.slot % trip::kSlots, path, qwc)) return false;
        trip::g_counts.restored.fetch_add(1);
        trip::report();
        return true;
    }
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const bool same = g_transfer.active && (g_state.trxdir & 3u) == 0 && g_transfer.x == 0 && g_transfer.y == 0 && ((buf >> 32) & 0x3FFFu) == (s.buf & 0x3FFFu) && ((buf >> 48) & 0x3Fu) == ((s.buf >> 16) & 0x3Fu) &&
                      ((buf >> 56) & 0x3Fu) == ((s.buf >> 24) & 0x3Fu) && ((pos >> 32) & 0x7FFu) == (s.pos & 0x7FFu) && ((pos >> 48) & 0x7FFu) == ((s.pos >> 16) & 0x7FFu) &&
                      (reg & 0xFFFu) == (s.reg & 0xFFFu) && ((reg >> 32) & 0xFFFu) == ((s.reg >> 32) & 0xFFFu);
    if (!same || !gpu::trip_restore(ticket.slot % trip::kSlots, s.first, s.bytes)) return false;
    trip::g_counts.restored.fetch_add(1);
    trip::report();
    return true;
#else
    (void)ticket, (void)qwc, (void)path;
    return false;
#endif
}

const std::vector<std::uint8_t> &trip_bytes(const TripTicket &ticket) {
    static const std::vector<std::uint8_t> none;
#ifdef PS2_GPU
    trip::Slot &s = trip::g_slots[ticket.slot % trip::kSlots];
    if (s.id != ticket.id || !(s.saved || s.have_real)) {
        std::fprintf(stderr, "[depth-trip] an upload ticket for a download the drawing thread does not have\n");
        return none;
    }
    if (!s.have_real) trip::decode(ticket.slot % trip::kSlots);
    trip::g_counts.uploaded.fetch_add(1);
    trip::report();
    return s.real;
#else
    (void)ticket;
    return none;
#endif
}

void read_image(std::uint8_t *data, std::uint32_t qwords) {
    DownloadKey key = g_shadow;
    key.qwords = qwords;
    g_shadow.offset += qwords * 16;
    ++g_shadow_download.reads;
    if (!queue::active()) {
        render_read_image(data, qwords);
        return;
    }
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    const std::uint32_t kind = static_cast<std::uint32_t>(key.buf >> 24) & 0x3Fu;
    if ((kind == PSMZ32 || kind == PSMZ16 || kind == PSMZ16S) && trip::arm(key, data, qwords)) return;
    trip::touch(data, bytes);
    const std::uint32_t spsm = static_cast<std::uint32_t>(key.buf >> 24) & 0x3Fu;
    const bool depth = spsm == PSMZ32 || spsm == PSMZ24 || spsm == PSMZ16 || spsm == PSMZ16S;
    if (!depth) {
        std::lock_guard lock(g_cache_mutex);
        const auto it = std::find_if(g_download_cache.begin(), g_download_cache.end(), [&](const CachedDownload &c) { return c.key == key; });
        const std::uint64_t age = it != g_download_cache.end() ? frames_run() - it->frame : 0;
        if (it != g_download_cache.end() && it->data.size() == bytes && age >= 1 && age <= kCacheFrames) {
            std::memcpy(data, it->data.data(), bytes);
            it->used = ++g_cache_clock;
            it->frame = frames_run();
            queue::post(queue::kDownloadAsync, qwords, 0, &key, sizeof key);
            return;
        }
    }
    const std::uint32_t seen = g_downloads.load();
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(data);
    queue::post(queue::kDownload, qwords, 0, &target, sizeof target);
    while (g_downloads.load() == seen) queue::wait(g_downloads, seen, queue::Wait::Download);
    remember(key, data, bytes);
}

void note_transfer(std::uint32_t reg, std::uint64_t value) {
    switch (reg) {
    case 0x50: g_shadow.buf = value; break;
    case 0x51: g_shadow.pos = value; break;
    case 0x52: g_shadow.reg = value; break;
    default: {
        ShadowDownload &d = g_shadow_download;
        if (static const bool trace = std::getenv("PS2_TRACE_DOWNLOADS") != nullptr; trace && d.active && !snapshot::speculating())
            std::fprintf(stderr, "[gs] download %ux%u psm %02X: %llu qwords, read %u in %u reads (frame %llu)\n", d.w, d.h, d.psm,
                         static_cast<unsigned long long>(d.qwords), g_shadow.offset / 16, d.reads,
                         static_cast<unsigned long long>(frames_run()));
        g_shadow.offset = 0;
        d = ShadowDownload{};
        const std::uint32_t xdir = static_cast<std::uint32_t>(value & 3u);
        if (xdir == 0u || xdir == 2u) {
            const auto [lo, hi] = transfer_vram_range(g_shadow.buf, g_shadow.pos, g_shadow.reg, false);
            invalidate_download_cache(lo, hi);
        } else if (xdir == 1u && g_shadow.reg) {
            d.active = true;
            d.w = g_shadow.reg & 0xFFFu;
            d.h = (g_shadow.reg >> 32) & 0xFFFu;
            d.psm = (g_shadow.buf >> 24) & 0x3Fu;
            d.qwords = (std::uint64_t{d.w} * d.h * bits_per_pixel(d.psm) + 127) / 128;
        }
        break;
    }
    }
}

int download_left() {
    const ShadowDownload &d = g_shadow_download;
    if (!d.active) return -1;
    const std::uint64_t read = g_shadow.offset / 16;
    return read >= d.qwords ? 0 : static_cast<int>(std::min<std::uint64_t>(d.qwords - read, 0x7FFFFFFF));
}

void render_read_image(std::uint8_t *data, std::uint32_t qwords) {
    if (const Backend *b = backend()) {
        b->read_image(data, qwords);
        return;
    }
    const std::size_t bytes = static_cast<std::size_t>(qwords) * 16;
    std::memset(data, 0, bytes);
    if (!g_transfer.active || (g_state.trxdir & 3u) != 1) return;
    const std::uint64_t buf = g_state.bitbltbuf, pos = g_state.trxpos, reg = g_state.trxreg;
    const std::uint32_t sbp = static_cast<std::uint32_t>(buf) & 0x3FFFu, sbw = static_cast<std::uint32_t>(buf >> 16) & 0x3Fu;
    const std::uint32_t spsm = static_cast<std::uint32_t>(buf >> 24) & 0x3Fu;
    const std::uint32_t ssax = static_cast<std::uint32_t>(pos) & 0x7FFu, ssay = static_cast<std::uint32_t>(pos >> 16) & 0x7FFu;
    const std::uint32_t rrw = static_cast<std::uint32_t>(reg) & 0xFFFu, rrh = static_cast<std::uint32_t>(reg >> 32) & 0xFFFu;
    const std::uint32_t bits = bits_per_pixel(spsm);
    auto next = [&]() {
        const std::uint32_t v = read_pixel(spsm, sbp, sbw, (ssax + g_transfer.x) & 0x7FFu, (ssay + g_transfer.y) & 0x7FFu);
        if (++g_transfer.x >= rrw) {
            g_transfer.x = 0;
            if (++g_transfer.y >= rrh) g_transfer.active = false;
        }
        return v;
    };
    if (bits == 24) {
        for (std::size_t i = 0; i < bytes && (g_transfer.active || g_carried); ++i) {
            if (!g_carried) {
                const std::uint32_t v = next();
                g_carry[0] = static_cast<std::uint8_t>(v);
                g_carry[1] = static_cast<std::uint8_t>(v >> 8);
                g_carry[2] = static_cast<std::uint8_t>(v >> 16);
                g_carried = 3;
            }
            data[i] = g_carry[3 - g_carried--];
        }
        return;
    }
    for (std::size_t bit = 0; bit + bits <= bytes * 8 && g_transfer.active; bit += bits) {
        const std::uint32_t v = next();
        if (bits == 4) data[bit / 8] |= static_cast<std::uint8_t>((v & 15u) << (bit & 4));
        else std::memcpy(data + bit / 8, &v, bits / 8);
    }
}

std::uint64_t read_privileged(std::uint32_t address) {
    if (gif::path1_live() && ((address & 0x1FFFu) == 0x1000 || (address & 0x1FFFu) == 0x1080)) gif::deliver_path1_live();
    switch (address & 0x1FFFu) {
    case 0x1000:
        if (g_offered) g_field_read_early = now() - g_vblank_at < hblank_cycles() * (g_options.pal ? 6u : 7u) / 2u;
        return g_csr | (g_odd_field ? 0x2000u : 0u);
    case 0x1010: return g_imr;
    case 0x1040: return g_busdir;
    case 0x1080: return g_siglblid;
    default: return 0;
    }
}

void write_privileged(std::uint32_t address, std::uint64_t value) {
    if (const std::uint32_t a = address & 0x1FF0u; gif::path1_live() && (a == 0x1000 || a == 0x1010 || a == 0x1080)) gif::deliver_path1_live();
    switch (address & 0x1FF0u) {
    case 0x0000:
        if (trace_display() && value != g_pmode) std::fprintf(stderr, "[gs] pmode 0x%llX\n", static_cast<unsigned long long>(value));
        g_pmode = value;
        break;
    case 0x0010: g_smode1 = value; break;
    case 0x0020:
        if (trace_display() && value != g_smode2) std::fprintf(stderr, "[gs] smode2 0x%llX\n", static_cast<unsigned long long>(value));
        g_smode2 = value;
        break;
    case 0x0030: g_srfsh = value; break;
    case 0x0040: g_synch1 = value; break;
    case 0x0050: g_synch2 = value; break;
    case 0x0060: g_syncv = value; break;
    case 0x0070:
        if (value != g_dispfb[0]) {
            if (trace_display()) std::fprintf(stderr, "[gs] dispfb1 0x%llX f%llu\n", static_cast<unsigned long long>(value), static_cast<unsigned long long>(frame_count()));
            kernel::pace_picture(pace::lead_circuit(g_pmode) == 0);
        }
        g_dispfb[0] = value;
        break;
    case 0x0080:
        if (trace_display() && value != g_display[0]) std::fprintf(stderr, "[gs] display1 0x%llX\n", static_cast<unsigned long long>(value));
        g_display[0] = value;
        break;
    case 0x0090:
        if (value != g_dispfb[1]) {
            if (trace_display()) std::fprintf(stderr, "[gs] dispfb2 0x%llX f%llu\n", static_cast<unsigned long long>(value), static_cast<unsigned long long>(frame_count()));
            kernel::pace_picture(pace::lead_circuit(g_pmode) == 1);
        }
        g_dispfb[1] = value;
        break;
    case 0x00A0:
        if (trace_display() && value != g_display[1]) std::fprintf(stderr, "[gs] display2 0x%llX\n", static_cast<unsigned long long>(value));
        g_display[1] = value;
        break;
    case 0x00B0: g_extbuf = value; break;
    case 0x00C0: g_extdata = value; break;
    case 0x00D0: g_extwrite = value; break;
    case 0x00E0: g_bgcolor = value; break;
    case 0x1000:
        if (trace_finish()) std::fprintf(stderr, "[gs] CSR write %llX f%llu csr %llX pending %u\n", static_cast<unsigned long long>(value),
                                         static_cast<unsigned long long>(frame_count()), static_cast<unsigned long long>(g_csr), g_finish_pending);
        g_csr &= ~(value & 0x1Fu);
        if ((value & 2u) && g_finish_pending) {
            --g_finish_pending;
            raise(2);
        }
        if (value & 0x200u) {
            g_finish_pending = 0;
            g_finish_queued = 0;
            g_csr = 0x551B4000ull;
            if (queue::active()) queue::post(queue::kSoftReset, 0, 0, nullptr, 0);
            else soft_reset();
        }
        break;
    case 0x1010:
        g_imr = value;
        if (g_csr & ~(g_imr >> 8) & 0x1Fu) hw::intc_raise(0);
        break;
    case 0x1040: g_busdir = value; break;
    case 0x1080: g_siglblid = value; break;
    default: break;
    }
}

void vblank(bool start) {
    if (start) {
        g_vblank_at = now();
        g_odd_field = !g_odd_field;
        raise(8);
        if (backend_on()) {
            const PrivRegs regs = priv_regs(g_odd_field);
            if (queue::active()) queue::post(queue::kRegisters, 0, 0, &regs, sizeof regs);
            else if (const Backend *b = backend()) {
                backend_vsync(*b, regs);
                g_backend_vsynced = false;
            }
        }
        if (queue::active()) queue::post(queue::kVblank, static_cast<std::uint32_t>(frame_count()), 0, nullptr, 0);
        else {
            trace::frame_start(frame_count());
#ifdef PS2_GPU
            if (gpu_on()) gpu::flush();
#endif
        }
    }
}

bool interlaced_odd_field() { return g_odd_field; }

static struct {
    bool known = false;
    int kind = 0;
    void *display = nullptr;
    std::uint64_t window = 0;
    void *surface = nullptr;
    const char *selector = nullptr;
    std::uint32_t width = 0, height = 0;
} g_window;

bool attach_window(int kind, void *display, std::uint64_t window, void *surface, const char *selector, std::uint32_t width, std::uint32_t height) {
    g_window = {true, kind, display, window, surface, selector, width, height};
    if (backend_on() && g_backend.load()->set_window(kind, display, window, surface, width, height) && backend()) return true;
    if (backend_on()) return false;
#ifdef PS2_GPU
    if (gpu::mode() != gpu::Mode::primary) return false;
    const gpu::SurfaceTarget target{static_cast<gpu::SurfaceTarget::Kind>(kind), display, window, surface, selector, width, height};
    return gpu::attach_surface(target);
#else
    (void)kind, (void)display, (void)window, (void)surface, (void)selector, (void)width, (void)height;
    return false;
#endif
}

void resize_window(std::uint32_t width, std::uint32_t height) {
    g_window.width = width, g_window.height = height;
    if (const Backend *b = backend()) {
        b->resize_window(width, height);
        return;
    }
#ifdef PS2_GPU
    gpu::resize_surface(width, height);
#else
    (void)width, (void)height;
#endif
}

double gpu_busy_ms() {
    if (backend_on()) return g_backend_open ? g_backend.load()->busy_ms() : 0.0;
#ifdef PS2_GPU
    return gpu::busy_ms();
#else
    return 0.0;
#endif
}

DisplayRegs display_regs() { return DisplayRegs{g_pmode, g_smode2, {g_dispfb[0], g_dispfb[1]}, {g_display[0], g_display[1]}}; }

bool present() { return present(display_regs()); }

bool present(const DisplayRegs &r) {
    if (const Backend *b = backend()) {
        if (!queue::active()) backend_vsync(*b, priv_regs(!g_odd_field));
        return true;
    }
#ifdef PS2_GPU
    if (!gpu::has_surface()) return false;
    const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
    if (circuit < 0) return true;
    const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
    const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1;
    const std::uint32_t width = ((static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1) / magh, height = display_height(disp, r.smode2);
    if (!width || !height || width > 2048 || height > 2048) return true;
    const gpu::DisplaySource src{(static_cast<std::uint32_t>(fb) & 0x1FFu) * 32, static_cast<std::uint32_t>(fb >> 9) & 0x3Fu, static_cast<std::uint32_t>(fb >> 15) & 0x1Fu,
                                 static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, static_cast<std::uint32_t>(fb >> 43) & 0x7FFu, width, height, (r.smode2 & 3u) == 3u, display_overlay(r.pmode, r.smode2, r.dispfb[0], r.display[0], r.display[1])};
    return gpu::present(src);
#else
    return false;
#endif
}

bool display(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return display(display_regs(), rgba, width, height); }

bool display(const DisplayRegs &r, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    if (const Backend *b = backend()) {
        if (!queue::active()) backend_vsync(*b, priv_regs(!g_odd_field));
        return b->picture(rgba, width, height);
    }
    const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
    if (circuit < 0) return false;
    const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
    const std::uint32_t fbp = static_cast<std::uint32_t>(fb) & 0x1FFu, fbw = static_cast<std::uint32_t>(fb >> 9) & 0x3Fu;
    const std::uint32_t psm = static_cast<std::uint32_t>(fb >> 15) & 0x1Fu;
    const std::uint32_t dbx = static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, dby = static_cast<std::uint32_t>(fb >> 43) & 0x7FFu;
    const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1;
    const std::uint32_t dw = (static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1;
    width = dw / magh;
    height = display_height(disp, r.smode2);
    if (!width || !height || width > 2048 || height > 2048) return false;
    const bool halved = (r.smode2 & 3u) == 3u;
#ifdef PS2_GPU
    if (gpu_on()) {
        const gpu::DisplaySource src{fbp * 32, fbw, psm, dbx, dby, width, height, halved, display_overlay(r.pmode, r.smode2, r.dispfb[0], r.display[0], r.display[1])};
        if (!cpu_raster()) return gpu::display(src, rgba, width, height);
        static const bool compare = std::getenv("PS2_GS_COMPARE") != nullptr;
        std::uint32_t gw = 0, gh = 0;
        if (compare) g_gpu_frame.clear(), gpu::display(src, g_gpu_frame, gw, gh);
    }
#endif
    rgba.resize(static_cast<std::size_t>(width) * height);
    for (std::uint32_t y = 0; y < height; ++y)
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint32_t c = read_pixel(psm, fbp * 32, fbw, dbx + x, dby + (halved ? y / 2 : y));
            if (psm == PSMCT16 || psm == PSMCT16S)
                c = ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9) | 0xFF000000u;
            rgba[static_cast<std::size_t>(y) * width + x] = c | 0xFF000000u;
        }
    if (const DisplayOverlay o = display_overlay(r.pmode, r.smode2, r.dispfb[0], r.display[0], r.display[1]); o.active) {
        const std::uint32_t ofbp = o.fbp, ofbw = o.fbw, opsm = o.psm;
        for (std::uint32_t y = 0; y < o.height; ++y) {
            const std::int32_t py = o.y + static_cast<std::int32_t>(y);
            if (py < 0 || py >= static_cast<std::int32_t>(height)) continue;
            for (std::uint32_t x = 0; x < o.width; ++x) {
                const std::int32_t px = o.x + static_cast<std::int32_t>(x);
                if (px < 0 || px >= static_cast<std::int32_t>(width)) continue;
                std::uint32_t c = read_pixel(opsm, ofbp, ofbw, o.dbx + x, o.dby + (halved ? y / 2 : y));
                if (opsm == PSMCT16 || opsm == PSMCT16S) c = ((c & 0x1Fu) << 3) | ((c & 0x3E0u) << 6) | ((c & 0x7C00u) << 9);
                rgba[static_cast<std::size_t>(py) * width + static_cast<std::uint32_t>(px)] = c | 0xFF000000u;
            }
        }
    }
#ifdef PS2_GPU
    if (!g_gpu_frame.empty() && g_gpu_frame.size() == rgba.size()) {
        std::size_t differ = 0;
        int worst = 0;
        for (std::size_t i = 0; i < rgba.size(); ++i) {
            int delta = 0;
            for (int ch = 0; ch < 24; ch += 8)
                delta = std::max(delta, std::abs(static_cast<int>((rgba[i] >> ch) & 0xFFu) - static_cast<int>((g_gpu_frame[i] >> ch) & 0xFFu)));
            if (delta > 2) ++differ;
            worst = std::max(worst, delta);
        }
        std::fprintf(stderr, "[gs] gpu differs in %zu of %zu pixels (max %d)\n", differ, rgba.size(), worst);
        if (std::strcmp(std::getenv("PS2_GS_COMPARE"), "show") == 0) rgba.swap(g_gpu_frame);
    }
#endif
    return true;
}

bool copy_frame(std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) { return copy_frame(display_regs(), rgba, width, height); }

bool copy_frame(const DisplayRegs &r, std::vector<std::uint32_t> &rgba, std::uint32_t &width, std::uint32_t &height) {
    if (backend_on()) return display(r, rgba, width, height);
    static std::vector<std::uint32_t> previous;
    bool got = false;
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) {
        const int circuit = (r.pmode & 2u) ? 1 : (r.pmode & 1u) ? 0 : -1;
        if (circuit < 0) return false;
        const std::uint64_t fb = r.dispfb[circuit], disp = r.display[circuit];
        const std::uint32_t magh = (static_cast<std::uint32_t>(disp >> 23) & 0xFu) + 1;
        const std::uint32_t w = ((static_cast<std::uint32_t>(disp >> 32) & 0xFFFu) + 1) / magh, h = display_height(disp, r.smode2);
        if (!w || !h || w > 2048 || h > 2048) return false;
        const gpu::DisplaySource src{(static_cast<std::uint32_t>(fb) & 0x1FFu) * 32, static_cast<std::uint32_t>(fb >> 9) & 0x3Fu, static_cast<std::uint32_t>(fb >> 15) & 0x1Fu,
                                     static_cast<std::uint32_t>(fb >> 32) & 0x7FFu, static_cast<std::uint32_t>(fb >> 43) & 0x7FFu, w, h, (r.smode2 & 3u) == 3u, display_overlay(r.pmode, r.smode2, r.dispfb[0], r.display[0], r.display[1])};
        got = gpu::display_async(src, rgba, width, height);
    } else
#endif
        got = display(r, rgba, width, height);
    if (!got) return false;
    if (previous.size() != rgba.size()) {
        previous = rgba;
        return true;
    }
    static const bool weave_off = std::getenv("PS2_NO_DEINTERLACE") != nullptr;
    const bool blend = (r.smode2 & 3u) == 3u && !weave_off;
    for (std::size_t i = 0; i < rgba.size(); ++i) {
        const std::uint32_t c = rgba[i];
        if (blend) rgba[i] = (c & previous[i]) + (((c ^ previous[i]) & 0xFEFEFEFEu) >> 1);
        previous[i] = c;
    }
    return true;
}

std::atomic<std::uint32_t> g_presented{0};
std::uint32_t g_posted_presents = 0;

std::atomic<std::uint32_t> g_idle_done{0};

void flush_and_wait() {
    if (queue::active() && queue::role() != queue::Role::Render) {
        const std::uint32_t seen = g_idle_done.load();
        queue::post(queue::kIdle, 0, 0, nullptr, 0);
        while (g_idle_done.load() == seen) queue::wait(g_idle_done, seen);
        return;
    }
    if (const Backend *b = backend()) {
        b->wait_idle();
        return;
    }
#ifdef PS2_GPU
    if (gpu_on()) gpu::wait_idle();
#endif
}

void start_thread() {
    const char *mb = std::getenv("PS2_GS_RING_MB");
    queue::render().start((mb && std::atoi(mb) > 0 ? static_cast<std::size_t>(std::atoi(mb)) : 8u) << 20);
}

std::uint32_t g_present_frame = 0;

std::uint32_t present_frame() { return g_present_frame; }

void post_present() {
    const DisplayRegs regs = display_regs();
    if (backend_on()) {
        const PrivRegs all = priv_regs(!g_odd_field);
        queue::post(queue::kRegisters, 1, 0, &all, sizeof all);
    }
    queue::post(queue::kPresent, static_cast<std::uint32_t>(frame_count()), 0, &regs, sizeof regs);
    ++g_posted_presents;
    queue::stats_vblank(static_cast<std::uint32_t>(frame_count()), g_posted_presents - g_presented.load(), kernel::pace_pictures(),
                        kernel::pace_refreshes(), kernel::pace_copies());
    for (std::uint32_t done = g_presented.load(); g_posted_presents - done > 2; done = g_presented.load()) queue::wait(g_presented, done, queue::Wait::Present);
}

static void serve_renderer(bool other);

Rendered render_pending(const std::function<void(const DisplayRegs &)> &on_present, double budget_ms) {
    queue::role() = queue::Role::Render;
    queue::Header h;
    const std::uint8_t *payload = nullptr;
    const auto start = std::chrono::steady_clock::now();
    struct BusyNote {
        std::chrono::steady_clock::time_point from;
        ~BusyNote() { if (queue::wait_stats()) queue::note_window_busy(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count())); }
    } busy_note{start};
    static double busy[16] = {};
    static std::uint32_t messages[16] = {}, last_frame = 0;
    static double cpu_at_start = 0;
    const bool hitch_on = hitch::on();
    trip::serve_all();
    for (std::uint32_t n = 1; queue::render().peek(h, payload); ++n) {
        trip::serve_all();
        if (!(n & 7u) && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > budget_ms) return Rendered::busy;
        bool presented = false;
        hitch::Clock::time_point step_start{};
        double step_cpu = 0;
        if (hitch_on) {
            step_start = hitch::Clock::now();
            step_cpu = hitch::thread_cpu_ms();
            if (!cpu_at_start) cpu_at_start = step_cpu;
        }
        switch (h.type) {
        case queue::kGif: gif::render(static_cast<int>(h.arg0), payload, h.arg1); break;
        case queue::kGifReset: gif::render_reset(); break;
        case queue::kReset: render_reset(); break;
        case queue::kSoftReset: soft_reset(); break;
        case queue::kVblank:
            trace::frame_start(h.arg0);
            if (!backend_on()) frame_stats(nullptr);
#ifdef PS2_GPU
            if (gpu_on()) gpu::flush();
#endif
            break;
        case queue::kRegisters:
            if (const Backend *b = backend()) {
                PrivRegs regs;
                std::memcpy(&regs, payload, sizeof regs);
                backend_vsync(*b, regs);
                if (!h.arg0) g_backend_vsynced = false;
            }
            break;
        case queue::kPresent: {
            DisplayRegs regs;
            std::memcpy(&regs, payload, sizeof regs);
            g_present_frame = h.arg0;
            on_present(regs);
            presented = true;
            break;
        }
        case queue::kState: serve_state(payload); break;
        case queue::kRenderer: serve_renderer(h.arg0 != 0); break;
        case queue::kIdle:
            flush_and_wait();
            g_idle_done.fetch_add(1);
            queue::notify(g_idle_done);
            break;
        case queue::kDownload: {
            std::uintptr_t target;
            std::memcpy(&target, payload, sizeof target);
            exact_download();
            render_read_image(reinterpret_cast<std::uint8_t *>(target), h.arg0);
            g_downloads.fetch_add(1);
            queue::notify(g_downloads);
            break;
        }
        case queue::kDownloadTrip: {
#ifdef PS2_GPU
            trip::Payload p;
            std::memcpy(&p, payload, sizeof p);
            trip::on_download(p, h.arg0);
#endif
            break;
        }
        case queue::kDownloadAsync: {
            DownloadKey key;
            std::memcpy(&key, payload, sizeof key);
            std::vector<std::uint8_t> fresh(static_cast<std::size_t>(h.arg0) * 16);
            render_read_image(fresh.data(), h.arg0);
            if (const Backend *b = backend()) b->transfer_registers(g_state.bitbltbuf, g_state.trxpos, g_state.trxreg);
            if (key.buf == g_state.bitbltbuf && key.pos == g_state.trxpos && key.reg == g_state.trxreg) remember(key, fresh.data(), fresh.size(), true);
            else forget(key);
            break;
        }
        default: break;
        }
        if (hitch_on) {
            const double ms = hitch::ms_since(step_start);
            const unsigned kind = h.type < 16 ? h.type : 15;
            busy[kind] += ms;
            ++messages[kind];
            if (h.type == queue::kVblank) last_frame = h.arg0;
            if (ms > hitch::threshold_ms())
                std::fprintf(stderr, "[hitch] window thread: one message of kind %u (arg %u, %u bytes) took %.1f ms (its CPU time %.1f ms), around frame %u\n", h.type, h.arg0, h.arg1, ms,
                             hitch::thread_cpu_ms() - step_cpu, last_frame);
            if (presented) {
                double total = 0;
                for (const double b : busy) total += b;
                static std::FILE *const table = [] {
                    const std::string path = os::env("PS2_HITCH_PICTURES");
                    std::FILE *f = path.empty() ? nullptr : os::open(path.c_str(), "w");
                    if (f) std::fprintf(f, "frame gap_ms gif_msgs gif_ms other_ms flush_ms acquire_ms submit_ms present_ms\n");
                    return f;
                }();
                if (table) {
                    static hitch::Clock::time_point last_picture = hitch::Clock::now();
                    const auto now = hitch::Clock::now();
                    const hitch::PictureTimes &pt = hitch::picture_times();
                    std::fprintf(table, "%u %.2f %u %.2f %.2f %.2f %.2f %.2f %.2f\n", last_frame, std::chrono::duration<double, std::milli>(now - last_picture).count(), messages[queue::kGif],
                                 busy[queue::kGif], total - busy[queue::kGif] - busy[queue::kPresent], pt.flush, pt.acquire, pt.submit, pt.present);
                    last_picture = now;
                }
                if (total > hitch::threshold_ms()) {
                    std::fprintf(stderr, "[hitch] window thread, picture after frame %u: %.1f ms busy (CPU %.1f ms):", last_frame, total, hitch::thread_cpu_ms() - cpu_at_start);
                    static const char *const names[] = {"wrap", "gif", "gif-reset", "reset", "soft-reset", "vblank", "present", "download", "vif1", "vif1-write", "vu-reset", "state", "vu-fence", "download-async", "path3-idle"};
                    for (unsigned k = 0; k < 16; ++k)
                        if (messages[k]) std::fprintf(stderr, " %s %u msgs %.1f ms;", k < sizeof names / sizeof *names ? names[k] : "other", messages[k], busy[k]);
                    std::fprintf(stderr, "\n");
                }
                for (unsigned k = 0; k < 16; ++k) busy[k] = 0, messages[k] = 0;
                cpu_at_start = 0;
            }
        }
        queue::render().pop(h);
        if (presented) {
            g_presented.fetch_add(1);
            queue::notify(g_presented);
            return Rendered::presented;
        }
    }
    return Rendered::idle;
}

std::uint64_t primitives_drawn() { return g_primitives; }

static void fetch_memory() {
    const Backend *b = queue::active() ? nullptr : backend();
    static State none;
    Extras extras;
    if (b) b->save(none, g_memory, extras);
}

void close_backend() {
    if (!g_backend_open) return;
    g_backend.load()->close();
    g_backend_open = false;
    g_backend.store(nullptr);
}

void dump_region(const char *spec) {
    fetch_memory();
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) gpu::download(g_memory);
#endif
    unsigned bp = 0, bw = 0, psm = 0, w = 0, h = 0;
    char path[256] = {};
    if (std::sscanf(spec, "%x,%u,%u,%u,%u,%255s", &bp, &bw, &psm, &w, &h, path) != 6) return;
    std::FILE *f = os::open(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const std::uint32_t c = read_pixel(psm, bp, bw, x, y);
            const std::uint8_t px[3] = {static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(c >> 8), static_cast<std::uint8_t>(c >> 16)};
            std::fwrite(px, 1, 3, f);
        }
    std::fclose(f);
}

void dump_raw(const char *path) {
    fetch_memory();
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster()) gpu::download(g_memory);
#endif
    std::uint64_t h = 1469598103934665603ull;
    for (std::uint32_t i = 0; i < kMemorySize; ++i) h = (h ^ g_memory[i]) * 1099511628211ull;
    std::fprintf(stderr, "[gs] graphics memory hash %016llx\n", static_cast<unsigned long long>(h));
    if (std::FILE *f = os::open(path, "wb")) {
        std::fwrite(g_memory, 1, kMemorySize, f);
        std::fclose(f);
    }
}

void stats() {
    if (const std::string spec = os::env("PS2_DUMP_VRAM"); !spec.empty()) dump_region(spec.c_str());
    if (const std::string raw = os::env("PS2_DUMP_VRAM_RAW"); !raw.empty()) dump_raw(raw.c_str());
#ifdef PS2_GPU
    gpu::stats();
#endif
    std::fprintf(stderr, "[gs] %llu primitives drawn, register writes:", static_cast<unsigned long long>(g_primitives));
    for (int r = 0; r < 128; ++r)
        if (g_writes[r]) std::fprintf(stderr, " %02X:%llu", r, static_cast<unsigned long long>(g_writes[r]));
    std::fprintf(stderr, "\n");
}

}

namespace ps2::gs {

namespace {

std::atomic<std::uint32_t> g_state_done{0};
std::string g_state_error;

void reread_clut() {
    const Context &c = g_state.ctx[(g_state.prim >> 9) & 1u];
    const std::uint32_t psm = static_cast<std::uint32_t>(c.tex0 >> 20) & 0x3Fu;
    if ((psm & 7u) == 3u || (psm & 7u) == 4u) read_clut(c.tex0);
}

void painter_extras(Extras &e) {
#ifdef PS2_GPU
    if (gpu_on() && !cpu_raster() && (g_state.trxdir & 3u) == 0 && g_transfer.active) {
        g_transfer.active = gpu::image_progress(g_transfer.x, g_transfer.y, g_carry, e.part_bytes);
        g_carried = g_transfer.active ? e.part_bytes : 0;
        if (!g_transfer.active) g_transfer.x = g_transfer.y = 0;
    }
#endif
    e.transfer = g_transfer.active && (g_state.trxdir & 3u) < 2;
    e.x = g_transfer.x, e.y = g_transfer.y;
    e.part_bytes = static_cast<std::uint32_t>(g_carried);
    std::memcpy(e.part, g_carry, sizeof e.part);
    e.clut = true;
    std::memcpy(e.clut_cbp, g_clut_cbp, sizeof e.clut_cbp);
}

void extras_to_painter(const Extras &e) {
    g_transfer.active = e.transfer;
    g_transfer.x = e.x, g_transfer.y = e.y;
    g_carried = e.part_bytes;
    std::memcpy(g_carry, e.part, sizeof e.part);
    if (!e.clut) reread_clut();
    std::memcpy(g_clut_cbp, e.clut_cbp, sizeof e.clut_cbp);
}

void render_state(ps2::state::Stream &s) {
    if (!s.transient()) flush_and_wait();
    if (!s.transient() && s.loading()) {
        {
            std::lock_guard lock(g_cache_mutex);
            g_download_cache.clear();
            g_download_cache_count.store(0, std::memory_order_relaxed);
        }
#ifdef PS2_GPU
        g_seen_ranges.clear();
        g_transfer_stale = false;
#endif
    }
    std::vector<std::uint32_t> vram, clut;
    std::uint32_t scale = 1;
    Extras extras;
    if (!s.transient() && s.saving()) {
        if (const Backend *b = backend()) {
            if (!b->save(g_state, g_memory, extras)) throw std::runtime_error("the renderer gave no state");
            extras_to_painter(extras);
        } else {
#ifdef PS2_GPU
            if (gpu_on()) {
                gpu::download(g_memory);
                gpu::read_state(vram, scale, clut);
                if (!cpu_raster()) std::copy_n(clut.begin(), std::min<std::size_t>(clut.size(), 512), g_state.clut);
            }
#endif
            painter_extras(extras);
        }
        g_transfer.mark = kMarked | kMarkClut | (g_field_read_early ? kMarkEarly : 0u);
        g_transfer.cbp = ((g_clut_cbp[0] + 1) & 0x7FFFu) | ((g_clut_cbp[1] + 1) & 0x7FFFu) << 16;
    }
    s.pod(g_state);
    if (!s.transient()) ++g_setup_generation;
    s.pod(g_pmode);
    s.pod(g_smode1);
    s.pod(g_smode2);
    s.pod(g_srfsh);
    s.pod(g_synch1);
    s.pod(g_synch2);
    s.pod(g_syncv);
    s.pod(g_dispfb);
    s.pod(g_display);
    s.pod(g_extbuf);
    s.pod(g_extdata);
    s.pod(g_extwrite);
    s.pod(g_bgcolor);
    s.pod(g_csr);
    s.pod(g_imr);
    s.pod(g_busdir);
    s.pod(g_siglblid);
    if (s.transient() || s.version() >= 9) s.pod(g_finish_pending);
    else g_finish_pending = 0;
    if (!s.transient() && s.loading()) g_finish_queued = 0;
    s.pod(g_primitives);
    s.pod(g_odd_field);
    s.pod(g_transfer);
    s.pod(g_carry);
    s.size(g_carried);
    s.pages(g_memory, kMemorySize);
    if (s.transient()) {
        s.pod(g_finish_queued);
        s.pod(g_path1_drawing);
        s.pod(g_field_read_early);
        s.pod(g_vblank_at);
        s.pod(g_clut_cbp);
        s.pod(g_shadow);
        s.pod(g_shadow_download);
        s.pod(g_setup_generation);
        s.pod(g_writes);
        s.pod(trace::g_frame);
        s.pod(trace::g_number);
        s.pod(trace::g_path);
        s.pod(raster::g_probe);
        return;
    }
    s.pod(scale);
    s.vec(vram);
    s.vec(clut);
    if (s.loading()) {
        const bool marked = (g_transfer.mark & 0xFFFF0000u) == kMarked;
        const auto any = [](std::uint32_t word) { return word != 0; };
        if (clut.size() >= 512) std::copy_n(clut.begin(), 512, g_state.clut);
        extras.clut = marked ? (g_transfer.mark & kMarkClut) != 0 : std::any_of(std::begin(g_state.clut), std::end(g_state.clut), any);
        for (int i = 0; i < 2; ++i) extras.clut_cbp[i] = marked ? ((g_transfer.cbp >> (i * 16)) & 0x7FFFu) - 1 : Extras::kNoCbp;
        extras.transfer = g_transfer.active;
        extras.x = g_transfer.x, extras.y = g_transfer.y;
        extras.part_bytes = static_cast<std::uint32_t>(g_carried);
        std::memcpy(extras.part, g_carry, sizeof extras.part);
        g_field_read_early = marked && (g_transfer.mark & kMarkEarly);
        if (!backend_on()) extras_to_painter(extras);
    }
#ifdef PS2_GPU
    if (s.loading() && gpu_on()) {
        if (vram.empty()) {
            vram.resize(kMemorySize / 4);
            std::memcpy(vram.data(), g_memory, kMemorySize);
            clut.assign(g_state.clut, g_state.clut + 512);
            scale = 1;
        }
        gpu::write_state(vram, scale, clut);
        if (extras.transfer && (g_state.trxdir & 3u) == 0 && (g_transfer.mark & 0xFFFF0000u) == kMarked) gpu::image_resume(g_state, extras.x, extras.y, extras.part, extras.part_bytes);
    }
#endif
    if (const Backend *b = s.loading() ? backend() : nullptr) b->load(g_state, g_memory, extras);
}

std::atomic<std::uint32_t> g_renderer_done{0};
std::string g_renderer_error;

void while_busy(const std::function<void()> &work) {
    if (g_options.while_busy) g_options.while_busy(work);
    else work();
}

bool window_to_painter() {
#ifdef PS2_GPU
    if (!g_window.known) return true;
    const gpu::SurfaceTarget target{static_cast<gpu::SurfaceTarget::Kind>(g_window.kind), g_window.display, g_window.window, g_window.surface, g_window.selector, g_window.width, g_window.height};
    return gpu::attach_surface(target);
#else
    return !g_window.known;
#endif
}

void fill_painter(const Extras &extras) {
    extras_to_painter(extras);
    ++g_setup_generation;
#ifdef PS2_GPU
    g_seen_ranges.clear();
    g_transfer_stale = false;
    if (!gpu_on()) return;
    std::vector<std::uint32_t> vram(kMemorySize / 4);
    std::memcpy(vram.data(), g_memory, kMemorySize);
    gpu::write_state(vram, 1, std::vector<std::uint32_t>(g_state.clut, g_state.clut + 512));
    if (extras.transfer && (g_state.trxdir & 3u) == 0) gpu::image_resume(g_state, extras.x, extras.y, extras.part, extras.part_bytes);
#endif
}

bool open_for_window(std::uint32_t scale) {
    if (g_window.known && !g_offered->set_window(g_window.kind, g_window.display, g_window.window, g_window.surface, g_window.width, g_window.height)) return false;
    return open_offered(scale);
}

bool change_renderer(bool other, std::string &why) {
    if (!g_offered) {
        why = "this program has only one renderer";
        return false;
    }
    if (other == backend_on()) return true;
    if (g_options.run_ahead || g_options.netplay_enabled) {
        why = "rollback and run-ahead use the software renderer";
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    Extras extras;
    flush_and_wait();
    if (other) {
#ifdef PS2_GPU
        if (gpu_on() && (cpu_raster() || !gpu::can_suspend())) {
            why = "the graphics switches of this run keep the classic renderer";
            return false;
        }
        std::vector<std::uint32_t> vram, clut;
        std::uint32_t at_scale = 1;
        if (gpu_on()) {
            gpu::download(g_memory);
            gpu::read_state(vram, at_scale, clut);
            std::copy_n(clut.begin(), std::min<std::size_t>(clut.size(), 512), g_state.clut);
            vram = {};
        }
#endif
        painter_extras(extras);
#ifdef PS2_GPU
        if (gpu_on()) gpu::detach_surface();
#endif
        const std::uint32_t now_at = video_scale();
        if (!open_for_window(g_scale_beyond && now_at == 4 ? g_scale_beyond : now_at)) {
            why = std::string(g_offered->name) + "'s renderer could not start";
            set_video_scale(now_at);
            if (!window_to_painter()) std::fprintf(stderr, "[gs] the painter did not get the window back: no picture until the next start\n");
            return false;
        }
        g_backend.store(g_offered);
        g_backend_vsynced = false;
        g_offered->load(g_state, g_memory, extras);
#ifdef PS2_GPU
        if (gpu_on()) gpu::suspend();
#endif
    } else {
        if (!g_backend_open) {
            why = "the renderer is not open yet";
            return false;
        }
        if (!g_offered->save(g_state, g_memory, extras)) {
            why = "the renderer gave no state";
            return false;
        }
        const std::uint32_t asked = video_scale();
        g_scale_beyond = asked > 4 ? asked : 0;
        const std::uint32_t scale = std::min(asked, 4u);
#ifdef PS2_GPU
        bool ready = false;
        while_busy([&] { ready = gpu::suspended() ? gpu::resume(scale) : gpu::init(gpu::Mode::primary, scale); });
        if (!ready) {
            set_video_scale(asked);
            why = "the classic renderer could not start";
            return false;
        }
#endif
        g_offered->close();
        g_backend_open = false;
        g_backend.store(nullptr);
        if (!window_to_painter()) {
            why = "the classic renderer did not get the window";
#ifdef PS2_GPU
            gpu::suspend();
#endif
            if (open_for_window(asked)) {
                g_backend.store(g_offered);
                g_offered->load(g_state, g_memory, extras);
            }
            return false;
        }
        fill_painter(extras);
        set_video_scale(scale);
    }
    gif::renderer_changed(other);
    std::fprintf(stderr, "[gs] frame %llu: %s draws from here on (%ux), changed in %.0f ms\n", static_cast<unsigned long long>(frame_count()),
                 other ? (std::string(g_offered->name) + "'s renderer").c_str() : "the painter", video_scale(),
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    return true;
}

}

static bool g_renderer_ok = false;

static void serve_renderer(bool other) {
    g_renderer_ok = change_renderer(other, g_renderer_error);
    g_renderer_done.fetch_add(1);
    queue::notify(g_renderer_done);
}

bool use_backend(bool other, std::string &why) {
#ifdef PS2_GPU
    trip::resolve([](const trip::Armed &) { return true; });
#endif
    g_renderer_error.clear();
    if (queue::active()) {
        const std::uint32_t seen = g_renderer_done.load();
        queue::post(queue::kRenderer, other, 0, nullptr, 0);
        while (g_renderer_done.load() == seen) queue::wait(g_renderer_done, seen, queue::Wait::State);
    } else {
        serve_renderer(other);
    }
    why = g_renderer_error;
    if (!g_renderer_ok) std::fprintf(stderr, "[gs] the renderer stays: %s\n", why.c_str());
    return g_renderer_ok;
}

void serve_state(const void *payload) {
    std::uintptr_t target;
    std::memcpy(&target, payload, sizeof target);
    try {
        render_state(*reinterpret_cast<ps2::state::Stream *>(target));
    } catch (const std::exception &e) {
        g_state_error = e.what();
    }
    g_state_done.fetch_add(1);
    queue::notify(g_state_done);
}

void state(ps2::state::Stream &s) {
    s.tag("gs");
    if (s.transient() && (queue::active() || queue::vu_active() || gpu_on() || backend_on()))
        throw std::runtime_error("snapshots require single-threaded software rendering");
    if (!queue::active()) {
        render_state(s);
        return;
    }
    g_state_error.clear();
    const std::uint32_t seen = g_state_done.load();
    const std::uintptr_t target = reinterpret_cast<std::uintptr_t>(&s);
    queue::post(queue::kState, 0, 0, &target, sizeof target);
    while (g_state_done.load() == seen) queue::wait(g_state_done, seen, queue::Wait::State);
    if (!g_state_error.empty()) throw std::runtime_error(g_state_error);
}

}
