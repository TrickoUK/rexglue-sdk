/**
 * @file        tests/unit/ppc/dot_product_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <bit>
#include <span>

#include "rex_test.h"

#include <rex/ppc/context.h>
#include <rex/ppc/fpu.h>

#include "dot_product_cases.h"
#include "dot_product_nj0_cases.h"
#include "host_flush_scope.h"

// game_march_tests is there for the code with 256 bit vectors.
#if defined(REX_TEST_EXPECT_FMA) && !defined(__AVX2__)
#error "This program must be compiled for a CPU with AVX2"
#endif

namespace {

/** Four vector elements in the order of the guest, element 0 first. */
using Elements = std::array<u32, 4>;

simde__m128 Load(const Elements& elements) {
  return simde_mm_castsi128_ps(
      simde_mm_set_epi32(static_cast<i32>(elements[0]), static_cast<i32>(elements[1]),
                         static_cast<i32>(elements[2]), static_cast<i32>(elements[3])));
}

/** Calls the function out of line, so that nothing is computed before the host bits are set. */
template <u32 Terms>
[[gnu::noinline]] simde__m128 Compute(simde__m128 a, simde__m128 b, bool non_java) {
  return Terms == 3 ? rex::ppc::simd::DotProduct3(a, b, non_java)
                    : rex::ppc::simd::DotProduct4(a, b, non_java);
}

/** Checks all four lanes of a dot product. The host flush bits must match non_java. */
template <u32 Terms>
void CheckDot(const Elements& a, const Elements& b, bool non_java, u32 expected) {
  alignas(16) std::array<u32, 4> out;
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(out.data()),
                       simde_mm_castps_si128(Compute<Terms>(Load(a), Load(b), non_java)));
  if (out != std::array<u32, 4>{expected, expected, expected, expected}) {
    CAPTURE(Terms, non_java, simde_mm_getcsr(), a, b, out, expected);
    FAIL_CHECK("a lane differs");
  }
}

template <u32 Terms>
void CheckAgainstReference(const Elements& a, const Elements& b, bool non_java) {
  std::array<u32, Terms> terms_a;
  std::array<u32, Terms> terms_b;
  for (u32 i = 0; i < Terms; ++i) {
    terms_a[i] = a[i];
    terms_b[i] = b[i];
  }
  CheckDot<Terms>(
      a, b, non_java,
      rex::ppc::simd::detail::DotProductReference<Terms>(terms_a, terms_b, non_java));
}

/** Runs a check with VSCR NJ and the host flush bits set, then with both clear. */
template <typename Check>
void ForBothFlushModes(Check check) {
  for (const bool non_java : {true, false}) {
    const HostFlushScope scope(non_java);
    check(non_java);
  }
}

class SplitMix {
 public:
  explicit SplitMix(u64 initial_state) : state_(initial_state) {}

  u64 operator()() {
    u64 z = (state_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }

 private:
  u64 state_;
};

/** Draws ordinary values, zeros, denormals, infinities and NaNs. */
u32 RandomOperand(SplitMix& rng) {
  const u32 sign = static_cast<u32>(rng() & 1) << 31;
  const u32 mantissa = static_cast<u32>(rng()) & 0x7FFFFFu;
  switch (rng() % 16) {
    case 0:
      return sign;
    case 1:
      return sign | mantissa;
    case 2:
      return sign | 0x7F800000u;
    case 3:
      return sign | 0x7F800000u | mantissa;
    case 4:
    case 5:
      return sign | ((124u + static_cast<u32>(rng() % 5)) << 23) | mantissa;
    default:
      return sign | ((1u + static_cast<u32>(rng() % 254)) << 23) | mantissa;
  }
}

/** Draws two operands whose biased exponents add up to sum, or nearly so at the ends. */
std::array<u32, 2> OperandsWithExponentSum(SplitMix& rng, i32 sum) {
  i32 first = 1 + static_cast<i32>(rng() % 254);
  if (sum - first < 1 || sum - first > 254) {
    first = sum / 2;
  }
  const u32 bits_a = static_cast<u32>(rng()) & 0x807FFFFFu;
  const u32 bits_b = static_cast<u32>(rng()) & 0x807FFFFFu;
  return {bits_a | (static_cast<u32>(first) << 23), bits_b | (static_cast<u32>(sum - first) << 23)};
}

/** Checks every combination of the values as the operands of all terms. */
template <u32 Terms>
void CheckGrid(std::span<const u32> values) {
  size_t combinations = 1;
  for (u32 i = 0; i < 2 * Terms; ++i) {
    combinations *= values.size();
  }
  ForBothFlushModes([&](bool non_java) {
    for (size_t index = 0; index < combinations; ++index) {
      // Element 3 of a 3 term product is a NaN and an infinity: it must not count.
      Elements a{0, 0, 0, 0x7FC00000u};
      Elements b{0, 0, 0, 0x7F800000u};
      size_t rest = index;
      for (u32 i = 0; i < Terms; ++i) {
        a[i] = values[rest % values.size()];
        rest /= values.size();
        b[i] = values[rest % values.size()];
        rest /= values.size();
      }
      CheckAgainstReference<Terms>(a, b, non_java);
    }
  });
}

}  // namespace

REX_TEST_CASE("DotProduct3 matches the sampled results", "[ppc][dot_product]") {
  const HostFlushScope scope(true);
  for (const DotProductCase& expected : kDotProduct3Cases) {
    CheckDot<3>(expected.a, expected.b, true, expected.out);
  }
}

