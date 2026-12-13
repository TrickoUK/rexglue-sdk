/**
 * @file        tests/unit/kernel/xmp_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <rex/kernel/function_dispatcher.h>

#include "kernel/apu.h"
#include "kernel/title_state.h"
#include "xam/app/xam_apps.h"
#include "xam/app/xmp_decoder.h"
#include "xam/xam_state.h"

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

u32 PlayEmptyPlaylist(Caller& c, rex::xam::apps::XMPApp& app) {
  const u32 handle = c.Alloc(4);
  REQUIRE(app.XMPCreateTitlePlaylist(0, 0, 0, u"", 0, 0, handle) == rex::kernel::X_E_SUCCESS);
  REQUIRE(app.XMPPlayTitlePlaylist(c.Load32(handle), 0) == rex::kernel::X_E_SUCCESS);
  return c.Load32(handle);
}

}  // namespace

REX_TEST_CASE("xmp: next and previous on an empty playlist find no song", "[kernel][xmp]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle());
    PlayEmptyPlaylist(c, app);
    CHECK(app.XMPNext() == rex::kernel::X_E_NOTFOUND);
    CHECK(app.XMPPrevious() == rex::kernel::X_E_NOTFOUND);
  });
}

REX_TEST_CASE("xmp: song info on an empty playlist fails", "[kernel][xmp]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle());
    PlayEmptyPlaylist(c, app);
    const u32 args = c.Alloc(12);
    c.Store32(args, 2);
    c.Store32(args + 4, 0);
    c.Store32(args + 8, c.Alloc(0x400));
    CHECK(app.DispatchMessageSync(0x0007000E, args, 12) == rex::kernel::X_E_FAIL);
  });
}

REX_TEST_CASE("xmp: the playback controller query reports controller 0 unlocked", "[kernel][xmp]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle());
    const u32 args = c.Alloc(12);
    c.Store32(args, 2);
    const u32 controller = c.Alloc(4);
    const u32 locked = c.Alloc(4);
    c.Store32(controller, 0xFFFFFFFF);
    c.Store32(locked, 0xFFFFFFFF);
    c.Store32(args + 4, controller);
    c.Store32(args + 8, locked);
    CHECK(app.DispatchMessageSync(0x0007001B, args, 12) == rex::kernel::X_E_SUCCESS);
    CHECK(c.Load32(controller) == 0);
    CHECK(c.Load32(locked) == 0);
  });
}

namespace {

/** Stores a big-endian UTF-16 string of ASCII text and returns its guest address. */
u32 AllocWideString(Caller& c, std::string_view text) {
  const u32 address = c.Alloc(static_cast<u32>(text.size() * 2 + 4));
  for (size_t i = 0; i < text.size(); i += 2) {
    const u32 high = static_cast<u8>(text[i]);
    const u32 low = i + 1 < text.size() ? static_cast<u8>(text[i + 1]) : 0;
    c.Store32(address + static_cast<u32>(i * 2), (high << 16) | low);
  }
  return address;
}

/** Creates a playlist of one song through message 0x0007000D and returns the storage address. */
u32 CreateOneSongPlaylist(Caller& c, rex::xam::apps::XMPApp& app, std::string_view name) {
  const u32 song = c.Alloc(36);
  c.Store32(song + 0, AllocWideString(c, "game:\\music\\song.wma"));
  c.Store32(song + 4, AllocWideString(c, name));
  const u32 storage = c.Alloc(4 + 128);
  const u32 handles = c.Alloc(4);
  const u32 args = c.Alloc(36);
  c.Store32(args + 0, 2);
  c.Store32(args + 4, storage);
  c.Store32(args + 8, 4 + 128);
  c.Store32(args + 12, song);
  c.Store32(args + 16, 1);
  c.Store32(args + 20, 0);
  c.Store32(args + 24, 0);
  c.Store32(args + 28, handles);
  c.Store32(args + 32, c.Alloc(4));
  REQUIRE(app.DispatchMessageSync(0x0007000D, args, 36) == rex::kernel::X_E_SUCCESS);
  return storage;
}

u32 QueryStatus(Caller& c, rex::xam::apps::XMPApp& app) {
  const u32 args = c.Alloc(8);
  const u32 state = c.Alloc(4);
  c.Store32(args, 2);
  c.Store32(args + 4, state);
  REQUIRE(app.DispatchMessageSync(0x00070009, args, 8) == rex::kernel::X_E_SUCCESS);
  return c.Load32(state);
}

