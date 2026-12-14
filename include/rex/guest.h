/**
 * @file        guest.h
 * @brief       Guest memory, write watch and interrupt interfaces
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <span>
#include <stop_token>
#include <string_view>

#include <rex/platform.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex {

struct PhysicalRange {
  u32 address = 0;
  u32 length = 0;
};

class IPhysicalWriteListener {
 public:
  virtual ~IPhysicalWriteListener() = default;

  /**
   * Called once per watched range that overlaps a write, on the writing thread under the write
   * watch lock. The watch fires once. A "write" is also a commit, decommit or release of a watched
   * page in any CPU view (called on the thread doing it, before a commit makes the page writable),
   * and UnwatchPhysicalWrites; the memory may then hold new bytes, so a copy of it is stale.
   *
   * Locks: the write watch lock is held, no heap lock is. The listener may take its own locks,
   * and another thread may hold those while it queries guest memory; it must not call the write
   * watch, nor allocate, free or protect memory in a physical view (each takes the watch lock).
   *
   * @param range The written range, in whole pages.
   * @param exact True when only this exact range is unwatched.
   * @return The largest range around it that needs no watch, or {0, 0xFFFFFFFF} for none.
   */
  virtual PhysicalRange OnPhysicalWrite(PhysicalRange range, bool exact) = 0;

  /**
   * Called by IPhysicalWriteWatch::WatchPhysicalWritesAllOrNone for the listener it was given,
   * under the write watch lock, when the range became watched: before any OnPhysicalWrite for a
   * later write to it. A listener that counts its watched pages stays exact with it.
   *
   * @param range The watched range, in whole pages.
   */
  virtual void OnPhysicalWatched([[maybe_unused]] PhysicalRange range) {}
};

/**
 * Guest physical memory. Each call fails only for a range outside the 512 MiB of physical memory.
 * It does not check mapping or protection.
 */
class IPhysicalMemory {
 public:
  virtual ~IPhysicalMemory() = default;

  /**
   * Copies guest physical memory into a buffer.
   *
   * @param out The destination, sized to the length.
   * @return Ok, or an error when the range is outside physical memory.
   */
  [[nodiscard]] virtual Result<void> CopyFromPhysical(u32 address, std::span<std::byte> out) = 0;

  /**
   * Copies a buffer into guest physical memory and notifies the listeners of watched pages, also
   * of pages watched while the title could not write them.
   *
   * @param data The bytes to copy.
   * @return Ok, or an error when the range is outside physical memory.
   */
  [[nodiscard]] virtual Result<void> CopyToPhysical(u32 address,
                                                    std::span<const std::byte> data) = 0;

  /**
   * Returns a read only view of guest physical memory, or an error when the range is outside it.
   */
  [[nodiscard]] virtual Result<std::span<const std::byte>> GetReadOnlyPhysicalSpan(
      PhysicalRange range) = 0;

  /**
   * Returns a writable view of guest physical memory, or an error when the range is outside it.
   * Writes through it do not notify listeners.
   */
  [[nodiscard]] virtual Result<std::span<std::byte>> GetWritablePhysicalSpan(
      PhysicalRange range) = 0;

  /**
   * Writes a big endian u32 with release ordering, for GPU fences.
   *
   * @param address The 4 byte aligned address.
   * @return Ok, or an error when the address is outside physical memory.
   */
  [[nodiscard]] virtual Result<void> StoreRelease32(u32 address, u32 value) = 0;

  /**
   * Reads a big endian u32 with acquire ordering.
   *
   * @param address The 4 byte aligned address.
   * @return The value, or an error when the address is outside physical memory.
   */
  [[nodiscard]] virtual Result<u32> LoadAcquire32(u32 address) = 0;
};

class IPhysicalWriteWatch {
 public:
  virtual ~IPhysicalWriteWatch() = default;

  /**
   * Adds a write listener.
   *
   * @param listener The listener, which must outlive the guard.
   * @return The guard, destroyed to remove the listener.
   */
  [[nodiscard]] virtual ScopeGuard AddWriteListener(IPhysicalWriteListener& listener) = 0;

