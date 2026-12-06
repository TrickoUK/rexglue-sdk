/**
 * @file        codegen/phase_live_ins.cpp
 * @brief       Functions that read non volatile registers their caller set
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "pipeline.h"

#include <algorithm>
#include <format>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "builder/builder_context.h"
#include "call_usage.h"
#include "codegen_categories.h"
#include "config.h"
#include <rex/logging/log_category.h>

namespace rex::codegen::detail {

namespace {

/** Appends the set registers of one class as "r14-r16 r31". */
template <typename IsSet>
void AppendRegisters(std::string& out, char prefix, u32 count, IsSet is_set) {
  for (u32 first = 0; first < count; ++first) {
    if (!is_set(first)) {
      continue;
    }
    u32 last = first;
    while (last + 1 < count && is_set(last + 1)) {
      ++last;
    }
    if (!out.empty()) {
      out += ' ';
    }
    out += last == first ? std::format("{}{}", prefix, first)
                         : std::format("{}{}-{}{}", prefix, first, prefix, last);
    first = last;
  }
}

std::string RegisterList(const NonVolatileLiveIns& live) {
  std::string out;
  AppendRegisters(out, 'r', 32, [&](u32 n) { return (live.gpr >> n) & 1; });
  AppendRegisters(out, 'f', 32, [&](u32 n) { return (live.fpr >> n) & 1; });
  AppendRegisters(out, 'v', 128, [&](u32 n) { return live.vr.test(n); });
  return out;
}

}  // namespace

/**
 * With non_argument_as_local or non_volatile_as_local, reports the two other ways a function sees
 * a register through its own zeroed copy: it reads a localizable register before writing it on some
 * path (r12 in a stack probe, a value a split piece of a function was handed), or its caller reads
 * a localizable register after a call that changes it (a value returned in r11, f0 or a vector
 * register by code built with link-time code generation).
 */
void WarnLocalizedRegisterFlow(CodegenContext& ctx, const std::vector<const FunctionNode*>& functions,
                               const std::unordered_set<u32>& opaque) {
  const RecompilerConfig& config = ctx.GetConfig();
  if (!config.non_argument_registers_as_local_variables &&
      !config.non_volatile_registers_as_local_variables) {
    return;
  }
  NonVolatileLiveIns mask = LocalizableRegisters();
  if (!config.non_argument_registers_as_local_variables) {
    mask.gpr &= ~0x1801u;
    mask.fpr &= ~0x1u;
    for (u32 n = 32; n < 64; ++n) {
      mask.vr.reset(n);
    }
  }
  if (!config.non_volatile_registers_as_local_variables) {
    mask.gpr &= 0x1801u;
    mask.fpr &= 0x1u;
    for (u32 n = 0; n < 128; ++n) {
      if (n < 32 || n >= 64) {
        mask.vr.reset(n);
      }
    }
  }
  const auto localizes = [&](u32 address) {
    const FunctionNode* fn = ctx.graph.GetFunction(address);
    // non_argument_as_local applies to every function but millicode and register sharing ones;
    // non_volatile_as_local also skips SEH scopes, which this check does not single out.
    return fn && !opaque.contains(address) && !fn->GetMillicode() && !fn->IsRegisterSharing();
  };

  // On entry, only r0, r11, r12 and f0: WarnNonVolatileLiveIns covers the non volatile registers,
  // and without path information a vector read here is nearly always a lane insert (vrlimi128) on
  // a path the code does not take.
  const NonVolatileLiveIns entry_mask{0x1801u, 0x1u, {}};
  size_t reads = 0;
  for (const auto& [address, live] : ComputeLocalizableLiveIns(functions, opaque)) {
    const NonVolatileLiveIns read = live & mask & entry_mask;
    if (localizes(address) && !(read == NonVolatileLiveIns{})) {
      REXCG_WARN("0x{:08X} may read {} on entry (localized register flow)", address,
                 RegisterList(read));
      ++reads;
    }
  }

  std::unordered_map<u32, MillicodeEntry> saves;
  for (const auto& [address, node] : ctx.graph.GetFunctions()) {
    if (node->GetMillicode()) {
      saves.emplace(address, *node->GetMillicode());
    }
  }
  const auto changes = ComputeLocalizableChanges(functions, opaque, saves);
  std::unordered_set<u32> callees;
  size_t sites = 0;
  for (const CalleeChangeRead& found : FindCalleeChangeReads(functions, opaque, changes)) {
    const NonVolatileLiveIns read = found.registers & mask;
    // A call to a function that never returns (a throw) has no code after it, only a label
    // another path reaches.
    // A register sharing callee works on ctx, and its caller copies the registers back after the
    // call, so only a callee with its own locals loses what it changes.
    if (read == NonVolatileLiveIns{} || ctx.graph.IsNoReturn(found.callee) ||
        !localizes(found.callee)) {
      continue;
    }
    REXCG_WARN("0x{:08X} reads {} after its call at 0x{:08X} to 0x{:08X}, which changes them "
               "(localized register flow)",
               found.caller, RegisterList(read), found.site, found.callee);
    callees.insert(found.callee);
    ++sites;
  }
  if (reads != 0 || sites != 0) {
    REXCG_WARN(
        "{} functions may read a localized register their caller set, and {} calls to {} functions "
        "return values in localized registers. Give those functions share_registers = true in "
        "[functions], or turn the *_as_local flags off",
        reads, sites, callees.size());
  }
}

void WarnNonVolatileLiveIns(CodegenContext& ctx) {
  const RecompilerConfig& config = ctx.GetConfig();
  if (!config.non_volatile_registers_as_local_variables &&
      !config.non_argument_registers_as_local_variables) {
    return;
  }

  std::vector<const FunctionNode*> functions;
  std::unordered_set<u32> opaque;
  for (const u32 address : {config.setjmp_address, config.longjmp_address}) {
    if (address != 0) {
      opaque.insert(address);
    }
  }
  for (const auto& [address, node] : ctx.graph.GetFunctions()) {
    if (node->GetMillicode()) {
      opaque.insert(address);
    }
    if (node->GetAuthority() != FunctionAuthority::kImport) {
      functions.push_back(node.get());
    }
  }
  std::ranges::sort(functions, {}, &FunctionNode::GetBase);

  WarnLocalizedRegisterFlow(ctx, functions, opaque);
  if (!config.non_volatile_registers_as_local_variables) {
    return;
  }
  const auto live_ins = ComputeNonVolatileLiveIns(functions, opaque);
  std::vector<std::pair<u32, NonVolatileLiveIns>> found;
  for (const FunctionNode* fn : functions) {
    const auto live = live_ins.find(fn->GetBase());
    if (live != live_ins.end() && !opaque.contains(fn->GetBase()) &&
        LocalizesNonVolatiles(*fn, config)) {
      found.emplace_back(fn->GetBase(), live->second);
    }
  }
  if (found.empty()) {
    return;
  }

  for (const auto& [address, live] : found) {
    REXCG_WARN("0x{:08X} reads {} before it writes them", address, RegisterList(live));
  }
  REXCG_WARN(
      "{} functions read non volatile registers before they write them. These are values their "
      "caller set, but with non_volatile_as_local each function has its own copy, so they read "
      "zero. Give them share_registers = true in [functions]",
      found.size());
}

}  // namespace rex::codegen::detail
