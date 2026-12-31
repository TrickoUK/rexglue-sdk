/**
 * @file        tests/unit/ppc/host_flush_scope.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <simde/x86/sse4.1.h>

/** The x86 control word bits for flush to zero and denormals are zero. */
constexpr unsigned int kHostFlushBits = 0x8040;

/** Sets or clears the host flush bits, as recompiled code does from VSCR NJ, and restores them. */
class HostFlushScope {
 public:
  explicit HostFlushScope(bool on) : saved_(simde_mm_getcsr()) {
    simde_mm_setcsr(on ? (saved_ | kHostFlushBits) : (saved_ & ~kHostFlushBits));
  }
  ~HostFlushScope() { simde_mm_setcsr(saved_); }
  HostFlushScope(const HostFlushScope&) = delete;
  HostFlushScope& operator=(const HostFlushScope&) = delete;

 private:
  unsigned int saved_;
};