rex::xam::apps::XMPPlayer::Config NoDecoding() {
  rex::xam::apps::XMPPlayer::Config config;
  config.decode = false;
  return config;
}

}  // namespace

REX_TEST_CASE("xmp: a title that takes playback control plays its playlist", "[kernel][xmp]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle(), NoDecoding());
    // XMPSetPlaybackController(client 2, controller 0, lock word 0), as titles call it before
    // they play: the title takes control.
    const u32 controller = c.Alloc(12);
    c.Store32(controller, 2);
    c.Store32(controller + 4, 0);
    c.Store32(controller + 8, 0);
    CHECK(app.DispatchMessageSync(0x0007001A, controller, 12) == rex::kernel::X_E_SUCCESS);

    const u32 storage = CreateOneSongPlaylist(c, app, "A made-up song");
    const u32 play = c.Alloc(12);
    c.Store32(play, 2);
    c.Store32(play + 4, storage);
    c.Store32(play + 8, 0);
    CHECK(app.DispatchMessageSync(0x00070002, play, 12) == rex::kernel::X_E_SUCCESS);
    CHECK(QueryStatus(c, app) == 1);

    // Pause (0x05), continue (0x03) and stop (0x04) through the messages.
    const u32 client = c.Alloc(8);
    c.Store32(client, 2);
    CHECK(app.DispatchMessageSync(0x00070005, client, 4) == rex::kernel::X_E_SUCCESS);
    CHECK(QueryStatus(c, app) == 2);
    CHECK(app.DispatchMessageSync(0x00070003, client, 4) == rex::kernel::X_E_SUCCESS);
    CHECK(QueryStatus(c, app) == 1);
    CHECK(app.DispatchMessageSync(0x00070004, client, 8) == rex::kernel::X_E_SUCCESS);
    CHECK(QueryStatus(c, app) == 0);
  });
}

REX_TEST_CASE("xmp: the playback controller query reports what the title set", "[kernel][xmp]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle(), NoDecoding());
    const u32 set = c.Alloc(12);
    c.Store32(set, 2);
    c.Store32(set + 4, 0);
    c.Store32(set + 8, 1);
    CHECK(app.DispatchMessageSync(0x0007001A, set, 12) == rex::kernel::X_E_SUCCESS);
    const u32 args = c.Alloc(12);
    const u32 controller = c.Alloc(4);
    const u32 locked = c.Alloc(4);
    c.Store32(args, 2);
    c.Store32(args + 4, controller);
    c.Store32(args + 8, locked);
    CHECK(app.DispatchMessageSync(0x0007001B, args, 12) == rex::kernel::X_E_SUCCESS);
    CHECK(c.Load32(controller) == 0);
    CHECK(c.Load32(locked) == 1);
  });
}

REX_TEST_CASE("xmp: the current song info cuts long names to fit", "[kernel][xmp]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle(), NoDecoding());
    const std::string long_name(60, 'x');
    const u32 storage = CreateOneSongPlaylist(c, app, long_name);
    const u32 play = c.Alloc(12);
    c.Store32(play, 2);
    c.Store32(play + 4, storage);
    CHECK(app.DispatchMessageSync(0x00070002, play, 12) == rex::kernel::X_E_SUCCESS);
    const u32 info = c.Alloc(0x400);
    for (u32 i = 0; i < 0x400; i += 4) {
      c.Store32(info + i, 0xA5A5A5A5);
    }
    const u32 args = c.Alloc(12);
    c.Store32(args, 2);
    c.Store32(args + 4, 0);
    c.Store32(args + 8, info);
    CHECK(app.DispatchMessageSync(0x0007000E, args, 12) == rex::kernel::X_E_SUCCESS);
    constexpr u32 kName = 4 + 572;
    CHECK(c.Load32(info + kName) == ((u32{'x'} << 16) | 'x'));
    // 39 characters and a terminator.
    CHECK(c.Load32(info + kName + 76) == (u32{'x'} << 16));
    // The artist field after it is empty, not overwritten by the name.
    CHECK(c.Load32(info + kName + 80) == 0);
    // Nothing is written past the structure.
    CHECK(c.Load32(info + 0x3E0) == 0xA5A5A5A5);
  });
}

