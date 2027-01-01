/**
 * @file        tests/unit/gpu/texture_layout_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <utility>

#include <rex/math.h>
#include <rex/types.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/fetch.h>

namespace {

constexpr rex::u32 kPitch = 64;
constexpr rex::u32 kHeight = 64;
constexpr rex::u32 kBytesPerBlockLog2 = 2;

}  // namespace

REX_TEST_CASE("The 3D lower bound of every layer in a tile is the first layer of the tile",
              "[gpu][texture]") {
  const rex::u32 first =
      rex::xenos::GetTiledAddressLowerBound3D(0, 0, 0, kPitch, kHeight, kBytesPerBlockLog2);
  for (rex::u32 front = 1; front < rex::xenos::kTextureTileDepth; ++front) {
    CHECK(rex::xenos::GetTiledAddressLowerBound3D(0, 0, front, kPitch, kHeight,
                                                  kBytesPerBlockLog2) == first);
  }
}

REX_TEST_CASE("The 3D lower bound moves to the next tile at the tile depth", "[gpu][texture]") {
  const rex::u32 first =
      rex::xenos::GetTiledAddressLowerBound3D(0, 0, 0, kPitch, kHeight, kBytesPerBlockLog2);
  const rex::u32 next = rex::xenos::GetTiledAddressLowerBound3D(
      0, 0, rex::xenos::kTextureTileDepth, kPitch, kHeight, kBytesPerBlockLog2);
  constexpr rex::u32 kTileBlocks = rex::xenos::kTextureTileWidthHeight *
                                   rex::xenos::kTextureTileWidthHeight *
                                   rex::xenos::kTextureTileDepth;
  constexpr rex::u32 kTilesPerSlab = (kPitch / rex::xenos::kTextureTileWidthHeight) *
                                     (kHeight / rex::xenos::kTextureTileWidthHeight);
  constexpr rex::u32 kSlabBytes = kTilesPerSlab * (kTileBlocks << kBytesPerBlockLog2);
  constexpr rex::u32 kBankSwizzleBytes = 0x880;
  CHECK(first == 0);
  CHECK(next == kSlabBytes + kBankSwizzleBytes);
}

REX_TEST_CASE("Each 3D mip level is strided by its own depth, not the base depth",
              "[gpu][texture]") {
  // A made-up 256x256x16 tiled DXT1 volume with packed mips: mip 1 (128x128x8) is at the mip
  // address, mip 2 (64x64x4) 64 KB in, mip 3 and the packed tail (mip 4 and up) 32 KB apart after
  // it. Striding every level by the base depth (16 slices) would put mip 2 at 128 KB, past mip 3.
  const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
      rex::xenos::DataDimension::k3D, 256 / 32, 256, 256, 16, false, true,
      rex::xenos::TextureFormat::k_DXT1, true, true, 8);
  REQUIRE(layout.packed_level == 4);
  CHECK(layout.mip_offsets_bytes[1] == 0);
  // Mip 1: 32-block (256 B) rows x 32 rows x 8 slices.
  CHECK(layout.mips[1].array_layer_stride_bytes == 256u * 32u * 8u);
  CHECK(layout.mip_offsets_bytes[2] == 0x10000);
  // Mip 2: 4 slices, its 16 blocks aligned up to a 32-block tile.
  CHECK(layout.mips[2].array_layer_stride_bytes == 256u * 32u * 4u);
  CHECK(layout.mip_offsets_bytes[3] == 0x18000);
  // Mip 3: 2 slices, aligned up to the 4-slice tile.
  CHECK(layout.mip_offsets_bytes[4] == 0x20000);
  // The base level keeps the full depth.
  CHECK(layout.base.array_layer_stride_bytes == 512u * 64u * 16u);
}

REX_TEST_CASE("A 3D mip level smaller than a tile in depth still takes a whole 4-slice tile",
              "[gpu][texture]") {
  // 64x64x2 volume: mip 1 has 1 slice, aligned up to the 4-slice tile.
  const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
      rex::xenos::DataDimension::k3D, 64 / 32, 64, 64, 2, false, true,
      rex::xenos::TextureFormat::k_8_8_8_8, false, true, 1);
  // Mip 1 is 32x32: a 32-block (128 B) row pitch, 32 rows, 1 slice aligned up to 4.
  CHECK(layout.mips[1].array_layer_stride_bytes == 128u * 32u * 4u);
}

namespace {

/** A made-up 2D tiled DXT1 fetch constant: size, packed tail, pages and mip clamps. */
rex::xenos::TextureFetch MipFetch(rex::u32 width, rex::u32 height, bool packed_mips,
                                  rex::u32 base_page, rex::u32 mip_page, rex::u32 mip_min_level,
                                  rex::u32 mip_max_level) {
  rex::xenos::TextureFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.format = rex::xenos::TextureFormat::k_DXT1;
  fetch.tiled = 1;
  fetch.pitch = std::max<rex::u32>(width / 32, 1);
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.packed_mips = packed_mips ? 1 : 0;
  fetch.base_address = base_page;
  fetch.mip_address = mip_page;
  fetch.mip_min_level = mip_min_level;
  fetch.mip_max_level = mip_max_level;
  return fetch;
}

