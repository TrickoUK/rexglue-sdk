/**
 * @file        tests/unit/base/event_wake_test.cpp
 * @brief       Which waiters a set of an auto reset event and a take of a semaphore wake, and that
 *              no wake is lost
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#if defined(__linux__)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <rex/platform/sync.h>
#include <rex/platform/thread.h>

#include "thread_wait_state.h"

using namespace std::chrono_literals;
using rex::platform::Event;
using rex::platform::Mutant;
using rex::platform::Semaphore;
using rex::platform::Thread;
using rex::platform::WaitHandle;
using rex::platform::WaitResult;

namespace {

using Clock = std::chrono::steady_clock;

template <typename Predicate>
bool WaitUntil(Predicate ready, std::chrono::milliseconds limit = 5s) {
  const auto deadline = Clock::now() + limit;
  while (!ready()) {
    if (Clock::now() >= deadline) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

/** Returns how often the thread went to sleep, or -1 when it is gone. */
long SleepCount(u32 id) {
  std::ifstream status("/proc/self/task/" + std::to_string(id) + "/status");
  const std::string key = "voluntary_ctxt_switches:";
  for (std::string line; std::getline(status, line);) {
    if (line.starts_with(key)) {
      return std::stol(line.substr(key.size()));
    }
  }
  return -1;
}

}  // namespace

REX_TEST_CASE("A set of an auto reset event wakes one of its waiters", "[base][event_wake]") {
  enum class Kind : u8 { kAlertable, kPlain, kAny, kMixed };
  constexpr size_t kWaiters = 5;
  for (const Kind kind : {Kind::kAlertable, Kind::kPlain, Kind::kAny, Kind::kMixed}) {
    INFO("kind " << static_cast<int>(kind));
    auto event = Event::CreateAutoResetEvent(false);
    auto never = Event::CreateManualResetEvent(false);
    std::array<std::atomic<u32>, kWaiters> ids{};
    std::array<std::atomic<int>, kWaiters> results{};
    std::array<std::thread, kWaiters> waiters;
    bool all_slept = true;
    for (size_t i = 0; i < kWaiters; ++i) {
      results[i] = -1;
      waiters[i] = std::thread([&, i] {
        const Kind own = kind == Kind::kMixed ? static_cast<Kind>(i % 3) : kind;
        WaitHandle* handles[2] = {event.get(), never.get()};
        ids[i] = rex::platform::GetCallerSystemThreadID();
        const WaitResult result =
            own == Kind::kAny ? rex::platform::WaitAny(handles, 2, false, 10s).first
                              : rex::platform::Wait(event.get(), own == Kind::kAlertable, 10s);
        results[i] = static_cast<int>(result);
      });
      all_slept = all_slept && WaitUntil([&] {
                    return ids[i] != 0 && rex::test::IsThreadWaitingOnObject(ids[i]);
                  });
    }
    // Set n goes to waiter n, the oldest. The others must not even wake up to look.
    long woken_for_nothing = 0;
    bool in_order = true;
    for (size_t next = 0; next < kWaiters; ++next) {
      std::array<long, kWaiters> before{};
      for (size_t i = next + 1; i < kWaiters; ++i) {
        before[i] = SleepCount(ids[i]);
      }
      event->Set();
      in_order = in_order && WaitUntil([&] { return results[next] != -1; });
      std::this_thread::sleep_for(20ms);
      for (size_t i = next + 1; i < kWaiters; ++i) {
        in_order = in_order && results[i] == -1;
        woken_for_nothing += SleepCount(ids[i]) - before[i];
      }
    }
    for (std::thread& waiter : waiters) {
      waiter.join();
    }
    CHECK(all_slept);
    CHECK(in_order);
    CHECK(woken_for_nothing == 0);
    for (const auto& result : results) {
      CHECK(result == static_cast<int>(WaitResult::kSuccess));
    }
  }
}

REX_TEST_CASE("A set of an auto reset event does not wait for a suspended waiter",
              "[base][event_wake]") {
  auto event = Event::CreateAutoResetEvent(false);
  std::array<std::atomic<u32>, 2> ids{};
  std::array<WaitResult, 2> results{WaitResult::kFailed, WaitResult::kFailed};
  std::array<std::unique_ptr<Thread>, 2> waiters;
  const auto start = [&](size_t i) {
    waiters[i] = Thread::Create({}, [&, i] {
      ids[i] = rex::platform::GetCallerSystemThreadID();
      results[i] = rex::platform::Wait(event.get(), false, 20s);
    });
    return WaitUntil(
        [&] { return ids[i] != 0 && rex::test::IsThreadWaitingOnObject(ids[i]); });
  };
  const bool first_slept = start(0);
  const bool suspended = waiters[0]->Suspend();
  event->Set();
  const bool second_slept = start(1);
  // The first waiter holds the first signal and cannot leave. The second signal is for the second.
  std::atomic<bool> returned{false};
  std::thread setter([&] {
    event->Set();
    returned = true;
  });
  const bool returned_in_time = WaitUntil([&] { return returned.load(); }, 2s);
  const bool second_ended =
      rex::platform::Wait(waiters[1].get(), false, 2s) == WaitResult::kSuccess;
  waiters[0]->Resume();
  setter.join();
  for (auto& waiter : waiters) {
    CHECK(rex::platform::Wait(waiter.get(), false, 5s) == WaitResult::kSuccess);
  }
  CHECK(first_slept);
  CHECK(suspended);
  CHECK(second_slept);
  CHECK(returned_in_time);
  CHECK(second_ended);
  CHECK(results[0] == WaitResult::kSuccess);
  CHECK(results[1] == WaitResult::kSuccess);
}

namespace {

/** Threads asleep on an event, for the checks that something wakes none of them. */
class Sleepers {
 public:
  /** @param wait The wait of thread i. */
  Sleepers(size_t count, std::function<WaitResult(size_t)> wait)
      : ids_(count), ended_(count), results_(count, WaitResult::kFailed) {
    for (size_t i = 0; i < count; ++i) {
      threads_.push_back(Thread::Create({}, [this, wait, i] {
        ids_[i] = rex::platform::GetCallerSystemThreadID();
        results_[i] = wait(i);
        ended_[i] = true;
      }));
      slept_ = slept_ && WaitUntil([&] {
                 return ids_[i] != 0 && rex::test::IsThreadWaitingOnObject(ids_[i]);
               });
    }
  }

