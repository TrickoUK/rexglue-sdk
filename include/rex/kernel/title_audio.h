/**
 * @file        rex/kernel/title_audio.h
 * @brief       System audio work run on the title's audio worker
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <span>

#include <rex/module.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::kernel {

/** Runs guest functions on the guest thread a system hook was called on. */
class IGuestCaller {
 public:
  virtual ~IGuestCaller() = default;

  /**
   * Calls a guest function on the calling thread. A stop request may end the thread with
   * rex::ThreadStop thrown through this call.
   *
   * @param address The guest address of the function.
   * @param args Up to 8 arguments, passed in r3 to r10.
   * @return The function's r3.
   */
  virtual u64 Call(u32 address, std::span<const u64> args) = 0;
};

/** The hook SetFrameHook installs: the caller, and the slot of the render client about to be called. */
using AudioFrameHook = rex::MoveOnlyFunction<void(IGuestCaller& caller, u32 client)>;

/** System audio work that has to run in step with the title's audio frames. */
REX_DECLARE_INTERFACE(ITitleAudio, 1)
  virtual ~ITitleAudio() = default;

  /**
   * Sets the frame hook. The audio worker runs it on its guest thread right before each title
   * render client callback, so whatever it hands the title (an XMP capture buffer, for one) is
   * there for the title's next mix and is never written while that mix reads it. Replacing or
   * clearing it waits up to 2 s for a call in progress, except when called from the hook itself.
   * There is one hook per title, used by XMP's capture: setting another replaces it (warned).
   * A title without audio never runs it.
   *
   * @param hook The hook, or null to remove it.
   */
  virtual void SetFrameHook(AudioFrameHook hook) = 0;
};

}  // namespace rex::kernel