struct Subresources {
  rex::u32 base_page, mip_page, mip_min_level, mip_max_level;
};

Subresources Get(const rex::xenos::TextureFetch& fetch, bool mip_rules) {
  Subresources s{};
  rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, &s.base_page,
                                               &s.mip_page, &s.mip_min_level, &s.mip_max_level,
                                               mip_rules);
  return s;
}

}  // namespace

REX_TEST_CASE("A packed level 0 keeps the whole mip tail at the base address", "[gpu][texture]") {
  // 16x16: level 0 is already in the packed tail, so levels 1+ sit beside it in the same tile at
  // the base address, whatever the mip address says (Xenia Canary 344fca7).
  const rex::xenos::TextureFetch fetch = MipFetch(16, 16, true, 0x100, 0x200, 0, 4);
  const Subresources s = Get(fetch, true);
  CHECK(s.base_page == 0x100);
  CHECK(s.mip_page == 0x100);
  CHECK(s.mip_min_level == 0);
  CHECK(s.mip_max_level == 4);
  const Subresources old = Get(fetch, false);  // REX_TEXTURE_MIP_RULES=0: levels 1+ at 0x200.
  CHECK(old.mip_page == 0x200);
}

REX_TEST_CASE("A packed level 0 with no mip address still has its mips, at the base",
              "[gpu][texture]") {
  // D3D leaves the mip address 0 when level 0 is the packed tail (Xenia Canary ace153c).
  const rex::xenos::TextureFetch fetch = MipFetch(8, 8, true, 0x100, 0, 0, 3);
  const Subresources s = Get(fetch, true);
  CHECK(s.mip_page == 0x100);
  CHECK(s.mip_max_level == 3);
  const Subresources old = Get(fetch, false);  // Old: no mips at all.
  CHECK(old.mip_page == 0);
  CHECK(old.mip_max_level == 0);
}

REX_TEST_CASE("A packed tail below level 0 keeps the separate mip address", "[gpu][texture]") {
  // 64x64: level 0 is not packed, so the mips are at the mip address under both rules.
  const rex::xenos::TextureFetch fetch = MipFetch(64, 64, true, 0x100, 0x200, 0, 6);
  CHECK(Get(fetch, true).mip_page == 0x200);
  CHECK(Get(fetch, false).mip_page == 0x200);
}

REX_TEST_CASE("A raised mip_min_level keeps a separate base level", "[gpu][texture]") {
  // mip_min_level is sampler state: a base at its own page stays (Xenia Canary 4a863a0).
  const rex::xenos::TextureFetch fetch = MipFetch(256, 256, false, 0x100, 0x200, 2, 8);
  const Subresources s = Get(fetch, true);
  CHECK(s.base_page == 0x100);
  CHECK(s.mip_page == 0x200);
  CHECK(s.mip_min_level == 2);
  CHECK(s.mip_max_level == 8);
  const Subresources old = Get(fetch, false);  // Old: the base dropped.
  CHECK(old.base_page == 0);
  CHECK(old.mip_min_level == 2);
}

