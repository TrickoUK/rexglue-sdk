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

#include <chrono>

#include "xam/app/xam_apps.h"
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
