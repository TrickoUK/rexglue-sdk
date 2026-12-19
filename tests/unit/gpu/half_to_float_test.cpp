/**
 * @file        tests/unit/gpu/half_to_float_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Cherry-picked test of upstream f82c5707 (upstream adds it to float16_extended_range_test.cpp,
// which this branch does not have yet).

#include "rex_test.h"

#include <bit>
#include <cmath>

#include <rex/types.h>
#include <rex/xenos/format.h>

REX_TEST_CASE("HalfToFloat keeps every float16 denormal and reads exponent 31 as finite", "[gpu]") {
  u32 mismatches = 0;
  for (u32 value = 0; value <= 0xFFFF; ++value) {
    const u32 exponent = (value >> 10) & 0x1F;
    const u32 mantissa = value & 0x3FF;
    f32 expected =
        exponent ? std::ldexp(static_cast<f32>(1024 + mantissa), static_cast<int>(exponent) - 25)
                 : std::ldexp(static_cast<f32>(mantissa), -24);
    if (value & 0x8000) {
      expected = -expected;
    }
    const f32 converted = rex::xenos::HalfToFloat(static_cast<u16>(value), true);
    mismatches += std::bit_cast<u32>(converted) != std::bit_cast<u32>(expected);
  }
  CHECK(mismatches == 0);
}