  bool AllSlept() const { return slept_; }
  bool Ended(size_t i) const { return ended_[i]; }
  Thread& Get(size_t i) { return *threads_[i]; }

  void Mark() {
    before_.clear();
    for (const auto& id : ids_) {
      before_.push_back(SleepCount(id));
    }
  }

  /** Waits until every thread sleeps and has stayed asleep for a while, then calls Mark. */
  bool Settle() {
    return WaitUntil([&] {
      Mark();
      std::this_thread::sleep_for(20ms);
      for (size_t i = 0; i < ids_.size(); ++i) {
        if (!rex::test::IsThreadWaitingOnObject(ids_[i]) || WokenSinceMark(i) != 0) {
          return false;
        }
      }
      return true;
    });
  }

  /** Returns how often thread i went back to sleep since Mark. */
  long WokenSinceMark(size_t i) const { return SleepCount(ids_[i]) - before_[i]; }

  /** Joins the threads and returns how many waits succeeded. */
  size_t Join() {
    for (auto& thread : threads_) {
      if (rex::platform::Wait(thread.get(), false, 15s) != WaitResult::kSuccess) {
        return 0;
      }
    }
    return static_cast<size_t>(std::ranges::count(results_, WaitResult::kSuccess));
  }

 private:
  std::vector<std::atomic<u32>> ids_;
  std::vector<std::atomic<bool>> ended_;
  std::vector<WaitResult> results_;
  std::vector<std::unique_ptr<Thread>> threads_;
  std::vector<long> before_;
  bool slept_ = true;
};

}  // namespace

REX_TEST_CASE("A signal that a waiter gives back wakes one other waiter", "[base][event_wake]") {
  auto event = Event::CreateAutoResetEvent(false);
  Sleepers sleepers(5, [&](size_t i) {
    // Every second one is plain. The first is alertable, so that a callback can end its wait.
    return rex::platform::Wait(event.get(), i % 2 == 0, 10s);
  });
  Thread& first = sleepers.Get(0);
  const bool suspended = first.Suspend();
  first.QueueUserCallback([] {});
  event->Set();
  sleepers.Mark();
  // The first holds the signal, but its callback came before that, so it gives the signal back.
  first.Resume();
  const bool passed_on = WaitUntil([&] { return sleepers.Ended(0) && sleepers.Ended(1); });
  std::this_thread::sleep_for(20ms);
  long woken_for_nothing = 0;
  for (size_t i = 2; i < 5; ++i) {
    woken_for_nothing += sleepers.WokenSinceMark(i);
  }
  for (size_t i = 2; i < 5; ++i) {
    event->Set();
    WaitUntil([&] { return sleepers.Ended(i); });
  }
  const size_t succeeded = sleepers.Join();
  CHECK(sleepers.AllSlept());
  CHECK(suspended);
  CHECK(passed_on);
  CHECK(woken_for_nothing == 0);
  CHECK(succeeded == 4);
}

REX_TEST_CASE("The end of a signal and wait wakes no waiter of an event that is not set",
              "[base][event_wake]") {
  auto event = Event::CreateAutoResetEvent(false);
  auto bell = Event::CreateAutoResetEvent(false);
  Sleepers sleepers(
      4, [&](size_t i) { return rex::platform::Wait(event.get(), i % 2 == 0, 10s); });
  sleepers.Mark();
  bool timed_out = true;
  for (int n = 0; n < 5; ++n) {
    timed_out = timed_out && rex::platform::SignalAndWait(bell.get(), event.get(), false, 1ms) ==
                                 WaitResult::kTimeout;
  }
  std::this_thread::sleep_for(20ms);
  long woken_for_nothing = 0;
  for (size_t i = 0; i < 4; ++i) {
    woken_for_nothing += sleepers.WokenSinceMark(i);
  }
  for (size_t i = 0; i < 4; ++i) {
    event->Set();
    WaitUntil([&] { return sleepers.Ended(i); });
  }
  const size_t succeeded = sleepers.Join();
  CHECK(sleepers.AllSlept());
  CHECK(timed_out);
  CHECK(woken_for_nothing == 0);
  CHECK(succeeded == 4);
}

REX_TEST_CASE("The end of a signal and wait wakes a waiter that it held back",
              "[base][event_wake]") {
  auto event = Event::CreateAutoResetEvent(false);
  auto bell = Event::CreateAutoResetEvent(false);
  for (const bool alertable : {false, true}) {
    INFO("alertable " << alertable);
    Sleepers holder(1, [&](size_t) {
      return rex::platform::SignalAndWait(bell.get(), event.get(), true, 10s);
    });
    const bool suspended = holder.Get(0).Suspend();
    // The first signal is handed to the holder. The second goes up, reserved by its ticket.
    event->Set();
    event->Set();
    Sleepers held(1, [&](size_t) { return rex::platform::Wait(event.get(), alertable, 10s); });
    const bool held_back = held.Settle() && !held.Ended(0);
    holder.Get(0).Resume();
    const bool both_ended =
        WaitUntil([&] { return holder.Ended(0) && held.Ended(0); });
    CHECK(holder.AllSlept());
    CHECK(suspended);
    CHECK(held.AllSlept());
    CHECK(held_back);
    CHECK(both_ended);
    CHECK(holder.Join() == 1);
    CHECK(held.Join() == 1);
  }
}

REX_TEST_CASE("REX_EVENT_WAKE_GRANTEE selects how many waiters a set wakes",
              "[base][event_wake][event_wake_off]") {
  const char* value = std::getenv("REX_EVENT_WAKE_GRANTEE");
  const bool off = value && std::string_view(value) == "0";
  auto event = Event::CreateAutoResetEvent(false);
  Sleepers sleepers(5, [&](size_t) { return rex::platform::Wait(event.get(), true, 10s); });
  const bool settled = sleepers.Settle();
  event->Set();
  const auto woken = [&] {
    long count = 0;
    for (size_t i = 1; i < 5; ++i) {
      count += sleepers.WokenSinceMark(i);
    }
    return count;
  };
  const bool some_woken = WaitUntil([&] { return woken() > 0; }, off ? 5000ms : 50ms);
  for (size_t i = 1; i < 5; ++i) {
    event->Set();
    WaitUntil([&] { return sleepers.Ended(i); });
  }
  CHECK(sleepers.AllSlept());
  CHECK(settled);
  CHECK(some_woken == off);
  CHECK(sleepers.Join() == 5);
}

