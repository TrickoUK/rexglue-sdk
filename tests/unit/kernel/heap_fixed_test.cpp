/**
 * @file        tests/unit/kernel/heap_fixed_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// BaseHeap::AllocFixed at an address that is not free: a reserve never takes over the pages of
// another allocation (NtAllocateVirtualMemory returns STATUS_CONFLICTING_ADDRESSES), a commit
// into a reservation still works, the check and the allocation happen under one lock, and
// REX_HEAP_FIXED_TAKEOVER=1 brings the old takeover back.

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <string>
#include <thread>
#include <vector>

#include <rex/logging/logger.h>
#include <rex/kernel/heap.h>
#include <rex/utility.h>

#include "test_memory.h"

namespace {

using rex::kernel::BaseHeap;
using rex::kernel::FixedAllocation;
using rex::kernel::HeapAllocation;
using rex::test::GetTestMemory;

constexpr u32 kPage = 0x1000;
constexpr u32 kReserve = rex::kernel::kMemoryAllocationReserve;
constexpr u32 kCommit = rex::kernel::kMemoryAllocationCommit;
constexpr u32 kReserveCommit = kReserve | kCommit;
constexpr u32 kRW = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;
constexpr const char* kTakeoverSwitch = "REX_HEAP_FIXED_TAKEOVER";

BaseHeap* SmallHeap() {
  BaseHeap* heap = GetTestMemory().LookupHeap(0x10000000);
  REQUIRE(heap != nullptr);
  REQUIRE(heap->GetPageSize() == kPage);
  return heap;
}

HeapAllocation Query(BaseHeap* heap, u32 address) {
  HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(address, &info));
  return info;
}

/** Sets the kill switch for one scope, then restores its previous value. */
rex::ScopeGuard TakeoverSwitch(const char* value) {
  const char* previous = std::getenv(kTakeoverSwitch);
  std::string saved = previous ? previous : "";
  const bool had = previous != nullptr;
  if (value) {
    setenv(kTakeoverSwitch, value, 1);
  } else {
    unsetenv(kTakeoverSwitch);
  }
  return rex::ScopeGuard([saved, had] {
    if (had) {
      setenv(kTakeoverSwitch, saved.c_str(), 1);
    } else {
      unsetenv(kTakeoverSwitch);
    }
  });
}

bool Logged(const rex::log::LogCaptureSink& sink, const std::string& a, const std::string& b) {
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  return std::ranges::any_of(entries, [&](const rex::log::CapturedMessage& entry) {
    return entry.text.find(a) != std::string::npos && entry.text.find(b) != std::string::npos;
  });
}

}  // namespace

REX_TEST_CASE("AllocFixed reserve and commit refuses pages another allocation holds",
              "[kernel][heap][fixed]") {
  const auto takeover = TakeoverSwitch(nullptr);
  BaseHeap* heap = SmallHeap();
  constexpr u32 kOwner = 0x23000000;
  REQUIRE(heap->AllocFixed(kOwner, 2 * kPage, kPage, kReserveCommit, kRW));
  std::memcpy(GetTestMemory().TranslateVirtual(kOwner + kPage), "made", 4);

  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  FixedAllocation result;
  CHECK_FALSE(heap->AllocFixed(kOwner + kPage, 2 * kPage, kPage, kReserveCommit, kRW, &result));
  sink_guard.Reset();
  CHECK(result.conflict);
  CHECK(result.conflict_base == kOwner);
  CHECK(result.committed.empty());
  CHECK(Logged(sink, "AllocFixed refused 23001000-23002FFF", "allocation at 23000000"));

  // The owner keeps its pages and contents, and the free page after it stays free.
  const HeapAllocation owner = Query(heap, kOwner + kPage);
  CHECK(owner.allocation_base == kOwner);
  CHECK(owner.allocation_size == 2 * kPage);
  CHECK(std::memcmp(GetTestMemory().TranslateVirtual(kOwner + kPage), "made", 4) == 0);
  CHECK(Query(heap, kOwner + 2 * kPage).state == 0);

  // A reserve alone is refused as before.
  CHECK_FALSE(heap->AllocFixed(kOwner, kPage, kPage, kReserve, kRW, &result));
  CHECK(result.conflict);
  CHECK(heap->Release(kOwner));
}

