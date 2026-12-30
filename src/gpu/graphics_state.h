/**
 * @file        gpu/graphics_state.h
 * @brief       Private state of GraphicsSystem
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>

#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/xenos_graphics_driver.h>
#include "gpu/graphics_system.h"
#include <rex/guest.h>
#include <rex/platform/native_window.h>
#include <rex/ppc/mmio.h>
#include <rex/title.h>
#include <rex/utility.h>

#include "gpu/xenos/display_scan.h"

namespace rex::gpu {

struct GraphicsSystem::State {
  explicit State(GraphicsSystem& owner_system) : owner(owner_system) {}

  void CountFrame();

  void PresentLoop(const std::stop_token& stop);

  /** Warns once that a Vd call arrived with no Xenos driver. */
  void WarnNoXenos(const char* what);

  u32 ReadNullRegister(u32 index);

  void WriteNullRegister(u32 index, u32 value);

  /** The title's ring is new: nothing of it is submitted. */
  void StartNullRing(u32 address, u32 size_log2);

  /** Gives the consumer what lies between the last write pointer and this one. */
  void SubmitNullRing(u32 write_pointer);

  GraphicsSystem& owner;
  rex::gpu::IGraphicsDriver* driver = nullptr;
  MoveOnlyFunction<bool(std::chrono::milliseconds)> serve_ui;
  rex::gpu::IXenosGraphicsDriver* xenos = nullptr;
  std::jthread present_thread;
  std::atomic<bool> present_finished{false};

  mutable std::mutex stats_mutex;
  std::deque<std::chrono::steady_clock::time_point> frame_times;
  u64 frame_count = 0;

  std::mutex hook_mutex;
  MoveOnlyFunction<void(IOverlayRenderer&)> overlay_hook;

  std::mutex resize_mutex;
  bool resize_pending = false;
  u32 width = 0;
  u32 height = 0;
  std::optional<NativeWindow> window_pending;

  TitleInfo title_info;
  IPhysicalMemory* memory = nullptr;
  std::atomic<u32> null_writeback{0};
  /** The ring without a driver as one value (PackedRing), so that no store pairs a pointer with
   * another ring. 0 for none. */
  std::atomic<u64> null_ring{0};
  std::atomic<IRingConsumer*> ring_consumer{nullptr};
  std::array<std::atomic<u32>, rex::ppc::kMMIOBlockSize / 4> null_registers{};

  std::atomic<bool> warned{false};
  std::atomic<u32> warning_count{0};

  /**
   * With no driver, raises the guest's vblank interrupts (source 0, CPU 2) on a host thread, as
   * the Xenos driver's vsync thread does. The console's display controller raises them whether or
   * not anything executes the GPU ring; titles count them for game time (gpu.null_vblank).
   */
  [[nodiscard]] Result<void> StartNullVblanks(IGuestInterrupts& interrupts, f64 refresh_rate_hz);

  std::atomic<u64> null_vblanks{0};
  /** Written by the null vblank thread, read for D1MODE_V_COUNTER. */
  DisplayScan display_scan;
  /** Declared last, so the thread stops before the state it reads goes away. */
  ScopeGuard null_vblank_thread;
};

}  // namespace rex::gpu
