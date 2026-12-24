/**
 * @file        tests/unit/kernel/thread_create_priority_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/platform.h>

#if REX_PLATFORM_LINUX

#include <pthread.h>
#include <sched.h>

#include <atomic>
#include <string_view>

#include <rex/kernel/runtime_settings.h>
#include <rex/logging/logger.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "kernel_fixture.h"
#include "kernel/settings_access.h"

using rex::u32;
using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

/** Counts the lines about a priority the host refused, which a run without the right gets. */
class RefusalCounter final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override {
    if (std::string_view(message.text).find("SetPriority:") != std::string_view::npos) {
      ++count;
    }
  }
  void Flush() override {}

  std::atomic<int> count{0};
};

/** The scheduling policy a thread created with the flags runs under. */
int PolicyOf(Caller& c, u32 flags) {
  std::atomic<int> policy{-1};
  const u32 thread = c.Spawn(
      [&policy](Caller&) {
        sched_param param{};
        int current = -1;
        pthread_getschedparam(pthread_self(), &current, &param);
        policy = current;
      },
      flags);
  rex::test::Join(c, thread);
  return policy;
}

}  // namespace

REX_TEST_CASE("threads: a priority creation flag asks the host for no real time priority",
              "[kernel][threads]") {
  KernelFixture fixture;
  RefusalCounter refusals;
  const auto guard = REX_LOGGER().AddSink(refusals);
  const int before = refusals.count;  // a new sink gets the lines kept from earlier tests
  fixture.RunOnGuestThread([](Caller& c) {
    for (const u32 flags : {0x20u, 0x40u, 0x60u}) {
      CHECK(PolicyOf(c, flags) == SCHED_OTHER);
    }
  });
  CHECK(refusals.count == before);
}

REX_TEST_CASE("threads: with priorities on, only the raised creation flag reaches the host",
              "[kernel][threads]") {
  KernelFixture fixture;
  auto& setting = rex::kernel::GetRuntimeSettings().ignore_thread_priorities;
  REQUIRE(setting.Set(false));
  const rex::ScopeGuard restore([&setting] { (void)setting.Set(true); });
  RefusalCounter refusals;
  const auto guard = REX_LOGGER().AddSink(refusals);
  fixture.RunOnGuestThread([&refusals](Caller& c) {
    int before = refusals.count;
    CHECK(PolicyOf(c, 0x40) == SCHED_OTHER);
    CHECK(refusals.count == before);
    before = refusals.count;
    // A process without the right to a real time priority gets a refusal in the log instead.
    const bool real_time = PolicyOf(c, 0x20) == SCHED_FIFO;
    CHECK((real_time || refusals.count > before));
  });
}

#endif  // REX_PLATFORM_LINUX
