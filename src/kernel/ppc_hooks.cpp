#include "kernel/ppc_hooks.h"

#include <algorithm>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <rex/assert.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/title_debug_output.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/hook.h>
#include <rex/ppc/kernel_hook.h>
#include <rex/ppc/recompiled_code.h>

#include "kernel/title_state.h"

namespace rex::kernel {

namespace {

ppc::BoundThread ReadBoundThread() {
  const ThreadState* state = ThreadState::Get();
  if (!state) {
    return {nullptr, nullptr};
  }
  GuestAddressSpace* memory = state->GetAddressSpace();
  return {state->GetContext(), memory ? memory->GetVirtualMembase() : nullptr};
}

FunctionDispatcher* GetBoundFunctionDispatcher() {
  ThreadState* state = ThreadState::Get();
  TitleRuntime* instance = state != nullptr ? state->GetRuntime() : nullptr;
  return instance != nullptr ? StateOf(*instance).GetFunctionDispatcher() : nullptr;
}

PPCFunc* ResolveBoundFunction(u32 guest_address) {
  FunctionDispatcher* dispatcher = GetBoundFunctionDispatcher();
  return dispatcher ? dispatcher->GetFunction(guest_address) : nullptr;
}

#ifndef NDEBUG
void CheckHookRegisterFile(const PPCContext& ctx, const char* name) {
  const auto* thread_state = ThreadState::Get();
  if (thread_state && &ctx != thread_state->GetContext()) {
    REXCPU_ERROR("Hook {} runs on a register file that is not its thread's", name);
  }
  REX_ASSERT(!thread_state || &ctx == thread_state->GetContext(),
             "A hook runs on a register file that is not its thread's");
  REX_ASSERT(!thread_state || ctx.thread_state == thread_state,
             "A hook runs on a register file another thread state owns");
}
#endif

void CheckKernelDetourLocalWrites(const char* name, const PPCContext& at_entry,
                                  const PPCContext& at_exit, std::atomic_flag& warned) {
  const ThreadState* state = ThreadState::Get();
  if (state == nullptr || state->GetRuntime() == nullptr) {
    return;
  }
  ppc::detail::CheckDetourLocalWrites(name, StateOf(*state->GetRuntime()).GetCodegenFlags(),
                                      at_entry, at_exit, warned);
}

void CheckKernelDetourArguments(const char* name, PPCFunc* host, u8 declared_gpr,
                                u16 declared_fpr) {
  const ThreadState* state = ThreadState::Get();
  if (state == nullptr || state->GetRuntime() == nullptr) {
    return;
  }
  const std::optional<ppc::PPCCallUsage> usage = StateOf(*state->GetRuntime()).GetCallUsage(host);
  if (usage) {
    ppc::detail::CheckDetourArguments(name, *usage, declared_gpr, declared_fpr);
  }
}

void WriteDebugText(u32 address, u32 length) {
  const ThreadState* state = ThreadState::Get();
  TitleRuntime* runtime = state != nullptr ? state->GetRuntime() : nullptr;
  const GuestAddressSpace* memory = state != nullptr ? state->GetAddressSpace() : nullptr;
  if (runtime == nullptr || memory == nullptr) {
    return;
  }
  ITitleDebugOutput& output = runtime->GetDebugOutput();
  if (!output.IsEnabled()) {
    return;
  }
  if (const auto text = MemoryView(*memory).TryGetCString(address, length)) {
    output.Write(*text, output.GetEncoding());
  }
}

void LogInvalidCall(const PPCContext& ctx) {
  const ThreadState* state = ThreadState::Get();
  const GuestAddressSpace* memory = state != nullptr ? state->GetAddressSpace() : nullptr;
  if (memory == nullptr) {
    return;
  }
  for (const std::string& line : DescribeInvalidCall(ctx, MemoryView(*memory))) {
    REXCPU_ERROR("{}", line);
  }
}

std::mutex g_hooks_mutex;
u32 g_hooks_count = 0;

const ppc::KernelHooks kHooks = {
    ReadBoundThread,
    ResolveBoundFunction,
#ifndef NDEBUG
    CheckHookRegisterFile,
#else
    nullptr,
#endif
    CheckKernelDetourLocalWrites,
    CheckKernelDetourArguments,
    WriteDebugText,
    LogInvalidCall,
};

}  // namespace

namespace {

constexpr u32 kDumpWords = 32;
constexpr u32 kWordsPerLine = 8;
constexpr u32 kMaxFollowedPointers = 12;

void DumpWords(std::vector<std::string>& lines, const MemoryView& memory, std::string_view label,
               u32 address, u32 words = kDumpWords) {
  for (u32 line = 0; line < words / kWordsPerLine; ++line) {
    std::string text = std::format("invalid call: [{} 0x{:08X}] +0x{:02X}:", label, address,
                                   line * kWordsPerLine * 4);
    for (u32 word = 0; word < kWordsPerLine; ++word) {
      const u32 offset = (line * kWordsPerLine + word) * 4;
      const std::optional<u32> value =
          address + offset >= address ? memory.TryLoad<u32>(address + offset) : std::nullopt;
      text += value ? std::format(" {:08X}", *value) : std::string(" --------");
    }
    lines.push_back(std::move(text));
  }
}

}  // namespace

std::vector<std::string> DescribeInvalidCall(const PPCContext& ctx, const MemoryView& memory) {
  std::vector<std::string> lines;
  const u32 lr = static_cast<u32>(ctx.lr);
  lines.push_back(std::format(
      "invalid call: target 0x{:08X}, lr 0x{:08X} (a bctrl sets lr to its return address, so the "
      "call site is lr - 4; a bctr tail call leaves the caller's lr), r1 0x{:08X}",
      ctx.last_indirect_target, lr, ctx.r1.u32));
  lines.push_back(std::format(
      "invalid call: r3 {:08X} r4 {:08X} r5 {:08X} r6 {:08X} r7 {:08X} r8 {:08X} r9 {:08X} r10 "
      "{:08X}",
      ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32,
      ctx.r10.u32));
  if (!memory.TryLoad<u32>(ctx.r3.u32)) {
    lines.push_back(std::format("invalid call: r3 0x{:08X} is not readable guest memory",
                                ctx.r3.u32));
    return lines;
  }
  DumpWords(lines, memory, "r3", ctx.r3.u32);
  const u32 pointer = *memory.TryLoad<u32>(ctx.r3.u32);
  if (!memory.TryLoad<u32>(pointer)) {
    return lines;
  }
  DumpWords(lines, memory, "[r3]", pointer);
  // One more level: the words [r3] points at that are themselves guest pointers (a structure's
  // buffers and cursors, or a table's functions), 8 words each.
  std::vector<u32> followed = {ctx.r3.u32, pointer};
  for (u32 index = 0; index < kDumpWords && followed.size() < kMaxFollowedPointers + 2; ++index) {
    const std::optional<u32> value = memory.TryLoad<u32>(pointer + index * 4);
    if (!value || std::ranges::find(followed, *value) != followed.end() ||
        !memory.TryLoad<u32>(*value)) {
      continue;
    }
    followed.push_back(*value);
    DumpWords(lines, memory, std::format("[r3]+0x{:02X} ->", index * 4), *value, kWordsPerLine);
  }
  return lines;
}

void RegisterPPCHooks() {
  std::lock_guard lock(g_hooks_mutex);
  if (g_hooks_count++ == 0) {
    ppc::SetKernelHooks(&kHooks);
  }
}

void UnregisterPPCHooks() {
  std::lock_guard lock(g_hooks_mutex);
  REX_ASSERT(g_hooks_count != 0, "The PPC hooks are released more often than registered");
  if (--g_hooks_count == 0) {
    ppc::SetKernelHooks(nullptr);
  }
}

}  // namespace rex::kernel