REX_TEST_CASE("A set of an auto reset event that is set already wakes nobody",
              "[base][event_wake]") {
  auto event = Event::CreateAutoResetEvent(false);
  auto other = Event::CreateManualResetEvent(false);
  Sleepers sleepers(3, [&](size_t) {
    WaitHandle* handles[2] = {event.get(), other.get()};
    return rex::platform::WaitAll(handles, 2, false, 10s);
  });
  // The first set wakes all three to look. Only then can they be waited for to sleep again.
  sleepers.Settle();
  event->Set();
  const bool all_looked = WaitUntil([&] {
    return sleepers.WokenSinceMark(0) > 0 && sleepers.WokenSinceMark(1) > 0 &&
           sleepers.WokenSinceMark(2) > 0;
  });
  const bool settled = all_looked && sleepers.Settle();
  for (int n = 0; n < 5; ++n) {
    event->Set();
  }
  std::this_thread::sleep_for(20ms);
  long woken_for_nothing = 0;
  for (size_t i = 0; i < 3; ++i) {
    woken_for_nothing += sleepers.WokenSinceMark(i);
  }
  // The event stayed set, so it satisfies one of them, and each more signal one other.
  other->Set();
  const auto ended = [&] {
    return size_t{sleepers.Ended(0)} + size_t{sleepers.Ended(1)} + size_t{sleepers.Ended(2)};
  };
  bool one_by_one = true;
  for (size_t n = 1; n <= 3; ++n) {
    one_by_one = one_by_one && WaitUntil([&] { return ended() == n; });
    std::this_thread::sleep_for(5ms);
    one_by_one = one_by_one && ended() == n;
    if (n < 3) {
      event->Set();
    }
  }
  const size_t succeeded = sleepers.Join();
  CHECK(sleepers.AllSlept());
  CHECK(settled);
  CHECK(woken_for_nothing == 0);
  CHECK(one_by_one);
  CHECK(succeeded == 3);
}

REX_TEST_CASE("Taking a count of a semaphore wakes nobody unless REX_EVENT_WAKE_GRANTEE is 0",
              "[base][event_wake][event_wake_off]") {
  const char* value = std::getenv("REX_EVENT_WAKE_GRANTEE");
  const bool off = value && std::string_view(value) == "0";
  auto semaphore = Semaphore::Create(0, 20);
  auto other = Event::CreateManualResetEvent(false);
  Sleepers sleepers(3, [&](size_t i) {
    WaitHandle* handles[2] = {semaphore.get(), other.get()};
    return rex::platform::WaitAll(handles, 2, i % 2 == 0, 10s);
  });
  // The release wakes all three to look. Only then can they be waited for to sleep again.
  sleepers.Settle();
  semaphore->Release(8, nullptr);
  const bool all_looked = WaitUntil([&] {
    return sleepers.WokenSinceMark(0) > 0 && sleepers.WokenSinceMark(1) > 0 &&
           sleepers.WokenSinceMark(2) > 0;
  });
  const bool settled = all_looked && sleepers.Settle();
  bool taken = true;
  for (int n = 0; n < 5; ++n) {
    taken = taken && rex::platform::Wait(semaphore.get(), false, 0ms) == WaitResult::kSuccess;
  }
  const auto woken = [&] {
    long count = 0;
    for (size_t i = 0; i < 3; ++i) {
      count += sleepers.WokenSinceMark(i);
    }
    return count;
  };
  const bool some_woken = WaitUntil([&] { return woken() > 0; }, off ? 5000ms : 50ms);
  // Three counts are left, one for each.
  other->Set();
  const size_t succeeded = sleepers.Join();
  CHECK(sleepers.AllSlept());
  CHECK(settled);
  CHECK(taken);
  CHECK(some_woken == off);
  CHECK(succeeded == 3);
  CHECK(rex::platform::Wait(semaphore.get(), false, 0ms) == WaitResult::kTimeout);
}

REX_TEST_CASE("Every count of a semaphore reaches a waiter of its own",
              "[base][event_wake][event_wake_off]") {
  constexpr int kWaiters = 8;
  constexpr u64 kRounds = rex::test::kThreadSanitizer ? 200 : 2000;
  auto semaphore = Semaphore::Create(0, 2 * kWaiters);
  auto never = Event::CreateManualResetEvent(false);
  auto always = Event::CreateManualResetEvent(true);
  auto bell = Event::CreateAutoResetEvent(false);
  std::atomic<u64> round{0};
  std::atomic<u64> taken{0};
  std::atomic<u64> failed{0};
  std::atomic<bool> stop{false};
  std::vector<std::thread> waiters;
  waiters.reserve(kWaiters);
  for (int i = 0; i < kWaiters; ++i) {
    waiters.emplace_back([&, i] {
      std::mt19937 random(static_cast<u32>(i + 1));
      while (!stop) {
        constexpr auto kForever = std::chrono::milliseconds::max();
        const bool alertable = random() % 2 == 0;
        const u32 shape = random() % 4;
        WaitHandle* any[2] = {never.get(), semaphore.get()};
        WaitHandle* all[2] = {always.get(), semaphore.get()};
        WaitResult result;
        if (shape == 0) {
          result = rex::platform::Wait(semaphore.get(), alertable, kForever);
        } else if (shape == 1) {
          result = rex::platform::WaitAny(any, 2, alertable, kForever).first;
        } else if (shape == 2) {
          result = rex::platform::WaitAll(all, 2, alertable, kForever);
        } else {
          result = rex::platform::SignalAndWait(bell.get(), semaphore.get(), alertable, kForever);
        }
        // A waiter takes one count a round, so a count that wakes nobody stays and is noticed.
        const u64 now = round;
        ++(result == WaitResult::kSuccess ? taken : failed);
        while (round == now && !stop) {
          round.wait(now);
        }
      }
    });
  }
  std::mt19937 random(0x5EED);
  u64 released = 0;
  bool lost = false;
  for (u64 n = 0; n < kRounds && !lost; ++n) {
    const int count = 1 + static_cast<int>(random() % kWaiters);
    released += static_cast<u64>(count);
    semaphore->Release(count, nullptr);
    lost = !WaitUntil([&] { return taken >= released; }, 10s);
    if (!lost) {
      ++round;
      round.notify_all();
    }
  }
  const u64 taken_in_rounds = taken;
  stop = true;
  ++round;
  round.notify_all();
  semaphore->Release(kWaiters, nullptr);
  for (auto& waiter : waiters) {
    waiter.join();
  }
  CHECK_FALSE(lost);
  CHECK(taken_in_rounds == released);
  CHECK(failed == 0);
}

