/**
 * @file        base/affinity_mask.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>

#include <sched.h>

#include <rex/types.h>

namespace rex::platform {

/** Returns the first 64 processors of a host set as a mask, processor 0 in the lowest bit. */
inline u64 AffinityMaskOf(const cpu_set_t& cpu_set) {
  u64 result = 0;
  for (int i = 0; i < std::min(CPU_SETSIZE, 64); ++i) {
    if (CPU_ISSET(i, &cpu_set)) {
      result |= u64{1} << i;
    }
  }
  return result;
}

}  // namespace rex::platform
