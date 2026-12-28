// SPDX-License-Identifier: GPL-3.0-or-later
// Based on PCSX2 texture replacement conventions (https://github.com/PCSX2/pcsx2).
// Copyright (C) PCSX2 Dev Team and contributors.
// The names PCSX2 gives the textures of a game and the replacement pack that uses them: the hash of a texture's
// contents, the hash of its palette, the format bits and the file name they make up.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <algorithm>
#include <cctype>
#include <string>
#include <vector>
#include "ps2/os.hpp"

namespace ps2::gs::gpu::pcsx2tex {

inline std::string pack_log_name(const std::string &text) {
    const auto sep = [](char c) { return c == '/' || c == '\\'; };
    std::string rest = text;
    while (rest.size() > 1 && sep(rest.back())) rest.pop_back();
    const auto cut = std::find_if(rest.rbegin(), rest.rend(), sep);
    std::string last = (cut == rest.rend()) ? rest : std::string(cut.base(), rest.end());
    if (last.empty()) last = rest;
    std::string parent;
    if (cut != rest.rend()) {
        const std::string head(rest.begin(), cut.base() - 1);
        const auto cut2 = std::find_if(head.rbegin(), head.rend(), sep);
        parent = (cut2 == head.rend()) ? head : std::string(cut2.base(), head.end());
    }
    std::string user = os::env("USERNAME");
    if (user.empty()) user = os::env("USER");
    const auto same = [&](const std::string &part) {
        return !user.empty() && user.size() == part.size() &&
               std::equal(user.begin(), user.end(), part.begin(),
                          [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
    };
    if (same(last)) last = "<user>";
    if (same(parent)) parent = "<user>";
    const auto control = [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == '\x7f'; };
    last.erase(std::remove_if(last.begin(), last.end(), control), last.end());
    parent.erase(std::remove_if(parent.begin(), parent.end(), control), parent.end());
    return parent.empty() ? last : parent + "/" + last;
}

inline constexpr std::uint32_t override_alpha_to_gs(std::uint32_t a) { return (a * 128u + 127u) / 255u; }

inline constexpr std::size_t kMaxPackFiles = 65536;
inline constexpr std::size_t kMaxPackVisited = 262144;
inline constexpr std::size_t kMaxPackPathBytes = 16u << 20;

struct Memory {
    const std::uint8_t *bytes = nullptr;
    const std::uint32_t *swizzle = nullptr;
    std::uint32_t base = 0;
    std::uint32_t row_pages = 0;
    std::uint32_t table = 0;
    std::uint32_t page_w = 64;
    std::uint32_t page_h = 32;
    std::uint32_t swizzle_words = 0;
};

struct Setup {
    std::uint32_t psm = 0;
    std::uint32_t tw = 0, th = 0;
    std::uint32_t ta0 = 0, ta1 = 0;
    bool aem = false;
    std::uint32_t region_minx = 0, region_miny = 0;
    std::uint32_t region_maxx = 0, region_maxy = 0;
};

struct Clamp {
    std::uint32_t wms = 0, wmt = 0;
    std::uint32_t minu = 0, maxu = 0;
    std::uint32_t minv = 0, maxv = 0;
};

struct Name {
    std::uint64_t tex0_hash = 0;
    std::uint64_t clut_hash = 0;
    std::uint32_t bits = 0;
    std::uint32_t region_w = 0;
    std::uint32_t region_h = 0;
    bool operator==(const Name &other) const = default;
    bool operator<(const Name &other) const
    {
        if (tex0_hash != other.tex0_hash) return tex0_hash < other.tex0_hash;
        if (clut_hash != other.clut_hash) return clut_hash < other.clut_hash;
        if (bits != other.bits) return bits < other.bits;
        if (region_w != other.region_w) return region_w < other.region_w;
        return region_h < other.region_h;
    }
};

std::uint64_t hash_texture(const Memory &memory, const Setup &setup);

std::uint64_t hash_texture_levels(const Memory *memories, const Setup *setups, std::size_t count);

std::uint64_t hash_clut(const std::uint32_t *clut, std::uint32_t entries);

std::uint32_t name_bits(const Setup &setup);

std::string filename(const Name &name, bool palette);
bool parse_filename(const std::string &file, Name &name, bool &palette);

class Pack {
public:
    bool load(const std::string &directory, bool *reported_error = nullptr,
              std::size_t *skipped_out = nullptr, bool log_skipped = false);
    bool empty() const { return files_.empty(); }
    const std::string *find(const Name &name) const;
    std::size_t size() const { return files_.size(); }

private:
    std::map<Name, std::string> files_;
};

Setup setup_for_mip_base(const Setup &base, const Clamp &clamp, std::uint32_t b);

Setup setup_for_mip_child(const Setup &selected_base, std::uint32_t relative_level);

std::uint32_t fixed_lod_level(std::int32_t k_fixed, std::uint32_t mxl);

std::uint64_t hash_mip_candidate(const Memory *memories, const Setup &base_setup, const Clamp &clamp,
                                 std::uint32_t b, std::size_t count, std::uint64_t clut_hash, Name &out_name);

const std::string *lookup_mip_pack(const Pack &pack, const Memory *memories, std::uint32_t level_count,
                                   const Setup &base_setup, const Clamp &clamp, std::uint64_t clut_hash,
                                   bool palette, bool fixed_lod, std::int32_t k_fixed,
                                   Name &out_name, std::uint32_t &out_matched_level);

inline void cap_pack_alpha(std::vector<std::uint32_t> &words) {
    for (std::uint32_t &w : words)
        if ((w >> 24) > 0x80u) w = (w & 0x00FFFFFFu) | 0x80000000u;
}

bool decode_dds_rgba(const std::string &path, std::uint32_t max_words, std::uint32_t &out_w, std::uint32_t &out_h,
                     std::vector<std::uint32_t> &out_words, std::string *error = nullptr);

bool decode_png_rgba(const std::string &path, std::uint32_t max_words, bool fold_alpha,
                     std::uint32_t &out_w, std::uint32_t &out_h, std::vector<std::uint32_t> &out_words,
                     std::string *error = nullptr);

}
