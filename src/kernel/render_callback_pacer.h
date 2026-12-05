/**
 * @file        kernel/render_callback_pacer.h
 * @brief       Spaces the calls of an audio render client callback (apu.pace_render_callbacks).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>

#include <rex/apu/audio_driver.h>

namespace rex::kernel {

/**
 * The console calls a render client from its audio interrupt once per frame, every 256 samples
 * (5.33 ms at 48 kHz). The host device instead pulls a whole device buffer at once (often 1024
 * samples or more), which hands the APU worker several credits together. Without spacing, the
 * title's callback runs that many times back to back and then not at all until the next pull.
 *
 * Titles whose mixer polls the play position (frames submitted so far) and mixes the blocks the
 * output has consumed see the position jump by a whole ring at once, find the cursor on the same
 * block, mix nothing, and replay the old ring. FMOD's polled output with a ring of 4 frames, and a
 * 1024 sample device buffer, repeats each chunk about 5 times that way.
 *
 * The pacer keeps calls at least kSpacing apart. kSpacing is a little shorter than a frame, so the
 * average rate is still set by the credits and the queue never falls behind the device.
 */
class RenderCallbackPacer {
 public:
  using Clock = std::chrono::steady_clock;

  /** 90% of the 256 sample frame period. */
  static constexpr Clock::duration kSpacing =
      std::chrono::nanoseconds(u64{1'000'000'000} * rex::apu::kAudioChannelSamples * 9 /
                               (u64{10} * rex::apu::kAudioSampleRate));

  /**
   * @return When the next call may run: now, or kSpacing after the previous call.
   */
  Clock::time_point Due(Clock::time_point now) const {
    return (has_last_ && now < last_ + kSpacing) ? last_ + kSpacing : now;
  }

  /** Records a call that starts at `at`. */
  void OnCall(Clock::time_point at) {
    last_ = at;
    has_last_ = true;
  }


 private:
  Clock::time_point last_{};
  bool has_last_ = false;
};

}  // namespace rex::kernel
