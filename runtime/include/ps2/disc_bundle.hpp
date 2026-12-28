#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps2::disc {

inline constexpr const char *kBundleSentinel = "@bundle";

inline constexpr const char *kBundleMagicV1 = "PS2PACK1";
inline constexpr const char *kBundleMagicV2 = "PS2PACK2";
inline constexpr std::uint8_t kBundleKindAsset = 0, kBundleKindSpan = 1, kBundleBlockIndex = 2;
inline constexpr std::uint8_t kBundleFlagPacked = 1;

#pragma pack(push, 1)
struct Ps2BundleFooter {
    char magic[8];
    std::uint64_t bundle_start;
    std::uint64_t toc_offset;
    std::uint64_t toc_size;
    std::uint64_t total_sectors;
    std::uint32_t layer1_start;
    std::uint32_t entry_count;
    char game_id[16];
};

struct Ps2BundleTocEntryHeader {
    std::uint8_t kind;
    std::uint8_t flags;
    std::uint16_t reserved;
    std::uint32_t path_len;
    std::uint64_t disk_offset;
    std::uint64_t bundle_offset;
    std::uint64_t byte_length;
};

struct Ps2BundleBlockIndexHeader {
    char magic[4];
    std::uint32_t block_size;
    std::uint32_t block_count;
    std::uint32_t reserved;
};

struct Ps2BundleBlock {
    std::uint64_t offset;
    std::uint32_t stored;
    std::uint8_t codec;
    std::uint8_t reserved[3];
};
#pragma pack(pop)

static_assert(sizeof(Ps2BundleFooter) == 64, "Ps2BundleFooter must be 64 bytes");
static_assert(sizeof(Ps2BundleTocEntryHeader) == 32, "Ps2BundleTocEntryHeader must be 32 bytes");
static_assert(sizeof(Ps2BundleBlockIndexHeader) == 16 && sizeof(Ps2BundleBlock) == 16, "block index entries are 16 bytes");

struct SelfBundleInfo {
    std::string exe_path;
    std::string game_id;
    std::string boot_elf_arg;
    std::uint64_t bundle_start = 0;
    std::uint64_t toc_offset = 0;
    std::uint64_t total_sectors = 0;
    std::uint32_t layer1_start = 0;
    int version = 1;
};

std::string current_executable_path();

bool detect_self_bundle(SelfBundleInfo *out_info = nullptr, const std::string &exe_path = {});

bool open_bundle(const std::string &path);

std::string bundle_problem();

bool read_bundle_asset(const std::string &virtual_path, std::vector<std::uint8_t> &out);

std::vector<std::string> list_bundle_assets(const std::string &prefix);

std::string bundle_writable_data_dir();

std::string ensure_bundle_live_cache(const std::string &subdir);

}