REX_TEST_CASE("AllocFixed commits into a reservation and reports the pages it committed",
              "[kernel][heap][fixed]") {
  const auto takeover = TakeoverSwitch(nullptr);
  BaseHeap* heap = SmallHeap();
  constexpr u32 kBase = 0x23100000;
  REQUIRE(heap->AllocFixed(kBase, 4 * kPage, kPage, kReserve, kRW));
  REQUIRE(heap->AllocFixed(kBase + kPage, kPage, kPage, kCommit, kRW));

  // A commit over the whole reservation, one page already committed: the reservation is kept and
  // only the pages this call committed are reported.
  FixedAllocation result;
  REQUIRE(heap->AllocFixed(kBase, 4 * kPage, kPage, kCommit, kRW, &result));
  CHECK_FALSE(result.conflict);
  REQUIRE(result.committed.size() == 2);
  CHECK(result.committed[0] == std::pair<u32, u32>{kBase, kPage});
  CHECK(result.committed[1] == std::pair<u32, u32>{kBase + 2 * kPage, 2 * kPage});
  const HeapAllocation info = Query(heap, kBase);
  CHECK(info.allocation_base == kBase);
  CHECK(info.allocation_size == 4 * kPage);
  CHECK((info.state & kCommit) != 0);
  CHECK(info.region_size == 4 * kPage);

  // Committing it all again commits nothing new.
  REQUIRE(heap->AllocFixed(kBase, 4 * kPage, kPage, kCommit, kRW, &result));
  CHECK(result.committed.empty());

  // A commit on a range with no page reserved still reserves it (lenient, as before).
  constexpr u32 kLoose = 0x23200000;
  REQUIRE(heap->AllocFixed(kLoose, 2 * kPage, kPage, kCommit, kRW, &result));
  CHECK(result.committed.size() == 1);
  CHECK(Query(heap, kLoose + kPage).allocation_base == kLoose);
  CHECK(heap->Release(kLoose));
  CHECK(heap->Release(kBase));
}

REX_TEST_CASE("AllocFixed commit over a partly reserved range is refused",
              "[kernel][heap][fixed]") {
  const auto takeover = TakeoverSwitch(nullptr);
  BaseHeap* heap = SmallHeap();
  constexpr u32 kOwner = 0x23300000;
  REQUIRE(heap->AllocFixed(kOwner, kPage, kPage, kReserve, kRW));

  FixedAllocation result;
  CHECK_FALSE(heap->AllocFixed(kOwner, 2 * kPage, kPage, kCommit, kRW, &result));
  CHECK(result.conflict);
  CHECK(result.conflict_base == kOwner);
  const HeapAllocation owner = Query(heap, kOwner);
  CHECK(owner.allocation_size == kPage);
  CHECK((owner.state & kCommit) == 0);
  CHECK(Query(heap, kOwner + kPage).state == 0);
  CHECK(heap->Release(kOwner));
}

REX_TEST_CASE("REX_HEAP_FIXED_TAKEOVER=1 restores the takeover and warns",
              "[kernel][heap][fixed]") {
  const auto takeover = TakeoverSwitch("1");
  BaseHeap* heap = SmallHeap();
  constexpr u32 kOwner = 0x23400000;
  REQUIRE(heap->AllocFixed(kOwner, 2 * kPage, kPage, kReserveCommit, kRW));

  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  FixedAllocation result;
  CHECK(heap->AllocFixed(kOwner + kPage, 2 * kPage, kPage, kReserveCommit, kRW, &result));
  sink_guard.Reset();
  CHECK_FALSE(result.conflict);
  CHECK(Logged(sink, "AllocFixed taking over 23401000-23402FFF", "allocation at 23400000"));
  const HeapAllocation taken = Query(heap, kOwner + kPage);
  CHECK(taken.allocation_base == kOwner + kPage);
  CHECK(taken.allocation_size == 2 * kPage);

  // A reserve alone stays refused with the switch on, and so does a caller that never relied on
  // the takeover.
  CHECK_FALSE(heap->AllocFixed(kOwner, kPage, kPage, kReserve, kRW));
  FixedAllocation strict;
  strict.never_take_over = true;
  CHECK_FALSE(heap->AllocFixed(kOwner + 2 * kPage, kPage, kPage, kReserveCommit, kRW, &strict));
  CHECK(strict.conflict);
  CHECK(strict.never_take_over);
  CHECK(heap->Release(kOwner + kPage));
}

