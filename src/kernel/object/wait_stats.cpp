/**
 * @file        kernel/object/wait_stats.cpp
 * @brief       Guest wait statistics by thread and caller (kernel.wait_stats).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "kernel/object/wait_stats.h"

#include <algorithm>
#include <format>

namespace rex::kernel {

std::vector<std::string> WaitStats::TakeReport(size_t top, u64 window_us) {
  std::vector<std::pair<Key, Entry>> sorted;
  {
    std::lock_guard lock(mutex_);
    sorted.reserve(entries_.size());
    for (auto& [key, entry] : entries_) {
      if (entry.count) {
        sorted.emplace_back(key, entry);
      }
      // Keep the name, start the counts again.
      entry = Entry{entry.thread_name, entry.host_thread_id};
    }
  }
  std::ranges::sort(sorted, [](const auto& a, const auto& b) {
    return a.second.total_us > b.second.total_us;
  });
  std::vector<std::string> lines;
  for (size_t i = 0; i < sorted.size() && i < top; ++i) {
    const auto& [key, e] = sorted[i];
    const f64 share = window_us ? 100.0 * static_cast<f64>(e.total_us) / window_us : 0.0;
    std::string timeout =
        e.timeout_ms < 0 ? std::string("none") : std::format("{} ms", e.timeout_ms);
    lines.push_back(std::format(
        "thread {:08X} t{} '{}' caller {:08X}: {} waits on {} object(s), timeout {}, blocked {} ms "
        "({:.0f}% of the window), avg {} us, max {} us, {} timed out, worst {} us past "
        "the timeout",
        key.first, e.host_thread_id, e.thread_name, key.second, e.count, e.objects, timeout, e.total_us / 1000,
        share, e.total_us / e.count, e.max_us, e.timeouts, e.max_late_us));
  }
  return lines;
}

bool WaitStats::Due(std::chrono::steady_clock::time_point now,
                    std::chrono::steady_clock::duration period) {
  std::lock_guard lock(mutex_);
  if (next_report_ == std::chrono::steady_clock::time_point{}) {
    next_report_ = now + period;
    return false;
  }
  if (now < next_report_) {
    return false;
  }
  next_report_ = now + period;
  return true;
}

}  // namespace rex::kernel