REX_TEST_CASE("A thread can wait on an event while its thread_local objects are destroyed",
              "[base][event_wake][event_wake_off]") {
  static std::atomic<int> result;
  result = -1;
  auto event = Event::CreateAutoResetEvent(false);
  std::thread thread([&] {
    struct AtExit {
      Event* event = nullptr;
      ~AtExit() {
        if (event) {
          result = static_cast<int>(rex::platform::Wait(event, false, 5ms));
        }
      }
    };
    // Made before the object of the thread, so destroyed after it. A wait in the freed object
    // usually works, so only ThreadSanitizer shows a use after free.
    static thread_local AtExit at_exit;
    at_exit.event = event.get();
    [[maybe_unused]] Thread* self = Thread::GetCallingThread();
  });
  thread.join();
  CHECK(result == static_cast<int>(WaitResult::kTimeout));
}

namespace {

enum class Kind : u8 { kAuto, kManual, kSemaphore, kMutant };

constexpr std::array kKinds = {Kind::kAuto,   Kind::kAuto,      Kind::kAuto,
                               Kind::kManual, Kind::kSemaphore, Kind::kMutant};
constexpr size_t kObjects = kKinds.size();
constexpr size_t kMutantIndex = 5;
constexpr int kNobody = -1;

enum class End : u8 { kSuccess, kAbandoned, kCallback, kTimeout, kStopped };

struct Outcome {
  End end = End::kSuccess;
  size_t index = 0;
  bool operator==(const Outcome&) const = default;
};

/** One wait call. */
struct WaitCall {
  std::vector<size_t> objects;
  bool all = false;
  bool alertable = false;
  int signal = kNobody; /**< Object a signal and wait signals first, or kNobody. */
  bool brief = false;   /**< Times out when it is not satisfied at once. */
};

/** What the wait objects must do, one step at a time and with no threads. */
class Model {
 public:
  struct Object {
    bool up = false;
    int count = 0;
    int owner = kNobody;
    bool abandoned = false;
    u64 sets = 0;
    std::deque<int> queue; /**< Waiters that can be handed the signal, oldest first. */
    std::vector<int> grants;
    std::vector<int> late; /**< Of grants, those handed out after a callback was queued. */
  };
  struct Worker {
    std::optional<WaitCall> wait;
    std::vector<u64> seen;
    bool suspended = false;
    bool gone = false;
    u64 ticket = 0; /**< Of a signal and wait: lower for one that began earlier. */
    std::deque<bool> callbacks; /**< True for one that stops the thread. */
    int hits = 0;
    std::optional<Outcome> outcome; /**< Set by the operation that ended the wait. */
  };

  explicit Model(size_t workers) : workers(workers) {}

  std::array<Object, kObjects> objects;
  std::vector<Worker> workers;
  /** An operation whose result depends on which thread runs first. It is not issued. */
  bool racy = false;
  u64 handed_over = 0; /**< Waits that ended with a signal handed to them. */

  void Begin() {
    for (Worker& worker : workers) {
      worker.hits = 0;
      worker.outcome.reset();
    }
  }

  void Signal(size_t o) {
    Object& object = objects[o];
    switch (kKinds[o]) {
      case Kind::kAuto:
        if (!object.up) {
          Deliver(o);
        }
        return;
      case Kind::kManual:
        object.up = true;
        ++object.sets;
        break;
      case Kind::kSemaphore:
        ++object.count;
        break;
      case Kind::kMutant:
        break;
    }
    HitAnyWaiters(o);
  }

  void Wait(int w, const WaitCall& call) {
    Worker& worker = workers[w];
    worker.wait = call;
    worker.ticket = ++tickets_;
    if (call.signal != kNobody) {
      // A signal and wait takes a signal that is up before it signals.
      const size_t o = call.objects[0];
      if (kKinds[o] == Kind::kAuto && static_cast<size_t>(call.signal) != o && CanTake(o, w)) {
        objects[o].up = false;
        objects[o].grants.push_back(w);
      }
      Signal(static_cast<size_t>(call.signal));
    }
    worker.seen.clear();
    for (const size_t o : call.objects) {
      worker.seen.push_back(objects[o].sets);
      if (!call.all || call.objects.size() == 1) {
        objects[o].queue.push_back(w);
      }
    }
    Try(w);
    if (worker.wait && call.brief) {
      Leave(w, {End::kTimeout, 0});
    }
  }

  void ReleaseMutant() {
    objects[kMutantIndex].count--;
    if (objects[kMutantIndex].count == 0) {
      objects[kMutantIndex].owner = kNobody;
      HitAnyWaiters(kMutantIndex);
    }
  }

  /** Lists every wait and object, for the message of a failure. */
  std::string Describe() const {
    std::string text;
    for (size_t w = 0; w < workers.size(); ++w) {
      const Worker& worker = workers[w];
      text += "\n  worker " + std::to_string(w) + (worker.suspended ? " suspended" : "") +
              " callbacks " + std::to_string(worker.callbacks.size());
      if (const auto& wait = worker.wait) {
        text += wait->all ? " all of" : " waits on";
        for (const size_t o : wait->objects) {
          text += " " + std::to_string(o);
        }
        text += wait->alertable ? " alertable" : "";
        text += wait->signal != kNobody ? " signal " + std::to_string(wait->signal) : "";
      }
      text += worker.outcome ? " ended" : "";
    }
    for (size_t o = 0; o < kObjects; ++o) {
      const Object& object = objects[o];
      text += "\n  object " + std::to_string(o) + (object.up ? " up" : "") + " count " +
              std::to_string(object.count) + " owner " + std::to_string(object.owner) + " grants";
      for (const int w : object.grants) {
        text += " " + std::to_string(w);
      }
    }
    return text;
  }

