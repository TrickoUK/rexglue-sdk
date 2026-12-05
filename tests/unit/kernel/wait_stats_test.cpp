/**
 * @file        tests/unit/kernel/wait_stats_test.cpp
 * @brief       Guest wait statistics (kernel.wait_stats)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <string>

#include "kernel/object/wait_stats.h"

using rex::kernel::WaitSample;
using rex::kernel::WaitStats;

TEST_CASE("Wait stats: ranks thread and caller by blocked time", "[kernel][wait_stats]") {
  WaitStats stats;
  int names = 0;
  auto name = [&] {
    ++names;
    return std::string("mixer");
  };
  // A mixer that should wake every 21 ms and wakes 180 ms later.
  for (int i = 0; i < 3; ++i) {
    stats.Record({.thread_id = 7, .host_thread_id = 1234, .caller = 0x88B17B54, .objects = 3, .timeout_ms = 21,
                  .elapsed_us = 180000, .timed_out = true},
                 name);
  }
  stats.Record({.thread_id = 9, .caller = 0x88001000, .elapsed_us = 1000}, name);
  REQUIRE(names == 2);

  const auto lines = stats.TakeReport(10, 5'000'000);
  REQUIRE(lines.size() == 2);
  CHECK(lines[0].find("thread 00000007 t1234 'mixer' caller 88B17B54") != std::string::npos);
  CHECK(lines[0].find("3 waits on 3 object(s), timeout 21 ms, blocked 540 ms") !=
        std::string::npos);
  CHECK(lines[0].find("3 timed out, worst 159000 us past the timeout") != std::string::npos);
  CHECK(lines[1].find("caller 88001000") != std::string::npos);
  CHECK(lines[1].find("timeout none") != std::string::npos);

  // The report starts a new window but keeps the names.
  REQUIRE(stats.TakeReport(10, 5'000'000).empty());
  stats.Record({.thread_id = 7, .caller = 0x88B17B54, .elapsed_us = 10}, name);
  REQUIRE(names == 2);
  REQUIRE(stats.TakeReport(1, 5'000'000).size() == 1);
}

TEST_CASE("Wait stats: a report is due once per period", "[kernel][wait_stats]") {
  WaitStats stats;
  const auto t0 = std::chrono::steady_clock::now();
  const auto period = std::chrono::seconds(5);
  REQUIRE_FALSE(stats.Due(t0, period));
  REQUIRE_FALSE(stats.Due(t0 + std::chrono::seconds(4), period));
  REQUIRE(stats.Due(t0 + std::chrono::seconds(5), period));
  REQUIRE_FALSE(stats.Due(t0 + std::chrono::seconds(6), period));
}
