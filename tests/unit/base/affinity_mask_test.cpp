/**
 * @file        tests/unit/base/affinity_mask_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/platform.h>
#include <rex/types.h>

#if REX_PLATFORM_LINUX

#include "base/affinity_mask.h"

REX_TEST_CASE("an affinity mask holds the processors above 31", "[base][threading]") {
  for (int cpu = 0; cpu < 64; ++cpu) {
    INFO(cpu);
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    CHECK(rex::platform::AffinityMaskOf(set) == rex::u64{1} << cpu);
  }
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(64, &set);
  CHECK(rex::platform::AffinityMaskOf(set) == 0);
}

#endif
