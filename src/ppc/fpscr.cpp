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

#include <rex/ppc/context.h>

namespace rex::ppc {

namespace {

std::atomic<u64> g_non_nearest_rounding_writes{0};

}  // namespace

void CountNonNearestRoundingWrite() noexcept {
  g_non_nearest_rounding_writes.fetch_add(1, std::memory_order_relaxed);
}

u64 GetNonNearestRoundingWrites() noexcept {
  return g_non_nearest_rounding_writes.load(std::memory_order_relaxed);
}

}  // namespace rex::ppc
