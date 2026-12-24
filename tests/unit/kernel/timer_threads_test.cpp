/**
 * @file        tests/unit/kernel/timer_threads_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <atomic>
#include <chrono>
#include <thread>

#include <rex/kernel/types/status.h>
#include <rex/types.h>

#include "kernel_fixture.h"

using rex::i64;
using rex::u32;
using rex::u64;
using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kTimeout = rex::kernel::X_STATUS_TIMEOUT;

/** Lets two threads leave Arrive at nearly the same moment, once per round. */
class Meeting {
 public:
  void Arrive(u32 round) {
    arrived_.fetch_add(1, std::memory_order_acq_rel);
    while (arrived_.load(std::memory_order_acquire) < (round + 1) * 2) {
      if (++spins_ % 4096 == 0) {
        std::this_thread::yield();
      }
    }
  }

 private:
  std::atomic<u32> arrived_{0};
  static thread_local u32 spins_;
};
thread_local u32 Meeting::spins_ = 0;

u32 NewKeTimer(Caller& c, u32 type) {
  const u32 timer = c.Alloc(0x28);
  c.Kernel("KeInitializeTimerEx", {timer, type, 0});
  return timer;
}

u32 WaitKeTimer(Caller& c, u32 timer, u32 timeout_ptr) {
  return c.Kernel("KeWaitForSingleObject", {timer, 0, 0, 0, timeout_ptr});
}

/** One thread's half of a round: arms the timer once or repeating, and cancels it. */
void SetAndCancel(Caller& c, u32 handle, u32 due_ptr, u32 seed) {
  for (u32 i = 0; i < 150; ++i) {
    const u32 period = (i + seed) % 3 == 0 ? 1 : 0;
    c.Kernel("NtSetTimerEx", {handle, due_ptr, 0, 1, 0, 0, period, 0});
    if ((i + seed) % 2 == 0) {
      c.Kernel("NtCancelTimer", {handle, 0});
    }
  }
}

}  // namespace

// Without the lock this is a data race that rarely shows in a plain run. A ThreadSanitizer build
// reports it, and a use after free of the expiry entry, with REX_TIMER_LOCK=0.
REX_TEST_CASE("timers: two threads set, cancel and close one timer", "[kernel][timers][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kRounds = 150;
    Meeting start;
    Meeting done;
    std::atomic<u32> handle{0};
    const auto due = [](Caller& on) { return on.AllocQuad(-200); };
    const u32 other = c.Spawn([&](Caller& o) {
      const u32 due_ptr = due(o);
      for (u32 round = 0; round < kRounds; ++round) {
        start.Arrive(round);
        SetAndCancel(o, handle, due_ptr, 1);
        // The last calls run against the close: they get the timer or an invalid handle.
        done.Arrive(round);
      }
    });
    const u32 handle_ptr = c.Alloc(4);
    const u32 due_ptr = due(c);
    for (u32 round = 0; round < kRounds; ++round) {
      CHECK(c.Kernel("NtCreateTimer", {handle_ptr, 0, round & 1}) == 0);
      handle = c.Load32(handle_ptr);
      start.Arrive(round);
      SetAndCancel(c, handle, due_ptr, 0);
      CHECK(c.Kernel("NtClose", {handle}) == 0);
      done.Arrive(round);
    }
    rex::test::Join(c, other);
  });
}

REX_TEST_CASE("timers: a cancel that reports a set timer leaves it disarmed",
              "[kernel][timers][threads]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kBatches = 40;
    constexpr u32 kTimers = 64;
    std::array<u32, kTimers> timers{};
    std::array<u32, kTimers> canceled{};
    for (u32& timer : timers) {
      timer = NewKeTimer(c, 0);
    }
    Meeting meeting;
    const u32 other = c.Spawn([&](Caller& o) {
      u32 round = 0;
      for (u32 batch = 0; batch < kBatches; ++batch) {
        for (u32 i = 0; i < kTimers; ++i) {
          meeting.Arrive(round++);
          canceled[i] = o.Kernel("KeCancelTimer", {timers[i]});
        }
        meeting.Arrive(round++);
        meeting.Arrive(round++);
      }
    });
    const u32 no_wait = c.AllocQuad(0);
    const u32 long_wait = c.AllocQuad(-50000000);
    u32 round = 0;
    u32 fired_after_cancel = 0;
    u32 lost = 0;
    for (u32 batch = 0; batch < kBatches; ++batch) {
      for (const u32 timer : timers) {
        meeting.Arrive(round++);
        c.Kernel("KeSetTimer", {timer, static_cast<u64>(i64{-200000}), 0});
      }
      meeting.Arrive(round++);
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      for (u32 i = 0; i < kTimers; ++i) {
        if (canceled[i]) {
          fired_after_cancel += WaitKeTimer(c, timers[i], no_wait) != kTimeout;
        } else {
          lost += WaitKeTimer(c, timers[i], long_wait) != 0;
        }
        c.Kernel("KeCancelTimer", {timers[i]});
      }
      meeting.Arrive(round++);
    }
    rex::test::Join(c, other);
    CHECK(fired_after_cancel == 0);
    CHECK(lost == 0);
  });
}

REX_TEST_CASE("timers: a cancel just after the expiry keeps the signal", "[kernel][timers]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 no_wait = c.AllocQuad(0);
    for (const u32 type : {0u, 1u}) {
      const u32 timer = NewKeTimer(c, type);
      u32 lost = 0;
      for (int i = 0; i < 300; ++i) {
        c.Kernel("KeSetTimer", {timer, 0, 0});
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (c.LoadAcquire32(timer + 4) != 1 && std::chrono::steady_clock::now() < deadline) {
        }
        CHECK(c.Kernel("KeCancelTimer", {timer}) == 0);
        lost += WaitKeTimer(c, timer, no_wait) != 0;
      }
      CHECK(lost == 0);
    }
  });
}
