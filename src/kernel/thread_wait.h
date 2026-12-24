/**
 * @file        kernel/thread_wait.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <ranges>
#include <span>

#include <rex/platform/socket.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>

#include <rex/platform.h>

namespace rex::kernel {

/**
 * Serves UI work for a wait on a thread that may call IUISystem::RunSynchronous.
 *
 * @param timeout The longest wait for new work.
 * @return False when this is not the UI thread or no title runtime has the UI, and nothing ran.
 */
bool ServeUI(std::chrono::milliseconds timeout);

/**
 * Reports whether a wake of the calling thread ends its alertable wait. NT ends one with
 * STATUS_USER_APC to deliver an APC (KeWaitForSingleObject in the WDK), so there has to be one. A
 * host wake can be left over from an APC an earlier wait delivered, or come from a suspend. An APC
 * that a critical region holds back ends the wait too, or the wait could last forever. Always
 * true with REX_APC_WAIT_CHECKS=0: such a wake ends the wait with no APC run (kill switch).
 */
bool EndsAlertableWait();

/**
 * Measures the cost of one host block and wake across 2 processors once per process, and sets the
 * spin bound of contended critical sections to it. Later calls do nothing.
 */
void MeasureWaitSpinBound();

/** Returns the longest time a contended critical section spins before it blocks, 0 for none. */
std::chrono::nanoseconds GetWaitSpinBound();

/**
 * Replaces the spin bound of contended critical sections.
 *
 * @param bound The longest spin, 0 for none.
 */
void SetWaitSpinBoundForTest(std::chrono::nanoseconds bound);

/**
 * On a guest thread a stop request wakes the wait and throws ThreadStop. Any other wake waits
 * again for the time left.
 *
 * @param timeout The longest wait, milliseconds::max() for no limit.
 */
rex::platform::WaitResult WaitHostObject(rex::platform::WaitHandle* handle,
                                         std::chrono::milliseconds timeout);

/**
 * Waits until a socket may be ready, with the stop behavior of WaitHostObject.
 *
 * @param sockets The sockets to watch.
 * @param timeout The longest wait, milliseconds::max() for no limit.
 * @return kSuccess when a socket may be ready, kTimeout or kFailed.
 */
rex::platform::WaitResult WaitHostSockets(std::span<const rex::platform::SocketWait> sockets,
                                          std::chrono::milliseconds timeout);

/**
 * On the UI thread it runs the posted UI work between short waits.
 *
 * @param timeout The longest wait.
 */
inline rex::platform::WaitResult WaitThreadServingUI(rex::platform::WaitHandle* handle,
                                                     std::chrono::milliseconds timeout) {
  constexpr std::chrono::milliseconds kWaitStep{2};
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    const auto result = rex::platform::Wait(handle, false, std::chrono::milliseconds{0});
    if (result != rex::platform::WaitResult::kTimeout) {
      return result;
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0) {
      return rex::platform::WaitResult::kTimeout;
    }
    if (!ServeUI(std::min(kWaitStep, left))) {
      return rex::platform::Wait(handle, false, left);
    }
  }
}

/**
 * Waits until the host thread of every element ends. Once the timeout passes, it reports the
 * thread every timeout and forces its stop every 5 ms.
 *
 * @tparam Range A range whose elements dereference to an object with GetThread() and ForceStop().
 * @tparam Report A callable taking an element of the range.
 * @param threads The threads to wait for.
 * @param timeout The time each thread has to stop by itself, and the time between reports.
 * @param report Called with each thread that runs when a timeout ends.
 */
template <std::ranges::range Range, typename Report>
void WaitForThreadsToStop(const Range& threads, std::chrono::milliseconds timeout, Report report) {
  constexpr std::chrono::milliseconds kForceStopInterval{5};
  for (const auto& thread : threads) {
    auto wait = timeout;
    std::chrono::milliseconds waited{0};
    while (thread->GetThread() &&
           WaitThreadServingUI(thread->GetThread(), wait) == rex::platform::WaitResult::kTimeout) {
      waited += wait;
      if (waited >= timeout) {
        report(thread);
        waited = {};
      }
      thread->ForceStop();
      wait = kForceStopInterval;
    }
  }
}

/**
 * WaitForThreadsToStop with a limit on the whole wait. Once `timeout` plus `abandon_after` has
 * passed since the call, each thread still running is passed to `abandon` and no longer waited for
 * (its host thread keeps running). An `abandon_after` of 0 waits forever, as WaitForThreadsToStop.
 *
 * @param threads The threads to wait for.
 * @param timeout The time each thread has to stop by itself, and the time between reports.
 * @param abandon_after The time past `timeout` the wait keeps forcing stops, 0 for no limit.
 * @param report Called with each thread that runs when a timeout ends.
 * @param abandon Called once with each thread left running at the limit.
 * @return The number of threads left running.
 */
template <std::ranges::range Range, typename Report, typename Abandon>
size_t WaitForThreadsToStopOrAbandon(const Range& threads, std::chrono::milliseconds timeout,
                                     std::chrono::milliseconds abandon_after, Report report,
                                     Abandon abandon) {
  if (abandon_after.count() <= 0) {
    WaitForThreadsToStop(threads, timeout, report);
    return 0;
  }
  using Clock = std::chrono::steady_clock;
  constexpr std::chrono::milliseconds kForceStopInterval{5};
  const Clock::time_point deadline = Clock::now() + timeout + abandon_after;
  size_t abandoned = 0;
  for (const auto& thread : threads) {
    auto wait = timeout;
    std::chrono::milliseconds waited{0};
    while (thread->GetThread()) {
      const auto left =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
      if (left.count() <= 0) {
        abandon(thread);
        ++abandoned;
        break;
      }
      const auto step = std::min(wait, left);
      if (WaitThreadServingUI(thread->GetThread(), step) != rex::platform::WaitResult::kTimeout) {
        break;
      }
      waited += step;
      if (waited >= timeout) {
        report(thread);
        waited = {};
      }
      thread->ForceStop();
      wait = kForceStopInterval;
    }
  }
  return abandoned;
}

}  // namespace rex::kernel
