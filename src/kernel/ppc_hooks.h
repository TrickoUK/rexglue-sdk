/**
 * @file        kernel/ppc_hooks.h
 * @brief       Registration of the kernel calls the PPC runtime makes
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <vector>

#include <rex/platform.h>
#include <rex/ppc/context.h>

namespace rex::kernel {

class MemoryView;

/**
 * Describes an indirect call to a guest address with no recompiled function: the return address,
 * the stack pointer, r3 to r10, and the guest words at r3 and at the pointer stored at r3 (for a
 * virtual call, the object and its table; a null entry there is the usual cause).
 *
 * @param ctx The register file of the calling thread at the call.
 * @param memory The guest memory, read only where the title could read it.
 * @return One log line per entry, each starting with "invalid call:".
 */
std::vector<std::string> DescribeInvalidCall(const PPCContext& ctx, const MemoryView& memory);

/** Sets the kernel calls of the PPC runtime. Calls nest, and the last unregister clears them. */
void RegisterPPCHooks();

/** Releases one registration of the kernel calls of the PPC runtime. */
void UnregisterPPCHooks();

/** Holds the kernel calls of the PPC runtime registered for its lifetime. */
class ScopedPPCHookRegistration {
 public:
  ScopedPPCHookRegistration() { RegisterPPCHooks(); }
  ~ScopedPPCHookRegistration() { UnregisterPPCHooks(); }
  ScopedPPCHookRegistration(const ScopedPPCHookRegistration&) = delete;
  ScopedPPCHookRegistration& operator=(const ScopedPPCHookRegistration&) = delete;
};

}  // namespace rex::kernel
