/**
 * @file        tests/unit/ppc/multiply_add_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>

#include "rex_test.h"

#include <rex/ppc/fpu.h>

#include "multiply_add_cases.h"
#include "multiply_add_nj0_cases.h"

// game_march_tests is there for the code with the fused instruction.
#if defined(REX_TEST_EXPECT_FMA) && !defined(__FMA__)
#error "This program must be compiled for a CPU with FMA"
#endif

namespace {

/** The x86 control word bits for flush to zero and denormals are zero. */
constexpr unsigned int kHostFlushBits = 0x8040;

class HostFlushScope {
 public:
  explicit HostFlushScope(bool on) : saved_(simde_mm_getcsr()) {
    simde_mm_setcsr(on ? (saved_ | kHostFlushBits) : (saved_ & ~kHostFlushBits));
  }
  ~HostFlushScope() { simde_mm_setcsr(saved_); }
  HostFlushScope(const HostFlushScope&) = delete;
  HostFlushScope& operator=(const HostFlushScope&) = delete;

 private:
  unsigned int saved_;
};

/** Calls the function out of line, so that no lane is computed before the host flush bits are set. */
template <bool Negate>
[[gnu::noinline]] simde__m128 Compute(simde__m128 a, simde__m128 b, simde__m128 c, bool non_java) {
  return Negate ? rex::ppc::simd::NegativeMultiplySubtract(a, b, c, non_java)
                : rex::ppc::simd::MultiplyAdd(a, b, c, non_java);
}

/** Takes the cases of each vector at the given stride, with VSCR NJ set. */
template <bool Negate>
void CheckLanes(std::span<const MultiplyAddCase> cases, size_t stride) {
  const HostFlushScope scope(true);
  for (size_t first = 0; first < cases.size(); ++first) {
    alignas(16) u32 a[4];
    alignas(16) u32 b[4];
    alignas(16) u32 c[4];
    alignas(16) u32 out[4];
    const MultiplyAddCase* picked[4];
    for (size_t lane = 0; lane < 4; ++lane) {
      picked[lane] = &cases[(first + lane * stride) % cases.size()];
      a[lane] = picked[lane]->a;
      b[lane] = picked[lane]->b;
      c[lane] = picked[lane]->c;
    }
    const auto load = [](const u32* words) {
      return simde_mm_castsi128_ps(
          simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(words)));
    };
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(out),
                         simde_mm_castps_si128(Compute<Negate>(load(a), load(b), load(c), true)));
    for (size_t lane = 0; lane < 4; ++lane) {
      CAPTURE(lane, picked[lane]->a, picked[lane]->b, picked[lane]->c);
      CHECK(out[lane] == picked[lane]->out);
    }
  }
}

/** Returns the next splitmix64 output. */
u64 Next(u64& state) {
  u64 z = (state += 0x9E3779B97F4A7C15ull);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

/** Builds an f32 from a random draw and a biased exponent of 0 through 255. */
u32 Compose(u64 draw, u32 exponent) {
  return (static_cast<u32>(draw >> 40) & 0x80000000u) | (exponent << 23) |
         (static_cast<u32>(draw) & 0x7FFFFFu);
}

template <bool Negate>
bool SameAsFull(const std::array<u32, 4>& a, const std::array<u32, 4>& b,
                const std::array<u32, 4>& c, bool flush) {
  const auto load = [](const std::array<u32, 4>& words) {
    return simde_mm_castsi128_ps(
        simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(words.data())));
  };
  std::array<u32, 4> fast;
  std::array<u32, 4> full;
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(fast.data()),
                        simde_mm_castps_si128(Compute<Negate>(load(a), load(b), load(c), flush)));
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(full.data()),
                        simde_mm_castps_si128(rex::ppc::simd::detail::MultiplyAddFull<Negate>(
                            load(a), load(b), load(c), flush)));
  return fast == full;
}