REX_TEST_CASE("A raised mip_min_level drops a base that shares the mip page", "[gpu][texture]") {
  const rex::xenos::TextureFetch fetch = MipFetch(256, 256, false, 0x200, 0x200, 2, 8);
  CHECK(Get(fetch, true).base_page == 0);
  CHECK(Get(fetch, false).base_page == 0);
  // With no base the first level is at least 1 under both rules.
  const rex::xenos::TextureFetch no_base = MipFetch(256, 256, false, 0, 0x200, 0, 8);
  CHECK(Get(no_base, true).mip_min_level == 1);
  CHECK(Get(no_base, false).mip_min_level == 1);
}

REX_TEST_CASE("Base-map filtering with a base level fetches level 0", "[gpu][texture]") {
  using rex::xenos::GetSamplerMipMinLevel;
  CHECK(GetSamplerMipMinLevel(true, 0x100, 2, true) == 0);
  CHECK(GetSamplerMipMinLevel(true, 0, 2, true) == 2);       // No base: the first mip.
  CHECK(GetSamplerMipMinLevel(false, 0x100, 2, true) == 2);  // Mip filtering: the clamp.
  CHECK(GetSamplerMipMinLevel(true, 0x100, 2, false) == 2);  // Old rule.
}

namespace {

// 2D tiled fetch, D3D packs level 0 when the shorter side is 16 or less.
rex::xenos::TextureFetch MakePackedFetch(rex::u32 width, rex::u32 height, rex::u32 base_page,
                                         rex::u32 mip_page, bool packed_mips) {
  rex::xenos::TextureFetch fetch = {};
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
  fetch.tiled = 1;
  fetch.pitch = (width + 31) >> 5;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.base_address = base_page;
  fetch.mip_address = mip_page;
  fetch.packed_mips = packed_mips ? 1 : 0;
  fetch.mip_min_level = 0;
  fetch.mip_max_level = 15;
  return fetch;
}

struct FetchSubresources {
  rex::u32 base_page;
  rex::u32 mip_page;
  rex::u32 mip_min_level;
  rex::u32 mip_max_level;
};

FetchSubresources GetFetchSubresources(const rex::xenos::TextureFetch& fetch) {
  FetchSubresources result;
  rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, &result.base_page,
                                               &result.mip_page, &result.mip_min_level,
                                               &result.mip_max_level);
  return result;
}

}  // namespace

REX_TEST_CASE("A packed level 0 takes its mips from the base address without a mip address",
              "[gpu]") {
  const FetchSubresources sub = GetFetchSubresources(MakePackedFetch(16, 16, 0x10, 0, true));
  CHECK(sub.base_page == 0x10);
  CHECK(sub.mip_page == 0x10);
  CHECK(sub.mip_min_level == 0);
  CHECK(sub.mip_max_level == 4);
}

REX_TEST_CASE("A packed level 0 takes its mips from the base address over a mip address", "[gpu]") {
  const FetchSubresources sub = GetFetchSubresources(MakePackedFetch(32, 8, 0x10, 0x20, true));
  CHECK(sub.base_page == 0x10);
  CHECK(sub.mip_page == 0x10);
  CHECK(sub.mip_max_level == 5);
}

