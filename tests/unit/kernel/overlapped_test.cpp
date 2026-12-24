/**
 * @file        tests/unit/kernel/overlapped_test.cpp
 * @brief       Overlapped request completion
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rex/kernel/title_runtime.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/types/io.h>

#include "kernel_fixture.h"
#include "kernel/dispatcher.h"
#include "kernel/title_state.h"

using rex::kernel::XOVERLAPPED;
using rex::test::Caller;
using rex::test::KernelFixture;

REX_TEST_CASE("Complete writes the result, the extended error and the length", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime())
        .GetOverlappedDispatcher()
        .Complete(overlapped,
                  {.result = rex::kernel::X_ERROR_SUCCESS, .extended_error = 5, .length = 64});
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, result)) == rex::kernel::X_ERROR_SUCCESS);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 64);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) == 5);
  });
}

namespace {

template <typename Ready>
void SpinUntil(Ready ready) {
  constexpr u32 kSpins = 256;
  u32 spins = 0;
  while (!ready()) {
    if (++spins == kSpins) {
      spins = 0;
      std::this_thread::yield();
    }
  }
}

}  // namespace

REX_TEST_CASE("Complete derives the extended error and the length from a failure", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime())
        .GetOverlappedDispatcher()
        .Complete(overlapped, {.result = rex::kernel::X_ERROR_NO_SUCH_USER});
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, result)) ==
            rex::kernel::X_ERROR_NO_SUCH_USER);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 0xFFFFFFFF);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) ==
            rex::kernel::X_ERROR_NO_SUCH_USER);
  });
}

REX_TEST_CASE("CompleteDeferred writes an explicit length on a failure", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    StateOf(c.GetRuntime()).GetOverlappedDispatcher().CompleteDeferred(overlapped, [] {
      return rex::kernel::CompletionOptions{.result = rex::kernel::X_ERROR_FUNCTION_FAILED,
                                            .length = 0};
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
               rex::kernel::X_ERROR_IO_PENDING &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) ==
            rex::kernel::X_ERROR_FUNCTION_FAILED);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, length)) == 0);
    REQUIRE(c.Load32(overlapped + offsetof(XOVERLAPPED, extended_error)) ==
            rex::kernel::X_ERROR_FUNCTION_FAILED);
  });
}

REX_TEST_CASE("XamGetOverlappedResult sees the event set once the result is complete", "[kernel]") {
  constexpr u32 kRounds = 20000;
  constexpr u32 kQuit = 0xFFFFFFFF;
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
    const u32 event = c.Load32(handle_ptr);
    const u32 overlapped = c.Alloc(sizeof(XOVERLAPPED));
    const u32 length = c.Alloc(4);
    const u32 poll = c.AllocQuad(0);
    c.Store32(overlapped + offsetof(XOVERLAPPED, event), event);

    std::atomic<u32> go{0};
    std::atomic<u32> completed{0};
    const u32 completer = c.Spawn([&](Caller& s) {
      u32 seen = 0;
      for (;;) {
        SpinUntil([&] { return go.load(std::memory_order_acquire) != seen; });
        const u32 round = go.load(std::memory_order_acquire);
        if (round == kQuit) {
          return;
        }
        seen = round;
        s.XAM("XMsgCompleteIORequest", {overlapped, 0, 0, 8});
        completed.store(round, std::memory_order_release);
      }
    });

    u32 wrong = 0;
    u32 unset = 0;
    for (u32 round = 1; round <= kRounds; ++round) {
      c.Store32(overlapped + offsetof(XOVERLAPPED, result), rex::kernel::X_ERROR_IO_PENDING);
      c.Kernel("NtClearEvent", {event});
      go.store(round, std::memory_order_release);
      SpinUntil([&] {
        return c.LoadAcquire32(overlapped + offsetof(XOVERLAPPED, result)) !=
               rex::kernel::X_ERROR_IO_PENDING;
      });
      if (c.XAM("XamGetOverlappedResult", {overlapped, length, 0}) != 0) {
        ++wrong;
      }
      if (c.Kernel("NtWaitForSingleObjectEx", {event, 1, 0, poll}) != 0) {
        ++unset;
      }
      while (completed.load(std::memory_order_acquire) != round) {
        std::this_thread::yield();
      }
    }
    go.store(kQuit, std::memory_order_release);
    Join(c, completer);
    CHECK(wrong == 0);
    CHECK(unset == 0);
  });
}

namespace {

/** Notes in which order the dispatch thread runs what a test queues, and when. */
struct RunLog {
  void Add(std::string what) {
    std::lock_guard lock(mutex);
    entries.push_back(std::move(what));
    times.push_back(std::chrono::steady_clock::now());
  }
  std::vector<std::string> Await(size_t count) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
      {
        std::lock_guard lock(mutex);
        if (entries.size() >= count || std::chrono::steady_clock::now() > deadline) {
          return entries;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  std::mutex mutex;
  std::vector<std::string> entries;
  std::vector<std::chrono::steady_clock::time_point> times;
};

rex::kernel::Dispatcher& DispatcherOf(Caller& c) {
  return static_cast<rex::kernel::Dispatcher&>(StateOf(c.GetRuntime()).GetDPCQueue());
}

}  // namespace

REX_TEST_CASE("Deferred completions wait together and hold up no other work", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr size_t kRequests = 5;
    bool posted_first = false;
    bool together = false;
    // A busy machine can stop this thread for longer than the delay, so one good round will do.
    for (int round = 0; round < 5 && !(posted_first && together); ++round) {
      RunLog log;
      for (size_t i = 0; i < kRequests; ++i) {
        DispatcherOf(c).CompleteDeferred(
            c.Alloc(sizeof(XOVERLAPPED)), [&log] { log.Add("complete"); },
            rex::kernel::CompletionOptions{});
      }
      DispatcherOf(c).Post([&log] { log.Add("posted"); });
      const std::vector<std::string> entries = log.Await(kRequests + 1);
      REQUIRE(entries.size() == kRequests + 1);
      posted_first = posted_first || entries.front() == "posted";
      together = together || log.times.back() - log.times[1] < std::chrono::milliseconds(200);
    }
    CHECK(posted_first);
    CHECK(together);
  });
}

REX_TEST_CASE("Deferred completions with pre and post functions run one at a time", "[kernel]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    RunLog log;
    for (const char* name : {"1", "2", "3"}) {
      const auto add = [&log, name](const char* what) {
        return [&log, entry = std::string(what) + name] { log.Add(entry); };
      };
      DispatcherOf(c).CompleteDeferred(c.Alloc(sizeof(XOVERLAPPED)), add("work"),
                                       rex::kernel::CompletionOptions{}, add("pre"), add("post"));
    }
    CHECK(log.Await(9) == std::vector<std::string>{"pre1", "work1", "post1", "pre2", "work2",
                                                   "post2", "pre3", "work3", "post3"});
  });
}