REX_TEST_CASE("DotProduct4 matches the sampled results", "[ppc][dot_product]") {
  const HostFlushScope scope(true);
  for (const DotProductCase& expected : kDotProduct4Cases) {
    CheckDot<4>(expected.a, expected.b, true, expected.out);
  }
}

REX_TEST_CASE(
    "DotProduct3 and DotProduct4 take a denormal operand at its value when VSCR NJ is clear",
    "[ppc][dot_product]") {
  const HostFlushScope scope(false);
  for (const DotProductNJ0Case& expected : kDotProductNJ0Cases) {
    if (expected.terms == 3) {
      CheckDot<3>(expected.a, expected.b, false, expected.out);
    } else {
      CheckDot<4>(expected.a, expected.b, false, expected.out);
    }
  }
}

REX_TEST_CASE("The dot products match the scalar reference on random operands",
              "[ppc][dot_product]") {
  ForBothFlushModes([](bool non_java) {
    SplitMix rng(2024);
    for (u32 iteration = 0; iteration < 200000; ++iteration) {
      Elements a;
      Elements b;
      for (u32 i = 0; i < 4; ++i) {
        a[i] = RandomOperand(rng);
        b[i] = RandomOperand(rng);
      }
      CheckAgainstReference<3>(a, b, non_java);
      CheckAgainstReference<4>(a, b, non_java);
    }
  });
}

REX_TEST_CASE("The dot products match the reference on every mix of corner values",
              "[ppc][dot_product]") {
  constexpr u32 kThreeTerms[] = {0,           0x80000000u, 0x3F800000u, 0xBF800000u, 0x3FFFFFFFu,
                                 0x00000001u, 0x00800000u, 0x7F800000u, 0xFFC00001u};
  constexpr u32 kFourTerms[] = {0, 0x80000000u, 0x3F800000u, 0xBFFFFFFFu, 0x807FFFFFu};
  CheckGrid<3>(kThreeTerms);
  CheckGrid<4>(kFourTerms);
}

REX_TEST_CASE("The dot products match the reference at both ends of the range and near zero sums",
              "[ppc][dot_product]") {
  // In every host rounding mode: a game can opt out of rounding to nearest (vmx_round_nearest).
  for (const u32 rounding : {SIMDE_MM_ROUND_NEAREST, SIMDE_MM_ROUND_DOWN, SIMDE_MM_ROUND_UP,
                             SIMDE_MM_ROUND_TOWARD_ZERO}) {
    const u32 saved = simde_mm_getcsr();
    simde_mm_setcsr((saved & ~static_cast<u32>(SIMDE_MM_ROUND_MASK)) | rounding);
    ForBothFlushModes([](bool non_java) {
      SplitMix rng(9);
      for (u32 iteration = 0; iteration < 60000; ++iteration) {
        const u32 kind = iteration % 3;
        Elements a;
        Elements b;
        for (u32 i = 0; i < 4; ++i) {
          const i32 sum = kind == 0   ? 379 + static_cast<i32>(rng() % 6)
                          : kind == 1 ? 122 + static_cast<i32>(rng() % 8)
                                      : 254;
          const auto pair = OperandsWithExponentSum(rng, sum);
          a[i] = pair[0];
          b[i] = pair[1];
        }
        if (kind == 2) {
          a[1] = a[0];
          b[1] = b[0] ^ 0x80000000u ^ static_cast<u32>(rng() & 1);
          if (rng() & 1) {
            a[2] &= 0x80000000u;
            a[3] &= 0x80000000u;
          }
        }
        CheckAgainstReference<3>(a, b, non_java);
        CheckAgainstReference<4>(a, b, non_java);
      }
    });
    simde_mm_setcsr(saved);
  }
}

namespace {

/** Sums dot products with an operand that stays the same, with the mode calls codegen emits. */
[[gnu::noinline]] simde__m128 SumWithFixedOperand(rex::ppc::FPSCRRegister& fpscr,
                                                  const simde__m128* a, simde__m128 fixed,
                                                  size_t count, bool non_java) {
  auto sum = simde_mm_setzero_ps();
  for (size_t i = 0; i < count; ++i) {
    fpscr.EnterVmxMode(non_java);
    sum = simde_mm_add_ps(sum, rex::ppc::simd::DotProduct4(a[i], fixed, non_java));
    fpscr.EnterFpuMode();
  }
  return sum;
}

}  // namespace

REX_TEST_CASE("A denormal operand that stays the same in a loop is flushed", "[ppc][dot_product]") {
  // The compiler may move the conversion of such an operand above the flush mode call.
  const u32 saved = simde_mm_getcsr();
  rex::ppc::FPSCRRegister fpscr{};
  {
    const HostFlushScope scope(false);
    fpscr.csr = simde_mm_getcsr();
    const std::array<simde__m128, 2> large{simde_mm_set1_ps(0x1p100f), simde_mm_set1_ps(0x1p100f)};
    volatile f32 denormal = 0x1p-130f;
    const simde__m128 sum =
        SumWithFixedOperand(fpscr, large.data(), simde_mm_set1_ps(denormal), large.size(), true);
    CHECK(std::bit_cast<u32>(simde_mm_cvtss_f32(sum)) == 0u);
  }
  simde_mm_setcsr(saved);
}