REX_TEST_CASE("Two threads reserving one range at once: exactly one wins",
              "[kernel][heap][fixed]") {
  // AllocFixed is the check: callers no longer query the range first (a query then an
  // allocation, under separate locks). Two threads reserve the same free range at once, many
  // times; with the takeover both won.
  const auto takeover = TakeoverSwitch(nullptr);
  BaseHeap* heap = SmallHeap();
  constexpr u32 kBase = 0x23500000;
  constexpr int kRounds = 200;
  int doubles = 0;
  int none = 0;
  for (int round = 0; round < kRounds; ++round) {
    std::latch start(2);
    std::atomic<int> wins{0};
    const auto contender = [&] {
      start.arrive_and_wait();
      if (heap->AllocFixed(kBase, 8 * kPage, kPage, kReserveCommit, kRW)) {
        wins.fetch_add(1);
      }
    };
    std::thread a(contender);
    std::thread b(contender);
    a.join();
    b.join();
    doubles += wins.load() > 1;
    none += wins.load() == 0;
    REQUIRE(heap->Release(kBase));
  }
  CHECK(doubles == 0);
  CHECK(none == 0);
}

REX_TEST_CASE("GrowFixed grows into free pages and refuses pages in use",
              "[kernel][heap][fixed]") {
  const auto takeover = TakeoverSwitch(nullptr);
  BaseHeap* heap = SmallHeap();
  constexpr u32 kBase = 0x23600000;
  REQUIRE(heap->AllocFixed(kBase, kPage, kPage, kReserveCommit, kRW));

  bool restored = false;
  REQUIRE(heap->GrowFixed(kBase, 3 * kPage, kReserveCommit, kRW, &restored));
  CHECK(restored);
  HeapAllocation info = Query(heap, kBase);
  CHECK(info.allocation_base == kBase);
  CHECK(info.allocation_size == 3 * kPage);
  CHECK((Query(heap, kBase + 2 * kPage).state & kCommit) != 0);

  // A neighbour holds the next page: the grow fails and both stay as they were.
  REQUIRE(heap->AllocFixed(kBase + 4 * kPage, kPage, kPage, kReserveCommit, kRW));
  CHECK_FALSE(heap->GrowFixed(kBase, 5 * kPage, kReserveCommit, kRW, &restored));
  CHECK(restored);
  info = Query(heap, kBase);
  CHECK(info.allocation_base == kBase);
  CHECK(info.allocation_size == 3 * kPage);
  info = Query(heap, kBase + 4 * kPage);
  CHECK(info.allocation_base == kBase + 4 * kPage);
  CHECK(info.allocation_size == kPage);

  // Not an allocation start.
  CHECK_FALSE(heap->GrowFixed(kBase + kPage, 3 * kPage, kReserveCommit, kRW, &restored));
  CHECK(heap->Release(kBase + 4 * kPage));
  CHECK(heap->Release(kBase));
}

