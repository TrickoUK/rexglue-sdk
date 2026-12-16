/**
 * @file        tests/unit/ppc/estimate_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <span>
#include <vector>

#include <catch2/catch_approx.hpp>

#include "rex_test.h"
#include "scoped_env.h"

#include <rex/ppc/fpu.h>

#include "estimate_cases.h"
#include "estimate_nj0_cases.h"

namespace {

/** Special lanes expect the result of the IEEE mode. */
template <simde__m128 (*Estimate)(simde__m128)>
void CheckVector(std::span<const EstimateCase32> cases) {
  for (size_t first = 0; first < cases.size(); first += 4) {
    alignas(16) u32 in[4];
    alignas(16) u32 out[4];
    for (size_t lane = 0; lane < 4; ++lane) {
      in[lane] = cases[(first + lane) % cases.size()].in;
    }
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(out),
                         simde_mm_castps_si128(Estimate(simde_mm_castsi128_ps(
                             simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(in))))));
    for (size_t lane = 0; lane < 4; ++lane) {
      const EstimateCase32& expected = cases[(first + lane) % cases.size()];
      CAPTURE(expected.in);
      CHECK(out[lane] == expected.out);
    }
  }
}

/** Takes the four lanes of each vector from unrelated cases. */
template <simde__m128 (*Estimate)(simde__m128)>
void CheckMixed(std::span<const EstimateCase32> cases) {
  for (size_t first = 0; first < cases.size(); first += 4) {
    alignas(16) u32 in[4];
    alignas(16) u32 out[4];
    const EstimateCase32* picked[4];
    for (size_t lane = 0; lane < 4; ++lane) {
      picked[lane] = &cases[((first + lane) * 2654435761ull) % cases.size()];
      in[lane] = picked[lane]->in;
    }
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(out),
                         simde_mm_castps_si128(Estimate(simde_mm_castsi128_ps(
                             simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(in))))));
    for (size_t lane = 0; lane < 4; ++lane) {
      CAPTURE(picked[lane]->in);
      CHECK(out[lane] == picked[lane]->out);
    }
  }
}

/** True for positive operands from 2^-126 up to the vexptefp bound, which take the fast path. */
bool IsRegular(u32 in) {
  return in >= 0x00800000u && in <= 0x42FBFFFFu;
}

template <simde__m128 (*Estimate)(simde__m128)>
void CheckLanes(const EstimateCase32* const (&picked)[4]) {
  alignas(16) u32 in[4];
  alignas(16) u32 out[4];
  for (size_t lane = 0; lane < 4; ++lane) {
    in[lane] = picked[lane]->in;
  }
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(out),
                       simde_mm_castps_si128(Estimate(simde_mm_castsi128_ps(
                           simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(in))))));
  for (size_t lane = 0; lane < 4; ++lane) {
    CAPTURE(lane, picked[lane]->in);
    CHECK(out[lane] == picked[lane]->out);
  }
}

template <simde__m128 (*Estimate)(simde__m128)>
void CheckRegular(std::span<const EstimateCase32> cases) {
  std::vector<const EstimateCase32*> regular;
  for (const EstimateCase32& c : cases) {
    if (IsRegular(c.in)) {
      regular.push_back(&c);
    }
  }
  REQUIRE(regular.size() >= 4);
  for (size_t first = 0; first < regular.size(); first += 4) {
    const EstimateCase32* const picked[4] = {regular[first], regular[(first + 1) % regular.size()],
                                             regular[(first + 2) % regular.size()],
                                             regular[(first + 3) % regular.size()]};
    CheckLanes<Estimate>(picked);
  }
}

/** Puts each case in each lane position, the other lanes taking the fast path. */
template <simde__m128 (*Estimate)(simde__m128)>
void CheckEachLane(std::span<const EstimateCase32> cases) {
  const auto filler =
      std::ranges::find_if(cases, [](const EstimateCase32& c) { return IsRegular(c.in); });
  REQUIRE(filler != cases.end());
  for (const EstimateCase32& c : cases) {
    for (size_t position = 0; position < 4; ++position) {
      const EstimateCase32* picked[4] = {&*filler, &*filler, &*filler, &*filler};
      picked[position] = &c;
      CheckLanes<Estimate>(picked);
    }
  }
}

template <f64 (*Estimate)(f64)>
void CheckScalar(std::span<const EstimateCase64> cases) {
  for (const EstimateCase64& expected : cases) {
    CAPTURE(expected.in);
    CHECK(std::bit_cast<u64>(Estimate(std::bit_cast<f64>(expected.in))) == expected.out);
  }
}

}  // namespace

REX_TEST_CASE("scalar ReciprocalEstimate matches the sampled results", "[ppc][estimate]") {
  CheckScalar<rex::ppc::ReciprocalEstimate>(kScalarReciprocalEstimateCases);
}

REX_TEST_CASE("scalar ReciprocalSqrtEstimate matches the sampled results", "[ppc][estimate]") {
  CheckScalar<rex::ppc::ReciprocalSqrtEstimate>(kScalarReciprocalSqrtEstimateCases);
}