  void Settle() {
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t w = 0; w < workers.size(); ++w) {
        if (workers[w].wait && !workers[w].suspended && Try(static_cast<int>(w))) {
          changed = true;
        }
      }
    }
    // 2 sleepers that would race for one raised signal: either may win.
    for (size_t o = 0; o < kObjects; ++o) {
      int rivals = 0;
      for (size_t w = 0; w < workers.size(); ++w) {
        const auto& wait = workers[w].wait;
        if (!wait || !std::ranges::count(wait->objects, o)) {
          continue;
        }
        if (kKinds[o] == Kind::kAuto) {
          // A waiter that can be handed a signal is only after a raised one while a ticket holds it
          // back.
          const bool all = wait->all && wait->objects.size() > 1;
          const bool held_back =
              objects[o].up && !std::ranges::count(objects[o].grants, static_cast<int>(w));
          rivals += all || held_back;
        } else {
          rivals += kKinds[o] != Kind::kManual;
        }
      }
      racy = racy || rivals > 1;
    }
  }

 private:
  bool SignaledFor(size_t o, int w) const {
    const Object& object = objects[o];
    switch (kKinds[o]) {
      case Kind::kSemaphore:
        return object.count > 0;
      case Kind::kMutant:
        return object.count == 0 || object.owner == w;
      default:
        return object.up;
    }
  }

  bool CanTake(size_t o, int w) const {
    if (!SignaledFor(o, w)) {
      return false;
    }
    const auto holds_ticket = [&](size_t t) {
      const auto& wait = workers[t].wait;
      return wait && wait->signal != kNobody && wait->objects[0] == o;
    };
    if (holds_ticket(static_cast<size_t>(w))) {
      int ahead = 0;
      for (size_t t = 0; t < workers.size(); ++t) {
        ahead += holds_ticket(t) && workers[t].ticket < workers[w].ticket &&
                 SignaledFor(o, static_cast<int>(t)) &&
                 !std::ranges::count(objects[o].grants, static_cast<int>(t));
      }
      switch (kKinds[o]) {
        case Kind::kManual:
          return true;
        case Kind::kSemaphore:
          return ahead < objects[o].count;
        default:
          return ahead == 0;
      }
    }
    for (size_t t = 0; t < workers.size(); ++t) {
      if (holds_ticket(t) && SignaledFor(o, static_cast<int>(t))) {
        return false;
      }
    }
    return true;
  }

  /** Takes the object, and returns whether its owner had abandoned it. */
  bool Take(size_t o, int w) {
    Object& object = objects[o];
    switch (kKinds[o]) {
      case Kind::kAuto:
        object.up = false;
        break;
      case Kind::kManual:
        break;
      case Kind::kSemaphore:
        --object.count;
        break;
      case Kind::kMutant:
        ++object.count;
        object.owner = w;
        return std::exchange(object.abandoned, false);
    }
    return false;
  }

  void Hit(int w) {
    Worker& worker = workers[w];
    if (!worker.suspended && ++worker.hits > 1) {
      racy = true;
    }
  }

  void HitAnyWaiters(size_t o) {
    for (const int w : objects[o].queue) {
      Hit(w);
    }
  }

  void Deliver(size_t o) {
    Object& object = objects[o];
    for (const int w : object.queue) {
      if (!std::ranges::count(object.grants, w)) {
        object.grants.push_back(w);
        if (!workers[w].callbacks.empty()) {
          object.late.push_back(w);
        }
        Hit(w);
        return;
      }
    }
    object.up = true;
  }

  void Leave(int w, Outcome outcome) {
    Worker& worker = workers[w];
    if (!worker.wait) {
      return;
    }
    const std::vector<size_t> waited = worker.wait->objects;
    worker.wait.reset();
    worker.outcome = outcome;
    for (const size_t o : waited) {
      std::erase(objects[o].queue, w);
      std::erase(objects[o].late, w);
      if (std::erase(objects[o].grants, w)) {
        Deliver(o);
      }
    }
    if (outcome.end == End::kStopped) {
      worker.gone = true;
      Object& mutant = objects[kMutantIndex];
      if (mutant.count > 0 && mutant.owner == w) {
        mutant.count = 0;
        mutant.owner = kNobody;
        mutant.abandoned = true;
        HitAnyWaiters(kMutantIndex);
      }
    }
  }

  bool Try(int w) {
    Worker& worker = workers[w];
    if (!worker.wait) {
      return false;
    }
    const WaitCall& call = *worker.wait;
    // A signal that came before the callback has ended the wait.
    const bool ended = std::ranges::any_of(call.objects, [&](size_t o) {
      return std::ranges::count(objects[o].grants, w) && !std::ranges::count(objects[o].late, w);
    });
    if (call.alertable && !ended && !worker.callbacks.empty()) {
      const bool stops = worker.callbacks.front();
      worker.callbacks.pop_front();
      Leave(w, {stops ? End::kStopped : End::kCallback, 0});
      return true;
    }
    for (size_t i = 0; i < call.objects.size(); ++i) {
      const size_t o = call.objects[i];
      if (call.alertable && !worker.callbacks.empty() && std::ranges::count(objects[o].late, w)) {
        continue;
      }
      if (std::erase(objects[o].grants, w)) {
        ++handed_over;
        Leave(w, {End::kSuccess, i});
        return true;
      }
    }
    // As in WaitMultiple: an alertable wait on one object looks at its state only, so it does not
    // see a manual reset event that was set and reset again before it could run. A signal and wait
    // sees it.
    if (call.all ||
        (call.alertable && call.objects.size() == 1 && call.signal == kNobody)) {
      if (!std::ranges::all_of(call.objects, [&](size_t o) { return CanTake(o, w); })) {
        return false;
      }
      Outcome outcome;
      for (size_t i = 0; i < call.objects.size(); ++i) {
        if (Take(call.objects[i], w)) {
          outcome = {End::kAbandoned, i};
        }
      }
      Leave(w, outcome);
      return true;
    }
    for (size_t i = 0; i < call.objects.size(); ++i) {
      const size_t o = call.objects[i];
      if (CanTake(o, w) || objects[o].sets != worker.seen[i]) {
        const bool abandoned = Take(o, w);
        Leave(w, {abandoned ? End::kAbandoned : End::kSuccess, i});
        return true;
      }
    }
    return false;
  }

  u64 tickets_ = 0;
};

/** A thread that runs one command after another. */
class Worker {
 public:
  Worker() {
    thread_ = Thread::Create({}, [this] { Run(); });
    WaitUntil([this] { return id_ != 0; });
  }

