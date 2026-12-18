/**
 * @file        ppc/fpscr.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>

#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>

namespace rex::ppc {

namespace {

// Touched only when a guest changes RN to a mode other than round to nearest, which is rare
std::atomic<u64> g_non_nearest_rounding_writes{0};
std::atomic<bool> g_non_nearest_rounding_warned{false};

}  // namespace

void NoteNonNearestRoundingWrite(u32 mode) noexcept {
  g_non_nearest_rounding_writes.fetch_add(1, std::memory_order_relaxed);
  if (!g_non_nearest_rounding_warned.exchange(true, std::memory_order_relaxed)) {
    constexpr const char* kNames[] = {"round to nearest", "toward zero", "toward +infinity",
                                      "toward -infinity"};
    REXCPU_WARN(
        "fpscr: the guest set the rounding mode to {} (first time). VMX float code ignores it "
        "and rounds to nearest unless the title opts out (vmx_round_nearest = false), then it "
        "rounds by it too; the exit line counts such writes",
        kNames[mode & kRoundMask]);
  }
}

u64 GetNonNearestRoundingWrites() noexcept {
  return g_non_nearest_rounding_writes.load(std::memory_order_relaxed);
}

}  // namespace rex::ppc
