#include "spu2.hpp"

#include "hw.hpp"
#include "iop.hpp"
#include "kernel.hpp"
#include "spu2_gauss.hpp"
#include "../load_stats.hpp"
#include "ps2/os.hpp"
#include "ps2/snapshot.hpp"

#include "ps2/state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <new>
#include <stdexcept>
#include <string>

namespace ps2::iop {
void bad_span(const char *what, std::uint32_t address, std::uint64_t size, const char *outcome);
}

namespace ps2::iop::spu2 {

namespace {

constexpr std::uint32_t kRamWords = 1u << 20;
constexpr std::uint32_t kRamMask = kRamWords - 1;
constexpr std::uint64_t kCyclesPerSample = 768;
constexpr unsigned kBatch = 32;
constexpr unsigned kInputFrames = 512;
constexpr std::uint32_t kInputBase[2] = {0x2000u, 0x2400u};
constexpr unsigned kSpuLine = 9;
constexpr std::uint32_t kRingWords = 0x200;
static_assert(kRingWords % kBatch == 0, "a batch must not straddle the ring end");

enum Phase { kOff, kAttack, kDecay, kSustain, kRelease };

struct Envelope {
    int counter = 0;
    std::int32_t level = 0;
};

struct Voice {
    std::uint16_t voll = 0, volr = 0, pitch = 0, adsr1 = 0, adsr2 = 0;
    Envelope vol[2];
    std::uint32_t ssa = 0, lsax = 0, next = 0, block[2] = {};
    bool lsax_written = false, key_on = false, end = false;
    std::uint8_t kon_sample = 0;
    Phase phase = kOff;
    Envelope env;
    std::int16_t buffer[56] = {};
    std::int32_t s1 = 0, s2 = 0;
    std::uint32_t position = 0;
};

static_assert(sizeof(Voice) == 188, "a voice is written into save states as it lies in memory");

struct Transfer {
    std::uint32_t madr = 0, bytes = 0;
    int channel = -1;
};

struct Core {
    Voice voices[24];
    std::uint16_t attr = 0, admas = 0;
    std::uint32_t irqa = 0x800u, tsa = 0;
    std::uint16_t mvol[2] = {0x3FFF, 0x3FFF}, bvol[2] = {0x7FFF, 0x7FFF}, avol[2] = {0x7FFF, 0x7FFF}, evol[2] = {};
    bool irq = false;
    std::int16_t input[kInputFrames][2] = {};
    unsigned input_read = 0, input_count = 0;
    std::deque<Transfer> transfers;
    std::uint16_t regs[0x200] = {};
};

alignas(4096) std::array<std::uint16_t, kRamWords> g_ram;
Core g_cores[2];
bool g_block_end[2][24][2];
struct ReverbHistory {
    std::int16_t in[2][39], made[2][19];
};
ReverbHistory g_reverb_history[2] = {};

bool *block_end(const Voice &v) {
    const int c = &v >= g_cores[1].voices ? 1 : 0;
    return g_block_end[c][&v - g_cores[c].voices];
}
std::uint16_t g_spdif_out = 0, g_spdif_mode = 0, g_spdif_media = 0;
std::function<void(const std::int16_t *, std::size_t)> g_sink;
bool g_output_suppressed = false;
std::uint64_t g_next_tick = 0;
bool g_reverb_off = false;
bool g_tick_pending = false;
std::uint64_t g_first_tick = 0, g_last_tick = 0;

constexpr std::uint64_t kClockHz = 36864000;
constexpr unsigned kBuckets = 8, kWindowSeconds = 5;
using Counter = std::atomic<std::uint32_t>;
using Counter64 = std::atomic<std::uint64_t>;

void bump(Counter &c, std::uint32_t n = 1) { c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
void bump(Counter64 &c, std::uint64_t n = 1) { c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
void raise(Counter &c, std::uint32_t v) {
    if (v > c.load(std::memory_order_relaxed)) c.store(v, std::memory_order_relaxed);
}

struct Bucket {
    Counter64 second;
    Counter kon[2], koff[2], blank_kon[2], upload_bytes[2], adma_bytes[2], peak_pre[2], peak_out;
};
Bucket g_buckets[kBuckets];

struct Totals {
    Counter64 kon[2], koff[2], blank_kon[2], upload_bytes[2], uploads[2], adma_bytes[2], adma_stops[2];
    Counter64 last_upload[2], last_adma[2], last_stop[2], last_kon[2], last_batch, batches;
    Counter peak_out, peak_pre[2];
};
Totals g_totals;

struct VoiceNote {
    Counter w[3];
};
struct Live {
    Counter attr[2], admas[2], input_frames[2], queued[2], playing[2], keyed_no_mixer[2];
    Counter mvol[2][2], bvol[2][2], evol[2][2];
    VoiceNote notes[2][3];
};
Live g_live;
constexpr unsigned kNoteFlagVoll = 1, kNoteFlagVolr = 2, kNoteFlagData = 4, kNoteFlagMixed = 8;

void clear_summary() {
    for (Bucket &b : g_buckets) {
        b.second.store(0, std::memory_order_relaxed);
    }
    new (&g_totals) Totals();
    new (&g_live) Live();
}

Bucket &bucket() {
    const std::uint64_t second = kernel::now() / kClockHz + 1;
    Bucket &b = g_buckets[second % kBuckets];
    if (b.second.load(std::memory_order_relaxed) != second) {
        for (int c = 0; c < 2; ++c) {
            b.kon[c].store(0, std::memory_order_relaxed);
            b.koff[c].store(0, std::memory_order_relaxed);
            b.blank_kon[c].store(0, std::memory_order_relaxed);
            b.upload_bytes[c].store(0, std::memory_order_relaxed);
            b.adma_bytes[c].store(0, std::memory_order_relaxed);
            b.peak_pre[c].store(0, std::memory_order_relaxed);
        }
        b.peak_out.store(0, std::memory_order_relaxed);
        b.second.store(second, std::memory_order_relaxed);
    }
    return b;
}
void stamp(Counter64 &t) { t.store(kernel::now() + 1, std::memory_order_relaxed); }

class WavFile {
public:
    ~WavFile() { close(); }
    bool open(const std::string &path) {
        if (file_) return false;
        file_ = os::open(path, "wb");
        if (!file_) {
            std::fprintf(stderr, "[spu2] cannot write %s\n", path.c_str());
            return false;
        }
        path_ = path;
        frames_ = synced_ = 0;
        header();
        return true;
    }
    explicit operator bool() const { return file_ != nullptr; }
    void write(const std::int16_t *samples, std::size_t frames) {
        if (!file_ || frames_ + frames > kMaxFrames) return;
        std::fwrite(samples, 4, frames, file_);
        frames_ += frames;
        if (frames_ - synced_ >= 48000) header();
    }
    void close() {
        if (!file_) return;
        header();
        std::fclose(file_);
        file_ = nullptr;
        const double emulated = g_first_tick ? static_cast<double>(g_last_tick - g_first_tick) / 36864000.0 + kBatch / 48000.0 : 0.0;
        std::fprintf(stderr, "[spu2] wrote %llu samples (%.2f s) to %s; the chip ran %.2f s of emulated time\n",
                     static_cast<unsigned long long>(frames_), static_cast<double>(frames_) / 48000.0, path_.c_str(), emulated);
    }

private:
    static constexpr std::uint64_t kMaxFrames = (0xFFFFFFFFull - 36) / 4;
    void header() {
        const std::uint32_t bytes = static_cast<std::uint32_t>(frames_ * 4);
        const std::uint32_t words[] = {0x46464952u, 36 + bytes, 0x45564157u, 0x20746D66u, 16,         0x00020001u,
                                       48000,       48000 * 4,  0x00100004u, 0x61746164u, bytes};
        std::fseek(file_, 0, SEEK_SET);
        std::fwrite(words, 4, sizeof words / 4, file_);
        std::fseek(file_, 0, SEEK_END);
        std::fflush(file_);
        synced_ = frames_;
    }
    std::FILE *file_ = nullptr;
    std::string path_;
    std::uint64_t frames_ = 0, synced_ = 0;
};

WavFile g_chip_wav, g_out_wav;

void check_irq(std::uint32_t address, std::uint32_t words) {
    for (Core &k : g_cores) {
        if (!(k.attr & 0x40u) || k.irq) continue;
        if (((k.irqa - address) & kRamMask) >= words) continue;
        k.irq = true;
        static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
        if (trace) std::fprintf(stderr, "[spu2] core %d irq at 0x%05X (access 0x%05X+%u) time %llu\n", static_cast<int>(&k - g_cores), k.irqa, address, words,
                                static_cast<unsigned long long>(kernel::now()));
        hw::raise_interrupt(kSpuLine);
    }
}

void decode_block(Voice &v, std::int16_t *out, bool samples = true) {
    static const int kFilter[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
    const std::uint16_t *const ram = g_ram.data();
    const std::uint32_t at = v.next & kRamMask;
    const std::uint16_t header = ram[at];
    const int shift = header & 0xF, filter = std::min((header >> 4) & 0xF, 4);
    const unsigned flags = header >> 8;
    if (samples) {
        const int f0 = kFilter[filter][0], f1 = kFilter[filter][1];
        std::int32_t s1 = v.s1, s2 = v.s2;
        for (int j = 0; j < 7; ++j) {
            const std::uint16_t word = ram[(at + 1 + j) & kRamMask];
            for (int q = 0; q < 4; ++q) {
                std::int32_t sample = static_cast<std::int16_t>(((word >> (q * 4)) & 0xF) << 12) >> shift;
                sample += (s1 * f0 + s2 * f1 + 32) >> 6;
                sample = std::clamp(sample, -32768, 32767);
                s2 = s1;
                s1 = sample;
                out[j * 4 + q] = static_cast<std::int16_t>(sample);
            }
        }
        v.s1 = s1;
        v.s2 = s2;
    }
    v.block[out == v.buffer ? 0 : 1] = at;
    block_end(v)[out == v.buffer ? 0 : 1] = (flags & 1u) != 0;
    v.next = (at + 8) & kRamMask;
}

void enter_block(Voice &v, bool samples) {
    if (((g_ram[v.block[0] & kRamMask] >> 8) & 4u) && !v.lsax_written) v.lsax = v.block[0];
    if (block_end(v)[0]) v.next = v.lsax;
    decode_block(v, v.buffer + 28, samples);
}

void loop_moved(Voice &v) {
    v.lsax_written = true;
    if (!block_end(v)[0] || (v.position >> 12) >= 14) return;
    v.next = v.lsax;
    v.s1 = v.buffer[27];
    v.s2 = v.buffer[26];
    decode_block(v, v.buffer + 28, v.phase != kOff);
}

void key_on(Voice &v) {
    v.key_on = false;
    v.lsax_written = false;
    v.end = false;
    v.next = v.ssa;
    v.s1 = v.s2 = 0;
    v.position = 0;
    v.phase = kAttack;
    v.env = Envelope{};
    decode_block(v, v.buffer);
    enter_block(v, true);
    check_irq(v.block[0], 8);
}

struct EnvRate {
    int count = 0, delta = 0;
    bool slow_top = false;
    bool scaled = false;
};
constexpr int kStepAt = 0x8000;

EnvRate env_rate(int rate, bool decrease, bool exponential, bool never) {
    const int shift = rate >> 2;
    EnvRate r;
    r.count = never ? 0 : std::max(1, kStepAt >> std::max(0, shift - 11));
    r.delta = (decrease ? -8 + (rate & 3) : 7 - (rate & 3)) << std::max(0, 11 - shift);
    r.slow_top = exponential && !decrease;
    r.scaled = exponential && decrease;
    return r;
}

inline int count_at(const EnvRate &r, std::int32_t level) { return r.slow_top && level > 0x6000 && r.count > 1 ? std::max(r.count >> 2, 1) : r.count; }

inline std::int32_t step_at(const EnvRate &r, std::int32_t level) { return r.scaled ? (r.delta * level) >> 15 : r.delta; }

EnvRate phase_rate(const Voice &v, Phase phase) {
    switch (phase) {
    case kAttack: return env_rate((v.adsr1 >> 8) & 0x7F, false, v.adsr1 & 0x8000u, (v.adsr1 & 0x7F00u) == 0x7F00u);
    case kDecay: return env_rate(((v.adsr1 >> 4) & 0xF) << 2, true, true, false);
    case kSustain: return env_rate((v.adsr2 >> 6) & 0x7F, v.adsr2 & 0x4000u, v.adsr2 & 0x8000u, (v.adsr2 & 0x1FC0u) == 0x1FC0u);
    case kRelease: return env_rate((v.adsr2 & 0x1F) << 2, true, v.adsr2 & 0x20u, (v.adsr2 & 0x1Fu) == 0x1Fu);
    default: return EnvRate{};
    }
}

inline Phase next_phase(Phase phase, std::int32_t level, std::uint16_t adsr1) {
    switch (phase) {
    case kAttack: return level >= 0x7FFF ? kDecay : phase;
    case kDecay: return level <= ((adsr1 & 0xF) + 1) * 0x800 ? kSustain : phase;
    case kRelease: return level <= 0 ? kOff : phase;
    default: return phase;
    }
}

inline void step_envelope(Phase &phase, Envelope &e, std::uint16_t adsr1, const EnvRate &r) {
    e.counter += count_at(r, e.level);
    if (e.counter >= kStepAt) {
        e.counter = 0;
        e.level = std::clamp(e.level + step_at(r, e.level), 0, 0x7FFF);
    }
    phase = next_phase(phase, e.level, adsr1);
}

unsigned run_envelope(Voice &v, std::int32_t *level) {
    unsigned n = 0;
    Phase phase = v.phase;
    Envelope e = v.env;
    while (n < kBatch && phase != kOff) {
        const EnvRate rate = phase_rate(v, phase);
        const Phase was = phase;
        do {
            const int count = count_at(rate, e.level);
            if (e.counter + count < kStepAt && next_phase(phase, e.level, v.adsr1) == phase) {
                const unsigned idle = count ? static_cast<unsigned>((kStepAt - 1 - e.counter) / count) : kBatch, run = std::min(idle, kBatch - n);
                for (unsigned i = 0; i < run; ++i) level[n + i] = e.level;
                n += run;
                e.counter += static_cast<int>(run) * count;
                if (n == kBatch) break;
            }
            step_envelope(phase, e, v.adsr1, rate);
            level[n++] = e.level;
        } while (n < kBatch && phase == was);
    }
    v.phase = phase;
    v.env = e;
    return n;
}

void run_sweep(std::uint16_t reg, Envelope &e, std::int32_t *level) {
    const bool negative = reg & 0x1000u, decrease = reg & 0x2000u, exponential = reg & 0x4000u;
    EnvRate rate = env_rate(reg & 0x7F, decrease, exponential, (reg & 0x7Fu) == 0x7Fu);
    if (negative && !rate.scaled) rate.delta = -rate.delta;
    const std::int32_t low = !decrease || (negative && !exponential) ? -0x8000 : 0, high = decrease && negative && !exponential ? 0 : 0x7FFF;
    for (unsigned n = 0; n < kBatch; ++n) {
        e.counter += count_at(rate, e.level);
        if (e.counter >= kStepAt) {
            e.counter = 0;
            e.level = std::clamp(e.level + step_at(rate, e.level), low, high);
        }
        level[n] = e.level;
    }
}

std::int16_t clamp16(std::int32_t v) { return static_cast<std::int16_t>(std::clamp(v, -32768, 32767)); }

struct Routing {
    std::uint32_t dry[2] = {}, wet[2] = {};
    std::int32_t voices_dry[2] = {}, input_dry[2] = {}, input_wet[2] = {}, core0_dry[2] = {}, core0_wet[2] = {};
    bool reverb = false;
};

Routing routing(const Core &k) {
    const auto pair = [&k](std::uint32_t off) { return static_cast<std::uint32_t>(k.regs[off >> 1]) | static_cast<std::uint32_t>(k.regs[(off + 2) >> 1] & 0xFFu) << 16; };
    const std::uint16_t mmix = k.regs[0x198 >> 1];
    const auto on = [mmix](unsigned bit) { return -static_cast<std::int32_t>((mmix >> bit) & 1u); };
    Routing r;
    r.reverb = (k.attr & 0x80u) != 0 && !g_reverb_off;
    r.dry[0] = pair(0x188);
    r.dry[1] = pair(0x190);
    const bool core1 = &k == &g_cores[1];
    for (unsigned side = 0; side < 2; ++side) {
        r.voices_dry[side] = on(11 - side);
        r.input_dry[side] = on(7 - side);
        if (core1) r.core0_dry[side] = on(3 - side);
        if (!r.reverb) continue;
        r.wet[side] = on(9 - side) ? pair(side ? 0x194 : 0x18C) : 0;
        r.input_wet[side] = on(5 - side);
        if (core1) r.core0_wet[side] = on(1 - side);
    }
    return r;
}

constexpr std::uint32_t kNoiseLevel = 0x3D0, kNoiseTimer = 0x3D2;
void run_noise(Core &k, std::int16_t *out) {
    const unsigned clock = (k.attr >> 8) & 0x3Fu, step = 4 + (clock & 3u), reload = 0x20000u >> (clock >> 2);
    std::uint16_t level = k.regs[kNoiseLevel >> 1];
    std::int32_t timer = static_cast<std::int32_t>(static_cast<std::uint32_t>(k.regs[kNoiseTimer >> 1]) | static_cast<std::uint32_t>(k.regs[(kNoiseTimer + 2) >> 1]) << 16);
    if (timer > static_cast<std::int32_t>(reload)) timer = static_cast<std::int32_t>(reload);
    for (unsigned n = 0; n < kBatch; ++n) {
        timer -= static_cast<std::int32_t>(step);
        if (timer < 0) {
            const unsigned parity = ((level >> 15) ^ (level >> 12) ^ (level >> 11) ^ (level >> 10) ^ 1u) & 1u;
            level = static_cast<std::uint16_t>(level << 1 | parity);
            timer += static_cast<std::int32_t>(reload);
            if (timer < 0) timer += static_cast<std::int32_t>(reload);
        }
        out[n] = static_cast<std::int16_t>(level);
    }
    k.regs[kNoiseLevel >> 1] = level;
    k.regs[kNoiseTimer >> 1] = static_cast<std::uint16_t>(timer);
    k.regs[(kNoiseTimer + 2) >> 1] = static_cast<std::uint16_t>(static_cast<std::uint32_t>(timer) >> 16);
}

using Words = std::int16_t __attribute__((vector_size(8)));
using Ints = std::int32_t __attribute__((vector_size(16)));
inline Ints weighted(const std::int16_t *buffer, std::uint32_t position) {
    Words samples, weights;
    std::memcpy(&samples, buffer + (position >> 12), sizeof samples);
    std::memcpy(&weights, kGauss[(position >> 4) & 0xFFu], sizeof weights);
    return __builtin_convertvector(samples, Ints) * __builtin_convertvector(weights, Ints) >> 15;
}
inline Ints pair_sums(Ints a, Ints b) { return __builtin_shufflevector(a, b, 0, 2, 4, 6) + __builtin_shufflevector(a, b, 1, 3, 5, 7); }
inline void interpolate(const std::int16_t *buffer, std::uint32_t position, std::uint32_t step, std::int32_t *out, unsigned count) {
    for (unsigned n = 0; n < count; n += 4, position += 4 * step) {
        const Ints sums = pair_sums(pair_sums(weighted(buffer, position), weighted(buffer, position + step)),
                                    pair_sums(weighted(buffer, position + 2 * step), weighted(buffer, position + 3 * step)));
        std::memcpy(out + n, &sums, sizeof sums);
    }
}

using Side = std::int32_t[kBatch];

unsigned run_reader(Voice &v, unsigned playing, std::int32_t *sample, const std::int16_t *noise, const Side *bend) {
    constexpr std::uint32_t kBlock = 28u << 12;
    std::uint32_t step = std::min<std::uint32_t>(v.pitch, 0x3FFFu);
    std::uint32_t position = v.position;
    for (unsigned n = 0; n < kBatch;) {
        const bool silent = n >= playing;
        if (silent && step == 0 && !bend) break;
        unsigned run = (silent ? kBatch : playing) - n;
        if (bend) {
            step = static_cast<std::uint32_t>(std::clamp(static_cast<std::int32_t>(static_cast<std::int16_t>(v.pitch)) * (0x8000 + (*bend)[n]) >> 15, 0, 0x3FFF));
            run = 1;
        } else if (step) run = std::min(run, (kBlock - position + step - 1) / step);
        if (!silent) {
            if (noise) for (unsigned i = 0; i < run; ++i) sample[n + i] = noise[n + i];
            else interpolate(v.buffer, position, step, sample + n, run);
        }
        n += run;
        position += run * step;
        while (position >= kBlock) [[unlikely]] {
            position -= kBlock;
            if (!silent) std::memmove(v.buffer, v.buffer + 28, 28 * sizeof(std::int16_t));
            if (block_end(v)[0]) {
                v.end = true;
                if (!silent && n <= playing && !((g_ram[v.block[0] & kRamMask] >> 8) & 2u)) {
                    playing = n - 1;
                    v.phase = kOff;
                    v.env.level = 0;
                }
            }
            v.block[0] = v.block[1];
            block_end(v)[0] = block_end(v)[1];
            v.position = position;
            check_irq(v.block[0], 8);
            enter_block(v, !silent);
        }
    }
    v.position = position;
    return playing;
}

inline void add(Side &sum, const Side &part) {
    for (unsigned n = 0; n < kBatch; ++n) sum[n] += part[n];
}

void render_voice(Voice &v, unsigned voice, const Routing &route, Side (&dry)[2], Side (&wet)[2], Side &made, const Side *bend, std::int16_t *raw, const std::int16_t *noise) {
    if (v.key_on) key_on(v);
    const std::uint32_t bit = 1u << voice;
    Side level, volume[2];
    alignas(32) std::int32_t sample[kBatch + 4];
    const std::uint16_t reg[2] = {v.voll, v.volr};
    for (unsigned side = 0; side < 2; ++side)
        if (reg[side] & 0x8000u) run_sweep(reg[side], v.vol[side], volume[side]);
    const unsigned playing = run_reader(v, run_envelope(v, level), sample, noise, bend);
    if (!playing) {
        std::memset(made, 0, sizeof made);
        return;
    }
    for (unsigned n = playing; n < kBatch; ++n) sample[n] = level[n] = 0;
    for (unsigned n = 0; n < kBatch; ++n) made[n] = sample[n] * level[n] >> 15;
    if (raw)
        for (unsigned n = 0; n < kBatch; ++n) raw[n] = static_cast<std::int16_t>(made[n]);
    for (unsigned side = 0; side < 2; ++side) {
        const bool to_dry = route.dry[side] & bit, to_wet = route.wet[side] & bit;
        if (!to_dry && !to_wet) continue;
        Side out;
        if (reg[side] & 0x8000u) {
            for (unsigned n = 0; n < kBatch; ++n) out[n] = made[n] * volume[side][n] >> 15;
        } else {
            const std::int32_t fixed = static_cast<std::int16_t>(reg[side] << 1);
            for (unsigned n = 0; n < kBatch; ++n) out[n] = made[n] * fixed >> 15;
        }
        if (to_dry) add(dry[side], out);
        if (to_wet) add(wet[side], out);
    }
}

void feed_input(int core) {
    Core &k = g_cores[core];
    while (!k.transfers.empty() && k.input_count + 256 <= kInputFrames) {
        Transfer &t = k.transfers.front();
        const std::uint32_t chunk = std::min<std::uint32_t>(t.bytes, 1024);
        const std::uint32_t frames = std::max<std::uint32_t>(chunk / 4, 1);
        const std::uint8_t *src = ram_ptr(t.madr);
        std::uint8_t wrapped[1024];
        if ((phys(t.madr) & (iop::kRamSize - 1)) + chunk > iop::kRamSize) {
            bad_span("ADMA sound input", t.madr, chunk, "read round to the start");
            for (std::uint32_t i = 0; i < chunk; ++i) wrapped[i] = *ram_ptr(t.madr + i);
            src = wrapped;
        }
        static const char *const trace_pieces = std::getenv("PS2_TRACE_ADMA");
        if (trace_pieces && trace_pieces[0] == '2')
            std::fprintf(stderr, "[adma-piece] %.5f s core %d reads 0x%06X (%u bytes), %u bytes of the block left, %u frames waiting\n",
                         static_cast<double>(kernel::now()) / 36864000.0, core, t.madr, chunk, t.bytes, k.input_count);
        static const char *const dump_adma = std::getenv("PS2_DUMP_ADMA");
        if (dump_adma && !snapshot::speculating()) {
            if (std::FILE *f = std::fopen(dump_adma, "ab")) {
                std::fwrite(src, 1, chunk, f);
                std::fclose(f);
            }
        }
        for (std::uint32_t i = 0; i < frames; ++i) {
            std::int16_t l, r;
            std::memcpy(&l, src + i * 2, 2);
            std::memcpy(&r, src + chunk / 2 + i * 2, 2);
            const unsigned slot = (k.input_read + k.input_count + i) % kInputFrames;
            k.input[slot][0] = l;
            k.input[slot][1] = r;
            g_ram[kInputBase[core] + slot] = static_cast<std::uint16_t>(l);
            g_ram[kInputBase[core] + 0x200 + slot] = static_cast<std::uint16_t>(r);
        }
        k.input_count += frames;
        if (!snapshot::speculating()) {
            bump(bucket().adma_bytes[core], chunk);
            bump(g_totals.adma_bytes[core], chunk);
            stamp(g_totals.last_adma[core]);
        }
        t.madr += chunk;
        t.bytes -= chunk;
        if (t.channel >= 0 && k.transfers.size() == 1) hw::dma_progress(static_cast<unsigned>(t.channel), t.madr);
        if (!t.bytes) {
            const int channel = t.channel;
            k.transfers.pop_front();
            if (channel >= 0) kernel::schedule(kernel::now() + 32, kernel::Job{kernel::kJobDmaDone, static_cast<std::uint32_t>(channel)});
        }
    }
}

void render_input(int core, Side (&in)[2], std::int16_t *raw_l, std::int16_t *raw_r) {
    Core &k = g_cores[core];
    const std::int32_t volume[2] = {static_cast<std::int16_t>(k.bvol[0]), static_cast<std::int16_t>(k.bvol[1])};
    for (unsigned n = 0; n < kBatch; ++n) {
        if (!k.input_count) {
            in[0][n] = in[1][n] = 0;
            continue;
        }
        const unsigned slot = k.input_read;
        if (raw_l) {
            raw_l[n] = k.input[slot][0];
            raw_r[n] = k.input[slot][1];
        }
        in[0][n] = k.input[slot][0] * volume[0] >> 15;
        in[1][n] = k.input[slot][1] * volume[1] >> 15;
        k.input_read = (k.input_read + 1) % kInputFrames;
        --k.input_count;
    }
}

constexpr std::uint32_t kStateMark = 0x3DE;
constexpr std::uint16_t kStateNow = 0x5350;
constexpr std::uint32_t kMasterLevel = 0x3E0, kMasterCounter = 0x3D6;
void set_master(Core &k, unsigned side, std::uint16_t value) {
    k.mvol[side] = value;
    if (!(value & 0x8000u)) k.regs[(kMasterLevel >> 1) + side] = static_cast<std::uint16_t>(value << 1);
}
void run_master(Core &k, unsigned side, Side &volume) {
    std::uint16_t &level = k.regs[(kMasterLevel >> 1) + side], &counter = k.regs[(kMasterCounter >> 1) + side];
    if (k.mvol[side] & 0x8000u) {
        Envelope e{counter, static_cast<std::int16_t>(level)};
        run_sweep(k.mvol[side], e, volume);
        counter = static_cast<std::uint16_t>(e.counter);
        level = static_cast<std::uint16_t>(e.level);
    } else {
        for (std::int32_t &v : volume) v = static_cast<std::int16_t>(level);
    }
}

enum { kRevAddress = 0x2E4, kRevVolume = 0x3E4 };
enum { kApf1Size, kApf2Size, kSameLDst, kSameRDst, kComb1L, kComb1R, kComb2L, kComb2R, kSameLSrc, kSameRSrc, kDiffLDst, kDiffRDst, kComb3L, kComb3R,
       kComb4L, kComb4R, kDiffLSrc, kDiffRSrc, kApf1LDst, kApf1RDst, kApf2LDst, kApf2RDst };
enum { kVolIir, kVolComb1, kVolComb2, kVolComb3, kVolComb4, kVolWall, kVolApf1, kVolApf2, kVolInL, kVolInR };

std::int32_t mul15(std::int32_t sample, std::uint16_t volume) { return sample * static_cast<std::int16_t>(volume) >> 15; }

constexpr std::int32_t kTaps[10] = {-1, 2, -10, 35, -103, 266, -616, 1332, -2960, 10246}, kMiddle = 16384;
constexpr unsigned kSteps = kBatch / 2;
void filter(const std::int32_t *in, std::int32_t (&sum)[kSteps]) {
    std::memset(sum, 0, sizeof sum);
    for (unsigned j = 0; j < 10; ++j)
        for (unsigned t = 0; t < kSteps; ++t) sum[t] += kTaps[j] * (in[t + j] + in[t + 19 - j]);
}

void check_reverb_irq(std::uint32_t start, std::uint32_t size, std::uint32_t at, const std::uint32_t *cells, unsigned count) {
    for (const Core &k : g_cores) {
        if (!(k.attr & 0x40u) || k.irq || k.irqa - start >= size) continue;
        for (unsigned i = 0; i < count; ++i) {
            const std::uint32_t first = (at + cells[i]) % size, ahead = (k.irqa - start + size - first) % size;
            if (ahead >= kSteps) continue;
            check_irq(k.irqa, 1);
            break;
        }
    }
}

void run_reverb(Core &k, std::uint64_t step_base, const Side (&in)[2], Side (&out)[2], ReverbHistory &history) {
    const auto reg32 = [&k](std::uint32_t off) { return static_cast<std::uint32_t>(k.regs[off >> 1]) << 16 | k.regs[(off + 2) >> 1]; };
    const std::uint32_t start = reg32(0x2E0) & kRamMask, end = ((static_cast<std::uint32_t>(k.regs[0x33C >> 1]) << 16) | 0xFFFFu) & kRamMask;
    const std::uint64_t size = end >= start ? end - start + 1u : 0u;
    if (size < 64) {
        std::memset(out, 0, sizeof out);
        return;
    }
    std::uint32_t address[22];
    for (unsigned i = 0; i < 22; ++i) address[i] = reg32(kRevAddress + i * 4);
    const std::uint16_t *vol = &k.regs[kRevVolume >> 1];
    std::uint32_t off[22];
    for (unsigned i = 0; i < 22; ++i) off[i] = static_cast<std::uint32_t>(address[i] % size);
    const auto back_off = [&](unsigned apf, unsigned back) {
        return static_cast<std::uint32_t>(static_cast<std::uint32_t>(address[apf] + size - address[back] % size) % size);
    };
    const std::uint32_t back_l[2] = {back_off(kApf1LDst, kApf1Size), back_off(kApf2LDst, kApf2Size)};
    const std::uint32_t back_r[2] = {back_off(kApf1RDst, kApf1Size), back_off(kApf2RDst, kApf2Size)};
    const auto n32 = static_cast<std::uint32_t>(size);
    std::uint32_t at = static_cast<std::uint32_t>(step_base % size);
    const auto before = [n32](std::uint32_t offset) { return offset ? offset - 1 : n32 - 1; };
    struct Cells {
        std::uint32_t same_src, same_dst, same_prev, cross_src, cross_dst, cross_prev, comb[4], apf1_src, apf1_dst, apf2_src, apf2_dst;
    };
    const Cells cells[2] = {
        {off[kSameLSrc], off[kSameLDst], before(off[kSameLDst]), off[kDiffRSrc], off[kDiffLDst], before(off[kDiffLDst]),
         {off[kComb1L], off[kComb2L], off[kComb3L], off[kComb4L]}, back_l[0], off[kApf1LDst], back_l[1], off[kApf2LDst]},
        {off[kSameRSrc], off[kSameRDst], before(off[kSameRDst]), off[kDiffLSrc], off[kDiffRDst], before(off[kDiffRDst]),
         {off[kComb1R], off[kComb2R], off[kComb3R], off[kComb4R]}, back_r[0], off[kApf1RDst], back_r[1], off[kApf2RDst]}};
    static_assert(sizeof(Cells) == 14 * sizeof(std::uint32_t));
    if ((g_cores[0].attr | g_cores[1].attr) & 0x40u) [[unlikely]] check_reverb_irq(start, n32, at, &cells[0].same_src, 28);
    std::int32_t input[2][kSteps];
    for (unsigned side = 0; side < 2; ++side) {
        std::int16_t x[39 + kBatch];
        std::memcpy(x, history.in[side], sizeof history.in[side]);
        for (unsigned n = 0; n < kBatch; ++n) x[39 + n] = clamp16(in[side][n]);
        std::memcpy(history.in[side], x + kBatch, sizeof history.in[side]);
        std::int32_t outer[19 + kSteps], sum[kSteps];
        for (unsigned i = 0; i < 19 + kSteps; ++i) outer[i] = x[side + i * 2];
        filter(outer, sum);
        for (unsigned t = 0; t < kSteps; ++t) input[side][t] = mul15(clamp16((sum[t] + x[side + t * 2 + 19] * kMiddle) >> 15), vol[side ? kVolInR : kVolInL]);
    }
    std::int32_t made[2][19 + kSteps];
    for (unsigned side = 0; side < 2; ++side)
        for (unsigned i = 0; i < 19; ++i) made[side][i] = history.made[side][i];
    std::uint16_t *const ring = g_ram.data() + start;
    for (unsigned t = 0; t < kSteps; ++t, at = at + 1 == n32 ? 0 : at + 1)
        for (unsigned side = 0; side < 2; ++side) {
            const auto place = [&](std::uint32_t offset) { return at + offset < n32 ? at + offset : at + offset - n32; };
            const auto cell = [&](std::uint32_t offset) { return static_cast<std::int32_t>(static_cast<std::int16_t>(ring[place(offset)])); };
            const auto store = [&](std::uint32_t offset, std::int32_t value) { ring[place(offset)] = static_cast<std::uint16_t>(clamp16(value)); };
            const Cells &c = cells[side];
            const std::int32_t same_prev = cell(c.same_prev), cross_prev = cell(c.cross_prev), d1 = cell(c.apf1_src), d2 = cell(c.apf2_src);
            const std::int32_t same = mul15(input[side][t] + mul15(cell(c.same_src), vol[kVolWall]) - same_prev, vol[kVolIir]) + same_prev;
            const std::int32_t cross = mul15(input[side][t] + mul15(cell(c.cross_src), vol[kVolWall]) - cross_prev, vol[kVolIir]) + cross_prev;
            const std::int32_t combs = mul15(cell(c.comb[0]), vol[kVolComb1]) + mul15(cell(c.comb[1]), vol[kVolComb2]) + mul15(cell(c.comb[2]), vol[kVolComb3]) +
                                       mul15(cell(c.comb[3]), vol[kVolComb4]);
            const std::int32_t apf1 = combs - mul15(d1, vol[kVolApf1]), apf2 = d1 + mul15(apf1, vol[kVolApf1]) - mul15(d2, vol[kVolApf2]);
            store(c.same_dst, same);
            store(c.cross_dst, cross);
            store(c.apf1_dst, apf1);
            store(c.apf2_dst, apf2);
            made[side][19 + t] = clamp16(d2 + mul15(apf2, vol[kVolApf2]));
        }
    for (unsigned side = 0; side < 2; ++side) {
        std::int32_t sum[kSteps];
        filter(made[side], sum);
        for (unsigned t = 0; t < kSteps; ++t) {
            out[side][t * 2 + side] = clamp16((sum[t] * 2) >> 15);
            out[side][t * 2 + 1 - side] = made[side][10 - side + t] * 0x7FFF >> 15;
        }
        for (unsigned i = 0; i < 19; ++i) history.made[side][i] = static_cast<std::int16_t>(made[side][kSteps + i]);
    }
}

void write_rings(int core, const std::int16_t (*rings)[kBatch]) {
    const auto pos = static_cast<std::uint32_t>(g_next_tick / (kBatch * kCyclesPerSample) % (kRingWords / kBatch) * kBatch);
    for (std::uint32_t r = 0; r < 8; ++r) {
        const std::uint32_t at = (r < 4 ? 0u : 0x1000u) + core * 0x800u + (r & 3u) * kRingWords + pos;
        for (unsigned n = 0; n < kBatch; ++n) g_ram[at + n] = static_cast<std::uint16_t>(rings[r][n]);
        check_irq(at, kBatch);
    }
    for (std::uint32_t side = 0; side < 2; ++side) check_irq(kInputBase[core] + side * kRingWords + pos, kBatch);
}

void check_voice_blocks() {
    for (const Core &waiting : g_cores) {
        if (!(waiting.attr & 0x40u) || waiting.irq) continue;
        for (const Core &k : g_cores)
            for (const Voice &v : k.voices)
                if (v.block[0] == waiting.irqa) check_irq(waiting.irqa, 1);
    }
}

void publish_live() {
    constexpr auto kRelaxed = std::memory_order_relaxed;
    for (int c = 0; c < 2; ++c) {
        const Core &k = g_cores[c];
        const Routing route = routing(k);
        g_live.attr[c].store(k.attr, kRelaxed);
        g_live.admas[c].store(k.admas, kRelaxed);
        g_live.input_frames[c].store(k.input_count, kRelaxed);
        g_live.queued[c].store(static_cast<std::uint32_t>(k.transfers.size()), kRelaxed);
        for (int i = 0; i < 2; ++i) {
            g_live.mvol[c][i].store(k.mvol[i], kRelaxed);
            g_live.bvol[c][i].store(k.bvol[i], kRelaxed);
            g_live.evol[c][i].store(k.evol[i], kRelaxed);
        }
        std::uint32_t playing = 0, shown = 0, no_mixer = 0;
        for (unsigned i = 0; i < 24; ++i) {
            const Voice &v = k.voices[i];
            if (v.phase == kOff && !v.key_on) continue;
            ++playing;
            const bool mixed = ((route.dry[0] | route.dry[1] | route.wet[0] | route.wet[1]) >> i) & 1u;
            if (!mixed) ++no_mixer;
            if (shown >= 3) continue;
            bool data = false;
            for (unsigned w = 0; w < 8; ++w) data |= g_ram[(v.ssa + w) & kRamMask] != 0;
            const std::uint32_t flags = ((v.voll & 0x7FFFu) ? kNoteFlagVoll : 0) | ((v.volr & 0x7FFFu) ? kNoteFlagVolr : 0) | (data ? kNoteFlagData : 0) | (mixed ? kNoteFlagMixed : 0);
            VoiceNote &n = g_live.notes[c][shown++];
            n.w[0].store(0x80000000u | i << 24 | static_cast<std::uint32_t>(v.phase) << 20 | (v.ssa & 0xFFFFFu), kRelaxed);
            n.w[1].store(v.pitch | flags << 16, kRelaxed);
            n.w[2].store(static_cast<std::uint32_t>(v.env.level), kRelaxed);
        }
        for (; shown < 3; ++shown) g_live.notes[c][shown].w[0].store(0, kRelaxed);
        g_live.playing[c].store(playing, kRelaxed);
        g_live.keyed_no_mixer[c].store(no_mixer, kRelaxed);
    }
}

void note_batch(const std::int32_t (&peak_pre)[2], std::int32_t peak_out) {
    Bucket &b = bucket();
    for (int c = 0; c < 2; ++c) {
        raise(b.peak_pre[c], static_cast<std::uint32_t>(peak_pre[c]));
        raise(g_totals.peak_pre[c], static_cast<std::uint32_t>(peak_pre[c]));
    }
    raise(b.peak_out, static_cast<std::uint32_t>(peak_out));
    raise(g_totals.peak_out, static_cast<std::uint32_t>(peak_out));
    stamp(g_totals.last_batch);
    if ((g_totals.batches.load(std::memory_order_relaxed) & 255u) == 0) publish_live();
    bump(g_totals.batches);
}

void tick() {
    const cost::Timer time_it(cost::kSpuTick);
    std::int16_t out[kBatch * 2];
    Side core0[2] = {};
    std::int16_t rings[2][8][kBatch] = {};
    std::int32_t peak_pre[2] = {}, peak_out = 0;
    static const bool count_enabled = std::getenv("PS2_SPU2_COUNT") != nullptr;
    const bool output = !snapshot::speculating();
    const bool count = count_enabled && output;
    static std::uint64_t ticks = 0, active = 0, phases[5] = {};
    if ((g_cores[0].attr | g_cores[1].attr) & 0x40u) check_voice_blocks();
    for (int c = 0; c < 2; ++c) {
        Core &k = g_cores[c];
        const Routing route = routing(k);
        Side dry[2] = {}, wet[2] = {}, in[2], mix[2];
        std::int16_t noise[kBatch];
        run_noise(g_cores[c], noise);
        const std::int32_t heard = c == 0 && (g_spdif_out & 0x100u) && !(g_spdif_mode & 0x2u) ? 0 : -1;
        const std::uint32_t non = g_cores[c].regs[0x184 >> 1] | static_cast<std::uint32_t>(g_cores[c].regs[0x186 >> 1] & 0xFFu) << 16;
        const std::uint32_t pmon = (k.regs[0x180 >> 1] | static_cast<std::uint32_t>(k.regs[0x182 >> 1] & 0xFFu) << 16) & ~1u;
        Side made[2] = {};
        for (int i = 0; i < 24; ++i) {
            Voice &v = g_cores[c].voices[i];
            const bool active_voice = v.key_on || v.phase != kOff;
            if (!active_voice && v.pitch == 0 && !((v.voll | v.volr) & 0x8000u)) {
                if (pmon >> 1 >> i & 1u) std::memset(made[i & 1], 0, sizeof made[0]);
                continue;
            }
            if (count && active_voice) {
                ++active;
                ++phases[v.phase];
            }
            render_voice(v, static_cast<unsigned>(i), route, dry, wet, made[i & 1], pmon >> i & 1u ? &made[~i & 1] : nullptr, i == 1 ? rings[c][2] : i == 3 ? rings[c][3] : nullptr,
                         (non >> i) & 1u ? noise : nullptr);
        }
        render_input(c, in, c ? nullptr : rings[0][0], c ? nullptr : rings[0][1]);
        for (unsigned side = 0; side < 2; ++side) {
            const std::int32_t from_core0 = static_cast<std::int16_t>(k.avol[side]);
            for (unsigned n = 0; n < kBatch; ++n) {
                const std::int32_t d = clamp16(dry[side][n]), w = clamp16(wet[side][n]), e = core0[side][n] * from_core0 >> 15;
                rings[c][4 + side][n] = static_cast<std::int16_t>(d);
                rings[c][6 + side][n] = static_cast<std::int16_t>(w);
                mix[side][n] = (d & route.voices_dry[side]) + (in[side][n] & route.input_dry[side]) + (e & route.core0_dry[side]);
                wet[side][n] = w + (in[side][n] & route.input_wet[side]) + (e & route.core0_wet[side]);
            }
        }
        if (route.reverb) {
            Side echo[2];
            run_reverb(k, g_next_tick / (2 * kCyclesPerSample), wet, echo, g_reverb_history[c]);
            for (unsigned side = 0; side < 2; ++side) {
                const std::int32_t volume = static_cast<std::int16_t>(k.evol[side]);
                for (unsigned n = 0; n < kBatch; ++n) mix[side][n] += echo[side][n] * volume >> 15;
            }
        }
        for (unsigned side = 0; side < 2; ++side) {
            std::int32_t loudest = 0, loudest_out = 0;
            Side made, volume;
            run_master(k, side, volume);
            for (unsigned n = 0; n < kBatch; ++n) {
                loudest = std::max(loudest, std::abs(mix[side][n]));
                made[n] = clamp16(mix[side][n]) * volume[n] >> 15;
                loudest_out = std::max(loudest_out, std::abs(made[n]));
            }
            peak_pre[c] = std::max(peak_pre[c], loudest);
            if (c) {
                peak_out = std::max(peak_out, loudest_out);
                for (unsigned n = 0; n < kBatch; ++n) out[n * 2 + side] = clamp16(made[n]);
            } else {
                for (unsigned n = 0; n < kBatch; ++n) core0[side][n] = made[n] & heard;
                for (unsigned n = 0; n < kBatch; ++n) rings[1][side][n] = static_cast<std::int16_t>(core0[side][n]);
            }
        }
    }
    if (output) note_batch(peak_pre, peak_out);
    write_rings(0, rings[0]);
    write_rings(1, rings[1]);
    if (count && ++ticks % 15000 == 0)
        std::fprintf(stderr, "[spu2] %.1f voices per batch (attack %.1f decay %.1f sustain %.1f release %.1f)\n", static_cast<double>(active) / ticks,
                     static_cast<double>(phases[1]) / ticks, static_cast<double>(phases[2]) / ticks, static_cast<double>(phases[3]) / ticks, static_cast<double>(phases[4]) / ticks);
    if (output) {
        if (!g_first_tick) g_first_tick = kernel::now();
        g_last_tick = kernel::now();
    }
    if (output && !g_output_suppressed) {
        g_chip_wav.write(out, kBatch);
        g_out_wav.write(out, kBatch);
        if (g_sink) g_sink(out, kBatch);
    }
    feed_input(0);
    feed_input(1);
    g_next_tick += kBatch * kCyclesPerSample;
    kernel::schedule(g_next_tick, kernel::Job{kernel::kJobSpuTick});
}

constexpr std::uint32_t kTransferIrq = 1;

void keep_ticking() {
    if (g_tick_pending) return;
    g_tick_pending = true;
    g_next_tick = kernel::now() + kBatch * kCyclesPerSample;
    kernel::schedule(g_next_tick, kernel::Job{kernel::kJobSpuTick});
}

std::uint32_t set_hi(std::uint32_t address, std::uint32_t v) { return ((v & 0xFu) << 16) | (address & 0xFFFFu); }
std::uint32_t set_lo(std::uint32_t address, std::uint32_t v) { return (address & 0xF0000u) | (v & 0xFFFFu); }

unsigned samples_into_batch() {
    const std::uint64_t now = kernel::now(), batch = g_next_tick - kBatch * kCyclesPerSample;
    return now <= batch ? 0u : static_cast<unsigned>(std::min<std::uint64_t>((now - batch) / kCyclesPerSample, kBatch));
}

std::uint32_t envx(const Voice &v) {
    if (v.phase != kAttack || v.env.level || v.env.counter) return static_cast<std::uint32_t>(v.env.level);
    Phase phase = v.phase;
    Envelope env = v.env;
    const EnvRate rate = phase_rate(v, phase);
    for (unsigned n = v.kon_sample, end = samples_into_batch(); n < end && phase == kAttack; ++n) step_envelope(phase, env, v.adsr1, rate);
    return static_cast<std::uint32_t>(env.level);
}

std::uint32_t read_voice(Core &k, std::uint32_t off) {
    if (off < 0x180u) {
        const Voice &v = k.voices[off >> 4];
        switch (off & 0xFu) {
        case 0x0: return v.voll;
        case 0x2: return v.volr;
        case 0x4: return v.pitch;
        case 0x6: return v.adsr1;
        case 0x8: return v.adsr2;
        case 0xA: return envx(v);
        case 0xC: return static_cast<std::uint32_t>(v.vol[0].level);
        default: return static_cast<std::uint32_t>(v.vol[1].level);
        }
    }
    const Voice &v = k.voices[(off - 0x1C0u) / 12];
    const std::uint32_t nax = (v.block[0] + 1 + (v.position >> 14)) & kRamMask;
    switch ((off - 0x1C0u) % 12) {
    case 0: return v.ssa >> 16;
    case 2: return v.ssa & 0xFFFFu;
    case 4: return v.lsax >> 16;
    case 6: return v.lsax & 0xFFFFu;
    case 8: return nax >> 16;
    default: return nax & 0xFFFFu;
    }
}

bool trace_sweep(std::uint32_t value) {
    static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
    static int reported = 0;
    return trace && (value & 0x8000u) && !snapshot::speculating() && reported++ < 40;
}

bool just_keyed_on(const Voice &v) {
    return v.phase == kAttack && !v.env.level && !v.env.counter && !v.position && v.block[0] == (v.ssa & kRamMask) && v.kon_sample == samples_into_batch();
}

void start_moved(Voice &v, std::uint32_t ssa) {
    const bool again = just_keyed_on(v);
    v.ssa = ssa;
    if (again) key_on(v);
}

void write_voice(Core &k, std::uint32_t off, std::uint32_t value) {
    if (off < 0x180u) {
        Voice &v = k.voices[off >> 4];
        switch (off & 0xFu) {
        case 0x0:
            if (trace_sweep(value)) std::fprintf(stderr, "[spu2] voice volume sweep L 0x%04X (voice %u)\n", value, off >> 4);
            v.voll = static_cast<std::uint16_t>(value);
            if (!(value & 0x8000u)) v.vol[0].level = static_cast<std::int16_t>(value << 1);
            break;
        case 0x2:
            if (trace_sweep(value)) std::fprintf(stderr, "[spu2] voice volume sweep R 0x%04X (voice %u)\n", value, off >> 4);
            v.volr = static_cast<std::uint16_t>(value);
            if (!(value & 0x8000u)) v.vol[1].level = static_cast<std::int16_t>(value << 1);
            break;
        case 0x4: v.pitch = static_cast<std::uint16_t>(value); break;
        case 0x6: v.adsr1 = static_cast<std::uint16_t>(value); break;
        case 0x8: v.adsr2 = static_cast<std::uint16_t>(value); break;
        case 0xA: v.env.level = static_cast<std::int16_t>(value); break;
        default: break;
        }
        return;
    }
    Voice &v = k.voices[(off - 0x1C0u) / 12];
    switch ((off - 0x1C0u) % 12) {
    case 0: start_moved(v, set_hi(v.ssa, value)); break;
    case 2: start_moved(v, set_lo(v.ssa, value)); break;
    case 4: v.lsax = set_hi(v.lsax, value); loop_moved(v); break;
    case 6: v.lsax = set_lo(v.lsax, value); loop_moved(v); break;
    case 8: v.next = set_hi(v.next, value); break;
    default: v.next = set_lo(v.next, value); break;
    }
}

bool trace_kon() {
    static const bool on = std::getenv("PS2_TRACE_KON") != nullptr;
    return on;
}
double trace_time() { return g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0; }

bool kon_late() {
    static const bool on = std::getenv("PS2_SPU2_KON_LATE") != nullptr;
    return on;
}

void key(Core &k, std::uint32_t mask, bool on) {
    for (int i = 0; i < 24; ++i) {
        if (!(mask & (1u << i))) continue;
        Voice &v = k.voices[i];
        if (trace_kon())
            std::fprintf(stderr, "[kon] %.4f s core %d voice %d %s (pending %d phase %d env %d end %d ssa 0x%05X)\n", trace_time(), static_cast<int>(&k - g_cores), i,
                         on ? "on" : "off", v.key_on ? 1 : 0, static_cast<int>(v.phase), v.env.level, v.end ? 1 : 0, v.ssa);
        if (on) {
            v.key_on = true;
            v.kon_sample = static_cast<std::uint8_t>(samples_into_batch());
            if (!kon_late()) key_on(v);
        } else if (v.key_on) v.key_on = false;
        else if (just_keyed_on(v)) {}
        else if (v.phase != kOff && v.phase != kRelease) {
            v.phase = kRelease;
            v.env.counter = 0;
        }
        if (snapshot::speculating()) continue;
        Bucket &b = bucket();
        const int c = static_cast<int>(&k - g_cores);
        if (on) {
            bool data = false;
            for (unsigned w = 0; w < 8; ++w) data |= g_ram[(v.ssa + w) & kRamMask] != 0;
            bump(b.kon[c]);
            bump(g_totals.kon[c]);
            if (!data) {
                bump(b.blank_kon[c]);
                bump(g_totals.blank_kon[c]);
            }
            stamp(g_totals.last_kon[c]);
        } else {
            bump(b.koff[c]);
            bump(g_totals.koff[c]);
        }
    }
}

constexpr std::uint32_t kStatx = 0x344, kReady = 0x80, kBusy = 0x400, kBusyUntil = 0x3C8;
void transfer_ended(Core &k) {
    std::uint16_t &statx = k.regs[kStatx >> 1];
    statx = static_cast<std::uint16_t>((statx & ~kBusy) | (k.attr & 0x30u ? kReady : 0u));
}
std::uint32_t status(Core &k) {
    std::uint64_t until;
    std::memcpy(&until, &k.regs[kBusyUntil >> 1], sizeof until);
    if ((k.regs[kStatx >> 1] & kBusy) && kernel::now() >= until) transfer_ended(k);
    return k.regs[kStatx >> 1];
}
void transfer_started(Core &k, std::uint64_t until) {
    k.regs[kStatx >> 1] = static_cast<std::uint16_t>((k.regs[kStatx >> 1] & ~kReady) | kBusy);
    std::memcpy(&k.regs[kBusyUntil >> 1], &until, sizeof until);
}
void set_transfer_mode(Core &k, std::uint32_t before, std::uint32_t attr) {
    const std::uint32_t statx = status(k);
    if (!(attr & 0x30u) && !(statx & kBusy)) k.regs[kStatx >> 1] = static_cast<std::uint16_t>(statx & ~kReady);
    else if (!(before & 0x30u) && (attr & 0x30u)) k.regs[kStatx >> 1] = static_cast<std::uint16_t>(statx | kReady);
}

std::uint32_t read_core(int core, std::uint32_t off) {
    Core &k = g_cores[core];
    if (trace_kon() && off < 0x180u && (off & 0xFu) == 0xA && k.voices[off >> 4].key_on)
        std::fprintf(stderr, "[kon] %.4f s core %d voice %u: ENVX read (%d) while its key on waits\n", trace_time(), core, off >> 4, k.voices[off >> 4].env.level);
    if (off < 0x180u || (off >= 0x1C0u && off < 0x2E0u)) return read_voice(k, off);
    switch (off) {
    case 0x19A: return k.attr;
    case 0x19C: return k.irqa >> 16;
    case 0x19E: return k.irqa & 0xFFFFu;
    case 0x1A8: return k.tsa >> 16;
    case 0x1AA: return k.tsa & 0xFFFFu;
    case 0x1B0: return k.admas;
    case 0x340:
    case 0x342: {
        std::uint32_t endx = 0;
        for (int i = 0; i < 24; ++i)
            if (k.voices[i].end) endx |= 1u << i;
        if (trace_kon())
            for (int i = 0; i < 24; ++i)
                if (k.voices[i].key_on && k.voices[i].end)
                    std::fprintf(stderr, "[kon] %.4f s core %d voice %d: ENDX read says ended while its key on waits\n", trace_time(), core, i);
        return off == 0x340 ? endx & 0xFFFFu : endx >> 16;
    }
    case 0x344: return status(k);
    default: return k.regs[off >> 1];
    }
}

void write_core(int core, std::uint32_t off, std::uint32_t value) {
    Core &k = g_cores[core];
    static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
    if (trace && off >= 0x180u && !(off >= 0x1C0u && off < 0x2E0u) && off != 0x1AC)
        std::fprintf(stderr, "[spu2] %.3f s core %d reg 0x%03X = 0x%04X\n", g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, core, off,
                     value);
    if (off < 0x180u || (off >= 0x1C0u && off < 0x2E0u)) {
        write_voice(k, off, value);
        return;
    }
    if (off == 0x344) return;
    k.regs[off >> 1] = static_cast<std::uint16_t>(value);
    switch (off) {
    case 0x19A:
        set_transfer_mode(k, k.attr, value);
        k.attr = static_cast<std::uint16_t>(value);
        if (!(value & 0x40u)) k.irq = false;
        break;
    case 0x19C: k.irqa = set_hi(k.irqa, value); break;
    case 0x19E: k.irqa = set_lo(k.irqa, value); break;
    case 0x1A0: key(k, value, true); break;
    case 0x1A2: key(k, value << 16, true); break;
    case 0x1A4: key(k, value, false); break;
    case 0x1A6: key(k, value << 16, false); break;
    case 0x1A8: k.tsa = set_hi(k.tsa, value); break;
    case 0x1AA: k.tsa = set_lo(k.tsa, value); break;
    case 0x1AC:
        check_irq(k.tsa, 1);
        g_ram[k.tsa] = static_cast<std::uint16_t>(value);
        k.tsa = (k.tsa + 1) & kRamMask;
        if (!snapshot::speculating()) {
            bump(g_totals.upload_bytes[core], 2);
            stamp(g_totals.last_upload[core]);
        }
        break;
    case 0x1B0:
        k.admas = static_cast<std::uint16_t>(value);
        if (!value) k.input_count = k.input_read = 0;
        break;
    case 0x340:
        for (int i = 0; i < 16; ++i) k.voices[i].end = false;
        break;
    case 0x342:
        for (int i = 16; i < 24; ++i) k.voices[i].end = false;
        break;
    default: break;
    }
}

std::uint16_t *master_reg(int core, std::uint32_t off) {
    Core &k = g_cores[core];
    switch (off) {
    case 0x0: return &k.mvol[0];
    case 0x2: return &k.mvol[1];
    case 0x4: return &k.evol[0];
    case 0x6: return &k.evol[1];
    case 0x8: return &k.avol[0];
    case 0xA: return &k.avol[1];
    case 0xC: return &k.bvol[0];
    case 0xE: return &k.bvol[1];
    case 0x10: case 0x12: case 0x14: case 0x16: case 0x18: case 0x1A: case 0x1C: case 0x1E: case 0x20: case 0x22: case 0x24: case 0x26:
        return &k.regs[(0x3E0 >> 1) + (off - 0x10) / 2];
    default: return nullptr;
    }
}

std::uint32_t read_global(std::uint32_t off) {
    switch (off) {
    case 0x7C0: return g_spdif_out;
    case 0x7C2: return (g_cores[0].irq ? 4u : 0u) | (g_cores[1].irq ? 8u : 0u);
    case 0x7C6: return g_spdif_mode;
    case 0x7C8: return g_spdif_media;
    default: return 0;
    }
}

void write_global(std::uint32_t off, std::uint32_t value) {
    switch (off) {
    case 0x7C0: g_spdif_out = static_cast<std::uint16_t>(value); break;
    case 0x7C6: g_spdif_mode = static_cast<std::uint16_t>(value); break;
    case 0x7C8: g_spdif_media = static_cast<std::uint16_t>(value); break;
    default: break;
    }
}

}

constexpr std::uint32_t kIdleBlock = 0x2800;

void reset() {
    kernel::register_job(kernel::kJobSpuTick, [](const kernel::Job &j) { j.a == kTransferIrq ? check_irq(j.b, 1) : tick(); });
    std::fill(g_ram.begin(), g_ram.end(), 0);
    for (Core &k : g_cores) {
        k = Core{};
        k.mvol[0] = k.mvol[1] = 0;
        for (std::uint32_t off = 0x188; off < 0x198; off += 4) {
            k.regs[off >> 1] = 0xFFFF;
            k.regs[(off + 2) >> 1] = 0x00FF;
        }
        k.regs[0x198 >> 1] = &k == &g_cores[0] ? 0xFF0 : 0xFFC;
        k.regs[kStateMark >> 1] = kStateNow;
        k.regs[kStatx >> 1] = kReady;
        for (Voice &v : k.voices) {
            v.pitch = 0x3FFF;
            v.ssa = v.lsax = v.next = v.block[0] = v.block[1] = kIdleBlock;
            v.end = true;
        }
    }
    for (std::uint32_t at : {kIdleBlock, 0xE870u}) std::fill_n(g_ram.begin() + at, 8, std::uint16_t{0x0707});
    std::memset(g_block_end, 0, sizeof g_block_end);
    std::memset(g_reverb_history, 0, sizeof g_reverb_history);
    g_spdif_out = g_spdif_mode = g_spdif_media = 0;
    g_next_tick = 0;
    g_tick_pending = false;
    if (snapshot::speculating()) return;
    g_reverb_off = os::env("PS2_SPU2_REVERB") == "0";
    g_first_tick = g_last_tick = 0;
    clear_summary();
    const std::string chip = os::env("PS2_DUMP_AUDIO"), out = os::env("PS2_AUDIO_DUMP");
    if (!chip.empty() && g_chip_wav.open(chip)) std::fprintf(stderr, "[spu2] writing the sound chip's output to %s\n", chip.c_str());
    if (!out.empty() && out != chip && !g_sink && g_out_wav.open(out)) std::fprintf(stderr, "[spu2] writing the sound to %s (no sound device)\n", out.c_str());
    if (g_chip_wav || g_out_wav) {
        static const bool registered = (os::at_exit([] { g_chip_wav.close(); g_out_wav.close(); }), true);
        static_cast<void>(registered);
    }
}

void restart_ticks() { g_tick_pending = false; }

std::uint16_t *ram() { return g_ram.data(); }

std::uint32_t read(std::uint32_t a, unsigned size) {
    keep_ticking();
    const std::uint32_t off = a & 0x7FEu;
    std::uint32_t value = 0;
    if (off < 0x760u) value = read_core((off & 0x400u) ? 1 : 0, off & 0x3FEu);
    else if (off < 0x7B0u) {
        if (const std::uint16_t *reg = master_reg((off - 0x760u) / 0x28, (off - 0x760u) % 0x28)) value = *reg;
    } else value = read_global(off);
    if (size == 4) value |= read(a + 2, 2) << 16;
    return value;
}

void write(std::uint32_t a, std::uint32_t v, unsigned size) {
    keep_ticking();
    if (size == 4) {
        write(a, v & 0xFFFFu, 2);
        write(a + 2, v >> 16, 2);
        return;
    }
    const std::uint32_t off = a & 0x7FEu;
    v &= 0xFFFFu;
    if (off < 0x760u) write_core((off & 0x400u) ? 1 : 0, off & 0x3FEu, v);
    else if (off < 0x7B0u) {
        const std::uint32_t core = (off - 0x760u) / 0x28, at = (off - 0x760u) % 0x28;
        if (at < 4) set_master(g_cores[core], at / 2, static_cast<std::uint16_t>(v));
        else if (at != 0x10 && at != 0x12) {
            if (std::uint16_t *reg = master_reg(static_cast<int>(core), at)) *reg = static_cast<std::uint16_t>(v);
        }
        static const bool trace = std::getenv("PS2_TRACE_SPU2") != nullptr;
        if (trace)
            std::fprintf(stderr, "[spu2] %.3f s core %u master reg 0x%02X = 0x%04X\n", g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0,
                         (off - 0x760u) / 0x28, (off - 0x760u) % 0x28, v);
    } else write_global(off, v);
}

namespace {

static_assert(kInputFrames == kRingWords, "the input buffer runs in step with the output rings");
void align_input(Core &k) {
    const auto pos = static_cast<unsigned>(g_next_tick / (kBatch * kCyclesPerSample) % (kRingWords / kBatch) * kBatch);
    const unsigned silence = kInputFrames / 2 - pos % (kInputFrames / 2);
    k.input_read = pos;
    for (unsigned i = 0; i < silence; ++i) k.input[(pos + i) % kInputFrames][0] = k.input[(pos + i) % kInputFrames][1] = 0;
    k.input_count = silence;
}

}

void dma(int core, std::uint32_t madr, std::uint32_t words, bool to_spu, int channel) {
    keep_ticking();
    Core &k = g_cores[core];
    if (to_spu && (k.admas & (1u << core))) {
        static const bool trace_adma = std::getenv("PS2_TRACE_ADMA") != nullptr;
        if (trace_adma) std::fprintf(stderr, "[adma] core %d dma of %u bytes from 0x%06X at %.4f s, %u frames already waiting, %zu transfers queued\n", core, words * 4, madr,
                                                        g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, k.input_count, k.transfers.size());
        if (!k.input_count && k.transfers.empty()) align_input(k);
        k.transfers.push_back(Transfer{madr, words * 4, channel});
        feed_input(core);
        return;
    }
    const std::uint32_t halfwords = words * 2;
    for (unsigned c = 0; c < 2; ++c) {
        const Core &waiting = g_cores[c];
        const std::uint32_t ahead = (waiting.irqa - k.tsa) & kRamMask;
        if (!(waiting.attr & 0x40u) || waiting.irq || ahead == 0 || ahead >= halfwords) continue;
        kernel::schedule(kernel::now() + 64 + static_cast<std::uint64_t>(std::min(halfwords, (ahead / 256 + 1) * 256)) * 24, kernel::Job{kernel::kJobSpuTick, kTransferIrq, waiting.irqa});
    }
    for (std::uint32_t i = 0; i < halfwords; ++i) {
        std::uint16_t *spu = &g_ram[(k.tsa + i) & kRamMask];
        std::uint8_t *iop = ram_ptr(madr + i * 2);
        if (to_spu) std::memcpy(spu, iop, 2);
        else std::memcpy(iop, spu, 2);
    }
    k.tsa = (k.tsa + halfwords) & kRamMask;
    if (to_spu && !snapshot::speculating()) {
        bump(bucket().upload_bytes[core], words * 4);
        bump(g_totals.upload_bytes[core], words * 4);
        bump(g_totals.uploads[core]);
        stamp(g_totals.last_upload[core]);
    }
    const std::uint64_t end = kernel::now() + 64 + static_cast<std::uint64_t>(words) * 48;
    transfer_started(k, end);
    if (channel >= 0) kernel::schedule(end, kernel::Job{kernel::kJobDmaDone, static_cast<std::uint32_t>(channel)});
}

void dma_stop(int core) {
    Core &k = g_cores[core];
    static const bool trace_adma = std::getenv("PS2_TRACE_ADMA") != nullptr;
    if (trace_adma && !k.transfers.empty())
        std::fprintf(stderr, "[adma] core %d dma stopped at %.4f s, %zu transfers dropped, %u frames waiting\n", core,
                     g_first_tick ? static_cast<double>(kernel::now() - g_first_tick) / 36864000.0 : 0.0, k.transfers.size(), k.input_count);
    k.transfers.clear();
    if (k.regs[kStatx >> 1] & kBusy) transfer_ended(k);
    kernel::cancel(kernel::kJobDmaDone, core == 0 ? 4u : 7u);
    if (!snapshot::speculating()) {
        bump(g_totals.adma_stops[core]);
        stamp(g_totals.last_stop[core]);
    }
}

void set_sink(std::function<void(const std::int16_t *, std::size_t)> sink) { g_sink = std::move(sink); }
void set_output_suppressed(bool suppressed) { g_output_suppressed = suppressed; }

void dump_voices() {
    for (int c = 0; c < 2; ++c) {
        const Core &k = g_cores[c];
        std::fprintf(stderr, "[spu2] core %d master volume %04X %04X dry %04X %04X wet %04X %04X input %04X %04X attr %04X admas %04X\n", c, k.mvol[0], k.mvol[1], k.avol[0], k.avol[1],
                     k.evol[0], k.evol[1], k.bvol[0], k.bvol[1], k.attr, k.admas);
        std::fprintf(stderr, "[spu2] core %d registers from 0x180:", c);
        for (std::uint32_t off = 0x180; off < 0x400; off += 2)
            if (!(off >= 0x1C0 && off < 0x2E0) && k.regs[off >> 1]) std::fprintf(stderr, " %03X=%04X", off, k.regs[off >> 1]);
        std::fprintf(stderr, "\n");
    }
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 24; ++i) {
            const Voice &v = g_cores[c].voices[i];
            if (v.phase == kOff && !v.end) continue;
            const std::uint16_t header = g_ram[v.block[0] & kRamMask];
            std::fprintf(stderr, "[spu2] core %d voice %d phase %d ssa 0x%05X lsax 0x%05X block 0x%05X flags %X next 0x%05X pitch 0x%04X env %d end %d\n", c, i,
                         static_cast<int>(v.phase), v.ssa, v.lsax, v.block[0], header >> 8, v.next, v.pitch, v.env.level, v.end ? 1 : 0);
        }
}

void dump_audio(const char *) {
    g_chip_wav.close();
    g_out_wav.close();
}

}

namespace ps2::iop::spu2 {

namespace {

void adopt(Core &k) {
    if (k.regs[kStateMark >> 1] == kStateNow) return;
    k.regs[kStateMark >> 1] = kStateNow;
    k.regs[kStatx >> 1] = k.attr & 0x30u ? kReady : 0;
    for (unsigned side = 0; side < 2; ++side) {
        k.regs[(kMasterLevel >> 1) + side] = static_cast<std::uint16_t>(k.mvol[side] & 0x8000u ? k.mvol[side] & 0x2000u ? 0 : 0x7FFF : k.mvol[side] << 1);
        k.regs[(kMasterCounter >> 1) + side] = 0;
    }
    if (!k.regs[0x198 >> 1]) k.regs[0x198 >> 1] = &k == &g_cores[0] ? 0xFF0 : 0xFFC;
}

}

void state(ps2::state::Stream &s) {
    s.tag("spu2");
    if (s.count(g_ram.size()) != g_ram.size()) throw std::runtime_error("invalid SPU2 RAM size");
    s.pages(g_ram.data(), g_ram.size() * sizeof(g_ram[0]));
    if (s.transient()) {
        s.pod(g_block_end);
        s.pod(g_reverb_history);
    } else if (s.loading()) {
        for (ReverbHistory &h : g_reverb_history) h = {};
    }
    for (Core &k : g_cores) {
        s.pod(k.voices);
        if (!s.transient() && s.loading())
            for (const Voice &v : k.voices)
                for (int i = 0; i < 2; ++i) block_end(v)[i] = (g_ram[v.block[i] & kRamMask] >> 8) & 1u;
        s.pod(k.attr);
        s.pod(k.admas);
        s.pod(k.irqa);
        s.pod(k.tsa);
        s.pod(k.mvol);
        s.pod(k.bvol);
        s.pod(k.avol);
        s.pod(k.evol);
        s.pod(k.irq);
        s.pod(k.input);
        s.pod(k.input_read);
        s.pod(k.input_count);
        s.deque(k.transfers, [&s](Transfer &t) {
            s.pod(t.madr);
            s.pod(t.bytes);
            s.pod(t.channel);
        });
        s.pod(k.regs);
        if (s.loading()) adopt(k);
    }
    s.pod(g_spdif_out);
    s.pod(g_spdif_mode);
    s.pod(g_spdif_media);
    s.pod(g_next_tick);
    s.pod(g_tick_pending);
}

}

namespace ps2::iop::spu2 {

namespace {

struct Window {
    std::uint64_t kon[2] = {}, koff[2] = {}, blank_kon[2] = {}, upload[2] = {}, adma[2] = {};
    std::uint32_t peak_pre[2] = {}, peak_out = 0;
};

Window window(std::uint64_t now) {
    Window w;
    const std::uint64_t current = now / kClockHz + 1;
    for (const Bucket &b : g_buckets) {
        const std::uint64_t second = b.second.load(std::memory_order_relaxed);
        if (!second || second > current || current - second >= kWindowSeconds) continue;
        for (int c = 0; c < 2; ++c) {
            w.kon[c] += b.kon[c].load(std::memory_order_relaxed);
            w.koff[c] += b.koff[c].load(std::memory_order_relaxed);
            w.blank_kon[c] += b.blank_kon[c].load(std::memory_order_relaxed);
            w.upload[c] += b.upload_bytes[c].load(std::memory_order_relaxed);
            w.adma[c] += b.adma_bytes[c].load(std::memory_order_relaxed);
            w.peak_pre[c] = std::max(w.peak_pre[c], b.peak_pre[c].load(std::memory_order_relaxed));
        }
        w.peak_out = std::max(w.peak_out, b.peak_out.load(std::memory_order_relaxed));
    }
    return w;
}

std::string text(const char *format, ...) __attribute__((format(printf, 1, 2)));
std::string text(const char *format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    return buffer;
}

std::string ago(std::uint64_t stamp, std::uint64_t now) {
    if (!stamp) return "never";
    const double seconds = stamp - 1 > now ? 0.0 : static_cast<double>(now - (stamp - 1)) / static_cast<double>(kClockHz);
    return text("%.1f s ago", seconds);
}

bool volume_set(std::uint32_t reg) { return (reg & 0x8000u) || (reg & 0x7FFFu); }

}

std::string summary() {
    constexpr auto kRelaxed = std::memory_order_relaxed;
    const std::uint64_t now = kernel::now();
    const Window w = window(now);
    const Totals &t = g_totals;
    const auto sum2 = [](const Counter64 (&a)[2]) { return a[0].load(kRelaxed) + a[1].load(kRelaxed); };
    const auto sum2w = [](const std::uint64_t (&a)[2]) { return a[0] + a[1]; };
    const std::uint64_t batches = t.batches.load(kRelaxed);
    std::string out;
    if (!batches) return "    the game has not used the sound chip yet (no sound batch has been made since the runner started)\n";

    out += text("    sound chip:      running, %llu batches made since start, the last one %s\n", static_cast<unsigned long long>(batches), ago(t.last_batch.load(kRelaxed), now).c_str());
    out += "    (\"last 5 s\" below = the last 4 to 5 seconds of the game's own time)\n";
    for (int c = 0; c < 2; ++c)
        out += text("    voices started:  core %d: last 5 s %llu on / %llu off; since start %llu on / %llu off (last start %s)\n", c, static_cast<unsigned long long>(w.kon[c]),
                    static_cast<unsigned long long>(w.koff[c]), static_cast<unsigned long long>(t.kon[c].load(kRelaxed)), static_cast<unsigned long long>(t.koff[c].load(kRelaxed)),
                    ago(t.last_kon[c].load(kRelaxed), now).c_str());
    out += text("    start data:      %llu of the %llu voices started since start had only zeros at their start address (last 5 s: %llu of %llu)\n",
                static_cast<unsigned long long>(sum2(t.blank_kon)), static_cast<unsigned long long>(sum2(t.kon)), static_cast<unsigned long long>(sum2w(w.blank_kon)),
                static_cast<unsigned long long>(sum2w(w.kon)));
    for (int c = 0; c < 2; ++c) {
        out += text("    playing now:     core %d: %u voices (%u not sent to the mixer)\n", c, g_live.playing[c].load(kRelaxed), g_live.keyed_no_mixer[c].load(kRelaxed));
        for (const VoiceNote &n : g_live.notes[c]) {
            const std::uint32_t w0 = n.w[0].load(kRelaxed), w1 = n.w[1].load(kRelaxed);
            if (!(w0 & 0x80000000u)) continue;
            static const char *const kPhase[] = {"off", "attack", "decay", "sustain", "release"};
            const std::uint32_t flags = w1 >> 16, phase = (w0 >> 20) & 7u;
            out += text("                     voice %u: start 0x%05X, pitch 0x%04X (0x1000 = normal), volume left %s right %s, %s, %s, %s, envelope %u of 32767\n", (w0 >> 24) & 31u, w0 & 0xFFFFFu,
                        w1 & 0xFFFFu, (flags & kNoteFlagVoll) ? "set" : "ZERO", (flags & kNoteFlagVolr) ? "set" : "ZERO", (flags & kNoteFlagData) ? "data at start" : "NO DATA at start (zeros)",
                        (flags & kNoteFlagMixed) ? "sent to the mixer" : "NOT sent to the mixer", phase < 5 ? kPhase[phase] : "?", n.w[2].load(kRelaxed));
        }
    }
    for (int c = 0; c < 2; ++c)
        out += text("    sound data in:   core %d: last 5 s %llu bytes into sound memory; since start %llu bytes in %llu transfers (last %s)\n", c, static_cast<unsigned long long>(w.upload[c]),
                    static_cast<unsigned long long>(t.upload_bytes[c].load(kRelaxed)), static_cast<unsigned long long>(t.uploads[c].load(kRelaxed)), ago(t.last_upload[c].load(kRelaxed), now).c_str());
    bool stream_stopped = false, stream_flowing = false;
    for (int c = 0; c < 2; ++c) {
        const bool on = (g_live.admas[c].load(kRelaxed) & (1u << c)) != 0;
        out += text("    stream (ADMA):   core %d: %s, last 5 s %llu bytes moved, since start %llu bytes (last %s), %u blocks waiting, stopped by the game %llu times\n", c, on ? "ON" : "off",
                    static_cast<unsigned long long>(w.adma[c]), static_cast<unsigned long long>(t.adma_bytes[c].load(kRelaxed)), ago(t.last_adma[c].load(kRelaxed), now).c_str(),
                    g_live.queued[c].load(kRelaxed), static_cast<unsigned long long>(t.adma_stops[c].load(kRelaxed)));
        if (on && !w.adma[c] && t.adma_bytes[c].load(kRelaxed)) stream_stopped = true;
        if (w.adma[c]) stream_flowing = true;
    }
    for (int c = 0; c < 2; ++c) {
        const std::uint32_t l = g_live.mvol[c][0].load(kRelaxed), r = g_live.mvol[c][1].load(kRelaxed), bl = g_live.bvol[c][0].load(kRelaxed), br = g_live.bvol[c][1].load(kRelaxed);
        const bool set = volume_set(l) || volume_set(r);
        out += text("    volumes:         core %d: master %s (0x%04X 0x%04X), stream input %s (0x%04X 0x%04X), core %s\n", c, set ? "not zero" : "ZERO", l, r, (volume_set(bl) || volume_set(br)) ? "not zero" : "ZERO", bl, br,
                    (g_live.attr[c].load(kRelaxed) & 0x8000u) ? "enabled" : "NOT enabled");
    }
    out += text("    loudness:        last 5 s: loudest output sample %u of 32767 (core 0 before its master volume %u, core 1 %u); since start %u\n", w.peak_out, w.peak_pre[0], w.peak_pre[1], t.peak_out.load(kRelaxed));

    const bool playing_now = g_live.playing[0].load(kRelaxed) + g_live.playing[1].load(kRelaxed) > 0;
    const bool active = sum2w(w.kon) > 0 || playing_now || stream_flowing;
    const bool ever_started = sum2(t.kon) > 0 || sum2(t.adma_bytes) > 0;
    std::string meaning;
    if (!ever_started) {
        meaning = sum2(t.upload_bytes) ? "sound data was loaded, but no voice was ever started and no stream ever ran: the game's sound driver has not played anything yet."
                                       : "no sound data was ever loaded and no voice or stream was ever started: the game's sound driver is probably not running.";
    } else if (active && w.peak_out == 0) {
        int muted_core = -1, quiet_stream = -1;
        for (int c = 0; c < 2; ++c) {
            if (w.peak_pre[c] && !volume_set(g_live.mvol[c][0].load(kRelaxed)) && !volume_set(g_live.mvol[c][1].load(kRelaxed))) muted_core = c;
            if (w.adma[c] && !volume_set(g_live.bvol[c][0].load(kRelaxed)) && !volume_set(g_live.bvol[c][1].load(kRelaxed))) quiet_stream = c;
        }
        if (muted_core >= 0) meaning = text("core %d makes sound but its master volume is zero, so nothing comes out.", muted_core);
        else if (quiet_stream >= 0) meaning = text("the stream of core %d is moving but its input volume is zero, so nothing comes out.", quiet_stream);
        else if (sum2w(w.kon) && sum2w(w.blank_kon) == sum2w(w.kon)) meaning = "voices are started but silent: the sound data at all their start addresses is zeros, so the sound bank probably did not land correctly in sound memory.";
        else if (!w.peak_pre[0] && !w.peak_pre[1]) meaning = "voices or the stream are active but silent before the master volume (voice volumes, envelopes or the mixer routing are zero).";
        else meaning = "sound is made before the master volume but nothing comes out of the chip.";
    } else if (!active) {
        meaning = stream_stopped ? "nothing plays right now and the stream is switched on but no data moved in the last 5 s: the streaming transfer has stopped (or the game paused it)."
                                 : "nothing plays right now (no voice started and no stream data in the last 5 s); sounds that should be heard now are not being started.";
    } else {
        meaning = "sound is coming out of the chip; if it is not heard, look after the chip (the sound device or the window's volume).";
    }
    out += "    reading:         " + meaning + "\n";
    return out;
}

}