  void Start(std::function<Outcome()> command) {
    {
      std::lock_guard lock(mutex_);
      command_ = std::move(command);
      finished_ = false;
      started_ = false;
    }
    changed_.notify_one();
  }

  void Quit() {
    {
      std::lock_guard lock(mutex_);
      quit_ = true;
    }
    changed_.notify_one();
  }

  bool IsFinished() const { return finished_; }

  /**
   * True when the thread sleeps in its command, not still in the wait for one: for a moment after
   * its wake up a thread looks asleep where it was.
   */
  bool IsAsleepInCommand() const {
    return started_ && !finished_ && rex::test::IsThreadWaitingOnObject(id_);
  }

  Outcome GetOutcome() const { return outcome_; }
  Thread& GetThread() { return *thread_; }
  bool Join() { return rex::platform::Wait(thread_.get(), false, 5s) == WaitResult::kSuccess; }

 private:
  void Run() {
    id_ = rex::platform::GetCallerSystemThreadID();
    for (;;) {
      std::function<Outcome()> command;
      {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this] { return quit_ || command_; });
        if (!command_) {
          return;
        }
        command = std::exchange(command_, nullptr);
      }
      started_ = true;
      outcome_ = command();
      finished_ = true;
    }
  }

  std::mutex mutex_;
  std::condition_variable changed_;
  std::function<Outcome()> command_;
  bool quit_ = false;
  Outcome outcome_;
  std::atomic<bool> started_{false};
  std::atomic<bool> finished_{true};
  std::atomic<u32> id_{0};
  std::unique_ptr<Thread> thread_; /**< Last, so the thread sees every other member. */
};

/** The real objects and threads, driven beside the model. */
class Rig {
 public:
  explicit Rig(size_t workers) : model(workers) {
    for (size_t o = 0; o < 3; ++o) {
      events_[o] = Event::CreateAutoResetEvent(false);
      handles_[o] = events_[o].get();
    }
    events_[3] = Event::CreateManualResetEvent(false);
    handles_[3] = events_[3].get();
    semaphore_ = Semaphore::Create(0, 1 << 20);
    handles_[4] = semaphore_.get();
    mutant_ = Mutant::Create(false);
    handles_[kMutantIndex] = mutant_.get();
    for (size_t w = 0; w < workers; ++w) {
      workers_.push_back(std::make_unique<Worker>());
    }
  }

  Model model;

  Worker& GetWorker(size_t w) { return *workers_[w]; }
  Event& GetEvent(size_t o) { return *events_[o]; }

  void Signal(size_t o) {
    if (kKinds[o] == Kind::kSemaphore) {
      semaphore_->Release(1, nullptr);
    } else {
      events_[o]->Set();
    }
  }

  void Replace(size_t w) { workers_[w] = std::make_unique<Worker>(); }

  void StartRelease(size_t w) {
    workers_[w]->Start([this] {
      mutant_->Release();
      return Outcome{};
    });
  }

  void StartWait(size_t w, const WaitCall& call) {
    workers_[w]->Start([this, call] {
      const auto timeout = call.brief ? 1ms : std::chrono::milliseconds::max();
      std::vector<WaitHandle*> handles;
      handles.reserve(call.objects.size());
      for (const size_t o : call.objects) {
        handles.push_back(handles_[o]);
      }
      std::pair<WaitResult, size_t> result{};
      if (call.signal != kNobody) {
        result.first = rex::platform::SignalAndWait(handles_[static_cast<size_t>(call.signal)],
                                                    handles[0], call.alertable, timeout);
      } else if (handles.size() == 1) {
        result.first = rex::platform::Wait(handles[0], call.alertable, timeout);
      } else {
        result = rex::platform::WaitMultiple(handles.data(), handles.size(), call.all,
                                             call.alertable, timeout);
      }
      switch (result.first) {
        case WaitResult::kSuccess:
          return Outcome{End::kSuccess, result.second};
        case WaitResult::kAbandoned:
          return Outcome{End::kAbandoned, result.second};
        case WaitResult::kUserCallback:
          return Outcome{End::kCallback, 0};
        default:
          return Outcome{End::kTimeout, 0};
      }
    });
  }

  void QueueCallback(size_t w, bool stops) {
    workers_[w]->GetThread().QueueUserCallback([stops] {
      if (stops) {
        Thread::Exit(0);
      }
    });
  }

  /** Waits until every thread is where the model has it, and returns what differs. */
  std::string Compare() {
    for (size_t w = 0; w < workers_.size(); ++w) {
      const Model::Worker& expected = model.workers[w];
      if (expected.gone) {
        if (!workers_[w]->Join()) {
          return "worker " + std::to_string(w) + " should have stopped";
        }
      } else if (expected.outcome) {
        if (!WaitUntil([&] { return workers_[w]->IsFinished(); })) {
          return "worker " + std::to_string(w) + " sleeps on, its wait is satisfied";
        }
        const Outcome got = workers_[w]->GetOutcome();
        const Outcome want = expected.outcome.value_or(Outcome{});
        if (got != want) {
          const auto text = [](Outcome outcome) {
            return std::to_string(static_cast<int>(outcome.end)) + "/" +
                   std::to_string(outcome.index);
          };
          return "worker " + std::to_string(w) + " ended " + text(got) + ", expected " + text(want);
        }
      }
    }
    for (size_t w = 0; w < workers_.size(); ++w) {
      const Model::Worker& expected = model.workers[w];
      if (!expected.wait) {
        continue;
      }
      if (!expected.suspended && !WaitUntil([&] {
            return workers_[w]->IsFinished() || workers_[w]->IsAsleepInCommand();
          })) {
        return "worker " + std::to_string(w) + " does not go to sleep";
      }
      if (workers_[w]->IsFinished()) {
        return "worker " + std::to_string(w) + " ended a wait that is not satisfied";
      }
    }
    return {};
  }

