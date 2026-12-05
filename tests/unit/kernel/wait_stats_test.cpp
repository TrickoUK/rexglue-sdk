/**
 * @file        tests/unit/kernel/wait_stats_test.cpp
 * @brief       Guest wait statistics (kernel.wait_stats)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "kernel/object/wait_stats.h"
#include "temp_folder.h"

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

TEST_CASE("Wait stats: a delay is reported as a delay", "[kernel][wait_stats]") {
  WaitStats stats;
  stats.Record({.thread_id = 3, .host_thread_id = 55, .caller = 0x88000010, .objects = 0,
                .timeout_ms = 1, .elapsed_us = 1100, .timed_out = true},
               [] { return std::string("sleeper"); });
  const auto lines = stats.TakeReport(4, 5'000'000);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0].find("1 delays, timeout 1 ms") != std::string::npos);
  CHECK(lines[0].find("worst 100 us past the timeout") != std::string::npos);
}

namespace {

void WriteTask(const std::filesystem::path& root, const char* tid, const char* name,
               const char* schedstat) {
  std::filesystem::create_directories(root / tid);
  std::ofstream(root / tid / "comm") << name << "\n";
  std::ofstream(root / tid / "schedstat") << schedstat << "\n";
}

}  // namespace

TEST_CASE("Thread CPU: shares of the window from schedstat", "[kernel][wait_stats]") {
  rex::test::TempFolder folder("rex_wait_");
  const auto root = folder.path / "task";
  WriteTask(root, "100", "mixer", "1000000000 0 10");
  WriteTask(root, "200", "idle", "5000000 0 10");
  rex::kernel::ThreadCpuSampler sampler(root);
  REQUIRE(sampler.TakeReport(8, 5'000'000'000).empty());
  // Over 5 s the mixer ran 4 s and waited 0.5 s for a CPU; the idle thread ran 5 ms more.
  WriteTask(root, "100", "mixer", "5000000000 500000000 20");
  WriteTask(root, "200", "idle", "10000000 0 11");
  const auto lines = sampler.TakeReport(8, 5'000'000'000);
  REQUIRE(lines.size() == 2);
  CHECK(lines[0] == "t100 'mixer': on CPU 80%, waiting for a CPU 10%");
  CHECK(lines[1] == "t200 'idle': on CPU 0%, waiting for a CPU 0%");
}
