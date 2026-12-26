/**
 * @file        tests/unit/gpu/display_scan_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "rex_test.h"

#include "gpu/xenos/display_scan.h"

using namespace rex::gpu;

REX_TEST_CASE("A frame has the display mode's lines and its blank", "[gpu][vblank]") {
  CHECK(GetTotalScanLines(720) == 750);
  CHECK(GetTotalScanLines(1080) == 1125);
  CHECK(GetTotalScanLines(1) == 2);
}

REX_TEST_CASE("The blank starts at the first line past the picture", "[gpu][vblank]") {
  constexpr rex::u64 kInterval = 7500;  // 10 ticks a line.
  CHECK(GetScanLine(0, kInterval, 720) == 720);
  CHECK(GetScanLine(299, kInterval, 720) == 749);
  CHECK(GetScanLine(300, kInterval, 720) == 0);
  CHECK(GetScanLine(7499, kInterval, 720) == 719);
  // The blank thread is late: the next frame's lines follow.
  CHECK(GetScanLine(7500, kInterval, 720) == 720);
  CHECK(GetScanLine(5 * kInterval + 300, kInterval, 720) == 0);
}

REX_TEST_CASE("The line counter has no answer while no blanks are raised", "[gpu][vblank]") {
  DisplayScan scan;
  CHECK_FALSE(scan.Read(1000, 720));
  scan.Publish(1000, 7500);
  CHECK(scan.Read(1000, 720) == 720u);
  CHECK(scan.Read(1300, 720) == 0u);
  // A clock read before the blank was published counts as the blank's start.
  CHECK(scan.Read(990, 720) == 720u);
  scan.Reset();
  CHECK_FALSE(scan.Read(1300, 720));
}