  /** Lets every thread go. */
  bool Finish() {
    for (size_t w = 0; w < workers_.size(); ++w) {
      if (model.workers[w].suspended) {
        workers_[w]->GetThread().Resume();
      }
    }
    const auto deadline = Clock::now() + 10s;
    for (size_t w = 0; w < workers_.size(); ++w) {
      while (!workers_[w]->IsFinished() &&
             rex::platform::Wait(&workers_[w]->GetThread(), false, 0ms) != WaitResult::kSuccess) {
        if (Clock::now() >= deadline) {
          return false;
        }
        if (const auto& wait = model.workers[w].wait; wait && wait->alertable) {
          QueueCallback(w, false);
        }
        for (size_t o = 0; o < kMutantIndex; ++o) {
          Signal(o);
        }
        std::this_thread::sleep_for(100us);
      }
      workers_[w]->Quit();
    }
    return std::ranges::all_of(workers_, [](const auto& worker) { return worker->Join(); });
  }

 private:
  std::array<std::unique_ptr<Event>, 4> events_;
  std::unique_ptr<Semaphore> semaphore_;
  std::unique_ptr<Mutant> mutant_;
  std::array<WaitHandle*, kObjects> handles_{};
  std::vector<std::unique_ptr<Worker>> workers_;
};

/** Issues random operations to a rig and its model. */
class Driver {
 public:
  Driver(u32 seed, size_t workers) : rig_(workers), random_(seed) {}

  /** Runs one operation, and returns what went wrong. */
  std::string Step() {
    for (;;) {
      Model next = rig_.model;
      next.Begin();
      std::function<void()> act = Choose(next);
      if (!act) {
        continue;
      }
      next.Settle();
      if (next.racy) {
        continue;
      }
      const Model before = std::exchange(rig_.model, std::move(next));
      act();
      const std::string wrong = rig_.Compare();
      if (!wrong.empty()) {
        return what_ + ": " + wrong + "\nbefore:" + before.Describe() +
               "\nafter:" + rig_.model.Describe();
      }
      for (size_t w = 0; w < rig_.model.workers.size(); ++w) {
        if (rig_.model.workers[w].gone) {
          rig_.model.workers[w] = {};
          rig_.Replace(w);
        }
      }
      return {};
    }
  }

  bool Finish() { return rig_.Finish(); }

  u64 GetHandedOver() const { return rig_.model.handed_over; }

 private:
  size_t Below(size_t limit) { return random_() % limit; }

  /**
   * False for a plain wait that shares its condition variable with other waiters. glibc lets a
   * second notify wait for a suspended thread that the first one signaled, and the setter hangs.
   */
  static bool CanSuspend(const WaitCall& call) {
    static const bool kOwnSignals = [] {
      const char* value = std::getenv("REX_EVENT_WAKE_GRANTEE");
      return !(value && std::string_view(value) == "0");
    }();
    return call.alertable || call.objects.size() > 1 ||
           (kOwnSignals && kKinds[call.objects[0]] == Kind::kAuto);
  }

  WaitCall RandomCall(int w) {
    WaitCall call;
    std::array<size_t, kObjects> order{};
    for (size_t o = 0; o < kObjects; ++o) {
      order[o] = o;
    }
    std::ranges::shuffle(order, random_);
    const size_t shape = Below(8);
    const size_t count = shape < 4 ? 1 : 2 + Below(2);
    call.objects.assign(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(count));
    if (count == 1 && Below(3) != 0) {
      call.objects[0] = Below(3);
    }
    call.all = shape >= 7;
    call.alertable = Below(2) == 0;
    call.brief = Below(6) == 0;
    if (shape == 3) {
      call.signal = static_cast<int>(Below(kMutantIndex));
    }
    // Only a callback is sure to end a wait on a mutant.
    if (std::ranges::count(call.objects, kMutantIndex)) {
      call.alertable = true;
    }
    what_ = "worker " + std::to_string(w) + " waits";
    return call;
  }

  /** Applies a random operation to the model, and returns how to do it, or null to try again. */
  std::function<void()> Choose(Model& next) {
    const size_t w = Below(next.workers.size());
    const size_t o = Below(kObjects);
    Model::Worker& worker = next.workers[w];
    const auto waits_for_all = [&](const Model::Worker& other) {
      return other.wait && other.wait->all && other.wait->objects.size() > 1 &&
             std::ranges::count(other.wait->objects, o) != 0;
    };
    switch (Below(16)) {
      case 0:
      case 1:
      case 2: {
        if (o == kMutantIndex) {
          return {};
        }
        next.Signal(o);
        what_ = "set " + std::to_string(o);
        return [this, o] { rig_.Signal(o); };
      }
      case 3: {
        // Back to back sets, with the waiters of the first still on their way out.
        if (kKinds[o] != Kind::kAuto || std::ranges::any_of(next.workers, waits_for_all)) {
          return {};
        }
        const size_t sets = 2 + Below(3);
        for (size_t i = 0; i < sets; ++i) {
          next.Signal(o);
        }
        what_ = std::to_string(sets) + " sets of " + std::to_string(o);
        return [this, o, sets] {
          for (size_t i = 0; i < sets; ++i) {
            rig_.Signal(o);
          }
        };
      }
      case 4: {
        if (kKinds[o] != Kind::kAuto && kKinds[o] != Kind::kManual) {
          return {};
        }
        next.objects[o].up = false;
        what_ = "reset " + std::to_string(o);
        return [this, o] { rig_.GetEvent(o).Reset(); };
      }
      case 5: {
        // A wait for all races with the reset of a pulse that nobody was handed.
        if (kKinds[o] != Kind::kAuto || std::ranges::any_of(next.workers, waits_for_all)) {
          return {};
        }
        next.Signal(o);
        next.objects[o].up = false;
        what_ = "pulse " + std::to_string(o);
        return [this, o] { rig_.GetEvent(o).Pulse(); };
      }
      case 6: {
        if (worker.callbacks.size() > 2) {
          return {};
        }
        const bool stops = Below(3) == 0;
        worker.callbacks.push_back(stops);
        what_ = "callback to worker " + std::to_string(w);
        return [this, w, stops] { rig_.QueueCallback(w, stops); };
      }
      case 7: {
        if (!worker.wait || worker.suspended || !CanSuspend(*worker.wait)) {
          return {};
        }
        worker.suspended = true;
        what_ = "suspend worker " + std::to_string(w);
        return [this, w] { rig_.GetWorker(w).GetThread().Suspend(); };
      }
      case 8:
      case 9: {
        if (!worker.suspended) {
          return {};
        }
        worker.suspended = false;
        what_ = "resume worker " + std::to_string(w);
        return [this, w] { rig_.GetWorker(w).GetThread().Resume(); };
      }
      case 10: {
        if (worker.wait || next.objects[kMutantIndex].count == 0 ||
            next.objects[kMutantIndex].owner != static_cast<int>(w)) {
          return {};
        }
        next.ReleaseMutant();
        worker.outcome = Outcome{};
        what_ = "worker " + std::to_string(w) + " releases";
        return [this, w] { rig_.StartRelease(w); };
      }
      default: {
        if (worker.wait) {
          return {};
        }
        const WaitCall call = RandomCall(static_cast<int>(w));
        next.Wait(static_cast<int>(w), call);
        return [this, w, call] { rig_.StartWait(w, call); };
      }
    }
  }

