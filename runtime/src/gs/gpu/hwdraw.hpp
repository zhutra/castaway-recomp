#pragma once

#include <webgpu/webgpu.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ps2::gs::gpu::hw {

bool enabled();
bool match();
bool left_out(const std::uint32_t *prim, const std::uint32_t *setup, std::uint32_t scale);

bool class_enabled();
int class_count();
const char *class_name(int c);
bool class_is_hardware(int c);
int shape_class(const std::uint32_t *prim, const std::uint32_t *setup);

struct Cmd {
    std::uint32_t pipeline, x, y, param;
};
struct Sub {
    std::vector<Cmd> commands;
    WGPUBindGroup group;
};

struct Context {
    WGPUDevice device;
    WGPUQueue queue;
    WGPUBuffer vram, tables, clut, scratch, cache;
    WGPUBindGroupLayout layout;
    std::vector<WGPUComputePipeline> pipelines;
    std::uint32_t id_upload, id_load_clut, id_raster, id_decode, id_snapshot;
    std::uint32_t scale;
    WGPUBuffer vram_copy;
    std::uint64_t vram_bytes;
    const char *gs_shader;
    void (*read_vram)(std::vector<std::uint32_t> &out) = nullptr;
    const std::vector<std::uint32_t> *painter_vram = nullptr;
    void (*read_before)(std::vector<std::uint32_t> &out) = nullptr;
};

bool diff_enabled();
struct DiffResult {
    bool valid = false;
    std::vector<std::uint32_t> before, painter, card;
    std::uint64_t shapes = 0, shapes_card = 0;
    std::vector<std::pair<std::string, std::uint64_t>> left_out;
    std::uint64_t draw_calls = 0, two_pass_shapes = 0, exact_order_shapes = 0;
};
DiffResult &diff_result();

struct LiveBatch {
    const std::uint32_t *prims;
    std::uint32_t prim_count;
    const std::uint32_t *setups;
    std::uint32_t setup_count;
    std::uint32_t fbp, fbw, fpsm, zbp, zpsm;
    bool zte, zwrite;
    int minx, miny, maxx, maxy;
    const std::uint64_t *reads;
    std::uint32_t read_count;
    std::uint64_t frame;
};
struct LiveDisplay {
    std::uint32_t fbp, fbw, psm, dbx, dby, width, height, scratch_at;
    bool halved, overlay;
};
bool live_init(Context &ctx);
bool live_on();
void live_position(std::uint32_t commands);
int live_route(const std::uint32_t *setup);
bool live_waits();
bool live_ready_changed(std::uint64_t &seen);
int live_look();
void live_shape(int look, const std::uint32_t *setup, const std::uint32_t *rec, bool fresh);
bool live_batch(const LiveBatch &b);
void live_painter(const LiveBatch &b);
void live_reader(std::uint64_t lo, std::uint64_t hi);
void live_writer(std::uint64_t lo, std::uint64_t hi);
bool live_display(const LiveDisplay &d, const std::uint32_t *params, std::uint32_t count);
void live_state_loaded();
void pal_upload(std::uint32_t dbp, std::uint32_t dbw, std::uint32_t dpsm, std::uint32_t dsax, std::uint32_t dsay, std::uint32_t rrw, std::uint32_t done, std::uint32_t pixels, std::uint32_t lead_bits,
                std::uint32_t bpp, const void *bytes, std::size_t size, std::uint64_t lo, std::uint64_t hi);
void pal_write(std::uint32_t bp, std::uint32_t bw, std::uint32_t psm, int x0, int y0, int x1, int y1);
void pal_clut(std::uint32_t from, std::uint32_t to, std::uint32_t cbp, std::uint32_t cpsm, std::uint32_t csm, std::uint32_t csa, bool eight);
void pal_state(const std::uint32_t *words, std::size_t count);
bool live_pending();
bool live_before(std::uint32_t command);
void live_prepare();
void live_encode_stage(WGPUCommandEncoder enc);
WGPUComputePassEncoder live_encode(WGPUCommandEncoder enc, std::uint32_t upto, WGPUComputePassEncoder pass);
void live_submitted();
void live_stats();
std::uint64_t live_clock();
void live_wgpu_time(bool card, std::uint64_t before_finish, std::uint64_t before_submit, std::uint64_t after);

extern bool g_memlog;
void read_switches();
void memlog_report(void *instance, void *queue, std::uint64_t frame);
inline void memlog_tick(void *instance, void *queue, std::uint64_t frame) {
    if (g_memlog) memlog_report(instance, queue, frame);
}

void capture_begin();
bool capturing();
void capture_batch(std::uint32_t submit, std::uint32_t command, const std::uint32_t *prims, std::uint32_t prim_count, const std::uint32_t *setups, std::uint32_t setup_count);
void capture_pre(std::uint32_t submit, std::uint32_t command, bool clut, std::uint64_t lo, std::uint64_t hi);

void survey_print();
void run(Context &ctx, std::vector<Sub> &subs, unsigned reps, void (*wait)(), void (*shot)(const char *tag));

}