/** Uses random operands where the addend exponent is near the product exponent. */
template <bool Negate>
void CheckAgainstFull(bool flush) {
  const HostFlushScope scope(flush);
  u64 state = 0x1234ABCDull + (Negate ? 1 : 0) + (flush ? 2 : 0);
  for (const char* name = REXGLUE_BUILD_CONFIG; *name; ++name) {
    state = state * 131 + static_cast<u64>(*name);
  }
  constexpr u32 kSpecial[] = {0, 1, 2, 126, 127, 253, 254, 255};
  for (size_t i = 0; i < 25000; ++i) {
    std::array<u32, 4> a;
    std::array<u32, 4> b;
    std::array<u32, 4> c;
    for (size_t lane = 0; lane < 4; ++lane) {
      const u64 mode = Next(state) % 16;
      u32 ea = 1 + static_cast<u32>(Next(state) % 254);
      u32 eb = 1 + static_cast<u32>(Next(state) % 254);
      if (mode < 12) {
        ea = 60 + static_cast<u32>(Next(state) % 130);
        eb = 60 + static_cast<u32>(Next(state) % 130);
      }
      i32 ec = static_cast<i32>(ea) + static_cast<i32>(eb) - 127 - 8 +
               static_cast<i32>(Next(state) % 40);
      if (mode >= 12 || ec < 0 || ec > 255) {
        ec = static_cast<i32>(1 + Next(state) % 254);
      }
      a[lane] = Compose(Next(state), ea);
      b[lane] = Compose(Next(state), eb);
      c[lane] = Compose(Next(state), static_cast<u32>(ec));
      if (mode == 15) {
        std::array<u32, 4>* picked[] = {&a, &b, &c};
        (*picked[Next(state) % 3])[lane] = Compose(Next(state), kSpecial[Next(state) % 8]);
      }
    }
    if (const bool same = SameAsFull<Negate>(a, b, c, flush); !same) {
      CAPTURE(i, flush, a, b, c);
      REQUIRE(same);
    }
  }
}

/** Uses operands at or below the smallest normal. */
template <bool Negate>
void CheckTinyAgainstFull(bool flush) {
  const HostFlushScope scope(flush);
  u64 state = 0x7157AB1Eull + (Negate ? 1 : 0);
  for (const char* name = REXGLUE_BUILD_CONFIG; *name; ++name) {
    state = state * 131 + static_cast<u64>(*name);
  }
  const auto mantissa = [&state]() -> u32 {
    switch (Next(state) % 4) {
      case 0:
        return 0;
      case 1:
        return 0x7FFFFF;
      case 2:
        return 1;
      default:
        return static_cast<u32>(Next(state)) & 0x7FFFFF;
    }
  };
  for (size_t i = 0; i < 25000; ++i) {
    std::array<u32, 4> a;
    std::array<u32, 4> b;
    std::array<u32, 4> c;
    for (size_t lane = 0; lane < 4; ++lane) {
      const u32 ea = 1 + static_cast<u32>(Next(state) % 253);
      const i32 wanted = 128 - static_cast<i32>(ea) + static_cast<i32>(Next(state) % 9) - 4;
      const u32 eb = static_cast<u32>(wanted < 0 ? 0 : (wanted > 254 ? 254 : wanted));
      u32 ec = 0;
      switch (Next(state) % 4) {
        case 0:
          ec = 0;
          break;
        case 1:
          ec = static_cast<u32>(Next(state) % 4);
          break;
        case 2:
          ec = ea + eb >= 127 + 25 ? ea + eb - 127 - 24 + static_cast<u32>(Next(state) % 3) : 0;
          break;
        default:
          ec = static_cast<u32>(Next(state) % 8);
          break;
      }
      a[lane] = (static_cast<u32>(Next(state) >> 40) & 0x80000000u) | (ea << 23) | mantissa();
      b[lane] = (static_cast<u32>(Next(state) >> 40) & 0x80000000u) | (eb << 23) | mantissa();
      c[lane] = (static_cast<u32>(Next(state) >> 40) & 0x80000000u) | (ec << 23) | mantissa();
    }
    if (const bool same = SameAsFull<Negate>(a, b, c, flush); !same) {
      CAPTURE(i, flush, a, b, c);
      REQUIRE(same);
    }
  }
}

}  // namespace

REX_TEST_CASE("MultiplyAdd matches the sampled results", "[ppc][multiply_add]") {
  CheckLanes<false>(kMultiplyAddCases, 1);
}

REX_TEST_CASE("NegativeMultiplySubtract matches the sampled results", "[ppc][multiply_add]") {
  CheckLanes<true>(kNegativeMultiplySubtractCases, 1);
}

REX_TEST_CASE("MultiplyAdd matches the full path over exponents near the exact range",
              "[ppc][multiply_add]") {
  CheckAgainstFull<false>(true);
  CheckAgainstFull<false>(false);
}

REX_TEST_CASE("NegativeMultiplySubtract matches the full path over exponents near the exact range",
              "[ppc][multiply_add]") {
  CheckAgainstFull<true>(true);
  CheckAgainstFull<true>(false);
}

