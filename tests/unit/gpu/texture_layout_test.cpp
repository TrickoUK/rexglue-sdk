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
