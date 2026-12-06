/**
 * @file        tests/unit/kernel/invalid_call_test.cpp
 * @brief       What the kernel logs about an indirect call to a guest address with no function
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <format>
#include <string>
#include <vector>

#include <rex/kernel/heap.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>

#include "../kernel/kernel_fixture.h"
#include "kernel/ppc_hooks.h"
#include "kernel/title_state.h"

namespace {

bool AnyLineHas(const std::vector<std::string>& lines, std::string_view text) {
  for (const std::string& line : lines) {
    if (line.find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace

// A guest crash (a worker thread calling a callback read from a shared structure) aborted with only
// the target address, 0, so the call site and the structure holding the null pointer had to be
// recovered by hand from the host backtrace.
REX_TEST_CASE("An invalid indirect call is described by its return address, arguments and memory",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::kernel::GuestAddressSpace& memory = *StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::kernel::MemoryView view(memory);
  rex::kernel::BaseHeap* heap = memory.LookupHeap(0x10000000);
  REQUIRE(heap != nullptr);
  u32 block = 0;
  REQUIRE(heap->Alloc(
      4096, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &block));

  // r3 is an object whose first word points at a table with a null entry at +0x10.
  const u32 object = block;
  const u32 table = block + 0x200;
  view.Store<u32>(object, table);
  view.Store<u32>(object + 4, 0x11223344);
  view.Store<u32>(table + 0x0C, 0x82001234);
  view.Store<u32>(table + 0x10, 0);

  PPCContext ctx{};
  ctx.last_indirect_target = 0;
  ctx.lr = 0x888E8908;
  ctx.r1.u64 = 0x7004FD40;
  ctx.r3.u64 = object;
  ctx.r4.u64 = 0xABCD0001;
  ctx.r6.u64 = 7;

  const std::vector<std::string> lines = rex::kernel::DescribeInvalidCall(ctx, view);
  CAPTURE(lines);
  CHECK(AnyLineHas(lines, "target 0x00000000, lr 0x888E8908"));
  CHECK(AnyLineHas(lines, "r1 0x7004FD40"));
  CHECK(AnyLineHas(lines, std::format("r3 {:08X} r4 ABCD0001 r5 00000000 r6 00000007", object)));
  CHECK(AnyLineHas(lines, std::format("[r3 0x{:08X}] +0x00: {:08X} 11223344", object, table)));
  CHECK(AnyLineHas(lines,
                   std::format("[[r3] 0x{:08X}] +0x00: 00000000 00000000 00000000 82001234 00000000",
                               table)));
  // A guest pointer stored in the table is followed one level.
  CHECK_FALSE(AnyLineHas(lines, "[[r3]+0x"));

  SECTION("Guest pointers stored at [r3] are followed one level") {
    const u32 cursor = block + 0x400;
    view.Store<u32>(table + 0x24, cursor);
    view.Store<u32>(cursor, 0x8C000000);
    view.Store<u32>(cursor + 4, 0x885E1938);
    const std::vector<std::string> followed = rex::kernel::DescribeInvalidCall(ctx, view);
    CAPTURE(followed);
    CHECK(AnyLineHas(followed,
                     std::format("[[r3]+0x24 -> 0x{:08X}] +0x00: 8C000000 885E1938", cursor)));
  }

  SECTION("An r3 that is not guest memory is named and not read") {
    ctx.r3.u64 = 0;
    const std::vector<std::string> bad = rex::kernel::DescribeInvalidCall(ctx, view);
    CAPTURE(bad);
    CHECK(AnyLineHas(bad, "r3 0x00000000 is not readable guest memory"));
    CHECK_FALSE(AnyLineHas(bad, "[r3 0x"));
  }
}
