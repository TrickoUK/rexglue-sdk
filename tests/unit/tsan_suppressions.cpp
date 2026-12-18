/**
 * @file        tests/unit/tsan_suppressions.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// ThreadSanitizer suppressions for the unit tests (linux-amd64-tsan preset), which TSan reads from
// this hook at start, so a plain ctest run applies them. Each entry names a test helper that does
// on purpose what TSan reports, and says why. SDK code is never suppressed here: a race in it is
// fixed.

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define REX_TEST_TSAN 1
#endif
#endif
#if defined(__SANITIZE_THREAD__) && !defined(REX_TEST_TSAN)
#define REX_TEST_TSAN 1
#endif

#ifdef REX_TEST_TSAN
extern "C" __attribute__((visibility("default"), used)) const char* __tsan_default_suppressions() {
  return
      // base/host_alloc_test.cpp, "A block freed twice is reported": the second free reads the
      // header of the block it was given to find that the block is no longer live, and reports
      // the pointer; that read of freed memory is what the test checks, and TSan reports it as a
      // heap use after free.
      "race:FreeTwiceOnPurpose\n"
      // kernel/lock_order_test.cpp, "lock order compares the numbers of ranks a module defines":
      // the test takes two ranked mutexes in one order and then in the other, on one thread, to
      // check that the rank checker counts the inversion; TSan's deadlock detector reports the
      // same inversion.
      "deadlock:LockInBothOrdersOnPurpose\n";
}
#endif
