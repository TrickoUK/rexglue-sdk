/**
 * @file        tests/unit/apu/frame_repeat_test.cpp
 * @brief       Repeated render client frames (apu.xma_stats)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>

#include "apu/frame_repeat.h"

namespace {

constexpr size_t kSamples = 16;
using Detector = rex::apu::FrameRepeatDetector<kSamples>;
using Frame = std::array<rex::f32, kSamples>;

Frame Tone(int seed) {
  Frame frame{};
  for (size_t i = 0; i < kSamples; ++i) {
    frame[i] = static_cast<rex::f32>(seed * 31 + static_cast<int>(i)) * 0.001f;
  }
  return frame;
}

}  // namespace

TEST_CASE("Frame repeats: new audio never repeats", "[apu]") {
  Detector detector;
  for (int i = 1; i <= 40; ++i) {
    REQUIRE(detector.Add(Tone(i)) == 0);
  }
  REQUIRE(detector.repeats() == 0);
  REQUIRE(detector.DominantLag() == 0);
  REQUIRE(detector.RepeatRatio() == 0.0);
}

TEST_CASE("Frame repeats: a replayed ring of four frames repeats at lag 4", "[apu]") {
  // A mixer that renders one four frame chunk and then hands the same ring out twice more.
  Detector detector;
  for (int chunk = 0; chunk < 4; ++chunk) {
    for (int pass = 0; pass < 3; ++pass) {
      for (int slot = 0; slot < 4; ++slot) {
        detector.Add(Tone(100 + chunk * 4 + slot));
      }
    }
  }
  REQUIRE(detector.frames() == 48);
  REQUIRE(detector.repeats() == 32);
  REQUIRE(detector.by_lag()[3] == 32);
  REQUIRE(detector.DominantLag() == 4);
  REQUIRE(detector.RepeatRatio() > 0.6);
}

TEST_CASE("Frame repeats: silence is counted apart, not as a repeat", "[apu]") {
  Detector detector;
  for (int i = 0; i < 10; ++i) {
    REQUIRE(detector.Add(Frame{}) == 0);
  }
  REQUIRE(detector.silent() == 10);
  REQUIRE(detector.repeats() == 0);
  REQUIRE(detector.Add(Tone(7)) == 0);
  REQUIRE(detector.Add(Tone(7)) == 1);
  detector.ResetCounts();
  REQUIRE(detector.frames() == 0);
  // The history survives the reset, so a repeat across windows is still found.
  REQUIRE(detector.Add(Tone(7)) == 1);
}
