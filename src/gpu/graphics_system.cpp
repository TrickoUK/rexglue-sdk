#include "gpu/graphics_system.h"

#include <algorithm>
#include <format>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/platform/thread.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/xenos/register.h>
#include <rex/utility.h>

#include "gpu/graphics_state.h"
#include "gpu/xenos/vblank_pacing.h"

namespace rex::gpu {

namespace {

constexpr auto kStatsWindow = std::chrono::seconds(1);

}  // namespace

rex::gpu::GraphicsSettings::GraphicsSettings() : SettingOwner("gpu") {}

GraphicsSystem::GraphicsSystem() : state_(std::make_unique<State>(*this)) {}

GraphicsSystem::~GraphicsSystem() {
  Stop();
}

bool GraphicsSystem::HasDriver() const {
  return state_->driver != nullptr;
}

std::string GraphicsSystem::GetDriverName() const {
  std::string name = settings_.driver.Get();
  if (name == "any") {
#if REX_PLATFORM_WIN32
    return "d3d12";
#else
    return "vulkan";
#endif
  }
  return name;
}

bool GraphicsSystem::HasXenos() const {
  return state_->xenos != nullptr;
}

void GraphicsSystem::ReportFrame() {
  state_->CountFrame();
}

rex::gpu::FrameStats GraphicsSystem::GetFrameStats() const {
  std::lock_guard lock(state_->stats_mutex);
  rex::gpu::FrameStats stats;
  stats.frame_count = state_->frame_count;
  const auto now = std::chrono::steady_clock::now();
  size_t recent = 0;
  std::chrono::steady_clock::time_point first = now;
  std::chrono::steady_clock::time_point last = now;
  for (const auto& time : state_->frame_times) {
    if (now - time > kStatsWindow) {
      continue;
    }
    if (recent == 0) {
      first = time;
    }
    last = time;
    ++recent;
  }
  stats.fps = static_cast<f64>(recent);
  if (recent > 1) {
    stats.frame_time_ms =
        std::chrono::duration<f64, std::milli>(last - first).count() / static_cast<f64>(recent - 1);
  }
  return stats;
}

void GraphicsSystem::State::CountFrame() {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(stats_mutex);
  ++frame_count;
  frame_times.push_back(now);
  while (!frame_times.empty() && now - frame_times.front() > kStatsWindow) {
    frame_times.pop_front();
  }
}

void GraphicsSystem::State::WarnNoXenos(const char* what) {
  if (!warned.exchange(true)) {
    REXGPU_WARN("{} has no Xenos graphics driver to run it", what);
    ++warning_count;
  }
}

u32 GraphicsSystem::State::ReadNullRegister(u32 index) {
  if (memory == nullptr || index >= null_registers.size()) {
    return 0;
  }
  if (index == static_cast<u32>(xenos::Register::D1MODE_V_COUNTER) && IsScanLineCounterOn()) {
    if (const auto line =
            display_scan.Read(Clock::QueryGuestTickCount(),
                              std::min(title_info.video_mode.height, xenos::kViewportLimit))) {
      return *line;
    }
  }
  if (const auto fixed = xenos::ReadFixedRegister(index, title_info.video_mode)) {
    return *fixed;
  }
  return null_registers[index].load(std::memory_order_relaxed);
}

namespace {

/** A ring and how far it is submitted: the physical address, the size, the write pointer. */
struct PackedRing {
  static constexpr u32 kPointerBits = 27, kSizeBits = 5;

  static u64 Pack(u32 address, u32 size_log2, u32 pointer) {
    return u64{address} << (kPointerBits + kSizeBits) | u64{size_log2} << kPointerBits | pointer;
  }
  explicit PackedRing(u64 bits)
      : address(static_cast<u32>(bits >> (kPointerBits + kSizeBits))),
        size_log2(static_cast<u32>(bits >> kPointerBits) & ((1u << kSizeBits) - 1)),
        pointer(static_cast<u32>(bits) & ((1u << kPointerBits) - 1)) {}

