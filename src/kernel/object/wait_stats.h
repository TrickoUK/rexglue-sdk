/**
 * @file        kernel/object/wait_stats.h
 * @brief       Guest wait statistics by thread and caller (kernel.wait_stats).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>

namespace rex::kernel {

/** One finished guest wait. */
struct WaitSample {
  u32 thread_id = 0;
  /** OS thread ID, the t<number> of the log lines. */
  u32 host_thread_id = 0;
  /** Guest link register at the wait export, the code that called it. */
  u32 caller = 0;
  /** Objects waited on, 0 for KeDelayExecutionThread or NtYieldExecution. */
  u32 objects = 1;
  /** Timeout in host milliseconds after scaling, -1 for none. */
  i64 timeout_ms = -1;
  u64 elapsed_us = 0;
  bool timed_out = false;
};

/**
 * Sums the guest waits by thread and caller. Shows which code a thread blocks in and for how long,
 * and how late waits with a timeout return. A thread that should run in real time (an audio mixer,
 * for example) and spends its time blocked, or wakes far past its timeout, is the one to examine.
 */
class WaitStats {
 public:
  struct Entry {
    std::string thread_name;
    u32 host_thread_id = 0;
    u32 objects = 0;
    i64 timeout_ms = -1;
    u64 count = 0;
    u64 timeouts = 0;
    u64 total_us = 0;
    u64 max_us = 0;
    /** Largest time past the timeout a timed out wait returned. */
    u64 max_late_us = 0;
  };
  using Key = std::pair<u32, u32>;

  /**
   * Adds a wait.
   *
   * @param name Called only for the first wait of a thread and caller, to name the thread.
   */
  template <typename NameFn>
  void Record(const WaitSample& sample, NameFn&& name) {
    std::lock_guard lock(mutex_);
    auto [it, added] = entries_.try_emplace(Key{sample.thread_id, sample.caller});
    Entry& e = it->second;
    if (added) {
      e.thread_name = name();
      e.host_thread_id = sample.host_thread_id;
    }
    e.objects = sample.objects;
    e.timeout_ms = sample.timeout_ms;
    ++e.count;
    e.total_us += sample.elapsed_us;
    e.max_us = std::max(e.max_us, sample.elapsed_us);
    if (sample.timed_out) {
      ++e.timeouts;
      if (sample.timeout_ms >= 0) {
        const u64 limit = static_cast<u64>(sample.timeout_ms) * 1000;
        if (sample.elapsed_us > limit) {
          e.max_late_us = std::max(e.max_late_us, sample.elapsed_us - limit);
        }
      }
    }
  }

  /**
   * Formats the entries with the most blocked time, one line each, and starts a new window.
   *
   * @param top Lines to return at most.
   * @param window_us Length of the window, for the share of it each entry spent blocked.
   */
  std::vector<std::string> TakeReport(size_t top, u64 window_us);

  /**
   * @return True once per period, for the caller to log a report.
   */
  bool Due(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::duration period);

 private:
  std::mutex mutex_;
  std::map<Key, Entry> entries_;
  std::chrono::steady_clock::time_point next_report_{};
};

/**
 * CPU time of every thread of the process from /proc (Linux), for kernel.wait_stats. A thread that
 * seldom waits is either running, spinning or sleeping; its on CPU share and its time waiting for
 * a CPU (run queue) tell those apart. Other platforms report nothing.
 */
class ThreadCpuSampler {
 public:
  /** @param task_dir The task folder of the process, /proc/self/task by default. */
  explicit ThreadCpuSampler(std::filesystem::path task_dir = "/proc/self/task")
      : task_dir_(std::move(task_dir)) {}

  /**
   * Reads every thread and formats the ones that used the most CPU since the previous call, one
   * line each. The first call only takes the baseline and returns nothing.
   *
   * @param top Lines to return at most.
   * @param window_ns Length of the window, for the shares.
   */
  std::vector<std::string> TakeReport(size_t top, u64 window_ns);

 private:
  struct Times {
    u64 on_cpu_ns = 0;
    u64 runqueue_ns = 0;
  };
  std::filesystem::path task_dir_;
  std::map<u32, Times> last_;
  bool primed_ = false;
};

class TitleRuntime;

/**
 * Times one guest wait or delay for kernel.wait_stats and logs the report every 5 s. Off by
 * default; the check is one setting read.
 */
class WaitProbe {
 public:
  WaitProbe(TitleRuntime& runtime, size_t objects, std::chrono::milliseconds timeout);
  void Finish(bool timed_out);

 private:
  bool enabled_;
  WaitSample sample_{};
  std::chrono::steady_clock::time_point start_{};
};

}  // namespace rex::kernel
