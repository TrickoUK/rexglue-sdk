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
  // A 128x128x32 tiled DXT1 volume with packed mips (Split/Second's particle flipbooks, guest
  // fetch constant 81000002 11773052 07C3F87F 00280D10 000001C3 117B3C00). Guest memory has mip 1
  // (64x64x16) at the mip address, mip 2 (32x32x8) 128 KB in, the packed tail (mip 3+) 64 KB
  // later. Striding every level by the base depth (32 slices) put mip 2 at 256 KB, inside
  // another texture, so both render paths sampled garbage alpha for small particles.
  const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
      rex::xenos::DataDimension::k3D, 128 / 32, 128, 128, 32, true,
      rex::xenos::TextureFormat::k_DXT1, true, true, 7);
  REQUIRE(layout.packed_level == 3);
  CHECK(layout.mip_offsets_bytes[1] == 0);
  // Mip 1: 32-block (256 B) rows x 32 rows x 16 slices.
  CHECK(layout.mips[1].array_layer_stride_bytes == 256u * 32u * 16u);
  CHECK(layout.mip_offsets_bytes[2] == 0x20000);
  // Mip 2: 8 slices.
  CHECK(layout.mips[2].array_layer_stride_bytes == 256u * 32u * 8u);
  CHECK(layout.mip_offsets_bytes[3] == 0x30000);
  // The base level keeps the full depth.
  CHECK(layout.base.array_layer_stride_bytes == 256u * 32u * 32u);
}

REX_TEST_CASE("A 3D mip level smaller than a tile in depth still takes a whole 4-slice tile",
              "[gpu][texture]") {
  // 64x64x2 volume: mip 1 has 1 slice, aligned up to the 4-slice tile.
  const rex::xenos::GuestTextureLayout layout = rex::xenos::GetGuestTextureLayout(
      rex::xenos::DataDimension::k3D, 64 / 32, 64, 64, 2, true,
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
