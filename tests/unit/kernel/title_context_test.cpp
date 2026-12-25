/**
 * @file        tests/unit/kernel/title_context_test.cpp
 * @brief       The title context of a running TitleRuntime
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
#include <cstring>
#include <fstream>
#include <future>
#include <initializer_list>
#include <memory>
#include <thread>
#include <vector>

#include <rex/kernel/title_runtime.h>
#include <rex/xam/achievement_manager.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/types/thread.h>
#include <rex/memory/virtual_memory.h>
#include <rex/title.h>

#include "../kernel/kernel_fixture.h"
#include "kernel/title_context.h"
#include "temp_folder.h"
#include "kernel/title_state.h"
#include "kernel/write_watch_test_hook.h"

namespace {

using namespace std::chrono_literals;

struct CountingListener final : rex::IPhysicalWriteListener {
  rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool) override {
    ++calls;
    last = range;
    return {0, 0xFFFFFFFF};
  }
  std::atomic<int> calls{0};
  rex::PhysicalRange last;
};

class PhysicalBlock {
 public:
  PhysicalBlock(rex::kernel::GuestAddressSpace& memory, rex::u32 size) : memory_(memory) {
    address_ = memory.SystemHeapAlloc(size, 0x1000, rex::kernel::kSystemHeapPhysical);
    REQUIRE(address_ != 0);
    physical_ = memory.GetPhysicalAddress(address_);
  }
  ~PhysicalBlock() { memory_.SystemHeapFree(address_); }

  rex::u32 GetPhysical() const { return physical_; }
  rex::u32 GetVirtual() const { return address_; }

 private:
  rex::kernel::GuestAddressSpace& memory_;
  rex::u32 address_ = 0;
  rex::u32 physical_ = 0;
};

/** Unwatches only the written pages, as a listener that keeps its own per page state must. */
struct ExactListener final : rex::IPhysicalWriteListener {
  rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool) override {
    ++calls;
    last = range;
    return range;
  }
  std::atomic<int> calls{0};
  rex::PhysicalRange last;
};

/** One page of physical memory allocated in the CPU view the page size selects. */
class ViewPage {
 public:
  ViewPage(rex::kernel::GuestAddressSpace& memory, rex::u32 page_size,
           rex::u32 protect = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite)
      : heap_(memory.LookupHeapByType(true, page_size)) {
    REQUIRE(heap_->Alloc(page_size, page_size,
                         rex::kernel::kMemoryAllocationReserve |
                             rex::kernel::kMemoryAllocationCommit,
                         protect, false, &address_));
    physical_ = memory.GetPhysicalAddress(address_);
    host_ = memory.TranslateVirtual<rex::u8*>(address_);
  }
  ~ViewPage() { heap_->Release(address_); }

  rex::kernel::BaseHeap& heap() const { return *heap_; }
  rex::u32 address() const { return address_; }
  rex::u32 physical() const { return physical_; }
  rex::u8* host() const { return host_; }

 private:
  rex::kernel::BaseHeap* heap_;
  rex::u32 address_ = 0;
  rex::u32 physical_ = 0;
  rex::u8* host_ = nullptr;
};

constexpr rex::u32 kReadWrite = rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite;

/** A read only 64 KiB block in the 0xA0000000 view, whose pages are whole host pages. */
class ReadOnlyCachedBlock {
 public:
  static constexpr rex::u32 kSize = 0x10000;

  explicit ReadOnlyCachedBlock(rex::kernel::GuestAddressSpace& memory)
      : heap_(memory.LookupHeap(0xA0000000)) {
    REQUIRE(heap_ != nullptr);
    REQUIRE(heap_->Alloc(
        kSize, kSize, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
        kReadWrite, true, &address_));
    physical_ = memory.GetPhysicalAddress(address_);
    REQUIRE(heap_->Protect(address_, kSize, rex::kernel::kMemoryProtectRead));
  }
  ~ReadOnlyCachedBlock() { heap_->Release(address_); }
  ReadOnlyCachedBlock(const ReadOnlyCachedBlock&) = delete;
  ReadOnlyCachedBlock& operator=(const ReadOnlyCachedBlock&) = delete;

  rex::kernel::BaseHeap& Heap() { return *heap_; }
  rex::u32 GetAddress() const { return address_; }
  rex::u32 GetPhysical() const { return physical_; }

 private:
  rex::kernel::BaseHeap* heap_ = nullptr;
  rex::u32 address_ = 0;
  rex::u32 physical_ = 0;
};

}  // namespace

REX_TEST_CASE("physical copy checks range", "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  PhysicalBlock block(*StateOf(fixture.GetRuntime()).GetAddressSpace(), 0x1000);

  std::array<std::byte, 16> in;
  in.fill(std::byte{0x5A});
  CHECK(context.CopyToPhysical(block.GetPhysical(), in).has_value());
  std::array<std::byte, 16> out{};
  CHECK(context.CopyFromPhysical(block.GetPhysical(), out).has_value());
  CHECK(out == in);

  CHECK_FALSE(context.CopyFromPhysical(0x1FFFFFF8, out).has_value());
  CHECK_FALSE(context.CopyToPhysical(0x20000000, in).has_value());
  CHECK_FALSE(context.GetReadOnlyPhysicalSpan({0x1FFFFFF0, 0x20}).has_value());
  CHECK_FALSE(context.GetWritablePhysicalSpan({0x1FFFFFF0, 0x20}).has_value());
  const auto store_out = context.StoreRelease32(0x1FFFFFFC + 4, 1);
  REQUIRE_FALSE(store_out.has_value());
  CHECK(store_out.error().message.contains("outside physical memory"));
  const auto load_out = context.LoadAcquire32(0x20000000);
  REQUIRE_FALSE(load_out.has_value());
  CHECK(load_out.error().message.contains("outside physical memory"));
  const auto store_unaligned = context.StoreRelease32(block.GetPhysical() + 1, 1);
  REQUIRE_FALSE(store_unaligned.has_value());
  CHECK(store_unaligned.error().message.contains("not 4 byte aligned"));
  const auto load_unaligned = context.LoadAcquire32(block.GetPhysical() + 2);
  REQUIRE_FALSE(load_unaligned.has_value());
  CHECK(load_unaligned.error().message.contains("not 4 byte aligned"));
  CHECK(context.GetReadOnlyPhysicalSpan({block.GetPhysical(), 0x40}).has_value());
}