REX_TEST_CASE("simd ReciprocalEstimate matches the sampled results", "[ppc][estimate]") {
  CheckVector<rex::ppc::simd::ReciprocalEstimate>(kReciprocalEstimateCases);
}

REX_TEST_CASE("simd ReciprocalSqrtEstimate matches the sampled results", "[ppc][estimate]") {
  CheckVector<rex::ppc::simd::ReciprocalSqrtEstimate>(kReciprocalSqrtEstimateCases);
}

REX_TEST_CASE("simd Log2Estimate matches the sampled results", "[ppc][estimate]") {
  CheckVector<rex::ppc::simd::Log2Estimate>(kLog2EstimateCases);
}

REX_TEST_CASE("simd Exp2Estimate matches the sampled results", "[ppc][estimate]") {
  CheckVector<rex::ppc::simd::Exp2Estimate>(kExp2EstimateCases);
}

namespace {

/** Runs the fast vexptefp on one operand placed in a lane, with an ordinary operand in the others. */
u32 Exp2FastOne(u32 bits, size_t lane, bool limit) {
  alignas(16) u32 in[4] = {0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000};
  alignas(16) u32 out[4];
  in[lane] = bits;
  simde_mm_store_si128(
      reinterpret_cast<simde__m128i*>(out),
      simde_mm_castps_si128(rex::ppc::simd::Exp2Fast(
          simde_mm_castsi128_ps(simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(in))),
          limit)));
  for (size_t other = 0; other < 4; ++other) {
    if (other != lane) {
      CHECK(std::bit_cast<f32>(out[other]) == Catch::Approx(2.0f).epsilon(1e-3));
    }
  }
  return out[lane];
}

}  // namespace

// The default for a title ([vector_math] vexptefp = "fast"). The exact form has its own cases, and
// tests/ppc/asm/instr_vexptefp.s covers only that one.
REX_TEST_CASE("simd Exp2Fast gives the console's result outside the polynomial's range",
              "[ppc][estimate]") {
  constexpr EstimateCase32 kCases[] = {
      {0xFF800000, 0x00000000},  // -infinity: a gain from a level of log2(0)
      {0xFF7FFFFF, 0x00000000},  // the lowest finite value
      {0xC47A0000, 0x00000000},  // -1000
      {0xC3480000, 0x00000000},  // -200
      {0xC2FE0000, 0x00000000},  // -127
      {0x43000000, 0x7F800000},  // 128
      {0x43480000, 0x7F800000},  // 200
      {0x7F7FFFFF, 0x7F800000},  // the highest finite value
      {0x7F800000, 0x7F800000},  // +infinity
      {0x7FC00000, 0x7FC00000},  // NaN passes through
  };
  for (const EstimateCase32& expected : kCases) {
    for (size_t lane = 0; lane < 4; ++lane) {
      CAPTURE(expected.in, lane);
      CHECK(Exp2FastOne(expected.in, lane, true) == expected.out);
    }
  }
}

REX_TEST_CASE("simd Exp2Fast stays close to the sampled results", "[ppc][estimate]") {
  for (const EstimateCase32& expected : kExp2EstimateCases) {
    CAPTURE(expected.in, expected.out);
    const f32 wanted = std::bit_cast<f32>(expected.out);
    const f32 got = std::bit_cast<f32>(Exp2FastOne(expected.in, 0, true));
    if (std::isnan(wanted)) {
      CHECK(std::isnan(got));
    } else if (std::isinf(wanted) || wanted == 0.0f) {
      CHECK(got == wanted);
    } else {
      // The console's table is up to 0.45% from 2^x, the polynomial much closer to it.
      CHECK(std::fabs(got - wanted) <= wanted * 0.005f);
    }
  }
}

REX_TEST_CASE("REX_VEXPTEFP_LIMIT turns the limit off only when it is 0", "[ppc][estimate]") {
  using rex::ppc::simd::ReadLimitExp2Operand;
  using rex::test::ScopedEnv;
  CHECK(ReadLimitExp2Operand() == rex::ppc::simd::kLimitExp2Operand);
  {
    const ScopedEnv env("REX_VEXPTEFP_LIMIT", nullptr);
    CHECK(ReadLimitExp2Operand());
  }
  for (const char* on : {"", "1", "00", "0 ", "off"}) {
    CAPTURE(on);
    const ScopedEnv env("REX_VEXPTEFP_LIMIT", on);
    CHECK(ReadLimitExp2Operand());
  }
  const ScopedEnv env("REX_VEXPTEFP_LIMIT", "0");
  CHECK_FALSE(ReadLimitExp2Operand());
}