REX_TEST_CASE("MultiplyAdd matches the full path at the smallest normal", "[ppc][multiply_add]") {
  CheckTinyAgainstFull<false>(true);
  CheckTinyAgainstFull<false>(false);
}

REX_TEST_CASE("NegativeMultiplySubtract matches the full path at the smallest normal",
              "[ppc][multiply_add]") {
  CheckTinyAgainstFull<true>(true);
  CheckTinyAgainstFull<true>(false);
}

REX_TEST_CASE("MultiplyAdd matches the full path at every exponent gap", "[ppc][multiply_add]") {
  const HostFlushScope scope(true);
  u64 state = 99;
  for (i32 gap = -10; gap <= 34; ++gap) {
    for (size_t i = 0; i < 4000; ++i) {
      const u32 ea = 100 + static_cast<u32>(Next(state) % 50);
      const u32 eb = 100 + static_cast<u32>(Next(state) % 50);
      const u32 ec = static_cast<u32>(static_cast<i32>(ea + eb) - 127 - gap);
      const std::array<u32, 4> a{Compose(Next(state), ea), Compose(Next(state), ea),
                                 Compose(Next(state), ea), Compose(Next(state), ea)};
      const std::array<u32, 4> b{Compose(Next(state), eb), Compose(Next(state), eb),
                                 Compose(Next(state), eb), Compose(Next(state), eb)};
      const std::array<u32, 4> c{Compose(Next(state), ec), Compose(Next(state), ec),
                                 Compose(Next(state), ec), Compose(Next(state), ec)};
      const bool same_add = SameAsFull<false>(a, b, c, true);
      const bool same_subtract = SameAsFull<true>(a, b, c, true);
      if (!same_add || !same_subtract) {
        CAPTURE(gap, a, b, c);
        REQUIRE(same_add);
        REQUIRE(same_subtract);
      }
    }
  }
}

REX_TEST_CASE("MultiplyAdd keeps each lane apart in a mixed vector", "[ppc][multiply_add]") {
  CheckLanes<false>(kMultiplyAddCases, 97);
}

REX_TEST_CASE("NegativeMultiplySubtract keeps each lane apart in a mixed vector",
              "[ppc][multiply_add]") {
  CheckLanes<true>(kNegativeMultiplySubtractCases, 97);
}

REX_TEST_CASE("MultiplyAdd and NegativeMultiplySubtract keep denormals when VSCR NJ is clear",
              "[ppc][multiply_add]") {
  const HostFlushScope scope(false);
  const auto load = [](const std::array<u32, 4>& words) {
    alignas(16) std::array<u32, 4> host;
    for (size_t i = 0; i < 4; ++i) {
      host[3 - i] = words[i];
    }
    return simde_mm_castsi128_ps(
        simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(host.data())));
  };
  for (const MultiplyAddNJ0Case& expected : kMultiplyAddNJ0Cases) {
    const simde__m128 result =
        expected.negate
            ? Compute<true>(load(expected.a), load(expected.b), load(expected.c), false)
            : Compute<false>(load(expected.a), load(expected.b), load(expected.c), false);
    alignas(16) std::array<u32, 4> host;
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(host.data()),
                         simde_mm_castps_si128(result));
    for (size_t i = 0; i < 4; ++i) {
      CAPTURE(expected.negate, i, expected.a[i], expected.b[i], expected.c[i]);
      CHECK(host[3 - i] == expected.out[i]);
    }
  }
}

REX_TEST_CASE("Byte weights unpacked with MultiplyAdd are within a rounding of n / 255",
              "[ppc][multiply_add]") {
  // Replicates the effect of a game unpacking bytes: 1.0 with the byte in the low bits, scaled so
  // that the byte's step becomes 1 / 255. The product alone does not fit an f32, so rounding it
  // before the sum loses up to half a step.
  const HostFlushScope scope(true);
  const f32 scale = 8388608.0f / 255.0f;
  f32 worst = 0.0f;
  for (u32 byte = 0; byte < 256; ++byte) {
    const simde__m128 value = Compute<false>(
        simde_mm_castsi128_ps(simde_mm_set1_epi32(static_cast<int>(0x3F800000u | byte))),
        simde_mm_set1_ps(scale), simde_mm_set1_ps(-scale), true);
    worst = std::max(worst, std::abs(simde_mm_cvtss_f32(value) - static_cast<f32>(byte) / 255.0f));
  }
  CHECK(worst < 1.0e-6f);
}
