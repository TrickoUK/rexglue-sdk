/**
 * @file        tests/unit/kernel/thread_state_clear_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <span>

#include <rex/kernel/thread_state.h>
#include <rex/ppc/context.h>
#include <rex/types.h>

using rex::u32;
using rex::u64;
using rex::u8;

namespace {

/** Counts the registers of a run of 64 bit registers that are not 0. */
u32 CountSet(const PPCRegister* first, const PPCRegister* last) {
  u32 set = 0;
  for (const PPCRegister* reg = first; reg <= last; ++reg) {
    set += reg->u64 != 0;
  }
  return set;
}

u32 CountSet(const PPCVRegister* first, const PPCVRegister* last) {
  u32 set = 0;
  for (const PPCVRegister* reg = first; reg <= last; ++reg) {
    set += reg->u64[0] != 0 || reg->u64[1] != 0;
  }
  return set;
}

}  // namespace

REX_TEST_CASE("thread state: a new state on used memory starts with every register 0",
              "[kernel][threads][context]") {
  using rex::kernel::ThreadState;
  struct Free {
    void operator()(void* block) const { ::operator delete(block, std::align_val_t{64}); }
  };
  static_assert(alignof(ThreadState) <= 64);
  const std::unique_ptr<void, Free> block(
      ::operator new(sizeof(ThreadState), std::align_val_t{64}));
  std::memset(block.get(), 0xA5, sizeof(ThreadState));

  constexpr u32 kStack = 0x70001000;
  constexpr u32 kPcr = 0x40002000;
  auto* state = new (block.get()) ThreadState(7, kStack, kPcr, nullptr, nullptr);
  PPCContext& ctx = *state->GetContext();

  CHECK(ctx.r1.u64 == kStack);
  CHECK(ctx.r13.u64 == kPcr);
  ctx.r1.u64 = 0;
  ctx.r13.u64 = 0;
  CHECK(CountSet(&ctx.r3, &ctx.r31) == 0);
  CHECK(ctx.ctr.u64 == 0);
  CHECK(ctx.reserved.u64 == 0);
  CHECK(ctx.lr == 0);
  CHECK(CountSet(&ctx.f0, &ctx.f31) == 0);
  CHECK(CountSet(&ctx.v0, &ctx.v127) == 0);
  CHECK((ctx.xer.so | ctx.xer.ov | ctx.xer.ca) == 0);
  for (const PPCCRRegister* cr = &ctx.cr0; cr <= &ctx.cr7; ++cr) {
    CHECK((cr->lt | cr->gt | cr->eq | cr->so) == 0);
  }

  // The values that do not start at 0 are still there.
  CHECK(ctx.msr == 0x200A000);
  CHECK(ctx.fpscr.csr == rex::ppc::FPSCRPlatform::kExceptionsMasked);
  CHECK(ctx.vscr.nj == 1);
  CHECK(ctx.thread_state == state);

  const auto& area = state->GetDPCSaveArea();
  CHECK(CountSet(&area.fpr.front(), &area.fpr.back()) == 0);
  CHECK(CountSet(&area.vr.front(), &area.vr.back()) == 0);
  CHECK(area.csr == rex::ppc::FPSCRPlatform::kExceptionsMasked);
  state->~ThreadState();
}