  Rig rig_;
  std::mt19937 random_;
  std::string what_;
};

}  // namespace

REX_TEST_CASE("Random waits, sets and interruptions end as the reference model says",
              "[base][event_wake][event_wake_off]") {
  constexpr u32 kSeeds = rex::test::kThreadSanitizer ? 6 : 40;
  constexpr int kSteps = 400;
  u64 handed_over = 0;
  for (u32 seed = 1; seed <= kSeeds; ++seed) {
    // 2 to 9 threads.
    auto driver = std::make_unique<Driver>(seed, 2 + seed % 8);
    for (int step = 0; step < kSteps; ++step) {
      const std::string wrong = driver->Step();
      if (!wrong.empty()) {
        // The threads of a failed run may never end, so the driver is left behind.
        [[maybe_unused]] auto* left = driver.release();
        FAIL("seed " << seed << " step " << step << ": " << wrong);
      }
    }
    if (!driver->Finish()) {
      [[maybe_unused]] auto* left = driver.release();
      FAIL("seed " << seed << ": the threads do not end");
    }
    handed_over += driver->GetHandedOver();
  }
  CHECK(handed_over > u64{kSeeds} * 10);
}

REX_TEST_CASE("Every signal of an auto reset event is taken once while waiters come and go",
              "[base][event_wake][event_wake_off]") {
  constexpr size_t kEvents = 4;
  constexpr size_t kWaiters = 10;
  constexpr u64 kSignals = rex::test::kThreadSanitizer ? 500 : 20000;
  struct Shared {
    std::array<std::unique_ptr<Event>, kEvents> events;
    std::unique_ptr<Event> bell = Event::CreateAutoResetEvent(false);
    std::array<std::atomic<u64>, kEvents> taken{};
    std::array<std::atomic<u64>, kEvents> sent{};
    std::atomic<bool> stop{false};
    std::atomic<bool> lost{false};
    std::vector<std::unique_ptr<Thread>> waiters;
  };
  auto shared = std::make_unique<Shared>();
  Shared& s = *shared;
  for (auto& event : s.events) {
    event = Event::CreateAutoResetEvent(false);
  }
  for (size_t i = 0; i < kWaiters; ++i) {
    s.waiters.push_back(Thread::Create({}, [&s, i] {
      std::mt19937 random(static_cast<u32>(i + 1));
      while (!s.stop) {
        const size_t first = random() % kEvents;
        const size_t second = (first + 1 + random() % (kEvents - 1)) % kEvents;
        WaitHandle* handles[2] = {s.events[first].get(), s.events[second].get()};
        const bool alertable = random() % 2 == 0;
        const u32 length = random() % 4;
        const auto timeout = length == 0   ? 0ms
                             : length == 1 ? 1ms
                                           : std::chrono::milliseconds::max();
        const u32 shape = random() % 8;
        if (shape == 0) {
          if (rex::platform::WaitAll(handles, 2, alertable, timeout) == WaitResult::kSuccess) {
            ++s.taken[first];
            ++s.taken[second];
          }
        } else if (shape < 4) {
          const auto [result, index] = rex::platform::WaitAny(handles, 2, alertable, timeout);
          if (result == WaitResult::kSuccess) {
            ++s.taken[index == 0 ? first : second];
          }
        } else {
          const WaitResult result =
              shape == 4
                  ? rex::platform::SignalAndWait(s.bell.get(), handles[0], alertable, timeout)
                  : rex::platform::Wait(handles[0], alertable, timeout);
          if (result == WaitResult::kSuccess) {
            ++s.taken[first];
          }
        }
      }
    }));
  }
  // One signal of an event is under way at a time, so each has to be taken exactly once. No setter
  // stops before every event had its share, or the waiters could all end up on the events of those
  // that did.
  std::vector<std::thread> setters;
  setters.reserve(kEvents);
  for (size_t e = 0; e < kEvents; ++e) {
    setters.emplace_back([&s, e] {
      const auto all_done = [&s] {
        return std::ranges::all_of(s.taken, [](const auto& taken) { return taken >= kSignals; });
      };
      for (u64 n = 1; !all_done() && !s.lost; ++n) {
        s.sent[e] = n;
        s.events[e]->Set();
        if (!WaitUntil([&] { return s.taken[e] >= n || s.lost; }, 10s)) {
          s.lost = true;
        }
      }
    });
  }
  std::atomic<bool> setting{true};
  std::thread meddler([&] {
    std::mt19937 random(0x5EED);
    while (setting) {
      Thread& victim = *s.waiters[random() % kWaiters];
      if (random() % 2 == 0) {
        victim.QueueUserCallback([] {});
      } else if (victim.Suspend()) {
        std::this_thread::sleep_for(20us);
        victim.Resume();
      }
      std::this_thread::sleep_for(200us);
    }
  });
  for (std::thread& setter : setters) {
    setter.join();
  }
  setting = false;
  meddler.join();
  std::array<u64, kEvents> taken{};
  for (size_t e = 0; e < kEvents; ++e) {
    taken[e] = s.taken[e];
  }
  if (s.lost) {
    [[maybe_unused]] auto* left = shared.release();
    FAIL("a signal was not taken within 10 s");
  }
  s.stop = true;
  for (auto& waiter : s.waiters) {
    const auto deadline = Clock::now() + 10s;
    while (rex::platform::Wait(waiter.get(), false, 1ms) != WaitResult::kSuccess &&
           Clock::now() < deadline) {
      for (auto& event : s.events) {
        event->Set();
      }
    }
  }
  for (size_t e = 0; e < kEvents; ++e) {
    CHECK(taken[e] >= kSignals);
    CHECK(taken[e] == s.sent[e]);
  }
}

#endif  // __linux__