namespace {

/** A made-up song: 0.25 on the left and -0.5 on the right for `frames` frames at 48 kHz. */
class ConstantDecoder final : public rex::xam::apps::ISongDecoder {
 public:
  explicit ConstantDecoder(u64 frames) : frames_(frames) {}
  u32 GetSampleRate() const override { return 48000; }
  u32 GetSourceChannels() const override { return 2; }
  const std::string& GetDescription() const override { return name_; }
  bool DecodeMore(std::vector<rex::f32>& stereo) override {
    if (done_ >= frames_) {
      return false;
    }
    const u64 count = std::min<u64>(1000, frames_ - done_);
    for (u64 i = 0; i < count; ++i) {
      stereo.push_back(0.25f);
      stereo.push_back(-0.5f);
    }
    done_ += count;
    return true;
  }

 private:
  u64 frames_;
  u64 done_ = 0;
  std::string name_ = "constant";
};

/** Keeps the largest sample the music stream got and the frame count. */
struct StreamLevel {
  std::mutex mutex;
  u64 frames = 0;
  rex::f32 peak = 0.0f;
};

class LevelOutput final : public rex::xam::apps::IMusicOutput {
 public:
  explicit LevelOutput(std::shared_ptr<StreamLevel> level) : level_(std::move(level)) {}
  rex::Result<void> Open(rex::MoveOnlyFunction<void()> on_frame_played) override {
    played_ = std::move(on_frame_played);
    return rex::Ok();
  }
  void Close() override { played_ = nullptr; }
  rex::Result<void> Submit(std::span<const rex::f32, rex::apu::kAudioFrameSamples> frame) override {
    {
      std::lock_guard lock(level_->mutex);
      ++level_->frames;
      for (rex::f32 v : frame) {
        level_->peak = std::max(level_->peak, std::abs(v));
      }
    }
    // Paced like a device: about one frame per 5 ms.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (played_) {
      played_();
    }
    return rex::Ok();
  }
  u32 GetQueueDepth() const override { return 2; }

 private:
  std::shared_ptr<StreamLevel> level_;
  rex::MoveOnlyFunction<void()> played_;
};

/** What the title's capture callback and render client saw. */
struct CaptureSeen {
  std::mutex mutex;
  u64 calls = 0;
  u32 buffer = 0;
  u32 context = 0;
  u32 title_renders = 0;
  bool samples_right = true;
  std::thread::id thread;
  bool on_client_thread = true;
  /** 'c' for a capture callback, 'r' for a render callback, in call order. */
  std::string order;
  rex::kernel::APU* apu = nullptr;
  u32 client = 0;
  u32 frame = 0;
};
CaptureSeen* g_capture_seen = nullptr;

/** Stands in for a title's XMPCaptureOutput callback(buffer, context, title_renders). */
void CaptureCallback(PPCContext& ctx, u8* base) {
  CaptureSeen& seen = *g_capture_seen;
  const u32 buffer = ctx.r3.u32;
  bool right = true;
  for (u32 i = 0; i < rex::xam::apps::XMPPlayer::kCaptureFrameSamples; i += 2) {
    const auto* sample = reinterpret_cast<const rex::be_f32*>(base + buffer + i * 4);
    right = right && static_cast<rex::f32>(sample[0]) == 0.25f &&
            static_cast<rex::f32>(sample[1]) == -0.5f;
  }
  std::lock_guard lock(seen.mutex);
  seen.on_client_thread = seen.on_client_thread && seen.thread == std::this_thread::get_id();
  ++seen.calls;
  seen.buffer = buffer;
  seen.context = ctx.r4.u32;
  seen.title_renders = ctx.r5.u32;
  seen.order += 'c';
  // The last frame of the song is padded with silence; every other frame holds the song.
  if (seen.calls < 20) {
    seen.samples_right = seen.samples_right && right;
  }
}

/** Stands in for the title's audio render callback: submits a silent frame. */
void RenderCallback(PPCContext&, u8*) {
  CaptureSeen& seen = *g_capture_seen;
  {
    std::lock_guard lock(seen.mutex);
    seen.thread = std::this_thread::get_id();
    seen.order += 'r';
  }
  seen.apu->SubmitFrame(seen.client, seen.frame);
}

/** The title audio of a test APU. */
class TitleAudio final : public rex::kernel::ITitleAudio {
 public:
  explicit TitleAudio(rex::kernel::APU& apu) : apu_(apu) {}
  void SetFrameHook(rex::kernel::AudioFrameHook hook) override { apu_.SetFrameHook(std::move(hook)); }

 private:
  rex::kernel::APU& apu_;
};

