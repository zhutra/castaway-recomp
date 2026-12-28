#pragma once

#ifndef __EMSCRIPTEN__
#include <webgpu/webgpu.h>
#endif

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ps2::gs::gpu::hwcache {

using Pages = std::bitset<512>;

enum Writer : std::uint8_t { kNone = 0, kUpload, kDraw, kCopy, kStore, kState, kWriters };

struct Request {
    std::uint32_t tbp, tbw, tpsm;
    std::uint32_t tw, th;
    std::uint32_t cpsm, csa;
    std::uint32_t texa;
    std::uint32_t texa_on;
    std::uint32_t clut_slot;
};

struct Lookup {
    bool hit = false;
    bool refused = false;
    bool picture = false;
    std::uint32_t entry = ~0u;
    std::uint32_t offset = 0;
    std::uint32_t words = 0;
    bool alpha_known = false;
    std::uint8_t alpha_min = 0, alpha_max = 255;
};

extern bool g_on;
inline bool on() { return g_on; }
bool counting();
bool verify_on();
void init();
void configure(std::uint32_t capacity_words, std::uint32_t stream_words, bool allow_move);

void write_region(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1, Writer who);
void write_pages(const Pages &pages, Writer who);
void write_upload(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1, bool whole_rows, const std::uint8_t *bytes, std::size_t size);
void state_loaded();

void clut_load(std::uint32_t from, std::uint32_t to, std::uint32_t cbp, std::uint32_t cpsm, std::uint32_t csm, std::uint32_t csa, std::uint32_t is8,
               std::uint32_t cbw, std::uint32_t cou, std::uint32_t cov);

void replay_snapshot();
void replay_restore();
void forget();
void capture_pre(std::uint32_t sub, std::uint32_t command, std::size_t first, std::size_t last);
void pending_clear();
void replay_compute(std::uint32_t sub, std::uint32_t command);
std::uint32_t reserve(const Request &r);
void stats_reset();
void stats_print(const char *label);

Request request_of(const std::uint32_t *setup);
Lookup lookup(const Request &r);
void set_alpha(std::uint32_t entry, std::uint8_t lo, std::uint8_t hi);

void batch_textures(const std::uint32_t *setups, std::uint32_t count, std::uint32_t stride);

#ifndef __EMSCRIPTEN__
std::size_t alpha_ranges(WGPUDevice device, WGPUQueue queue, WGPUBuffer decoded, std::uint64_t decoded_bytes);
void alpha_summary(std::size_t measured);
#endif

void frame_end();
void verify(const std::uint8_t *memory);
void report();

}