  u32 address;
  u32 size_log2;  ///< Of dwords.
  u32 pointer;
};

}  // namespace

void GraphicsSystem::State::StartNullRing(u32 address, u32 size_log2) {
  const u32 physical = address & 0x1FFFFFFF;
  const u32 dwords_log2 = size_log2 + 1;  // The title gives it in quadwords.
  if (dwords_log2 >= PackedRing::kPointerBits) {
    REXGPU_ERROR("null graphics: no ring at {:08X} of 2^{} quadwords, its submissions go unread",
                 address, size_log2);
    null_ring.store(0, std::memory_order_release);
    return;
  }
  // From 0, whatever the last ring's write pointer was: the title fills the first dwords of a new
  // ring without a store of 0.
  null_ring.store(PackedRing::Pack(physical, dwords_log2, 0), std::memory_order_release);
}

void GraphicsSystem::State::SubmitNullRing(u32 write_pointer) {
  u64 seen = null_ring.load(std::memory_order_acquire);
  if (seen == 0) {
    return;
  }
  PackedRing ring(seen);
  const u32 size = 1u << ring.size_log2;
  if (write_pointer >= size) {
    static log::OncePerKey<1> outside_once;
    REXGPU_WARN_ONCE(outside_once, 0,
                     "null graphics: write pointer {:X} outside the ring of {:X} dwords",
                     write_pointer, size);
    return;
  }
  do {
    const PackedRing now(seen);
    if (now.address != ring.address || now.size_log2 != ring.size_log2 ||
        now.pointer == write_pointer) {
      return;  // A ring that was replaced in between, or nothing new.
    }
    ring.pointer = now.pointer;  // Behind a store that came between.
  } while (!null_ring.compare_exchange_weak(
      seen, PackedRing::Pack(ring.address, ring.size_log2, write_pointer),
      std::memory_order_acq_rel, std::memory_order_acquire));
  if (IRingConsumer* consumer = ring_consumer.load(std::memory_order_seq_cst)) {
    consumer->OnSubmit({ring.address, size, ring.pointer, write_pointer});
  }
}

void GraphicsSystem::SetConsumer(IRingConsumer* consumer) {
  state_->ring_consumer.store(consumer, std::memory_order_seq_cst);
}

void GraphicsSystem::State::WriteNullRegister(u32 index, u32 value) {
  if (index >= null_registers.size()) {
    return;
  }
  null_registers[index].store(value, std::memory_order_relaxed);
  if (index != static_cast<u32>(xenos::Register::CP_RB_WPTR) || memory == nullptr) {
    return;
  }
  SubmitNullRing(value);  // Before the ring reads as free.
  const u32 writeback = null_writeback.load(std::memory_order_acquire);
  if (writeback != 0) {
    if (auto stored = memory->StoreRelease32(writeback & 0x1FFFFFFF, value); !stored) {
      static log::OncePerKey<1> write_back_failed_once;
      REXGPU_WARN_ONCE(write_back_failed_once, 0, "null graphics: write back to {:08X} failed, {}",
                       writeback & 0x1FFFFFFF, stored.error().message);
    }
  }
}

void GraphicsSystem::SetUIPump(MoveOnlyFunction<bool(std::chrono::milliseconds)> serve) {
  state_->serve_ui = std::move(serve);
}

Result<void> GraphicsSystem::Start(rex::gpu::IGraphicsDriver* graphics_driver) {
  Stop();
  State& state = *state_;
  state.driver = graphics_driver;
  if (graphics_driver == nullptr) {
    state.xenos = nullptr;
    return {};
  }
  state.xenos = graphics_driver->AsXenos();
  state.present_finished = false;
  state.present_thread = std::jthread([&state](const std::stop_token& stop) {
    state.PresentLoop(stop);
    state.present_finished = true;
  });
  return {};
}

void GraphicsSystem::Stop() {
  State& state = *state_;
  if (state.present_thread.joinable()) {
    state.present_thread.request_stop();
    while (!state.present_finished.load() && state.serve_ui &&
           state.serve_ui(std::chrono::milliseconds{2})) {}
    state.present_thread.join();
  }
  state.driver = nullptr;
  state.xenos = nullptr;
}

Result<void> GraphicsSystem::AttachTitle(const TitleInfo& info, IPhysicalMemory& memory,
                                         IPhysicalWriteWatch& watch, IGuestInterrupts& interrupts) {
  if (state_->driver == nullptr) {
    state_->title_info = info;
    state_->memory = &memory;
    if (!settings_.null_vblank.Get()) {
      REXGPU_INFO("no graphics driver: guest vblank interrupts off (gpu.null_vblank=false)");
      return {};
    }
    return state_->StartNullVblanks(interrupts, info.video_mode.refresh_rate);
  }
  return state_->driver->AttachTitle(info, memory, watch, interrupts);
}

void GraphicsSystem::DetachTitle() {
  if (state_->driver != nullptr) {
    state_->driver->DetachTitle();
  } else {
    state_->null_vblank_thread.Reset();
    state_->display_scan.Reset();
    state_->memory = nullptr;
    state_->null_ring.store(0, std::memory_order_release);
  }
}

Result<void> GraphicsSystem::State::StartNullVblanks(IGuestInterrupts& interrupts,
                                                     f64 refresh_rate_hz) {
  null_vblank_thread.Reset();
  const u64 frequency = Clock::GetGuestTickFrequency();
  const f64 nanoseconds_per_tick = 1e9 / static_cast<f64>(frequency);
  const f64 configured_rate = owner.settings_.vblank_rate.Get();
  const u64 first_interval = GetVblankIntervalTicks(configured_rate, refresh_rate_hz, frequency);
  REXGPU_INFO("no graphics driver: guest vblank interrupts at {:.2f} Hz (gpu.null_vblank, "
              "gpu.vblank_rate {})",
              static_cast<f64>(frequency) / static_cast<f64>(first_interval), configured_rate);
  auto thread = interrupts.StartHostThread(
      "Null VSync", [this, &interrupts, refresh_rate_hz, frequency,
                     nanoseconds_per_tick](const std::stop_token& stop) {
        constexpr std::chrono::milliseconds kLongestSleep{50};
        // A debug line every 10 s: delivered blanks per guest second, to check against the rate.
        const u64 report_ticks = frequency * 10;
        u64 last_frame_time = Clock::QueryGuestTickCount();
        u64 report_start = last_frame_time;
        u64 report_count = null_vblanks.load(std::memory_order_relaxed);
        u64 scheduled_interval = 0;
        bool refused = false;
        while (!stop.stop_requested()) {
          const u64 interval_ticks = GetVblankIntervalTicks(owner.settings_.vblank_rate.Get(),
                                                            refresh_rate_hz, frequency);
          ApplyVblankInterval(Clock::QueryGuestTickCount(), last_frame_time, scheduled_interval,
                              interval_ticks);
          DeliverVblanks(
              Clock::QueryGuestTickCount(), last_frame_time, interval_ticks, kMaxVblankCatchUp,
              [&] {
                null_vblanks.fetch_add(1, std::memory_order_relaxed);
                if (auto raised = interrupts.RaiseGraphicsInterrupt(0, 2); !raised && !refused) {
                  refused = true;
                  REXGPU_ERROR("Graphics interrupt refused, {}", raised.error().message);
                }
              },
              [&] { return !stop.stop_requested(); });
          display_scan.Publish(last_frame_time, interval_ticks);
          const u64 current_time = Clock::QueryGuestTickCount();
          if (current_time - report_start >= report_ticks) {
            const u64 count = null_vblanks.load(std::memory_order_relaxed);
            REXGPU_DEBUG("no graphics driver: {} guest vblanks in {:.2f} guest s ({:.2f} Hz), {} "
                         "total",
                         count - report_count,
                         static_cast<f64>(current_time - report_start) /
                             static_cast<f64>(frequency),
                         static_cast<f64>(count - report_count) * static_cast<f64>(frequency) /
                             static_cast<f64>(current_time - report_start),
                         count);
            report_start = current_time;
            report_count = count;
          }
          const u64 next_time = last_frame_time + interval_ticks;
          const u64 remaining_ticks = next_time > current_time ? next_time - current_time : 0;
          rex::platform::SleepFor(std::min<std::chrono::nanoseconds>(
              std::chrono::nanoseconds(
                  static_cast<i64>(static_cast<f64>(remaining_ticks) * nanoseconds_per_tick)),
              kLongestSleep));
        }
      });
  if (!thread) {
    return Err(ErrorCategory::kRuntime,
               std::format("Unable to start the null vblank thread, {}", thread.error().message));
  }
  null_vblank_thread = std::move(*thread);
  return {};
}

void GraphicsSystem::SetOverlayHook(MoveOnlyFunction<void(IOverlayRenderer&)> hook) {
  std::lock_guard lock(state_->hook_mutex);
  state_->overlay_hook = std::move(hook);
}

void GraphicsSystem::OnSurfaceResized(u32 width, u32 height) {
  std::lock_guard lock(state_->resize_mutex);
  state_->width = width;
  state_->height = height;
  state_->resize_pending = true;
}

void GraphicsSystem::OnNativeWindowChanged(const NativeWindow& window) {
  std::lock_guard lock(state_->resize_mutex);
  state_->window_pending = window;
}

void GraphicsSystem::InitializeRingBuffer(u32 address, u32 size_log2) {
  if (state_->xenos == nullptr) {
    if (state_->driver != nullptr) {
      state_->WarnNoXenos("VdInitializeRingBuffer");
    } else {
      state_->StartNullRing(address, size_log2);
    }
    return;
  }
  state_->xenos->InitializeRingBuffer(address, size_log2);
}

void GraphicsSystem::EnableReadPointerWriteBack(u32 address, u32 block_size_log2) {
  if (state_->xenos == nullptr) {
    if (state_->driver != nullptr) {
      state_->WarnNoXenos("VdEnableRingBufferRPtrWriteBack");
    } else {
      state_->null_writeback.store(address, std::memory_order_release);
    }
    return;
  }
  state_->xenos->EnableReadPointerWriteBack(address, block_size_log2);
}

u32 GraphicsSystem::GetRegisterCount() const {
  return static_cast<u32>(xenos::RegisterFile::kRegisterCount);
}

bool GraphicsSystem::ReadRegisterFile(u32 first, u32 count, u32* out) const {
  rex::gpu::IXenosGraphicsDriver* xenos = state_->xenos;
  if (xenos == nullptr || out == nullptr || first > xenos::RegisterFile::kRegisterCount ||
      count > xenos::RegisterFile::kRegisterCount - first) {
    return false;
  }
  xenos->DebugReadRegisters(first, count, out);
  return true;
}

u32 GraphicsSystem::ReadRegister(u32 index) {
  if (state_->xenos != nullptr) {
    return state_->xenos->ReadRegister(index);
  }
  return state_->driver == nullptr ? state_->ReadNullRegister(index) : 0;
}

void GraphicsSystem::WriteRegister(u32 index, u32 value) {
  if (state_->xenos != nullptr) {
    state_->xenos->WriteRegister(index, value);
  } else if (state_->driver == nullptr) {
    state_->WriteNullRegister(index, value);
  }
}

}  // namespace rex::gpu