REX_TEST_CASE("A reserve and commit through a second physical view shares the parent pages",
              "[kernel][heap][fixed][physical]") {
  // Physical pages a view allocated are committed through another view without taking over the
  // parent allocation: its base and size stay those of the first view's allocation.
  const auto takeover = TakeoverSwitch(nullptr);
  auto& memory = GetTestMemory();
  BaseHeap* large = memory.LookupHeapByType(true, 0x10000);
  BaseHeap* small = memory.LookupHeapByType(true, 0x1000);
  BaseHeap* parent = memory.GetPhysicalHeap();
  u32 address = 0;
  REQUIRE(large->Alloc(0x10000, 0x10000, kReserveCommit, kRW, false, &address));
  const u32 physical = memory.GetPhysicalAddress(address);
  const u32 small_address = small->GetHeapBase() + physical - memory.GetPhysicalAddress(
                                                                  small->GetHeapBase());

  CHECK(small->AllocFixed(small_address, kPage, kPage, kReserveCommit, kRW));
  HeapAllocation info = Query(parent, physical);
  CHECK(info.allocation_base == physical);
  CHECK(info.allocation_size == 0x10000);

  // Releasing the second view's allocation leaves the physical pages to the first view, whose
  // own release then frees them.
  CHECK(small->Release(small_address));
  CHECK(Query(small, small_address).state == 0);
  info = Query(parent, physical);
  CHECK(info.state != 0);
  CHECK(info.allocation_size == 0x10000);
  CHECK(large->Release(address));
  CHECK(Query(parent, physical).state == 0);
}

REX_TEST_CASE("A physical view range in use fails before the shared parent pages are committed",
              "[kernel][heap][fixed][physical]") {
  const auto takeover = TakeoverSwitch(nullptr);
  auto& memory = GetTestMemory();
  BaseHeap* large = memory.LookupHeapByType(true, 0x10000);
  BaseHeap* small = memory.LookupHeapByType(true, 0x1000);
  BaseHeap* parent = memory.GetPhysicalHeap();
  u32 address = 0;
  REQUIRE(large->Alloc(0x10000, 0x10000, kReserve, kRW, false, &address));
  const u32 physical = memory.GetPhysicalAddress(address);
  const u32 small_address = small->GetHeapBase() + physical - memory.GetPhysicalAddress(
                                                                  small->GetHeapBase());
  REQUIRE(small->AllocFixed(small_address, kPage, kPage, kReserveCommit, kRW));
  REQUIRE((Query(parent, physical + kPage).state & kCommit) == 0);

  // The first view page is in use in this view: refused, and the parent's second page stays
  // uncommitted.
  FixedAllocation result;
  CHECK_FALSE(small->AllocFixed(small_address, 2 * kPage, kPage, kReserveCommit, kRW, &result));
  CHECK(result.conflict);
  CHECK(result.conflict_base == small_address);
  CHECK((Query(parent, physical + kPage).state & kCommit) == 0);
  CHECK(small->Release(small_address));
  CHECK(large->Release(address));
}

REX_TEST_CASE("A commit into a view's own allocation still frees the parent pages on release",
              "[kernel][heap][fixed][physical]") {
  // Only an allocation made over another view's pages leaves them on release; a view that
  // commits (again) into its own reservation still owns its physical pages.
  const auto takeover = TakeoverSwitch(nullptr);
  auto& memory = GetTestMemory();
  BaseHeap* large = memory.LookupHeapByType(true, 0x10000);
  BaseHeap* parent = memory.GetPhysicalHeap();
  constexpr u32 kTitleCommit = kCommit | rex::kernel::kMemoryAllocationTitle;
  const u32 before = memory.GetTitlePages();
  for (const bool decommit_first : {false, true}) {
    INFO((decommit_first ? "decommitted, then committed again" : "reserved, then committed"));
    u32 address = 0;
    REQUIRE(large->Alloc(0x10000, 0x10000, decommit_first ? kReserveCommit : kReserve, kRW,
                         false, &address));
    if (decommit_first) {
      REQUIRE(large->Decommit(address, 0x10000));
    }
    const u32 physical = memory.GetPhysicalAddress(address);
    REQUIRE(large->AllocFixed(address, 0x10000, 0x10000, kTitleCommit, kRW));
    CHECK(memory.GetTitlePages() > before);
    CHECK(large->Release(address));
    CHECK(Query(parent, physical).state == 0);
    CHECK(memory.GetTitlePages() == before);
  }
}
