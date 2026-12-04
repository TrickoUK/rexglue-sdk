/**
 * @file        tests/unit/gpu/texture_conversion_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>

#include <rex/types.h>
#include <rex/xenos/texture.h>

TEST_CASE("CopySwapBlock k16in32 swaps halves and stays in bounds", "[gpu]") {
  // An 8 byte block (two dwords) at the start of a larger source whose tail holds different
  // bytes, so an over-long copy shows up in the output's guard area.
  std::array<rex::u8, 40> input;
  for (size_t i = 0; i < input.size(); ++i) {
    input[i] = static_cast<rex::u8>(0x80 + i);
  }
  const std::array<rex::u8, 8> block = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
  std::copy(block.begin(), block.end(), input.begin());
  std::array<rex::u8, 40> output;
  output.fill(0xCD);
  rex::xenos::CopySwapBlock(rex::xenos::Endian::k16in32, output.data(), input.data(), block.size());
  const std::array<rex::u8, 8> expected = {0x33, 0x44, 0x11, 0x22, 0x77, 0x88, 0x55, 0x66};
  for (size_t i = 0; i < expected.size(); ++i) {
    CHECK(output[i] == expected[i]);
  }
  for (size_t i = expected.size(); i < output.size(); ++i) {
    CHECK(output[i] == 0xCD);
  }
}
