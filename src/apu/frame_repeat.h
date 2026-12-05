/**
 * @file        apu/frame_repeat.h
 * @brief       Finds render client frames that repeat an earlier frame bit for bit (apu.xma_stats).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstring>
#include <span>

#include <rex/types.h>

namespace rex::apu {

/**
 * Compares each frame a title submits with the frames before it. A mixer that produces new audio
 * never repeats a non silent frame exactly, so a repeat means the title handed over a buffer it had
 * not refilled, for example a ring of mixed chunks that its mixer thread did not keep up with. The
 * lag of the repeat is the length of that ring in frames.
 */
template <size_t kFrameSamples, u32 kMaxLag = 8>
class FrameRepeatDetector {
 public:
  /**
   * Records a frame.
   *
   * @return The smallest lag in frames of an earlier identical frame, 0 when the frame is new or
   * silent.
   */
  u32 Add(std::span<const f32, kFrameSamples> frame) {
    ++frames_;
    bool silent = true;
    for (f32 sample : frame) {
      if (sample != 0.0f) {
        silent = false;
        break;
      }
    }
    u32 lag = 0;
    if (silent) {
      ++silent_;
    } else {
      for (u32 l = 1; l <= kMaxLag && l <= stored_; ++l) {
        const auto& earlier = history_[(next_ + kMaxLag - l) % kMaxLag];
        if (std::memcmp(earlier.data(), frame.data(), sizeof(f32) * kFrameSamples) == 0) {
          lag = l;
          break;
        }
      }
      if (lag) {
        ++repeats_;
        ++by_lag_[lag - 1];
      }
    }
    std::memcpy(history_[next_].data(), frame.data(), sizeof(f32) * kFrameSamples);
    next_ = (next_ + 1) % kMaxLag;
    if (stored_ < kMaxLag) {
      ++stored_;
    }
    return lag;
  }

  /** Frames added since the last ResetCounts. */
  u64 frames() const { return frames_; }
  /** Frames that were all zero. */
  u64 silent() const { return silent_; }
  /** Non silent frames identical to one of the kMaxLag frames before them. */
  u64 repeats() const { return repeats_; }
  /** Repeats by lag, index 0 is lag 1. */
  const std::array<u64, kMaxLag>& by_lag() const { return by_lag_; }

  /** The lag with the most repeats, 0 when there are none. */
  u32 DominantLag() const {
    u32 best = 0;
    for (u32 l = 0; l < kMaxLag; ++l) {
      if (by_lag_[l] && (best == 0 || by_lag_[l] > by_lag_[best - 1])) {
        best = l + 1;
      }
    }
    return best;
  }

  /** Share of the non silent frames that repeat, 0 to 1. */
  f64 RepeatRatio() const {
    const u64 audible = frames_ - silent_;
    return audible ? static_cast<f64>(repeats_) / static_cast<f64>(audible) : 0.0;
  }

  /** Starts a new counting window. The frame history stays. */
  void ResetCounts() {
    frames_ = silent_ = repeats_ = 0;
    by_lag_ = {};
  }

 private:
  std::array<std::array<f32, kFrameSamples>, kMaxLag> history_{};
  u32 next_ = 0;
  u32 stored_ = 0;
  u64 frames_ = 0;
  u64 silent_ = 0;
  u64 repeats_ = 0;
  std::array<u64, kMaxLag> by_lag_{};
};

}  // namespace rex::apu