// ctest runs this one a second time with REX_VEXPTEFP_LIMIT=0.
REX_TEST_CASE("simd Exp2Fast of generated code follows REX_VEXPTEFP_LIMIT", "[ppc][estimate]") {
  alignas(16) const u32 in[4] = {0xFF800000, 0x7F800000, 0x43480000, 0x40400000};  // 200, 3
  alignas(16) u32 out[4];
  simde_mm_store_si128(
      reinterpret_cast<simde__m128i*>(out),
      simde_mm_castps_si128(rex::ppc::simd::Exp2Fast(
          simde_mm_castsi128_ps(simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(in))))));
  CHECK(std::bit_cast<f32>(out[3]) == Catch::Approx(8.0f).epsilon(1e-3));
  if (rex::ppc::simd::ReadLimitExp2Operand()) {
    CHECK(out[0] == 0);
    CHECK(out[1] == 0x7F800000);
    CHECK(out[2] == 0x7F800000);
  } else {
    CHECK(std::isnan(std::bit_cast<f32>(out[0])));
    CHECK(std::isnan(std::bit_cast<f32>(out[1])));
    CHECK(std::bit_cast<f32>(out[2]) < 0.0f);
  }
}

REX_TEST_CASE("simd ReciprocalEstimate keeps each lane apart in a mixed vector",
              "[ppc][estimate]") {
  CheckMixed<rex::ppc::simd::ReciprocalEstimate>(kReciprocalEstimateCases);
}

REX_TEST_CASE("simd ReciprocalSqrtEstimate keeps each lane apart in a mixed vector",
              "[ppc][estimate]") {
  CheckMixed<rex::ppc::simd::ReciprocalSqrtEstimate>(kReciprocalSqrtEstimateCases);
}

REX_TEST_CASE("simd Log2Estimate keeps each lane apart in a mixed vector", "[ppc][estimate]") {
  CheckMixed<rex::ppc::simd::Log2Estimate>(kLog2EstimateCases);
}

REX_TEST_CASE("simd Exp2Estimate keeps each lane apart in a mixed vector", "[ppc][estimate]") {
  CheckMixed<rex::ppc::simd::Exp2Estimate>(kExp2EstimateCases);
}

REX_TEST_CASE("simd ReciprocalEstimate matches the sampled results when every lane is regular",
              "[ppc][estimate]") {
  CheckRegular<rex::ppc::simd::ReciprocalEstimate>(kReciprocalEstimateCases);
}

REX_TEST_CASE("simd ReciprocalEstimate matches each sampled result in each lane position",
              "[ppc][estimate]") {
  CheckEachLane<rex::ppc::simd::ReciprocalEstimate>(kReciprocalEstimateCases);
}

REX_TEST_CASE("simd ReciprocalSqrtEstimate matches the sampled results when every lane is regular",
              "[ppc][estimate]") {
  CheckRegular<rex::ppc::simd::ReciprocalSqrtEstimate>(kReciprocalSqrtEstimateCases);
}

REX_TEST_CASE("simd ReciprocalSqrtEstimate matches each sampled result in each lane position",
              "[ppc][estimate]") {
  CheckEachLane<rex::ppc::simd::ReciprocalSqrtEstimate>(kReciprocalSqrtEstimateCases);
}

REX_TEST_CASE("simd Log2Estimate matches the sampled results when every lane is regular",
              "[ppc][estimate]") {
  CheckRegular<rex::ppc::simd::Log2Estimate>(kLog2EstimateCases);
}

REX_TEST_CASE("simd Log2Estimate matches each sampled result in each lane position",
              "[ppc][estimate]") {
  CheckEachLane<rex::ppc::simd::Log2Estimate>(kLog2EstimateCases);
}

REX_TEST_CASE("simd Exp2Estimate matches the sampled results when every lane is regular",
              "[ppc][estimate]") {
  CheckRegular<rex::ppc::simd::Exp2Estimate>(kExp2EstimateCases);
}

REX_TEST_CASE("simd Exp2Estimate matches each sampled result in each lane position",
              "[ppc][estimate]") {
  CheckEachLane<rex::ppc::simd::Exp2Estimate>(kExp2EstimateCases);
}

REX_TEST_CASE("The vector estimates take a denormal operand at its value when VSCR NJ is clear",
              "[ppc][estimate]") {
  for (const EstimateNJ0Case& expected : kEstimateNJ0Cases) {
    alignas(16) std::array<u32, 4> host;
    for (size_t i = 0; i < 4; ++i) {
      host[3 - i] = expected.in[i];
    }
    const auto in = simde_mm_castsi128_ps(
        simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(host.data())));
    simde__m128 result;
    switch (expected.family) {
      case 0:
        result = rex::ppc::simd::ReciprocalEstimate(in, false);
        break;
      case 1:
        result = rex::ppc::simd::ReciprocalSqrtEstimate(in, false);
        break;
      case 2:
        result = rex::ppc::simd::Log2Estimate(in, false);
        break;
      default:
        result = rex::ppc::simd::Exp2Estimate(in, false);
        break;
    }
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(host.data()),
                         simde_mm_castps_si128(result));
    for (size_t i = 0; i < 4; ++i) {
      CAPTURE(expected.family, i, expected.in[i]);
      CHECK(host[3 - i] == expected.out[i]);
    }
  }
}