REX_TEST_CASE("The tail of a packed level 0 has the pitch and layer stride of the base", "[gpu]") {
  using rex::xenos::DataDimension;
  using rex::xenos::TextureFormat;
  // A 64 texel pitch, wider than the 32 texel pitch of a 16 texel wide mip.
  for (bool tiled : {true, false}) {
    CAPTURE(tiled);
    const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
        DataDimension::k2DOrStacked, 2, 16, 72, 2, true, tiled, TextureFormat::k_8_8_8_8, true, true, 4);
    REQUIRE(layout.packed_level == 0);
    CHECK(layout.base.row_pitch_bytes == 64 * 4);
    CHECK(layout.mips[0].row_pitch_bytes == layout.base.row_pitch_bytes);
    // 72 rows padded to 96, not to the power of two 128.
    CHECK(layout.base.z_layer_stride_block_rows == 96);
    CHECK(layout.mips[0].z_layer_stride_block_rows == layout.base.z_layer_stride_block_rows);
    CHECK(layout.mips[0].array_layer_stride_bytes == layout.base.array_layer_stride_bytes);
  }
  // A fetch from level 1 up reads the tail at the base address with the same strides.
  const rex::xenos::GuestTextureLayout no_base = rex::xenos::GetGuestTextureLayout(
      DataDimension::k2DOrStacked, 2, 16, 72, 2, true, true, TextureFormat::k_8_8_8_8, true, false, 4);
  CHECK(no_base.mips[0].row_pitch_bytes == 64 * 4);
  CHECK(no_base.mips[0].z_layer_stride_block_rows == 96);
}

REX_TEST_CASE("Mips of a texture without a packed level 0 stay at the mip address", "[gpu]") {
  const FetchSubresources packed_later =
      GetFetchSubresources(MakePackedFetch(64, 64, 0x10, 0x20, true));
  CHECK(packed_later.mip_page == 0x20);
  const FetchSubresources unpacked = GetFetchSubresources(MakePackedFetch(16, 16, 0x10, 0, false));
  CHECK(unpacked.mip_page == 0);
  CHECK(unpacked.mip_max_level == 0);
  const FetchSubresources no_base = GetFetchSubresources(MakePackedFetch(16, 16, 0, 0x20, true));
  CHECK(no_base.base_page == 0);
  CHECK(no_base.mip_page == 0x20);
}

namespace {

std::array<rex::u32, 3> GetMipOffsets(rex::xenos::DataDimension dimension,
                                      rex::u32 depth_or_array_size, bool is_stacked = false) {
  const rex::xenos::GuestTextureLayout layout =
      rex::xenos::GetGuestTextureLayout(dimension, 4, 128, 128, depth_or_array_size, is_stacked,
                                        true, rex::xenos::TextureFormat::k_8_8_8_8, false, true, 3);
  return {layout.mip_offsets_bytes[1], layout.mip_offsets_bytes[2], layout.mip_offsets_bytes[3]};
}

}  // namespace

REX_TEST_CASE("A stored mip level of a stack holds a multiple of four layers", "[gpu][texture]") {
  using rex::xenos::DataDimension;
  CHECK(GetMipOffsets(DataDimension::k2DOrStacked, 7, true) ==
        std::array<rex::u32, 3>{0, 131072, 163840});
  CHECK(GetMipOffsets(DataDimension::k2DOrStacked, 4, true) ==
        std::array<rex::u32, 3>{0, 65536, 81920});
}

REX_TEST_CASE("A stored mip level of a 3D texture holds a multiple of four slices of its own depth",
              "[gpu][texture]") {
  using rex::xenos::DataDimension;
  CHECK(GetMipOffsets(DataDimension::k3D, 6) == std::array<rex::u32, 3>{0, 65536, 81920});
  CHECK(GetMipOffsets(DataDimension::k3D, 16) == std::array<rex::u32, 3>{0, 131072, 147456});
}

REX_TEST_CASE("A stored mip level of a 2D texture or a cube map holds its layers only",
              "[gpu][texture]") {
  using rex::xenos::DataDimension;
  CHECK(GetMipOffsets(DataDimension::k2DOrStacked, 1) == std::array<rex::u32, 3>{0, 16384, 20480});
  CHECK(GetMipOffsets(DataDimension::kCube, 6) == std::array<rex::u32, 3>{0, 98304, 122880});
}