/** Plays ConstantDecoder songs of 0.5 s into a LevelOutput. */
rex::xam::apps::XMPPlayer::Config ConstantSongs(std::shared_ptr<StreamLevel> level) {
  rex::xam::apps::XMPPlayer::Config config;
  config.loader = [](std::string_view) -> rex::Result<std::vector<u8>> {
    return std::vector<u8>(4, 0);
  };
  config.open_decoder = [](std::vector<u8>) {
    return rex::Result<std::unique_ptr<rex::xam::apps::ISongDecoder>>(
        std::make_unique<ConstantDecoder>(24000));
  };
  config.make_output = [level] { return std::make_unique<LevelOutput>(level); };
  return config;
}

u64 CaptureCalls() {
  std::lock_guard lock(g_capture_seen->mutex);
  return g_capture_seen->calls;
}

/** XMPCaptureOutput through message 0x0007003D. */
rex::kernel::X_HRESULT CaptureOutput(Caller& c, rex::xam::apps::XMPApp& app, u32 callback,
                                     u32 context, u32 title_render) {
  const u32 args = c.Alloc(16);
  c.Store32(args, 2);
  c.Store32(args + 4, callback);
  c.Store32(args + 8, context);
  c.Store32(args + 12, title_render);
  return app.DispatchMessageSync(0x0007003D, args, 16);
}

}  // namespace

REX_TEST_CASE("xmp: XMPCaptureOutput hands the title the music before its volume, before each "
              "render callback, and silences the stream",
              "[kernel][xmp]") {
  KernelFixture fixture;
  CaptureSeen seen;
  g_capture_seen = &seen;
  auto& state = StateOf(fixture.GetRuntime());
  // The title's audio worker (a fixture title has none of its own).
  rex::kernel::APU apu(fixture.GetRuntime(), &fixture.GetAudio());
  REQUIRE(apu.Setup());
  TitleAudio title_audio(apu);
  const u32 callback = state.GetFunctionDispatcher()->AllocateThunk(&CaptureCallback, 0);
  const u32 render = state.GetFunctionDispatcher()->AllocateThunk(&RenderCallback, 0);
  REQUIRE(callback != 0);
  seen.apu = &apu;
  seen.frame = state.GetAddressSpace()->SystemHeapAlloc(rex::apu::kAudioFrameSamples * 4);
  // The title's audio: one render client that submits a frame per call.
  auto client = seen.apu->RegisterClient(render, 0);
  REQUIRE(client);
  seen.client = *client;
  auto level = std::make_shared<StreamLevel>();
  u64 calls_after_end = 0;
  u64 calls_at_end = 0;
  fixture.RunOnGuestThread([&](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle(), ConstantSongs(level));
    app.UseTitleAudio(&title_audio);
    // As a title that plays the music through its own mixer: XMP volume 0, then the capture.
    const u32 volume = c.Alloc(8);
    c.Store32(volume, 2);
    c.Store32(volume + 4, 0);  // 0.0f
    REQUIRE(app.DispatchMessageSync(0x0007000C, volume, 8) == rex::kernel::X_E_SUCCESS);
    REQUIRE(CaptureOutput(c, app, callback, 0x1234, 1) == rex::kernel::X_E_SUCCESS);

    const u32 storage = CreateOneSongPlaylist(c, app, "A made-up song");
    REQUIRE(app.XMPPlayTitlePlaylist(c.Load32(storage), 0) == rex::kernel::X_E_SUCCESS);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (CaptureCalls() < 30 && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    // A zero callback ends the capture; no call comes after it returns.
    REQUIRE(CaptureOutput(c, app, 0, 0, 0) == rex::kernel::X_E_SUCCESS);
    calls_at_end = CaptureCalls();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    calls_after_end = CaptureCalls();
  });
  apu.Shutdown();
  g_capture_seen = nullptr;
  CHECK(seen.calls >= 30);
  CHECK(calls_after_end == calls_at_end);
  CHECK(seen.buffer != 0);
  CHECK(seen.context == 0x1234);
  CHECK(seen.title_renders == 1);
  CHECK(seen.samples_right);
  // On the audio worker, each capture call right before a render call, never two in a row.
  CHECK(seen.on_client_thread);
  CHECK(seen.order.find("cc") == std::string::npos);
  CHECK(seen.order.find("cr") != std::string::npos);
  std::lock_guard lock(level->mutex);
  CHECK(level->frames >= 30);
  CHECK(level->peak == 0.0f);
}