REX_TEST_CASE("write listener fires once per watch", "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  PhysicalBlock block(*StateOf(fixture.GetRuntime()).GetAddressSpace(), 0x1000);
  CountingListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);

  const std::array<std::byte, 4> data{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
  context.WatchPhysicalWrites({block.GetPhysical(), 0x1000});
  REQUIRE(context.CopyToPhysical(block.GetPhysical(), data).has_value());
  CHECK(listener.calls.load() == 1);
  REQUIRE(context.CopyToPhysical(block.GetPhysical(), data).has_value());
  CHECK(listener.calls.load() == 1);
  context.WatchPhysicalWrites({block.GetPhysical(), 0x1000});
  REQUIRE(context.CopyToPhysical(block.GetPhysical(), data).has_value());
  CHECK(listener.calls.load() == 2);
}

// A store from host code into a watched page of a CPU view faults; the SDK's access violation
// handler calls the listener with the physical page, unprotects it and the store runs again.
// 4 KB pages at 0xE0000000, 64 KB at 0xA0000000, 16 MB at 0xC0000000.
REX_TEST_CASE("a watched page fires once for a store through each CPU view",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  for (const rex::u32 page_size : {0x1000u, 0x10000u, 0x1000000u}) {
    INFO("guest page size " << page_size);
    ViewPage page(memory, page_size);
    listener.calls = 0;
    context.WatchPhysicalWrites({page.physical() + 0x1000, 0x1000});
    *reinterpret_cast<volatile rex::u32*>(page.host() + 0x1010) = 0x5A5A0001;
    CHECK(listener.calls.load() == 1);
    CHECK(listener.last.address <= page.physical() + 0x1010);
    CHECK(listener.last.address + listener.last.length > page.physical() + 0x1010);
    CHECK(*reinterpret_cast<volatile rex::u32*>(page.host() + 0x1010) == 0x5A5A0001u);
    *reinterpret_cast<volatile rex::u32*>(page.host() + 0x1014) = 0x5A5A0002;
    CHECK(listener.calls.load() == 1);
    // A page outside the watched range never faults.
    *reinterpret_cast<volatile rex::u32*>(page.host()) = 0x5A5A0003;
    CHECK(listener.calls.load() == 1);
    // Watched again, it fires again.
    context.WatchPhysicalWrites({page.physical() + 0x1000, 0x1000});
    *reinterpret_cast<volatile rex::u32*>(page.host() + 0x1ffc) = 0x5A5A0004;
    CHECK(listener.calls.load() == 2);
  }
}

// A page the title cannot write is not protected (the title must see its own access violation),
// and WatchPhysicalWrites reports it as not watched. It is marked instead: the Protect that makes
// it writable arms its watch, so the first store after it calls the listener once. An all-or-none
// watch marks nothing: it refuses the range, and the store after the Protect tells no listener.
REX_TEST_CASE("a read only page is armed by the protect that makes it writable",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  {
    ViewPage page(memory, 0x1000, rex::kernel::kMemoryProtectRead);
    listener.calls = 0;  // The commit itself told the listener.
    CHECK_FALSE(context.WatchPhysicalWrites({page.physical(), 0x1000}));
    REQUIRE(page.heap().Protect(page.address(), 0x1000, rex::kernel::kMemoryProtectRead |
                                                            rex::kernel::kMemoryProtectWrite));
    CHECK(listener.calls.load() == 0);
    *reinterpret_cast<volatile rex::u32*>(page.host()) = 0x5A5A0005;
    CHECK(listener.calls.load() == 1);
    *reinterpret_cast<volatile rex::u32*>(page.host() + 4) = 0x5A5A0006;
    CHECK(listener.calls.load() == 1);
  }
  {
    ViewPage page(memory, 0x1000, rex::kernel::kMemoryProtectRead);
    listener.calls = 0;  // The commit itself told the listener.
    CHECK_FALSE(context.WatchPhysicalWritesAllOrNone({page.physical(), 0x1000}, nullptr));
    REQUIRE(page.heap().Protect(page.address(), 0x1000, rex::kernel::kMemoryProtectRead |
                                                            rex::kernel::kMemoryProtectWrite));
    *reinterpret_cast<volatile rex::u32*>(page.host()) = 0x5A5A0007;
    CHECK(listener.calls.load() == 0);
  }
}

// The kernel reads files through the physical view, which never faults, and notifies the
// listeners itself.
REX_TEST_CASE("a file read into a watched page fires the listener", "[kernel][title_context]") {
  rex::test::KernelFixture fixture([](const std::filesystem::path& root) {
    std::ofstream out(root / "watch.bin", std::ios::binary);
    const char bytes[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    out.write(bytes, sizeof(bytes));
  });
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  PhysicalBlock block(memory, 0x1000);
  listener.calls = 0;  // The commit itself told the listener.
  context.WatchPhysicalWrites({block.GetPhysical(), 0x1000});
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const rex::u32 handle_ptr = c.Alloc(4);
    const rex::u32 status_block = c.Alloc(8);
    REQUIRE(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes("game:\\watch.bin"),
                                      status_block, 0, 0, 3, 1, 0x20}) == 0);
    const rex::u32 file = c.Load32(handle_ptr);
    CHECK(c.Kernel("NtReadFile", {file, 0, 0, 0, status_block, block.GetVirtual(), 8,
                                  c.AllocQuad(0)}) == 0);
    CHECK(c.Load32(block.GetVirtual()) == 0x01020304u);
    CHECK(c.Kernel("NtClose", {file}) == 0);
  });
  CHECK(listener.calls.load() == 1);
  CHECK(listener.last.address <= block.GetPhysical());
  CHECK(listener.last.address + listener.last.length >= block.GetPhysical() + 8);
}