REX_TEST_CASE("A stacked texture of one layer holds four layers in a mip level", "[gpu][texture]") {
  using rex::xenos::DataDimension;
  using Offsets = std::array<rex::u32, 2>;
  struct Case {
    rex::u32 size, max_level;
    bool tiled, packed;
    Offsets stack, plain;
  };
  for (const Case& c : {Case{32, 5, true, false, {0, 16384}, {0, 4096}},
                        Case{32, 5, false, false, {0, 32768}, {0, 8192}},
                        Case{64, 6, true, true, {0, 16384}, {0, 4096}},
                        Case{64, 6, false, true, {0, 32768}, {0, 8192}}}) {
    CAPTURE(c.size, c.tiled);
    for (bool stacked : {true, false}) {
      CAPTURE(stacked);
      const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
          DataDimension::k2DOrStacked, c.size / 32, c.size, c.size, 1, stacked, c.tiled,
          rex::xenos::TextureFormat::k_8_8_8_8, c.packed, true, c.max_level);
      CHECK(Offsets{layout.mip_offsets_bytes[1], layout.mip_offsets_bytes[2]} ==
            (stacked ? c.stack : c.plain));
    }
  }
}

REX_TEST_CASE("The tail levels of a 2x1 texture go along X", "[gpu]") {
  using rex::xenos::TextureFormat;
  rex::u32 x = 0;
  rex::u32 y = 0;
  rex::u32 z = 0;
  REQUIRE(rex::xenos::GetPackedMipOffset(2, 1, 1, TextureFormat::k_8_8_8_8, 0, x, y, z));
  CHECK(x == 16);
  CHECK(y == 0);
  REQUIRE(rex::xenos::GetPackedMipOffset(2, 1, 1, TextureFormat::k_8_8_8_8, 1, x, y, z));
  CHECK(x == 8);
  CHECK(y == 0);
  // Other wide textures, the one whose level 1 is 2x1 included, have it along Y.
  REQUIRE(rex::xenos::GetPackedMipOffset(4, 1, 1, TextureFormat::k_8_8_8_8, 1, x, y, z));
  CHECK(x == 0);
  CHECK(y == 8);
}

REX_TEST_CASE("The levels of a volume past 1x1 are at a Z offset from the depth and the level",
              "[gpu][texture]") {
  using rex::xenos::TextureFormat;
  struct Case {
    rex::u32 width, height, depth, level, z;
  };
  for (const Case& c : {Case{4, 4, 256, 3, 128}, Case{4, 4, 256, 8, 4}, Case{8, 8, 65, 4, 32},
                        Case{5, 5, 128, 4, 32}, Case{16, 32, 256, 6, 16}, Case{32, 32, 256, 6, 16},
                        Case{64, 32, 256, 7, 8}}) {
    CAPTURE(c.width, c.height, c.depth, c.level);
    rex::u32 x = 0;
    rex::u32 y = 0;
    rex::u32 z = 0;
    REQUIRE(rex::xenos::GetPackedMipOffset(c.width, c.height, c.depth, TextureFormat::k_8_8_8_8,
                                           c.level, x, y, z));
    CHECK(x == 0);
    CHECK(y == 0);
    CHECK(z == c.z);
  }
}

REX_TEST_CASE("The levels of a packed tail up to 1x1 are along X or Y", "[gpu][texture]") {
  using rex::xenos::TextureFormat;
  struct Case {
    rex::u32 width, height, depth, level, x, y;
  };
  for (const Case& c : {Case{32, 32, 256, 4, 0, 8}, Case{32, 32, 256, 5, 0, 4},
                        Case{16, 16, 1, 4, 0, 4}, Case{64, 16, 1, 3, 32, 0}}) {
    CAPTURE(c.width, c.height, c.depth, c.level);
    rex::u32 x = 0;
    rex::u32 y = 0;
    rex::u32 z = 0;
    REQUIRE(rex::xenos::GetPackedMipOffset(c.width, c.height, c.depth, TextureFormat::k_8_8_8_8,
                                           c.level, x, y, z));
    CHECK(x == c.x);
    CHECK(y == c.y);
    CHECK(z == 0);
  }
}

