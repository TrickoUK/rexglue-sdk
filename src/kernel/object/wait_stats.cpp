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
#include <fstream>
#include <system_error>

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
    const std::string what =
        e.objects ? std::format("waits on {} object(s)", e.objects) : std::string("delays");
    lines.push_back(std::format(
        "thread {:08X} t{} '{}' caller {:08X}: {} {}, timeout {}, blocked {} ms "
        "({:.0f}% of the window), avg {} us, max {} us, {} timed out, worst {} us past "
        "the timeout",
        key.first, e.host_thread_id, e.thread_name, key.second, e.count, what, timeout, e.total_us / 1000,
        share, e.total_us / e.count, e.max_us, e.timeouts, e.max_late_us));
  }
  return lines;
}

std::vector<std::string> ThreadCpuSampler::TakeReport(size_t top, u64 window_ns) {
  struct Row {
    u32 tid;
    std::string name;
    Times delta;
  };
  std::vector<Row> rows;
  std::map<u32, Times> now;
  std::error_code ec;
  for (const auto& dir : std::filesystem::directory_iterator(task_dir_, ec)) {
    u32 tid = 0;
    try {
      tid = static_cast<u32>(std::stoul(dir.path().filename().string()));
    } catch (...) {
      continue;
    }
    std::ifstream stat(dir.path() / "schedstat");
    Times t;
    if (!(stat >> t.on_cpu_ns >> t.runqueue_ns)) {
      continue;
    }
    now[tid] = t;
    if (!primed_) {
      continue;
    }
    const auto old = last_.find(tid);
    const Times base = old != last_.end() ? old->second : Times{};
    std::string name;
    std::ifstream comm(dir.path() / "comm");
    std::getline(comm, name);
    rows.push_back({tid, std::move(name),
                    {t.on_cpu_ns - std::min(t.on_cpu_ns, base.on_cpu_ns),
                     t.runqueue_ns - std::min(t.runqueue_ns, base.runqueue_ns)}});
  }
  last_ = std::move(now);
  std::vector<std::string> lines;
  if (!primed_) {
    primed_ = true;
    return lines;
  }
  std::ranges::sort(rows, [](const Row& a, const Row& b) {
    return a.delta.on_cpu_ns > b.delta.on_cpu_ns;
  });
  for (size_t i = 0; i < rows.size() && i < top; ++i) {
    const Row& r = rows[i];
    const f64 cpu = window_ns ? 100.0 * static_cast<f64>(r.delta.on_cpu_ns) / window_ns : 0.0;
    const f64 queue = window_ns ? 100.0 * static_cast<f64>(r.delta.runqueue_ns) / window_ns : 0.0;
    lines.push_back(std::format("t{} '{}': on CPU {:.0f}%, waiting for a CPU {:.0f}%", r.tid,
                                r.name, cpu, queue));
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