namespace {

/** The host address of `physical` through the views 0xA0000000, 0xC0000000, 0xE0000000. */
std::array<rex::u8*, 3> ViewHosts(rex::kernel::GuestAddressSpace& memory, rex::u32 physical) {
  return {memory.TranslateVirtual<rex::u8*>(0xA0000000u + physical),
          memory.TranslateVirtual<rex::u8*>(0xC0000000u + physical),
          memory.TranslateVirtual<rex::u8*>(0xE0000000u + physical - 0x1000)};
}

void Store(rex::u8* host, rex::u32 value) {
  *reinterpret_cast<volatile rex::u32*>(host) = value;
}

rex::u32 Load(const rex::u8* host) {
  return *reinterpret_cast<const volatile rex::u32*>(host);
}

/** Replaces the watch's protection change for the scope of a test. */
struct ProtectHookScope {
  explicit ProtectHookScope(rex::kernel::WatchProtectHook hook) {
    rex::kernel::SetWatchProtectHookForTest(hook);
  }
  ~ProtectHookScope() { rex::kernel::SetWatchProtectHookForTest(nullptr); }
  ProtectHookScope(const ProtectHookScope&) = delete;
  ProtectHookScope& operator=(const ProtectHookScope&) = delete;
};

std::atomic<int> g_protect_calls_before_refusal{0};

/** Protects as the host would until g_protect_calls_before_refusal runs out, then refuses. */
bool RefuseAfterCount(void* base, size_t length) {
  if (g_protect_calls_before_refusal.fetch_sub(1) <= 0) {
    return false;
  }
  return rex::memory::Protect(base, length, rex::memory::PageAccess::kReadOnly);
}

}  // namespace

// The three CPU views map the same physical memory, and the title may write a page through any
// of them, not only the one it was allocated in. A watched page is protected in every view the
// title may write it through, and the first store through any of them notifies once: after it,
// the page is unwatched in all three, so no later store notifies again.
REX_TEST_CASE("a watched page fires once for a store through any alias view",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  for (const rex::u32 page_size : {0x1000u, 0x10000u, 0x1000000u}) {
    ViewPage page(memory, page_size);
    const rex::u32 physical = page.physical() + 0x1000;
    const std::array<rex::u8*, 3> hosts = ViewHosts(memory, physical);
    for (size_t v = 0; v < hosts.size(); ++v) {
      INFO("allocated with guest page size " << page_size << ", stored through view " << v);
      listener.calls = 0;
      CHECK(context.WatchPhysicalWrites({physical, 0x1000}));
      const rex::u32 value = 0x5A5A0100u + static_cast<rex::u32>(v);
      Store(hosts[v] + 0x20, value);
      CHECK(listener.calls.load() == 1);
      CHECK(listener.last.address <= physical + 0x20);
      CHECK(listener.last.address + listener.last.length > physical + 0x20);
      CHECK(Load(page.host() + 0x1020) == value);
      for (size_t w = 0; w < hosts.size(); ++w) {
        Store(hosts[w] + 0x24, static_cast<rex::u32>(w));
      }
      CHECK(listener.calls.load() == 1);
    }
  }
}

// WatchPhysicalWritesAllOrNone watches a range in every view or not at all: a page the title
// cannot write in one view refuses the whole range (a later protect change there would notify
// nobody), and none of it is protected anywhere.
REX_TEST_CASE("an all-or-none watch refuses a range with a read only page",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, 0x1000);
  rex::u32 address = 0;
  REQUIRE(heap->Alloc(0x2000, 0x1000,
                      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false,
                      &address));
  REQUIRE(heap->Protect(address + 0x1000, 0x1000, rex::kernel::kMemoryProtectRead));
  listener.calls = 0;  // The commit itself told the listener.
  const rex::u32 physical = memory.GetPhysicalAddress(address);
  CHECK_FALSE(context.WatchPhysicalWritesAllOrNone({physical, 0x2000}, nullptr));
  for (rex::u8* host : ViewHosts(memory, physical)) {
    Store(host, 1);  // The writable page, every view.
  }
  for (rex::u8* host : ViewHosts(memory, physical + 0x1000)) {
    if (host != memory.TranslateVirtual<rex::u8*>(address + 0x1000)) {
      Store(host, 2);  // The read only page through the aliases that may write it.
    }
  }
  CHECK(listener.calls.load() == 0);
  // The writable page alone is watched whole.
  CHECK(context.WatchPhysicalWritesAllOrNone({physical, 0x1000}, nullptr));
  Store(ViewHosts(memory, physical)[1], 3);
  CHECK(listener.calls.load() == 1);
  heap->Release(address);
}