REX_TEST_CASE("The extent of the packed tail of a volume reaches the levels past 1x1",
              "[gpu][texture]") {
  const rex::xenos::GuestTextureLayout layout =
      rex::xenos::GetGuestTextureLayout(rex::xenos::DataDimension::k3D, 1, 4, 4, 65, false, true,
                                        rex::xenos::TextureFormat::k_8_8_8_8, true, true, 6);
  REQUIRE(layout.packed_level == 0);
  CHECK(layout.base.z_extent == 65);
  CHECK(layout.mips[0].z_extent == 72);
}

namespace {

/** The end of the highest block of a region of a tiled 3D level, from its address. */
rex::u32 GetTiledEnd3D(rex::u32 width, rex::u32 height, rex::u32 depth, rex::u32 pitch,
                       rex::u32 stored_height, rex::u32 bytes_per_block_log2) {
  rex::u32 end = 0;
  for (rex::u32 z = 0; z < depth; ++z) {
    for (rex::u32 y = 0; y < height; ++y) {
      for (rex::u32 x = 0; x < width; ++x) {
        const rex::i32 offset = rex::xenos::GetTiledOffset3D(
            static_cast<rex::i32>(x), static_cast<rex::i32>(y), static_cast<rex::i32>(z), pitch,
            stored_height, bytes_per_block_log2);
        end = std::max(end, static_cast<rex::u32>(offset) + (1u << bytes_per_block_log2));
      }
    }
  }
  return end;
}

}  // namespace

REX_TEST_CASE("The extent of a tiled volume level reaches its highest block at the stored height",
              "[gpu][texture]") {
  using rex::xenos::TextureFormat;
  struct Size {
    rex::u32 width, height, depth, max_level;
  };
  /** The bytes that the bound of a region can be past its last tile. */
  constexpr rex::u32 kBankSwizzleBytes = 0x880;
  size_t levels = 0;
  // Levels whose stored height holds more rows than the level, in more than one tile of depth.
  size_t padded_levels = 0;
  for (const Size& size :
       {Size{40, 300, 64, 8}, Size{129, 129, 32, 7}, Size{65, 33, 9, 6}, Size{4, 4, 65, 6}}) {
    for (const TextureFormat format :
         {TextureFormat::k_8, TextureFormat::k_8_8_8_8, TextureFormat::k_16_16_16_16,
          TextureFormat::k_DXT1, TextureFormat::k_DXT4_5}) {
      for (const bool is_packed : {false, true}) {
        CAPTURE(size.width, size.height, size.depth, std::to_underlying(format), is_packed);
        const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
            rex::xenos::DataDimension::k3D, (size.width + 31) >> 5, size.width, size.height,
            size.depth, false, true, format, is_packed, true, size.max_level);
        const rex::u32 bytes_per_block = rex::xenos::FormatInfo::Get(format)->GetBytesPerBlock();
        const rex::u32 bytes_per_block_log2 =
            static_cast<rex::u32>(std::countr_zero(bytes_per_block));
        // Iteration 0 is the base, then the mip levels. A tail packed from level 0 is mip 0.
        const rex::u32 last_level =
            layout.packed_level == 0 ? 1 : std::min(layout.max_level, layout.packed_level);
        for (rex::u32 i = 0; i <= last_level; ++i) {
          const bool is_base = i == 0;
          const rex::u32 level = layout.packed_level == 0 ? 0 : i;
          CAPTURE(is_base, level);
          const rex::xenos::GuestTextureLayout::Level& stored =
              is_base ? layout.base : layout.mips[level];
          const rex::u32 pitch = stored.row_pitch_bytes / bytes_per_block;
          const rex::u32 end =
              GetTiledEnd3D(stored.x_extent_blocks, stored.y_extent_blocks, stored.z_extent, pitch,
                            stored.z_layer_stride_block_rows, bytes_per_block_log2);
          const rex::u32 tiles_end = GetTiledEnd3D(
              rex::RoundUpPow2(stored.x_extent_blocks, rex::xenos::kTextureTileWidthHeight),
              rex::RoundUpPow2(stored.y_extent_blocks, rex::xenos::kTextureTileWidthHeight),
              rex::RoundUpPow2(stored.z_extent, rex::xenos::kTextureTileDepth), pitch,
              stored.z_layer_stride_block_rows, bytes_per_block_log2);
          CHECK(stored.array_layer_data_extent_bytes >= end);
          CHECK(stored.array_layer_data_extent_bytes <= tiles_end + kBankSwizzleBytes);
          ++levels;
          padded_levels +=
              stored.z_extent > rex::xenos::kTextureTileDepth &&
              stored.z_layer_stride_block_rows >
                  rex::RoundUpPow2(stored.y_extent_blocks, rex::xenos::kTextureTileWidthHeight);
        }
      }
    }
  }
  CHECK(levels > 100);
  CHECK(padded_levels != 0);
}

