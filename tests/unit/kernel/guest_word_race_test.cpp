/**
 * @file        tests/unit/kernel/guest_word_race_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Guest words that kernel functions on different threads share. On the console an aligned load or
// store (lbz, lwz, stb, stw) is single-copy atomic, so a thread that reads a word while another
// thread changes it sees the old or the new value. The kernel's host code accesses such words
// atomically for the same reason: a plain access is a data race in C++.
//
// The threads in these tests are ordered by relaxed flags only, which give ThreadSanitizer no
// happens-before edge. Under the linux-amd64-tsan preset a plain access by the kernel to the word
// is therefore reported on every run, whatever the timing. Other builds check the results.

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include <rex/kernel/xboxkrnl.h>

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::Join;
using rex::test::KernelFixture;

namespace {

constexpr u32 kTimeout = 0x00000102;

/** Waits up to 5 seconds for a flag with relaxed loads, and returns the flag. */
bool WaitRelaxed(const std::atomic<bool>& flag) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!flag.load(std::memory_order_relaxed)) {
    if (std::chrono::steady_clock::now() >= until) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

/** Waits up to 5 seconds for a guest word to hold a value, reading it with relaxed loads. */
bool WaitForWord(Caller& c, u32 address, u32 value) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (c.Load32(address) != value) {
    if (std::chrono::steady_clock::now() >= until) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

}  // namespace

// RtlEnterCriticalSection and RtlTryEnterCriticalSection compare owning_thread with the calling
// thread before they own the section, while the owner stores it (enter) and clears it (leave).
REX_TEST_CASE("A thread that does not own a critical section reads its owner while it is held",
              "[kernel][interlocked][guest_words]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kOwningThread = 24;
    const u32 section = c.Alloc(28);
    c.Kernel("RtlInitializeCriticalSection", {section});
    auto entered = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto owner_object = std::make_shared<std::atomic<u32>>(0);
    const u32 owner = c.Spawn([section, entered, release, owner_object](Caller& t) {
      t.Kernel("RtlEnterCriticalSection", {section});
      owner_object->store(t.Load32(section + kOwningThread), std::memory_order_relaxed);
      entered->store(true, std::memory_order_relaxed);
      WaitRelaxed(*release);
      t.Kernel("RtlLeaveCriticalSection", {section});
    });
    REQUIRE(WaitRelaxed(*entered));
    CHECK(c.Kernel("RtlTryEnterCriticalSection", {section}) == 0);
    release->store(true, std::memory_order_relaxed);
    c.Kernel("RtlEnterCriticalSection", {section});
    // The enter took the section from the owner's leave, so these reads follow its stores.
    const u32 caller_object = c.Load32(section + kOwningThread);
    CHECK(owner_object->load(std::memory_order_relaxed) != 0);
    CHECK(caller_object != 0);
    CHECK(caller_object != owner_object->load(std::memory_order_relaxed));
    c.Kernel("RtlLeaveCriticalSection", {section});
    CHECK(c.Load32(section + kOwningThread) == 0);
    Join(c, owner);
  });
}

// The counts of a read/write lock change under its spin lock, and a title may read them without it.
REX_TEST_CASE("A thread reads the counts of a read/write lock without its spin lock",
              "[kernel][read_write_locks][guest_words]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kLockCount = 0;
    constexpr u32 kReadersWaiting = 8;
    constexpr u32 kReadersEntry = 12;
    const u32 lock = c.Alloc(0x38);
    c.Kernel("ExInitializeReadWriteLock", {lock});
    c.Kernel("ExAcquireReadWriteLockExclusive", {lock});
    auto acquired = std::make_shared<std::atomic<bool>>(false);
    auto done = std::make_shared<std::atomic<bool>>(false);
    const u32 reader = c.Spawn([lock, acquired, done](Caller& t) {
      t.Kernel("ExAcquireReadWriteLockShared", {lock});
      acquired->store(true, std::memory_order_relaxed);
      WaitRelaxed(*done);
      t.Kernel("ExReleaseReadWriteLock", {lock});
    });
    // The reader queues: it counts itself in lock_count and readers_waiting_count.
    REQUIRE(WaitForWord(c, lock + kReadersWaiting, 1));
    CHECK(c.Load32(lock + kLockCount) == 1);
    CHECK_FALSE(acquired->load(std::memory_order_relaxed));
    // The exclusive release hands the lock to the waiting reader.
    c.Kernel("ExReleaseReadWriteLock", {lock});
    REQUIRE(WaitRelaxed(*acquired));
    CHECK(c.Load32(lock + kLockCount) == 0);
    CHECK(c.Load32(lock + kReadersWaiting) == 0);
    CHECK(c.Load32(lock + kReadersEntry) == 1);
    done->store(true, std::memory_order_relaxed);
    Join(c, reader);
    CHECK(c.Load32(lock + kLockCount) == 0xFFFFFFFF);
    CHECK(c.Load32(lock + kReadersEntry) == 0);
  });
}

// KeInitializeEvent of an event that exists rewrites its header type, which every lookup of the
// event by address reads, here KeSetEvent's on another thread.
REX_TEST_CASE("A thread sets an event that another thread has just initialized again",
              "[kernel][events][identity][guest_words]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kSynchronizationEvent = 1;
    const u32 event = c.Alloc(16);
    c.Kernel("KeInitializeEvent", {event, kSynchronizationEvent, 0});
    auto go = std::make_shared<std::atomic<bool>>(false);
    const u32 setter = c.Spawn([event, go](Caller& t) {
      WaitRelaxed(*go);
      t.Kernel("KeSetEvent", {event, 0, 0});
    });
    c.Kernel("KeInitializeEvent", {event, kSynchronizationEvent, 0});
    go->store(true, std::memory_order_relaxed);
    Join(c, setter);
    const u32 poll = c.AllocQuad(0);
    CHECK(c.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, poll}) == 0);
    CHECK(c.Kernel("KeWaitForSingleObject", {event, 0, 0, 0, poll}) == kTimeout);
  });
}