// The host may refuse the protection change (mprotect fails at vm.max_map_count, 65530 by
// default on some systems). A refused page must not stay marked as watched while writable: the
// watch reports the failure, and watching it again later protects it.
REX_TEST_CASE("a refused protection change is reported and leaves the page unwatched",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  ViewPage page(memory, 0x1000);
  listener.calls = 0;  // The commit itself told the listener.
  {
    ProtectHookScope refuse([](void*, size_t) { return false; });
    CHECK_FALSE(context.WatchPhysicalWrites({page.physical(), 0x1000}));
    CHECK_FALSE(context.WatchPhysicalWritesAllOrNone({page.physical(), 0x1000}, nullptr));
  }
  for (rex::u8* host : ViewHosts(memory, page.physical())) {
    Store(host, 1);
  }
  CHECK(listener.calls.load() == 0);
  CHECK(context.WatchPhysicalWrites({page.physical(), 0x1000}));
  Store(page.host() + 4, 2);
  CHECK(listener.calls.load() == 1);

  // Refused part way (the second view): what the first view watched is undone.
  listener.calls = 0;
  {
    g_protect_calls_before_refusal = 1;
    ProtectHookScope refuse_second(&RefuseAfterCount);
    CHECK_FALSE(context.WatchPhysicalWritesAllOrNone({page.physical(), 0x1000}, nullptr));
  }
  const std::array<rex::u8*, 3> hosts = ViewHosts(memory, page.physical());
  for (size_t v = 0; v < hosts.size(); ++v) {
    INFO("store through view " << v);
    Store(hosts[v] + 8, 3);
    CHECK(listener.calls.load() == 0);
  }
  CHECK(context.WatchPhysicalWritesAllOrNone({page.physical(), 0x1000}, nullptr));
  Store(ViewHosts(memory, page.physical())[0] + 8, 4);
  CHECK(listener.calls.load() == 1);
}

// A listener that counts what it watched is told of a range when WatchPhysicalWritesAllOrNone
// watched it (not when it refused), and UnwatchPhysicalWrites calls the listeners of the watched
// pages as a write would and unwatches them in every view.
REX_TEST_CASE("an all-or-none watch tells its watcher, and unwatching tells the listeners",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  struct Counting final : rex::IPhysicalWriteListener {
    rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool) override {
      ++writes;
      last_write = range;
      return range;
    }
    void OnPhysicalWatched(rex::PhysicalRange range) override {
      ++watched;
      last_watched = range;
    }
    int writes = 0;
    int watched = 0;
    rex::PhysicalRange last_write;
    rex::PhysicalRange last_watched;
  } listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  ViewPage page(memory, 0x10000);
  listener.writes = 0;  // The commit itself told the listener.
  REQUIRE(context.WatchPhysicalWritesAllOrNone({page.physical() + 0x2000, 0x2000}, &listener));
  CHECK(listener.watched == 1);
  CHECK(listener.last_watched.address == page.physical() + 0x2000);
  CHECK(listener.last_watched.length == 0x2000);
  {
    ProtectHookScope refuse([](void*, size_t) { return false; });
    CHECK_FALSE(
        context.WatchPhysicalWritesAllOrNone({page.physical() + 0x8000, 0x1000}, &listener));
  }
  CHECK(listener.watched == 1);
  context.UnwatchPhysicalWrites({page.physical(), 0x10000});
  CHECK(listener.writes == 1);
  CHECK(listener.last_write.address <= page.physical() + 0x2000);
  CHECK(listener.last_write.address + listener.last_write.length >= page.physical() + 0x4000);
  for (rex::u8* host : ViewHosts(memory, page.physical() + 0x2000)) {
    Store(host, 5);
    Store(host + 0x1000, 6);
  }
  CHECK(listener.writes == 1);
}

// The order a write-tracking host relies on: take a sequence, watch, read. While no listener
// call was stamped after that sequence, the page still holds what was read, with a concurrent
// writer storing through the allocating view or through an alias.
REX_TEST_CASE("a watch armed before a read sees a concurrent store through any view",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  struct Stamping final : rex::IPhysicalWriteListener {
    rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool) override {
      const rex::u64 s = sequence.fetch_add(1) + 1;
      rex::u64 old = stamp.load();
      while (old < s && !stamp.compare_exchange_weak(old, s)) {
      }
      return range;
    }
    std::atomic<rex::u64> sequence{0};
    std::atomic<rex::u64> stamp{0};
  } listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  for (const rex::u32 page_size : {0x1000u, 0x10000u}) {
    ViewPage page(memory, page_size);
    for (int writer_view = 0; writer_view < 3; ++writer_view) {
      INFO("guest page size " << page_size << ", writer through view " << writer_view);
      auto* read_word = reinterpret_cast<std::atomic<rex::u32>*>(page.host() + 0x40);
      auto* write_word = reinterpret_cast<std::atomic<rex::u32>*>(
          ViewHosts(memory, page.physical())[writer_view] + 0x40);
      std::atomic<bool> stop{false};
      std::thread writer([&] {
        rex::u32 x = 0;
        while (!stop.load(std::memory_order_relaxed)) {
          write_word->store(++x, std::memory_order_relaxed);
          if ((x & 0x3FF) == 0) {
            std::this_thread::yield();
          }
        }
      });
      rex::u64 trusted = 0;
      rex::u64 stale = 0;
      const auto end = std::chrono::steady_clock::now() + 200ms;
      while (std::chrono::steady_clock::now() < end) {
        const rex::u64 seq = listener.sequence.load();
        (void)context.WatchPhysicalWritesAllOrNone({page.physical(), 0x1000}, nullptr);
        const rex::u32 read = read_word->load(std::memory_order_relaxed);
        for (int i = 0; i < 50 && listener.stamp.load() <= seq; ++i) {
          ++trusted;
          // Read again after the stamp check, so a store the check raced with is not counted.
          const rex::u32 now = read_word->load(std::memory_order_relaxed);
          if (now != read && listener.stamp.load() <= seq) {
            ++stale;
          }
        }
      }
      stop = true;
      writer.join();
      CHECK(trusted > 0);
      CHECK(stale == 0);
    }
  }
}

namespace {

constexpr rex::u32 kReserveCommit =
    rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit;

/**
 * After a commit gave a watched page write access: the commit itself called the listener once,
 * and watching the page again protects it, so a store through any view calls it once more.
 */
void CheckCommitEndedWatch(rex::kernel::TitleContext& context,
                           rex::kernel::GuestAddressSpace& memory, ExactListener& listener,
                           rex::u32 physical) {
  CHECK(listener.calls.load() == 1);
  const std::array<rex::u8*, 3> hosts = ViewHosts(memory, physical);
  for (size_t v = 0; v < hosts.size(); ++v) {
    INFO("watched again, store through view " << v);
    listener.calls = 0;
    REQUIRE(context.WatchPhysicalWritesAllOrNone({physical, 0x1000}, nullptr));
    Store(hosts[v] + 0x10, 0xC0DE0000u + static_cast<rex::u32>(v));
    CHECK(listener.calls.load() == 1);
  }
}

}  // namespace

