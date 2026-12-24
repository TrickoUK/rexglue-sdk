/**
 * @file        tests/unit/base/fiber_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include <rex/platform/thread.h>

#include <latch>
#include <thread>

#if REX_PLATFORM_LINUX
#include "base/proc_map.h"
#endif

using rex::platform::Fiber;

// Fiber entry functions cannot capture closures, so these are globals.
static Fiber* g_main = nullptr;
static int g_count = 0;

static void CountingFiber(void*) {
  ++g_count;
  Fiber::SwitchTo(g_main);
  ++g_count;
  Fiber::SwitchTo(g_main);
}

REX_TEST_CASE("rex::platform::Fiber switches context", "[base][fiber]") {
  g_count = 0;
  g_main = Fiber::ConvertCurrentThread();
  auto* f = Fiber::Create(size_t{256} * 1024, CountingFiber, nullptr);

  REQUIRE(g_count == 0);
  Fiber::SwitchTo(f);
  REQUIRE(g_count == 1);
  Fiber::SwitchTo(f);
  REQUIRE(g_count == 2);

  f->Destroy();
  g_main->Destroy();
  g_main = nullptr;
}

REX_TEST_CASE(
    "rex::platform::Fiber destroying another thread's fiber keeps the caller's current fiber",
    "[base][fiber]") {
  Fiber* other = nullptr;
  std::latch converted(1);
  std::latch destroyed(1);
  std::thread owner([&] {
    other = Fiber::ConvertCurrentThread();
    converted.count_down();
    destroyed.wait();
  });
  converted.wait();

  Fiber* mine = Fiber::ConvertCurrentThread();
  other->Destroy();
  Fiber* current = Fiber::GetCurrent();
  destroyed.count_down();
  owner.join();

  REQUIRE(current == mine);
  mine->Destroy();
}

#if REX_PLATFORM_LINUX

static rex::u64 g_stack_address = 0;

static void StackAddressFiber(void*) {
  volatile char local = 0;
  g_stack_address = reinterpret_cast<rex::u64>(&local);
  Fiber::SwitchTo(g_main);
}

REX_TEST_CASE("rex::platform::Fiber has a page without access below its stack", "[base][fiber]") {
  constexpr size_t kStackSize = size_t{256} * 1024;
  g_main = Fiber::ConvertCurrentThread();
  auto* f = Fiber::Create(kStackSize, StackAddressFiber, nullptr);
  REQUIRE(f);
  Fiber::SwitchTo(f);

  rex::memory::ProcMapping stack;
  REQUIRE(rex::memory::FindMapping(g_stack_address, stack));
  CHECK(g_stack_address - stack.start > kStackSize / 2);
  rex::memory::ProcMapping below;
  REQUIRE(rex::memory::FindMapping(stack.start - 1, below));
  CHECK(below.end == stack.start);
  CHECK(below.perms[0] == '-');
  CHECK(below.perms[1] == '-');

  f->Destroy();
  g_main->Destroy();
  g_main = nullptr;
}

#endif
