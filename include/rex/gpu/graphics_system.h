/**
 * @file        gpu/graphics_system.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>

namespace rex::gpu {

struct FrameStats {
  f64 frame_time_ms = 0.0; /**< Average time between title frames over the last second. */
  f64 fps = 0.0;
  u64 frame_count = 0; /**< Title frames since launch. */
};

class REX_GPU_API GraphicsSettings final : public SettingOwner {
 public:
  GraphicsSettings();

  REX_SETTING(
      std::string, driver, "any",
      "Graphics driver within the title's family. Values are d3d12, vulkan, null, none for no "
      "driver in an app that does not require one, or any for d3d12 on Windows and vulkan "
      "elsewhere",
      kInitOnly);
  REX_SETTING(bool, vsync, true, "Wait for vertical blank when presenting");
  REX_SETTING(f64, frame_limit, 0.0, "Most presents per second, 0 for no limit",
              Range{0.0, 1000.0});
  REX_SETTING(f64, vblank_rate, 0.0,
              "Guest vblank rate in Hz, 0 for the refresh rate of the title's video mode. Ignored "
              "when vsync is off",
              Range{0.0, 1000.0});
  REX_SETTING(bool, null_vblank, true,
              "With no graphics driver (a project that presents with its own renderer), still "
              "raise the guest's vblank interrupts at gpu.vblank_rate, as the console's display "
              "controller does. Titles that count vblanks for game time run slow without them. "
              "Off, the scanline counter stands still too, and a title that waits for the "
              "blank to end hangs. Read when the title attaches");
  REX_SETTING(i32, resolution_scale_x, 1, "Draw resolution scale X", Range{1, 8}, kRequiresRestart);
  REX_SETTING(i32, resolution_scale_y, 1, "Draw resolution scale Y", Range{1, 8}, kRequiresRestart);
  REX_SETTING(i32, anisotropic_override, 3,
              "Anisotropic filtering, -1 for the title's choice, 0 for off, 1 to 5 for 1x to 16x",
              Range{-1, 5});
};

/**
 * Runs the present thread when a driver exists and routes the guest kernel's
 * Vd calls and GPU register accesses to a Xenos driver. With no driver a project that presents
 * itself calls ReportFrame and UISystem::DrawOverlays from its own present.
 */
REX_DECLARE_INTERFACE(IGraphicsSystem, 5)
  virtual GraphicsSettings& GetSettings() = 0;

  virtual bool HasDriver() const = 0;

  /** Returns the name of the selected driver, with any resolved to d3d12 or vulkan, or none. */
  virtual std::string GetDriverName() const = 0;

  /**
   * Counts one title frame, for a project that presents with its own renderer. Any thread.
   */
  virtual void ReportFrame() = 0;

  /** Returns the frame counters. Any thread. The result is a snapshot. */
  virtual FrameStats GetFrameStats() const = 0;
};

/**
 * Read-only debug access to the Xenos register file, for tools that compare guest state with what
 * the emulated GPU holds (for example a guest D3D device dump). The guest MMIO window only reaches
 * registers below 0x4000; this also reaches the shader, fetch, bool and loop constants above it.
 * Values are a racy snapshot: the command processor may be writing while they are read.
 */
REX_DECLARE_INTERFACE(IGpuDebug, 1)
  /** Number of registers in the file; indices at or above it read as absent. */
  virtual u32 GetRegisterCount() const = 0;

  /**
   * Copies registers [first, first + count) into out, as the driver's register file holds them.
   *
   * @return False when no Xenos driver runs or the range leaves the file; out is then unchanged.
   */
  virtual bool ReadRegisterFile(u32 first, u32 count, u32* out) const = 0;
};

/**
 * What the title has just given the GPU: the dwords [from, to) of its primary ring, modulo size.
 */
struct RingSubmission {
  u32 address = 0; /**< The ring's guest physical address. */
  u32 size = 0;    /**< Its size in dwords, a power of two. */
  u32 from = 0;    /**< Where the last submission ended, 0 in a new ring. */
  u32 to = 0;      /**< The write pointer now, never equal to from. */
};

/** Reads what the title submits, in place of a command processor. */
class IRingConsumer {
 public:
  virtual ~IRingConsumer() = default;

  /**
   * Called in the title's store to the ring's write pointer, on the thread that stores. The ring
   * is reported as read when it returns, so the title may then write over these dwords. Two
   * threads of a title that store at once are called on both at the same time, each with a part of
   * its own.
   */
  virtual void OnSubmit(const RingSubmission& submission) = 0;
};

/**
 * The guest's primary ring, for a project that presents with its own renderer. Without a graphics
 * driver nothing executes the ring: the SDK only reports it as read at once.
 */
REX_DECLARE_INTERFACE(IGuestRing, 1)
  /**
   * Sets who reads the submissions while no graphics driver runs, or null for nobody. Any thread.
   * A call to the consumer set before may still be running when this returns.
   */
  virtual void SetConsumer(IRingConsumer* consumer) = 0;
};

}  // namespace rex::gpu

/**
 * Returns the graphics system of the running app, the pointer
 * REX_INTERFACE(::rex::gpu::IGraphicsSystem) returns.
 *
 * @return The system, or null when the app has none.
 *
 * @code
 * if (rex::gpu::IGraphicsSystem* graphics = REX_GRAPHICS()) {
 *   const rex::gpu::FrameStats stats = graphics->GetFrameStats();
 * }
 * @endcode
 */
#define REX_GRAPHICS() REX_INTERFACE(::rex::gpu::IGraphicsSystem)