// A released physical page stays writable through the CPU views (the alias rule), so it can be
// watched while free. Allocating it again commits it with write access in the allocating view,
// which ends the watch: the listeners hear of it as of a write, and the page is unwatched in
// every view, not left flagged as watched while writable (a later store unseen, a later watch
// reported as armed without protecting anything).
REX_TEST_CASE("a page watched while free stops being watched when it is allocated",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  for (const rex::u32 page_size : {0x1000u, 0x10000u, 0x1000000u}) {
    for (const int how : {0, 1, 2}) {
      INFO("guest page size " << page_size << ", allocated again with "
                              << (how == 0 ? "Alloc" : how == 1 ? "AllocFixed" : "AllocRange"));
      rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, page_size);
      rex::u32 address = 0;
      REQUIRE(heap->Alloc(page_size, page_size, kReserveCommit, kReadWrite, false, &address));
      const rex::u32 physical = memory.GetPhysicalAddress(address);
      REQUIRE(heap->Release(address));
      listener.calls = 0;
      REQUIRE(context.WatchPhysicalWritesAllOrNone({physical, 0x1000}, nullptr));
      CHECK(listener.calls.load() == 0);
      rex::u32 again = 0;
      if (how == 0) {
        REQUIRE(heap->Alloc(page_size, page_size, kReserveCommit, kReadWrite, false, &again));
      } else if (how == 1) {
        REQUIRE(heap->AllocFixed(address, page_size, page_size, kReserveCommit, kReadWrite));
        again = address;
      } else {
        REQUIRE(heap->AllocRange(address, address + page_size - 1, page_size, page_size,
                                 kReserveCommit, kReadWrite, false, &again));
      }
      REQUIRE(again == address);
      CheckCommitEndedWatch(context, memory, listener, physical);
      heap->Release(address);
    }
  }
}

// The same for a page decommitted (which unwatches it), watched while decommitted, and committed
// again, and for a live page that a second view commits over (AllocFixed through another view).
REX_TEST_CASE("a commit in any view ends the watch of a page watched while not committed there",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  for (const rex::u32 page_size : {0x1000u, 0x10000u}) {
    INFO("decommitted, guest page size " << page_size);
    rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, page_size);
    rex::u32 address = 0;
    REQUIRE(heap->Alloc(page_size, page_size, kReserveCommit, kReadWrite, false, &address));
    const rex::u32 physical = memory.GetPhysicalAddress(address);
    REQUIRE(heap->Decommit(address, page_size));
    listener.calls = 0;
    REQUIRE(context.WatchPhysicalWritesAllOrNone({physical, 0x1000}, nullptr));
    REQUIRE(heap->AllocFixed(address, page_size, page_size, rex::kernel::kMemoryAllocationCommit,
                             kReadWrite));
    CheckCommitEndedWatch(context, memory, listener, physical);
    heap->Release(address);
  }
  {
    INFO("live in the 64 KB view, committed over through the 4 KB view");
    ViewPage page(memory, 0x10000);
    rex::kernel::BaseHeap* small = memory.LookupHeapByType(true, 0x1000);
    const rex::u32 small_address = 0xE0000000u + page.physical() - 0x1000;
    listener.calls = 0;
    REQUIRE(context.WatchPhysicalWritesAllOrNone({page.physical(), 0x1000}, nullptr));
    REQUIRE(small->AllocFixed(small_address, 0x1000, 0x1000, kReserveCommit, kReadWrite));
    CheckCommitEndedWatch(context, memory, listener, page.physical());
    small->Release(small_address);
  }
}

