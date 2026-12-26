/**
 * @file        gpu/xenos/display_scan.h
 * @brief       The line the display controller is scanning out, from the vertical blank schedule
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <optional>

#include <rex/types.h>

#include "base/env_switch.h"

namespace rex::gpu {

/**
 * Lines of one frame, the visible ones and those of the vertical blank: 750 for 720 lines and 1125
 * for 1080, as those modes are timed. Always at least one line of blank.
 */
[[nodiscard]] constexpr u32 GetTotalScanLines(u32 visible_lines) {
  return visible_lines + std::max<u32>(1, visible_lines / 24);
}

/**
 * Returns the line being scanned out. The blank starts at line visible_lines, where the vertical
 * blank interrupt is raised, runs to the last line, and the picture follows from line 0.
 *
 * @param ticks_since_vblank Guest ticks since the last scheduled blank started. More than one
 *        interval (the blank thread is late) goes on into the next frame.
 * @param interval_ticks Guest ticks between blanks, at least 1.
 * @param visible_lines Height of the display mode.
 */
[[nodiscard]] constexpr u32 GetScanLine(u64 ticks_since_vblank, u64 interval_ticks,
                                        u32 visible_lines) {
  const u64 total = GetTotalScanLines(visible_lines);
  const u64 into_frame = ticks_since_vblank % interval_ticks;
  return static_cast<u32>((visible_lines + into_frame * total / interval_ticks) % total);
}

/** REX_SCANLINE_COUNTER=0 gives the line counter its fixed value again. */
[[nodiscard]] inline bool IsScanLineCounterOn() {
  static const bool on = ReadEnvSwitch("REX_SCANLINE_COUNTER");
  return on;
}

/**
 * The vertical blank schedule, published by the thread that raises the blanks and read by guest
 * threads that poll the line counter (D3DDevice_GetRasterStatus waits for the blank that way).
 */
class DisplayScan {
 public:
  /** Called by the blank thread after each pass. */
  void Publish(u64 last_vblank, u64 interval_ticks) {
    last_vblank_.store(last_vblank, std::memory_order_relaxed);
    interval_ticks_.store(interval_ticks, std::memory_order_release);
  }

  /** No blank is raised any more: Read has no answer. */
  void Reset() { interval_ticks_.store(0, std::memory_order_release); }

  /** Returns the current line, or empty while no thread raises blanks. */
  [[nodiscard]] std::optional<u32> Read(u64 now, u32 visible_lines) const {
    const u64 interval = interval_ticks_.load(std::memory_order_acquire);
    if (interval == 0) {
      return std::nullopt;
    }
    const u64 last = last_vblank_.load(std::memory_order_relaxed);
    // The reader's clock may have been read before the blank was published.
    return GetScanLine(now > last ? now - last : 0, interval, visible_lines);
  }

 private:
  std::atomic<u64> last_vblank_{0};
  std::atomic<u64> interval_ticks_{0};
};

}  // namespace rex::gpu