REX_TEST_CASE("xmp: REX_XMP_CAPTURE=0 refuses XMPCaptureOutput", "[kernel][xmp]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle(), NoDecoding());
    const char* old = std::getenv("REX_XMP_CAPTURE");
    const std::string saved = old ? old : "";
    ::setenv("REX_XMP_CAPTURE", "0", 1);
    CHECK(CaptureOutput(c, app, 0x82000000, 0, 1) == rex::kernel::X_E_FAIL);
    if (old) {
      ::setenv("REX_XMP_CAPTURE", saved.c_str(), 1);
    } else {
      ::unsetenv("REX_XMP_CAPTURE");
    }
    CHECK(CaptureOutput(c, app, 0, 0, 0) == rex::kernel::X_E_SUCCESS);
  });
}

REX_TEST_CASE("xmp: captured music plays on the stream again once the title no longer controls "
              "playback",
              "[kernel][xmp]") {
  KernelFixture fixture;
  auto level = std::make_shared<StreamLevel>();
  fixture.RunOnGuestThread([&](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle(), ConstantSongs(level));
    // No title audio: only the routing to the stream is looked at.
    const u32 volume = c.Alloc(8);
    c.Store32(volume, 2);
    c.Store32(volume + 4, 0x3F800000);  // 1.0f
    REQUIRE(app.DispatchMessageSync(0x0007000C, volume, 8) == rex::kernel::X_E_SUCCESS);
    REQUIRE(CaptureOutput(c, app, 0x82000000, 0, 1) == rex::kernel::X_E_SUCCESS);
    const u32 storage = CreateOneSongPlaylist(c, app, "A made-up song");
    REQUIRE(app.XMPPlayTitlePlaylist(c.Load32(storage), 0) == rex::kernel::X_E_SUCCESS);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    {
      std::lock_guard lock(level->mutex);
      CHECK(level->frames > 0);
      CHECK(level->peak == 0.0f);  // The title renders it.
    }
    // XMPSetPlaybackController(client 2, controller 1: the user's music).
    const u32 controller = c.Alloc(12);
    c.Store32(controller, 2);
    c.Store32(controller + 4, 1);
    c.Store32(controller + 8, 0);
    REQUIRE(app.DispatchMessageSync(0x0007001A, controller, 12) == rex::kernel::X_E_SUCCESS);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
      {
        std::lock_guard lock(level->mutex);
        if (level->peak > 0.0f || std::chrono::steady_clock::now() > until) {
          break;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(app.GetPlayer().IsCapturing());
  });
  std::lock_guard lock(level->mutex);
  CHECK(level->peak == Catch::Approx(0.5).epsilon(0.02));
}

REX_TEST_CASE("xmp: a paused capture hands the title none of the frames it had queued",
              "[kernel][xmp]") {
  KernelFixture fixture;
  CaptureSeen seen;
  g_capture_seen = &seen;
  auto& state = StateOf(fixture.GetRuntime());
  rex::kernel::APU apu(fixture.GetRuntime(), &fixture.GetAudio());
  REQUIRE(apu.Setup());
  TitleAudio title_audio(apu);
  const u32 callback = state.GetFunctionDispatcher()->AllocateThunk(&CaptureCallback, 0);
  const u32 render = state.GetFunctionDispatcher()->AllocateThunk(&RenderCallback, 0);
  seen.apu = &apu;
  seen.frame = state.GetAddressSpace()->SystemHeapAlloc(rex::apu::kAudioFrameSamples * 4);
  auto client = apu.RegisterClient(render, 0);
  REQUIRE(client);
  seen.client = *client;
  auto level = std::make_shared<StreamLevel>();
  u64 at_pause = 0;
  u64 after_pause = 0;
  fixture.RunOnGuestThread([&](Caller& c) {
    rex::xam::apps::XMPApp app(rex::xam::CurrentTitle(), ConstantSongs(level));
    app.UseTitleAudio(&title_audio);
    REQUIRE(CaptureOutput(c, app, callback, 0, 1) == rex::kernel::X_E_SUCCESS);
    const u32 storage = CreateOneSongPlaylist(c, app, "A made-up song");
    REQUIRE(app.XMPPlayTitlePlaylist(c.Load32(storage), 0) == rex::kernel::X_E_SUCCESS);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (CaptureCalls() < 10 && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(app.XMPPause() == rex::kernel::X_E_SUCCESS);
    at_pause = CaptureCalls();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    after_pause = CaptureCalls();
  });
  apu.Shutdown();
  g_capture_seen = nullptr;
  CHECK(at_pause >= 10);
  // At most the call already under way; the queue held about 8 frames (the stream's burst).
  CHECK(after_pause <= at_pause + 1);
}
