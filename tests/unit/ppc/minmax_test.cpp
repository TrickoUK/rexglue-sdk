/**
 * @file        tests/unit/ppc/minmax_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>

#include <rex/ppc/fpu.h>
#include <rex/types.h>

namespace {

using Lanes = std::array<rex::u32, 4>;

constexpr rex::u32 kOne = 0x3F800000;
constexpr rex::u32 kTwo = 0x40000000;
constexpr rex::u32 kZero = 0x00000000;
constexpr rex::u32 kMinusZero = 0x80000000;
constexpr rex::u32 kInfinity = 0x7F800000;
constexpr rex::u32 kQuietNaN = 0x7FC01234;
constexpr rex::u32 kOtherNaN = 0xFFC05678;
constexpr rex::u32 kSignalingNaN = 0x7F801234;

template <simde__m128 (*Function)(simde__m128, simde__m128)>
Lanes Run(const Lanes& a, const Lanes& b) {
  const auto load = [](const Lanes& lanes) {
    return simde_mm_castsi128_ps(
        simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(lanes.data())));
  };
  Lanes out;
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(out.data()),
                        simde_mm_castps_si128(Function(load(a), load(b))));
  return out;
}

simde__m128 CountedMaximum(simde__m128 a, simde__m128 b) {
  using namespace rex::ppc::simd;
  return CountMinMax(simde_mm_max_ps(a, b), MaximumExact(a, b));
}

}  // namespace

REX_TEST_CASE("exact vmaxfp and vminfp keep the NaN of either operand", "[ppc][vector]") {
  using namespace rex::ppc::simd;
  const Lanes a = {kQuietNaN, kOne, kSignalingNaN, kQuietNaN};
  const Lanes b = {kOne, kQuietNaN, kInfinity, kOtherNaN};
  const Lanes expected = {kQuietNaN, kQuietNaN, kQuietNaN, kQuietNaN};
  CHECK(Run<MaximumExact>(a, b) == expected);
  CHECK(Run<MinimumExact>(a, b) == expected);
  // The fast form returns the second operand.
  CHECK(Run<Maximum>(a, b) == b);
  CHECK(Run<Minimum>(a, b) == b);
}

REX_TEST_CASE("exact vmaxfp and vminfp order the zeros and numbers", "[ppc][vector]") {
  using namespace rex::ppc::simd;
  const Lanes a = {kZero, kMinusZero, kOne, kInfinity};
  const Lanes b = {kMinusZero, kZero, kTwo, kOne};
  CHECK(Run<MaximumExact>(a, b) == Lanes{kZero, kZero, kTwo, kInfinity});
  CHECK(Run<MinimumExact>(a, b) == Lanes{kMinusZero, kMinusZero, kOne, kOne});
}

REX_TEST_CASE("the count of vmaxfp and vminfp takes only the lanes that differ", "[ppc][vector]") {
  using namespace rex::ppc::simd;
  const rex::u64 before = GetMinMaxDifferences();
  CHECK(Run<CountedMaximum>({kOne, kTwo, kOne, kZero}, {kTwo, kOne, kOne, kZero}) ==
        Lanes{kTwo, kTwo, kOne, kZero});
  CHECK(GetMinMaxDifferences() == before);
  // A NaN in the first operand and +0 before -0 differ, a NaN in the second operand does not.
  CHECK(Run<CountedMaximum>({kQuietNaN, kZero, kOne, kOne}, {kOne, kMinusZero, kQuietNaN, kTwo}) ==
        Lanes{kOne, kMinusZero, kQuietNaN, kTwo});
  CHECK(GetMinMaxDifferences() == before + 2);
}
