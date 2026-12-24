/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/kernel/thread_state.h>
#include <rex/ppc/context.h>
#include <rex/platform/thread.h>

namespace rex::kernel {

void detail::AbortNoRuntime() {
  REXSYS_FATAL("GetCurrent() called on thread 0x{:X}, which has no runtime",
               rex::platform::GetCallerThreadID());
}

thread_local ThreadState* thread_state = nullptr;

namespace {

/** False when REX_THREAD_CLEAR_REGISTERS=0: registers keep 7 bytes of old memory (kill switch). */
bool ClearsRegisters() {
  static const bool kEnabled = [] {
    const char* value = std::getenv("REX_THREAD_CLEAR_REGISTERS");
    return !(value && std::string_view(value) == "0");
  }();
  return kEnabled;
}

/**
 * Sets the 64 bit registers of a new thread to 0. Their initializer clears only the first member of
 * the PPCRegister union, one byte, and leaves the other seven as the memory held them. Every other
 * field of the context starts at its default value in full.
 */
void ClearRegisters(PPCContext& ctx, DPCSaveArea& area) {
  constexpr size_t kGeneralSize =
      offsetof(PPCContext, r31) + sizeof(PPCRegister) - offsetof(PPCContext, r3);
  constexpr size_t kFloatSize =
      offsetof(PPCContext, f31) + sizeof(PPCRegister) - offsetof(PPCContext, f0);
  static_assert(kGeneralSize == 32 * sizeof(PPCRegister));
  static_assert(kFloatSize == 32 * sizeof(PPCRegister));
  auto* bytes = reinterpret_cast<u8*>(&ctx);
  std::memset(bytes + offsetof(PPCContext, r3), 0, kGeneralSize);
  std::memset(bytes + offsetof(PPCContext, f0), 0, kFloatSize);
  ctx.ctr.u64 = 0;
  ctx.reserved.u64 = 0;
  for (PPCRegister& fpr : area.fpr) {
    fpr.u64 = 0;
  }
}

}  // namespace

ThreadState::ThreadState(u32 thread_id, u32 stack_base, u32 pcr_address, GuestAddressSpace* memory,
                         TitleRuntime* runtime)
    : memory_(memory), runtime_(runtime), thread_id_(thread_id) {
  if (thread_id_ == UINT_MAX) {
    // System thread IDs set bit 31.
    u32 system_thread_id = rex::platform::GetCallerSystemThreadID();
    thread_id_ = 0x80000000 | system_thread_id;
  }

  if (ClearsRegisters()) {
    ClearRegisters(*context_, dpc_save_area_);
  }
  context_->r1.u64 = stack_base;
  context_->r13.u64 = pcr_address;
  context_->thread_state = this;
  context_->stop_requested = &stop_requested_;
  context_->vscr.nj = 1;
  rex::ppc::FPSCRPlatform::InitHostExceptions(dpc_save_area_.csr);
}

ThreadState::~ThreadState() {
  if (thread_state == this) {
    thread_state = nullptr;
  }
}

void ThreadState::Bind(ThreadState* state) {
  thread_state = state;
}

ThreadState* ThreadState::Get() {
  return thread_state;
}

u32 ThreadState::GetBoundThreadID() {
  auto* current = Get();
  return current ? current->thread_id_ : 0xFFFFFFFF;
}

}  // namespace rex::kernel
