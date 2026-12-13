/**
 * @file        tests/unit/kernel/apu_test.cpp
 * @brief       kernel::APU client credits, guest frames, pause and the client limit
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <rex/apu/audio_driver.h>
#include <rex/apu/audio_system.h>
#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/driver_module.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_state.h>

#include "../kernel/kernel_fixture.h"
#include "pull_device.h"
#include "kernel/apu.h"
#include "kernel/xma/decoder.h"
#include "kernel/title_state.h"

using rex::kernel::X_STATUS;

namespace {

constexpr rex::u32 kFrameBytes = rex::apu::kAudioFrameSamples * sizeof(rex::f32);

struct CaptureData {
  std::mutex mutex;
  std::vector<std::vector<rex::f32>> blocks;

  std::vector<std::vector<rex::f32>> Take() {
    std::lock_guard lock(mutex);
    return std::exchange(blocks, {});
  }
};

CaptureData g_capture;

class CaptureDriver final : public rex::apu::IAudioDriver {
 public:
  std::string_view GetName() const override { return "capture"; }
  rex::Result<void> Initialize(rex::IDriverContext&) override { return {}; }
  void Shutdown() override {}
  rex::Result<rex::u32> OpenDevice(rex::u32 channels, rex::apu::AudioFill fill) override {
    device_.Open(std::move(fill), channels, [](std::span<const rex::f32> samples) {
      std::lock_guard lock(g_capture.mutex);
      g_capture.blocks.emplace_back(samples.begin(), samples.end());
    });
    return channels;
  }
  void CloseDevice() override { device_.Close(); }
  bool IsDeviceLost() const override { return false; }

 private:
  rex::test::PullDevice device_;
};

std::unique_ptr<rex::IDriver> CreateCapture() {
  return std::make_unique<CaptureDriver>();
}

class CaptureProvider final : public rex::IModule, public rex::IDriverModule {
 public:
  REX_MODULE_SERVES(rex::IDriverModule)

  std::string_view GetName() const override { return "capture"; }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override { return {}; }
  void Disconnect() override {}
  rex::Result<void> Init() override { return {}; }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    return rex::FindModuleInterface<rex::IDriverModule>(*this, name, version);
  }
  std::span<const rex::DriverRegistration> GetDrivers() const override { return kDrivers; }

 private:
  static constexpr std::array<rex::DriverRegistration, 1> kDrivers = {
      rex::DriverRegistration{rex::DriverType::kAudio, "capture", {}, &CreateCapture}};
};

bool WaitFor(const std::function<bool()>& condition, int milliseconds = 3000) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  while (std::chrono::steady_clock::now() < end) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return condition();
}

rex::u32 AllocateFrame(rex::kernel::TitleRuntime& runtime) {
  return StateOf(runtime).GetAddressSpace()->SystemHeapAlloc(kFrameBytes);
}

}  // namespace

REX_TEST_CASE("APU gives a client its queue depth in credits", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  auto client = apu.RegisterClient(0, 0);
  REQUIRE(client);
  CHECK(apu.CountCredits(*client) == audio->GetSettings().max_queued_frames.Get());
  CHECK(audio->GetStats().open_streams == 1);
  apu.UnregisterClient(*client);
  CHECK(audio->GetStats().open_streams == 0);
  CHECK(apu.CountCredits(*client) == 0);
  apu.Shutdown();
}

REX_TEST_CASE("APU gets 1 credit back per played frame", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  auto client = apu.RegisterClient(0, 0);
  REQUIRE(client);
  const rex::u32 full = audio->GetSettings().max_queued_frames.Get();
  REQUIRE(apu.TakeCredit(*client));
  REQUIRE(apu.TakeCredit(*client));
  CHECK(apu.CountCredits(*client) == full - 2);
  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  apu.SubmitFrame(*client, frame);
  apu.SubmitFrame(*client, frame);
  CHECK(WaitFor([&] { return apu.CountCredits(*client) == full; }));
  apu.Shutdown();
}

REX_TEST_CASE("guest frame reaches the mix in host order", "[kernel]") {
  CaptureProvider provider;
  g_capture.Take();
  rex::test::KernelFixture fixture({}, {&provider}, "capture");
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  auto client = apu.RegisterClient(0, 0);
  REQUIRE(client);
  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  auto* bytes = StateOf(fixture.GetRuntime()).GetAddressSpace()->TranslateVirtual<rex::u8*>(frame);
  std::memset(bytes, 0, kFrameBytes);
  bytes[0] = 0x3F;
  apu.SubmitFrame(*client, frame);
  bool found = false;
  CHECK(WaitFor([&] {
    for (const auto& block : g_capture.Take()) {
      if (block.size() >= 6 && block[0] > 0.49f && block[0] < 0.51f) {
        found = true;
      }
    }
    return found;
  }));
  apu.Shutdown();
}

REX_TEST_CASE("a silenced client fades its next frame out and then plays silence", "[kernel]") {
  CaptureProvider provider;
  g_capture.Take();
  rex::test::KernelFixture fixture({}, {&provider}, "capture");
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  const rex::u32 channels = audio->GetOutputChannels();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  auto client = apu.RegisterClient(0, 0);
  REQUIRE(client);
  const rex::u32 full = audio->GetSettings().max_queued_frames.Get();
  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  auto* samples =
      StateOf(fixture.GetRuntime()).GetAddressSpace()->TranslateVirtual<rex::be_f32*>(frame);
  for (rex::u32 i = 0; i < rex::apu::kAudioFrameSamples; ++i) {
    samples[i] = i < rex::apu::kAudioChannelSamples ? 0.5f : 0.0f;
  }

  apu.Silence();
  CHECK(apu.IsSilenced());
  constexpr rex::u32 kFrames = 4;
  for (rex::u32 i = 0; i < kFrames; ++i) {
    REQUIRE(apu.TakeCredit(*client));
    apu.SubmitFrame(*client, frame);
  }
  CHECK(WaitFor([&] { return apu.CountCredits(*client) == full; }));

  std::vector<rex::f32> front_left;
  const auto played_after_fade = [&front_left] {
    const auto first =
        std::ranges::find_if(front_left, [](rex::f32 sample) { return sample != 0.0f; });
    return first != front_left.end() && static_cast<size_t>(front_left.end() - first) >=
                                            size_t{kFrames} * rex::apu::kAudioChannelSamples;
  };
  CHECK(WaitFor([&] {
    for (const auto& block : g_capture.Take()) {
      for (size_t i = 0; i < block.size(); i += channels) {
        front_left.push_back(block[i]);
      }
    }
    return played_after_fade();
  }));
  apu.Shutdown();

  const auto first =
      std::ranges::find_if(front_left, [](rex::f32 sample) { return sample != 0.0f; });
  REQUIRE(first != front_left.end());
  const auto last =
      std::ranges::find_if(front_left.rbegin(), front_left.rend(), [](rex::f32 sample) {
        return sample != 0.0f;
      }).base();
  CHECK(*first > 0.49f);
  CHECK(static_cast<size_t>(last - first) <= rex::apu::kAudioChannelSamples);
  CHECK(std::is_sorted(first, last, std::greater<>{}));
}

REX_TEST_CASE("a frame for an unknown client is ignored", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  apu.SubmitFrame(7, AllocateFrame(fixture.GetRuntime()));
  CHECK(audio->GetStats().queued_frames == 0);
  apu.Shutdown();
}

REX_TEST_CASE("APU refuses a 9th client with X_STATUS_NO_MEMORY", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  for (rex::u32 i = 0; i < rex::kernel::APU::kMaxClients; ++i) {
    REQUIRE(apu.RegisterClient(0, 0));
  }
  auto ninth = apu.RegisterClient(0, 0);
  REQUIRE_FALSE(ninth);
  CHECK(rex::kernel::ToXStatus(ninth.error()) == rex::kernel::X_STATUS_NO_MEMORY);
  CHECK(audio->GetStats().open_streams == rex::kernel::APU::kMaxClients);
  apu.Shutdown();
}

REX_TEST_CASE("APU pause is idempotent and resume restores it", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  apu.SetPaused(true);
  apu.SetPaused(true);
  CHECK(apu.IsPaused());
  CHECK(apu.GetXMADecoder().IsPaused());
  apu.SetPaused(false);
  CHECK_FALSE(apu.IsPaused());
  CHECK_FALSE(apu.GetXMADecoder().IsPaused());
  apu.Shutdown();
}

REX_TEST_CASE("APU shutdown releases a paused worker", "[kernel]") {
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  apu.SetPaused(true);
  const auto start = std::chrono::steady_clock::now();
  apu.Shutdown();
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
  CHECK_FALSE(apu.IsPaused());
}

namespace {

std::atomic<rex::u32> g_callback_event{0};
std::atomic<bool> g_in_callback{false};

void WaitingClientCallback(PPCContext& ctx, rex::u8* base) {
  g_in_callback.store(true);
  rex::test::Caller caller(ctx, base, *rex::kernel::ThreadState::Get()->GetRuntime());
  caller.Kernel("NtWaitForSingleObjectEx", {g_callback_event.load(), 1, 0, 0});
}

}  // namespace

REX_TEST_CASE("APU shutdown stops a worker blocked in its title callback", "[kernel][shutdown]") {
  rex::test::KernelFixture fixture;
  g_in_callback.store(false);
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    const rex::u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    g_callback_event.store(c.Load32(handle_ptr));
  });
  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&WaitingClientCallback, 0);
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  REQUIRE(apu.RegisterClient(callback, 0));
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!g_in_callback.load() && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(g_in_callback.load());
  const auto start = std::chrono::steady_clock::now();
  apu.Shutdown();
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
}

REX_TEST_CASE("APU shutdown releases an unregister waiting on a stopped callback",
              "[kernel][shutdown]") {
  rex::test::KernelFixture fixture;
  g_in_callback.store(false);
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    const rex::u32 handle_ptr = c.Alloc(4);
    CHECKED_ELSE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0) {
      FAIL_CHECK("the check above failed");
      return;
    }
    g_callback_event.store(c.Load32(handle_ptr));
  });
  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&WaitingClientCallback, 0);
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  auto client = apu.RegisterClient(callback, 0);
  REQUIRE(client);
  REQUIRE(WaitFor([&] { return g_in_callback.load(); }));
  std::atomic<bool> returned{false};
  std::thread unregister([&] {
    apu.UnregisterClient(*client);
    returned = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  // The callback ends by the stop, and that alone must wake the unregister: Shutdown, which
  // frees the clients and notifies too, comes after.
  apu.StopWorkerForTests();
  CHECK(WaitFor([&] { return returned.load(); }, 5000));
  apu.Shutdown();
  unregister.join();
}

TEST_CASE("Render callback pacer spaces a burst of credits by about a frame", "[kernel][apu]") {
  using rex::kernel::RenderCallbackPacer;
  using Clock = RenderCallbackPacer::Clock;
  RenderCallbackPacer pacer;
  const auto t0 = Clock::now();
  // A device pull hands over 4 credits at t0; the calls run at t0, +4.8, +9.6, +14.4 ms.
  auto at = t0;
  for (int i = 0; i < 4; ++i) {
    at = pacer.Due(t0);
    if (i > 0) {
      CHECK(at - t0 >= RenderCallbackPacer::kSpacing * i);
    }
    pacer.OnCall(at);
  }
  CHECK(RenderCallbackPacer::kSpacing == std::chrono::microseconds(4800));
  // A call that comes late runs at once.
  const auto late = at + std::chrono::milliseconds(20);
  CHECK(pacer.Due(late) == late);
}

namespace {

std::mutex g_call_mutex;
std::vector<std::chrono::steady_clock::time_point> g_call_times;

void TimedClientCallback(PPCContext&, rex::u8*) {
  std::lock_guard lock(g_call_mutex);
  g_call_times.push_back(std::chrono::steady_clock::now());
}

std::vector<std::chrono::steady_clock::duration> CallGapsForBurst(bool pace) {
  {
    std::lock_guard lock(g_call_mutex);
    g_call_times.clear();
  }
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  REQUIRE(audio->GetSettings().pace_render_callbacks.Set(pace));
  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&TimedClientCallback, 0);
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  // Registration gives the client its whole queue of credits at once, like a device pull.
  REQUIRE(apu.RegisterClient(callback, 0));
  const rex::u32 full = audio->GetSettings().max_queued_frames.Get();
  REQUIRE(WaitFor([&] {
    std::lock_guard lock(g_call_mutex);
    return g_call_times.size() >= full;
  }));
  apu.Shutdown();
  std::lock_guard lock(g_call_mutex);
  std::vector<std::chrono::steady_clock::duration> gaps;
  for (size_t i = 1; i < full; ++i) {
    gaps.push_back(g_call_times[i] - g_call_times[i - 1]);
  }
  return gaps;
}

}  // namespace

REX_TEST_CASE("APU calls a render client about once per frame, not in bursts", "[kernel][apu]") {
  // The callback never submits, so the only credits are the registration burst.
  const auto paced = CallGapsForBurst(true);
  for (const auto gap : paced) {
    CHECK(gap >= std::chrono::microseconds(4500));
  }
  // apu.pace_render_callbacks=false: the burst runs back to back.
  const auto burst = CallGapsForBurst(false);
  auto total = std::chrono::steady_clock::duration::zero();
  for (const auto gap : burst) {
    total += gap;
  }
  CHECK(total < rex::kernel::RenderCallbackPacer::kSpacing * burst.size() / 2);
}

namespace {

std::vector<int> g_call_clients;

void FirstClientCallback(PPCContext&, rex::u8*) {
  std::lock_guard lock(g_call_mutex);
  g_call_clients.push_back(0);
}

void SecondClientCallback(PPCContext&, rex::u8*) {
  std::lock_guard lock(g_call_mutex);
  g_call_clients.push_back(1);
}

}  // namespace

REX_TEST_CASE("APU paces each render client without holding up the others", "[kernel][apu]") {
  // Two clients get their whole queue of credits at registration. Each must still be called about
  // once per frame, side by side: the worker used to sleep out one client's spacing in place, so
  // the second client was called only once the first had no credit left (about half its rate
  // in play, and a title whose mixer advances once per call played at half speed).
  {
    std::lock_guard lock(g_call_mutex);
    g_call_clients.clear();
  }
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  REQUIRE(audio->GetSettings().pace_render_callbacks.Set(true));
  auto* dispatcher = StateOf(fixture.GetRuntime()).GetFunctionDispatcher();
  const rex::u32 first = dispatcher->AllocateThunk(&FirstClientCallback, 0);
  const rex::u32 second = dispatcher->AllocateThunk(&SecondClientCallback, 0);
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  // Register both while the worker is parked, so neither client is called before the other
  // exists, however slowly this test thread runs.
  apu.SetPaused(true);
  REQUIRE(apu.RegisterClient(first, 0));
  REQUIRE(apu.RegisterClient(second, 0));
  apu.SetPaused(false);
  const size_t full = audio->GetSettings().max_queued_frames.Get();
  REQUIRE(WaitFor([&] {
    std::lock_guard lock(g_call_mutex);
    return g_call_clients.size() >= 2 * full;
  }));
  apu.Shutdown();
  std::lock_guard lock(g_call_mutex);
  // Calls of the second client made before the first client's last call: about full - 1 when
  // they alternate, 0 when one client's burst runs out before the other is served.
  size_t last_first = 0;
  for (size_t i = 0; i < g_call_clients.size(); ++i) {
    if (g_call_clients[i] == 0) {
      last_first = i;
    }
  }
  const auto interleaved = std::count(g_call_clients.begin(),
                                      g_call_clients.begin() + static_cast<long>(last_first), 1);
  CHECK(interleaved >= static_cast<long>(full / 2));
}

namespace {

std::atomic<bool> g_block_entered{false};
std::atomic<bool> g_block_release{false};
std::atomic<bool> g_block_done{false};
std::atomic<bool> g_unregister_inside{false};
rex::kernel::APU* g_apu = nullptr;
std::atomic<rex::u32> g_own_index{0};

void BlockingClientCallback(PPCContext&, rex::u8*) {
  g_block_entered = true;
  while (!g_block_release) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  g_block_done = true;
}

void SelfUnregisteringCallback(PPCContext&, rex::u8*) {
  if (!g_unregister_inside.exchange(true)) {
    g_apu->UnregisterClient(g_own_index);
  }
}

void NoopCallback(PPCContext&, rex::u8*) {}

}  // namespace

REX_TEST_CASE("APU unregister waits for a render callback that is running", "[kernel][apu]") {
  // The callback's argument is freed by the unregister: it must not happen under the callback.
  g_block_entered = false;
  g_block_release = false;
  g_block_done = false;
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&BlockingClientCallback, 0);
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  auto client = apu.RegisterClient(callback, 0);
  REQUIRE(client);
  REQUIRE(WaitFor([&] { return g_block_entered.load(); }));
  std::atomic<bool> returned{false};
  std::thread unregister([&] {
    apu.UnregisterClient(*client);
    returned = true;
    CHECK(g_block_done.load());
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK_FALSE(returned.load());
  g_block_release = true;
  unregister.join();
  CHECK(returned.load());
  apu.Shutdown();
}

REX_TEST_CASE("APU render callback may unregister its own client", "[kernel][apu]") {
  g_unregister_inside = false;
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  auto* dispatcher = StateOf(fixture.GetRuntime()).GetFunctionDispatcher();
  const rex::u32 callback = dispatcher->AllocateThunk(&SelfUnregisteringCallback, 0);
  const rex::u32 other = dispatcher->AllocateThunk(&NoopCallback, 0);
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  g_apu = &apu;
  REQUIRE(apu.Setup());
  apu.SetPaused(true);
  auto client = apu.RegisterClient(callback, 0);
  REQUIRE(client);
  g_own_index = *client;
  apu.SetPaused(false);
  REQUIRE(WaitFor([&] { return g_unregister_inside.load(); }));
  // No deadlock, and the slot is free again once the callback has returned.
  CHECK(WaitFor([&] {
    auto next = apu.RegisterClient(other, 0);
    if (next && *next == *client) {
      return true;
    }
    if (next) {
      apu.UnregisterClient(*next);
    }
    return false;
  }));
  apu.Shutdown();
  g_apu = nullptr;
}

namespace {

std::atomic<int> g_counted_calls{0};
std::atomic<rex::u32> g_late_frame{0};
std::atomic<bool> g_late_submit{false};

void CountingCallback(PPCContext&, rex::u8*) {
  ++g_counted_calls;
}

void SubmittingAfterReleaseCallback(PPCContext&, rex::u8*) {
  g_block_entered = true;
  while (!g_block_release) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (!g_late_submit.exchange(true)) {
    g_apu->SubmitFrame(g_own_index, g_late_frame);
  }
}

}  // namespace

REX_TEST_CASE("APU gives a client registered while the worker waits every credit",
              "[kernel][apu]") {
  g_counted_calls = 0;
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&CountingCallback, 0);
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  // The worker is already waiting when the client registers.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  REQUIRE(apu.RegisterClient(callback, 0));
  const int full = static_cast<int>(audio->GetSettings().max_queued_frames.Get());
  CHECK(WaitFor([&] { return g_counted_calls.load() >= full; }));
  apu.Shutdown();
}

REX_TEST_CASE("APU ignores a frame of a client that is closing", "[kernel][apu]") {
  CaptureProvider provider;
  g_capture.Take();
  g_block_entered = false;
  g_block_release = false;
  g_late_submit = false;
  rex::test::KernelFixture fixture({}, {&provider}, "capture");
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  const rex::u32 callback = StateOf(fixture.GetRuntime())
                                .GetFunctionDispatcher()
                                ->AllocateThunk(&SubmittingAfterReleaseCallback, 0);
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  g_apu = &apu;
  REQUIRE(apu.Setup());
  const rex::u32 frame = AllocateFrame(fixture.GetRuntime());
  auto* bytes = StateOf(fixture.GetRuntime()).GetAddressSpace()->TranslateVirtual<rex::u8*>(frame);
  std::memset(bytes, 0, kFrameBytes);
  bytes[0] = 0x3F;
  g_late_frame = frame;
  auto client = apu.RegisterClient(callback, 0);
  REQUIRE(client);
  g_own_index = *client;
  REQUIRE(WaitFor([&] { return g_block_entered.load(); }));
  std::thread unregister([&] { apu.UnregisterClient(*client); });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  // The closed stream id is free again: the next client may get it.
  auto next = apu.RegisterClient(0, 0);
  REQUIRE(next);
  g_block_release = true;
  unregister.join();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  bool leaked = false;
  for (const auto& block : g_capture.Take()) {
    if (block.size() >= 6 && block[0] > 0.49f && block[0] < 0.51f) {
      leaked = true;
    }
  }
  CHECK_FALSE(leaked);
  apu.Shutdown();
  g_apu = nullptr;
}

REX_TEST_CASE("APU gives a client registered into a just closed slot every credit",
              "[kernel][apu]") {
  g_counted_calls = 0;
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  auto* dispatcher = StateOf(fixture.GetRuntime()).GetFunctionDispatcher();
  const rex::u32 other = dispatcher->AllocateThunk(&NoopCallback, 0);
  const rex::u32 counting = dispatcher->AllocateThunk(&CountingCallback, 0);
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  auto first = apu.RegisterClient(other, 0);
  REQUIRE(first);
  // The worker is waiting again when the slot is closed and taken by a new client.
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  apu.UnregisterClient(*first);
  auto second = apu.RegisterClient(counting, 0);
  REQUIRE(second);
  REQUIRE(*second == *first);
  const int full = static_cast<int>(audio->GetSettings().max_queued_frames.Get());
  CHECK(WaitFor([&] { return g_counted_calls.load() >= full; }));
  apu.Shutdown();
}

namespace {

std::string g_hook_order;
std::thread::id g_hook_thread;
std::thread::id g_render_thread;
std::atomic<int> g_hook_guest_calls{0};

void HookOrderRender(PPCContext&, rex::u8*) {
  std::lock_guard lock(g_call_mutex);
  g_render_thread = std::this_thread::get_id();
  g_hook_order += 'r';
}

void HookGuestFunction(PPCContext& ctx, rex::u8*) {
  // The hook's arguments arrive in r3 and r4.
  if (ctx.r3.u32 == 7 && ctx.r4.u32 == 9) {
    g_hook_guest_calls.fetch_add(1);
  }
}

}  // namespace

REX_TEST_CASE("APU runs the frame hook on the worker right before each render callback",
              "[kernel][apu]") {
  {
    std::lock_guard lock(g_call_mutex);
    g_hook_order.clear();
  }
  g_hook_guest_calls.store(0);
  rex::test::KernelFixture fixture;
  rex::apu::IAudioSystem* audio = &fixture.GetAudio();
  auto* dispatcher = StateOf(fixture.GetRuntime()).GetFunctionDispatcher();
  const rex::u32 render = dispatcher->AllocateThunk(&HookOrderRender, 0);
  const rex::u32 guest = dispatcher->AllocateThunk(&HookGuestFunction, 0);
  rex::kernel::APU apu(fixture.GetRuntime(), audio);
  REQUIRE(apu.Setup());
  std::atomic<rex::u32> hook_client{99};
  apu.SetFrameHook([&](rex::kernel::IGuestCaller& caller, rex::u32 client) {
    {
      std::lock_guard lock(g_call_mutex);
      g_hook_thread = std::this_thread::get_id();
      g_hook_order += 'h';
    }
    hook_client.store(client);
    const rex::u64 args[] = {7, 9};
    caller.Call(guest, args);
  });
  auto client = apu.RegisterClient(render, 0);
  REQUIRE(client);
  const rex::u32 full = audio->GetSettings().max_queued_frames.Get();
  REQUIRE(WaitFor([&] {
    std::lock_guard lock(g_call_mutex);
    return g_hook_order.size() >= full * 2;
  }));
  {
    std::lock_guard lock(g_call_mutex);
    // Every render call has the hook right before it, on the same thread.
    for (size_t i = 0; i + 1 < g_hook_order.size(); i += 2) {
      REQUIRE(g_hook_order.substr(i, 2) == "hr");
    }
    CHECK(g_hook_thread == g_render_thread);
  }
  CHECK(hook_client.load() == *client);
  CHECK(g_hook_guest_calls.load() >= static_cast<int>(full) - 1);
  // A removed hook runs no more.
  apu.SetFrameHook(nullptr);
  apu.Shutdown();
  std::lock_guard lock(g_call_mutex);
  CHECK(g_hook_order.find("hh") == std::string::npos);
}