  /**
   * Watches a range, snapped to whole pages, until the next write to it, in each CPU view
   * (0xA0000000, 0xC0000000, 0xE0000000) the title may write it through. A write is a CPU store
   * through one of those views (title or host code), a copy through this interface, or an event
   * that ends the watch as if it were one: a commit, decommit or release of the page in any view.
   * Writes that do not fault on the CPU (the GPU, or host code writing physical memory through
   * another mapping) are not seen. A page the title cannot write in a view is not watched there,
   * and a later protection change there notifies nobody.
   *
   * @return True when every page of the range is watched in every CPU view that maps it. False
   *         when a page was skipped, or the host refused a protection change (for example at
   *         vm.max_map_count); pages that could not be protected are left unwatched.
   */
  virtual bool WatchPhysicalWrites(PhysicalRange range) = 0;

  /**
   * Watches every page of a range, snapped to whole pages, until the next write to it, in every
   * CPU view that maps it, or none. For a listener that counts what it watched: it is called for
   * every page that stops being watched while it is registered, and `watcher` is told of the
   * range under the same lock when it is watched.
   *
   * @param watcher Told of the range (OnPhysicalWatched) when it is watched, or null.
   * @return True when the whole range is watched. False, with no page newly watched, when the
   *         title cannot write a page in some view, or the host refused a protection change (for
   *         example at vm.max_map_count).
   */
  [[nodiscard]] virtual bool WatchPhysicalWritesAllOrNone(PhysicalRange range,
                                                          IPhysicalWriteListener* watcher) = 0;

  /**
   * Stops watching a range: every listener is called for its watched pages as for a write (the
   * pages are unwatched in every CPU view).
   */
  virtual void UnwatchPhysicalWrites(PhysicalRange range) = 0;

  /**
   * Takes the write watch lock for a listener that updates its own watch state.
   *
   * @return The guard, destroyed to release the lock. Listeners run under it.
   */
  [[nodiscard]] virtual ScopeGuard LockWriteWatches() = 0;
};

/** Raises graphics interrupts into the title from host threads. */
class IGuestInterrupts {
 public:
  virtual ~IGuestInterrupts() = default;

  /**
   * Calls the title's interrupt callback on the calling thread, or does nothing until it sets one.
   *
   * @param source The interrupt source, such as vblank or a command processor event.
   * @param cpu The target guest CPU.
   * @return Ok, or an error when the calling thread did not come from StartHostThread.
   */
  [[nodiscard]] virtual Result<void> RaiseGraphicsInterrupt(u32 source, u32 cpu) = 0;

  /**
   * Calls a title function as an interrupt on the calling thread, as RaiseGraphicsInterrupt calls
   * the title's graphics interrupt callback: one interrupt at a time, at DPC level with no TLS,
   * with the thread's processor number set to `cpu`, its registers, IRQL and TLS restored and the
   * queued DPCs run afterwards. For a host that serves the GPU itself and raises the interrupts a
   * command buffer requests (the callbacks D3D's InsertCallback writes). Nothing runs once the
   * title is terminating.
   *
   * @param function The guest address of the function.
   * @param args Its arguments (r3 up), at most 5.
   * @param cpu The target guest CPU, 0 to 5, or 0xFFFFFFFF for CPU 2.
   * @return Ok, or an error when the calling thread did not come from StartHostThread, the
   *         arguments or CPU are out of range, the function is 0, or the host does not support it.
   */
  [[nodiscard]] virtual Result<void> RaiseInterrupt(u32 function, std::span<const u64> args,
                                                    u32 cpu) {
    (void)function;
    (void)args;
    (void)cpu;
    return Err(ErrorCategory::kRuntime, "this host cannot raise title interrupts");
  }

  /**
   * Starts a host thread that may call into the title, such as RaiseGraphicsInterrupt.
   *
   * @param fn The thread body, which returns when the stop token is requested.
   * @return The guard, destroyed to stop and join the thread.
   */
  [[nodiscard]] virtual Result<ScopeGuard> StartHostThread(
      std::string_view name, MoveOnlyFunction<void(std::stop_token)> fn) = 0;
};

}  // namespace rex