// A commit calls the listeners of the watched pages it commits before it makes them writable, and
// with no heap lock held, as a fault, a release or a decommit does: a listener may take its own
// lock while another thread holds that lock and queries a heap (that deadlocked when the commit
// called the listeners under the heap lock). The listener checks both: the page is not committed
// yet in the allocating view, and a query of that heap from another thread does not block.
REX_TEST_CASE("a commit calls the listeners before the page is writable, with no heap lock held",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  struct Probing final : rex::IPhysicalWriteListener {
    rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool) override {
      ++calls;
      if (heap == nullptr) {
        return range;
      }
      rex::u32 protect = 0;
      rex::u32 state = 0;
      committed = heap->QueryProtect(address, &protect, &state) &&
                  (state & rex::kernel::kMemoryAllocationCommit) != 0;
      auto queried = std::make_shared<std::promise<void>>();
      std::future<void> done = queried->get_future();
      query = std::thread([this, queried] {
        rex::u32 size = 0;
        (void)heap->QuerySize(other, &size);
        queried->set_value();
      });
      heap_locked = done.wait_for(1s) != std::future_status::ready;
      heap = nullptr;  // Once per commit.
      return range;
    }
    /** Arms the probe for the next listener call: `address` in `heap`, querying `other`. */
    void Arm(rex::kernel::BaseHeap* h, rex::u32 a, rex::u32 o) {
      heap = h;
      address = a;
      other = o;
      calls = 0;
      committed = true;
      heap_locked = true;
    }
    /** After the commit returned (the query thread may wait for it). */
    void Finish() {
      if (query.joinable()) {
        query.join();
      }
    }
    rex::kernel::BaseHeap* heap = nullptr;
    rex::u32 address = 0;
    rex::u32 other = 0;
    int calls = 0;
    bool committed = true;
    bool heap_locked = true;
    std::thread query;
  } listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);
  const auto check = [&] {
    listener.Finish();
    CHECK(listener.calls == 1);
    CHECK_FALSE(listener.committed);
    CHECK_FALSE(listener.heap_locked);
  };
  for (const rex::u32 page_size : {0x1000u, 0x10000u}) {
    rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, page_size);
    rex::u32 other = 0;
    REQUIRE(heap->Alloc(page_size, page_size, kReserveCommit, kReadWrite, false, &other));
    for (const int how : {0, 1, 2, 3}) {
      INFO("guest page size " << page_size << ", "
                              << (how == 0   ? "Alloc"
                                  : how == 1 ? "AllocFixed"
                                  : how == 2 ? "AllocRange"
                                             : "decommitted, then AllocFixed commits"));
      rex::u32 address = 0;
      REQUIRE(heap->Alloc(page_size, page_size, kReserveCommit, kReadWrite, false, &address));
      const rex::u32 physical = memory.GetPhysicalAddress(address);
      if (how == 3) {
        REQUIRE(heap->Decommit(address, page_size));
      } else {
        REQUIRE(heap->Release(address));
      }
      REQUIRE(context.WatchPhysicalWritesAllOrNone({physical, 0x1000}, nullptr));
      listener.Arm(heap, address, other);
      rex::u32 again = address;
      if (how == 0) {
        REQUIRE(heap->Alloc(page_size, page_size, kReserveCommit, kReadWrite, false, &again));
      } else if (how == 1) {
        REQUIRE(heap->AllocFixed(address, page_size, page_size, kReserveCommit, kReadWrite));
      } else if (how == 2) {
        REQUIRE(heap->AllocRange(address, address + page_size - 1, page_size, page_size,
                                 kReserveCommit, kReadWrite, false, &again));
      } else {
        REQUIRE(heap->AllocFixed(address, page_size, page_size,
                                 rex::kernel::kMemoryAllocationCommit, kReadWrite));
      }
      REQUIRE(again == address);
      check();
      heap->Release(address);
    }
    heap->Release(other);
  }
  {
    INFO("live in the 64 KB view, committed over through the 4 KB view");
    ViewPage page(memory, 0x10000);
    rex::kernel::BaseHeap* small = memory.LookupHeapByType(true, 0x1000);
    rex::u32 other = 0;
    REQUIRE(small->Alloc(0x1000, 0x1000, kReserveCommit, kReadWrite, false, &other));
    const rex::u32 small_address = 0xE0000000u + page.physical() - 0x1000;
    REQUIRE(context.WatchPhysicalWritesAllOrNone({page.physical(), 0x1000}, nullptr));
    listener.Arm(small, small_address, other);
    REQUIRE(small->AllocFixed(small_address, 0x1000, 0x1000, kReserveCommit, kReadWrite));
    check();
    small->Release(small_address);
    small->Release(other);
  }
}

REX_TEST_CASE("a copy to physical memory calls the listeners for a block watched while read only",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  ReadOnlyCachedBlock block(*StateOf(fixture.GetRuntime()).GetAddressSpace());
  CountingListener listener;
  const rex::ScopeGuard handle = context.AddWriteListener(listener);
  context.WatchPhysicalWrites({block.GetPhysical(), ReadOnlyCachedBlock::kSize});

  const std::vector<std::byte> data(ReadOnlyCachedBlock::kSize, std::byte{0x5A});
  REQUIRE(context.CopyToPhysical(block.GetPhysical(), data).has_value());
  CHECK(listener.calls.load() == 1);
  CHECK(listener.last.address == block.GetPhysical());
  CHECK(listener.last.length == ReadOnlyCachedBlock::kSize);
  // The copy used up the watch.
  REQUIRE(context.CopyToPhysical(block.GetPhysical(), data).has_value());
  CHECK(listener.calls.load() == 1);
}

REX_TEST_CASE("a protect to read write arms a block watched while read only",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  rex::kernel::TitleContext context(fixture.GetRuntime());
  ReadOnlyCachedBlock block(memory);
  CountingListener listener;
  const rex::ScopeGuard handle = context.AddWriteListener(listener);
  context.WatchPhysicalWrites({block.GetPhysical(), ReadOnlyCachedBlock::kSize});

  // The protect keeps the data valid, and the first write after it calls the listeners.
  REQUIRE(block.Heap().Protect(block.GetAddress(), ReadOnlyCachedBlock::kSize, kReadWrite));
  CHECK(listener.calls.load() == 0);
  CHECK(memory.HandleAccessViolation(memory.TranslateVirtual(block.GetAddress()), true) ==
        rex::kernel::AccessViolationResult::kResumed);
  CHECK(listener.calls.load() == 1);
  CHECK(listener.last.address == block.GetPhysical());
  CHECK(listener.last.length == static_cast<rex::u32>(rex::memory::GetPageSize()));
}

REX_TEST_CASE("release store seen by acquire load", "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  constexpr rex::u32 kRounds = 10000;
  PhysicalBlock block(*StateOf(fixture.GetRuntime()).GetAddressSpace(), 0x20000);
  const rex::u32 base = block.GetPhysical();
  auto span = context.GetWritablePhysicalSpan({base, kRounds * 8});
  REQUIRE(span.has_value());
  std::memset(span->data(), 0, span->size());

  std::atomic<bool> ordered{true};
  std::thread reader([&] {
    for (rex::u32 i = 0; i < kRounds; ++i) {
      const rex::u32 flag = base + i * 8 + 4;
      while (true) {
        auto value = context.LoadAcquire32(flag);
        if (value.has_value() && *value == 1) {
          break;
        }
      }
      auto data = context.LoadAcquire32(base + i * 8);
      if (!data.has_value() || *data != i + 1) {
        ordered = false;
      }
    }
  });
  auto* host = StateOf(fixture.GetRuntime()).GetAddressSpace();
  for (rex::u32 i = 0; i < kRounds; ++i) {
    host->TranslatePhysical<rex::be_u32*>(base + i * 8)->Store(i + 1, std::memory_order_relaxed);
    REQUIRE(context.StoreRelease32(base + i * 8 + 4, 1).has_value());
  }
  reader.join();
  CHECK(ordered.load());
}