REX_TEST_CASE("CopySwapBlock writes only the block in every endian mode", "[gpu]") {
  using rex::xenos::Endian;
  // Eight bytes of input, then guard bytes the copy must not change.
  const std::array<rex::u8, 8> input = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
  for (const auto& [endian, expected] :
       {std::pair{Endian::kNone,
                  std::array<rex::u8, 8>{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77}},
        std::pair{Endian::k8in16,
                  std::array<rex::u8, 8>{0x11, 0x00, 0x33, 0x22, 0x55, 0x44, 0x77, 0x66}},
        std::pair{Endian::k8in32,
                  std::array<rex::u8, 8>{0x33, 0x22, 0x11, 0x00, 0x77, 0x66, 0x55, 0x44}},
        std::pair{Endian::k16in32,
                  std::array<rex::u8, 8>{0x22, 0x33, 0x00, 0x11, 0x66, 0x77, 0x44, 0x55}}}) {
    CAPTURE(std::to_underlying(endian));
    std::array<rex::u8, 32> output;
    output.fill(0xCD);
    rex::xenos::CopySwapBlock(endian, output.data(), input.data(), input.size());
    CHECK(std::equal(expected.begin(), expected.end(), output.begin()));
    CHECK(std::all_of(output.begin() + 8, output.end(), [](rex::u8 byte) { return byte == 0xCD; }));
  }
}

REX_TEST_CASE("The old mip rules place the packed tail as before", "[gpu][texture]") {
  using rex::xenos::DataDimension;
  using rex::xenos::TextureFormat;
  // REX_TEXTURE_MIP_RULES=0 passes false for `mip_rules`; the calls without it take the new rules.
  rex::u32 x = 0, y = 0, z = 0;
  for (const bool rules : {true, false}) {
    CAPTURE(rules);
    REQUIRE(rex::xenos::GetPackedMipOffset(2, 1, 1, TextureFormat::k_8_8_8_8, 0, x, y, z, rules));
    CHECK(x == (rules ? 16u : 0u));
    CHECK(y == (rules ? 0u : 16u));
    // A 16x16 linear texture with a pitch of 128 texels, packed from level 0.
    const auto layout = rex::xenos::GetGuestTextureLayout(DataDimension::k2DOrStacked, 128 / 32, 16,
                                                          16, 1, false, false, TextureFormat::k_8_8_8_8,
                                                          true, true, 4, rules);
    CHECK(layout.packed_level == 0);
    CHECK(layout.base.row_pitch_bytes == 512);
    CHECK(layout.mips[0].row_pitch_bytes == (rules ? 512u : 256u));
    // A 16x16x9 volume, packed from level 0: 12 slices of the base, or 16 (9 to a power of two).
    const auto volume = rex::xenos::GetGuestTextureLayout(DataDimension::k3D, 1, 16, 16, 9, false, true,
                                                          TextureFormat::k_8_8_8_8, true, true, 4,
                                                          rules);
    CHECK(volume.base.array_layer_stride_bytes == 128u * 32u * (rules ? 12u : 16u));
  }
}