REX_TEST_CASE("interrupt refused on a foreign thread", "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  CHECK_FALSE(context.RaiseGraphicsInterrupt(0, 2).has_value());

  std::atomic<int> host_result{-1};
  auto thread = context.StartHostThread("title context test", [&](const std::stop_token&) {
    host_result = context.RaiseGraphicsInterrupt(0, 2).has_value() ? 1 : 0;
  });
  REQUIRE(thread.has_value());
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (host_result.load() < 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  CHECK(host_result.load() == 1);
}

namespace {

/** What an interrupt function saw (RaiseInterrupt test). */
struct InterruptSeen {
  std::atomic<int> runs{0};
  rex::u64 r3 = 0, r4 = 0;
  rex::u32 tls = 0xFFFFFFFF;
  rex::u8 irql = 0xFF, cpu = 0xFF;
};
InterruptSeen g_interrupt_seen;
rex::kernel::GuestAddressSpace* g_interrupt_space = nullptr;

void RecordInterrupt(PPCContext& ctx, rex::u8*) {
  const auto* pcr = g_interrupt_space->TranslateVirtual<const rex::kernel::X_KPCR*>(ctx.r13.u32);
  g_interrupt_seen.r3 = ctx.r3.u64;
  g_interrupt_seen.r4 = ctx.r4.u64;
  g_interrupt_seen.tls = pcr->tls_ptr;
  g_interrupt_seen.irql = pcr->current_irql;
  g_interrupt_seen.cpu = pcr->prcb_data.current_cpu;
  ctx.r3.u64 = 0;
  ++g_interrupt_seen.runs;
}

}  // namespace

// A host that serves the GPU itself raises the callbacks a command buffer requests as interrupts
// (rexrender's GPU interrupt thread): the function gets its arguments, runs at DPC level with no
// TLS on the target CPU, and the thread's IRQL and TLS come back afterwards; the CPU stays set.
REX_TEST_CASE("a title function raised as an interrupt from a host thread",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  g_interrupt_space = StateOf(fixture.GetRuntime()).GetAddressSpace();
  g_interrupt_seen.runs = 0;
  const rex::u32 function =
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher()->AllocateThunk(&RecordInterrupt, 0);
  REQUIRE(function != 0);
  const std::array<rex::u64, 2> args = {0x1234, 0x5678};

  // Refused on a thread StartHostThread did not start, and nothing runs.
  CHECK_FALSE(context.RaiseInterrupt(function, args, 1).has_value());
  CHECK(g_interrupt_seen.runs.load() == 0);

  struct After {
    bool ok = false, bad_args = false, bad_cpu = false, no_function = false;
    rex::u32 tls = 0;
    rex::u8 irql = 0xFF, cpu = 0xFF;
    rex::u32 tls_before = 0;
    rex::u8 irql_before = 0xFF;
    rex::u8 cpu_second = 0xFF;
  };
  After after;
  std::atomic<bool> done{false};
  auto thread = context.StartHostThread("interrupt test", [&](const std::stop_token&) {
    rex::kernel::KernelThread* self = rex::kernel::KernelThread::GetCallingThread();
    auto* pcr = g_interrupt_space->TranslateVirtual<rex::kernel::X_KPCR*>(self->GetPCRPtr());
    after.tls_before = pcr->tls_ptr;
    after.irql_before = pcr->current_irql;
    after.ok = context.RaiseInterrupt(function, args, 1).has_value();
    after.tls = pcr->tls_ptr;
    after.irql = pcr->current_irql;
    after.cpu = pcr->prcb_data.current_cpu;
    const std::array<rex::u64, 6> six{};
    after.bad_args = !context.RaiseInterrupt(function, six, 1).has_value();
    after.bad_cpu = !context.RaiseInterrupt(function, args, 6).has_value();
    after.no_function = !context.RaiseInterrupt(0, args, 1).has_value();
    // 0xFFFFFFFF is CPU 2, as for RaiseGraphicsInterrupt.
    if (context.RaiseInterrupt(function, args, 0xFFFFFFFF).has_value()) {
      after.cpu_second = g_interrupt_seen.cpu;
    }
    done = true;
  });
  REQUIRE(thread.has_value());
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!done.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  REQUIRE(done.load());
  CHECK(after.ok);
  CHECK(g_interrupt_seen.runs.load() == 2);  // The refused calls ran nothing.
  CHECK(g_interrupt_seen.r3 == 0x1234);
  CHECK(g_interrupt_seen.r4 == 0x5678);
  CHECK(g_interrupt_seen.tls == 0);
  CHECK(g_interrupt_seen.irql == rex::kernel::kIRQLDPC);
  CHECK(after.cpu_second == 2);
  CHECK(after.tls == after.tls_before);
  CHECK(after.irql == after.irql_before);
  CHECK(after.cpu == 1);
  CHECK(after.bad_args);
  CHECK(after.bad_cpu);
  CHECK(after.no_function);
}

REX_TEST_CASE("handles released before detach returns", "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  PhysicalBlock block(*StateOf(fixture.GetRuntime()).GetAddressSpace(), 0x1000);
  CountingListener listener;
  auto handle = std::make_unique<rex::ScopeGuard>(context.AddWriteListener(listener));
  context.WatchPhysicalWrites({block.GetPhysical(), 0x1000});
  std::atomic<bool> releasing{false};
  std::thread releaser([&] {
    std::this_thread::sleep_for(50ms);
    releasing = true;
    handle.reset();
  });
  context.Detach();
  CHECK(releasing.load());
  const std::array<std::byte, 4> data{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
  REQUIRE(context.CopyToPhysical(block.GetPhysical(), data).has_value());
  CHECK(listener.calls.load() == 0);
  releaser.join();
}

REX_TEST_CASE("achievements listed and icon found", "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::test::TempFolder folder("rexglue_title_context_");
  const auto icon_path = folder.path / "icon.png";
  {
    std::ofstream icon(icon_path, std::ios::binary);
    icon.write("\x89PNG", 4);
  }
  rex::Achievement achievement;
  achievement.id = 7;
  achievement.label = "First";
  achievement.description = "Done";
  achievement.unachieved_description = "Not yet";
  achievement.image_id = 70;
  achievement.gamerscore = 25;
  achievement.icon_path = icon_path.string();
  REQUIRE(
      fixture.GetRuntime().GetAchievementManager().RegisterAchievement(achievement).has_value());

  rex::kernel::TitleContext context(fixture.GetRuntime());
  const auto list = context.GetAchievements();
  REQUIRE(list.size() == 1);
  CHECK(list[0].id == 7);
  CHECK(list[0].label == "First");
  CHECK(list[0].GetDescription() == "Not yet");
  CHECK(list[0].gamerscore == 25);
  CHECK_FALSE(list[0].unlocked);

  auto icon = context.GetAchievementIcon(70);
  REQUIRE(icon.has_value());
  CHECK(icon->size() == 4);
  CHECK_FALSE(context.GetAchievementIcon(71).has_value());
}

REX_TEST_CASE("an achievement shows the text of its lock state", "[kernel][title_context]") {
  rex::Achievement achievement;
  achievement.description = "Done";
  achievement.unachieved_description = "Not yet";
  CHECK(achievement.GetDescription() == "Not yet");
  achievement.unlocked = true;
  CHECK(achievement.GetDescription() == "Done");
}

#if REX_PLATFORM_LINUX && !REX_PLATFORM_ANDROID && __has_include(<linux/udmabuf.h>)
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

// Guest memory is a sealed memfd by default (so a native renderer can let the GPU write it through
// a dma-buf). The write watch protects all three CPU views of that file, its commit listeners run
// as on an shm_open file, and a write through a dma-buf of the same pages (the GPU's) is not seen
// by the watch: it changes no CPU page table entry, so no fault. A renderer that skips compares of
// watched pages must therefore stamp its GPU writes itself (rexrender's completion tracker).
REX_TEST_CASE("the write watch on the sealed guest memory file: three views, commits, dma-buf",
              "[kernel][title_context]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleContext context(fixture.GetRuntime());
  auto& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::memory::FileMappingHandle fd = memory.GetSealedMappingFile();
  REQUIRE(fd != rex::memory::kFileMappingHandleInvalid);
  ExactListener listener;
  rex::ScopeGuard handle = context.AddWriteListener(listener);

  ViewPage page(memory, 0x10000);
  const rex::u32 physical = page.physical() + 0x1000;
  const std::array<rex::u8*, 3> hosts = ViewHosts(memory, physical);
  for (size_t v = 0; v < hosts.size(); ++v) {
    INFO("store through view " << v);
    listener.calls = 0;
    REQUIRE(context.WatchPhysicalWritesAllOrNone({physical, 0x1000}, nullptr));
    Store(hosts[v] + 0x20, 0xF00D0000u + static_cast<rex::u32>(v));
    CHECK(listener.calls.load() == 1);
    // The view is the file: the store is at the physical range's file offset.
    rex::u32 in_file = 0;
    REQUIRE(pread(fd, &in_file, 4,
                  static_cast<off_t>(rex::kernel::GuestAddressSpace::kPhysicalFileOffset +
                                     physical + 0x20)) == 4);
    CHECK(in_file == 0xF00D0000u + static_cast<rex::u32>(v));
  }

  {
    INFO("watched while free, allocated again");
    rex::kernel::BaseHeap* heap = memory.LookupHeapByType(true, 0x1000);
    rex::u32 address = 0;
    REQUIRE(heap->Alloc(0x1000, 0x1000, kReserveCommit, kReadWrite, false, &address));
    const rex::u32 freed = memory.GetPhysicalAddress(address);
    REQUIRE(heap->Release(address));
    listener.calls = 0;
    REQUIRE(context.WatchPhysicalWritesAllOrNone({freed, 0x1000}, nullptr));
    REQUIRE(heap->AllocFixed(address, 0x1000, 0x1000, kReserveCommit, kReadWrite));
    CheckCommitEndedWatch(context, memory, listener, freed);
    heap->Release(address);
  }

  const int udmabuf = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
  if (udmabuf < 0) {
    WARN("/dev/udmabuf cannot be opened (errno " << errno
                                                 << "): the dma-buf part is not checked");
    return;
  }
  udmabuf_create create{};
  create.memfd = static_cast<rex::u32>(fd);
  create.flags = UDMABUF_FLAGS_CLOEXEC;
  create.offset = rex::kernel::GuestAddressSpace::kPhysicalFileOffset + physical;
  create.size = 0x1000;
  const int dmabuf = ioctl(udmabuf, UDMABUF_CREATE, &create);
  close(udmabuf);
  REQUIRE(dmabuf >= 0);
  auto* through = static_cast<rex::u8*>(
      mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, dmabuf, 0));
  REQUIRE(through != MAP_FAILED);
  listener.calls = 0;
  REQUIRE(context.WatchPhysicalWritesAllOrNone({physical, 0x1000}, nullptr));
  Store(through + 0x40, 0xBEEF0001u);
  CHECK(listener.calls.load() == 0);  // No fault: the watch does not see it.
  for (rex::u8* host : hosts) {
    CHECK(Load(host + 0x40) == 0xBEEF0001u);  // Reading a watched page does not fault either.
  }
  CHECK(listener.calls.load() == 0);
  Store(hosts[0] + 0x44, 1);  // The watch is still armed for CPU stores.
  CHECK(listener.calls.load() == 1);
  munmap(through, 0x1000);
  close(dmabuf);
}
#endif
