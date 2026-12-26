/**
 * @file        tests/unit/hid/input_system_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <thread>
#include <chrono>
#include <atomic>
#include "input_harness.h"
#include "hid/input_internal.h"
#include "../ui/ui_harness.h"

#include <array>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <rex/input_keys.h>
#include <rex/hid/binding.h>
#include <rex/launch_menu.h>
#include <rex/logging/logger.h>
#include <rex/settings_registry.h>

using namespace rex::test_input;

namespace {

constexpr rex::hid::KeystrokeSource kAllSources =
    rex::hid::KeystrokeSource::kPad | rex::hid::KeystrokeSource::kKeyboard;

class WarningSink final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override {
    std::lock_guard lock(mutex_);
    lines_.emplace_back(message.text);
  }

  void Flush() override {}

  std::vector<std::string> Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(lines_, {});
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> lines_;
};

}  // namespace

REX_TEST_CASE("missing input driver keeps the others", "[hid]") {
  Run("nosuch,fake_a,fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 1)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto first = input.GetState(0);
    REQUIRE(first.has_value());
    CHECK(first->state.buttons == rex::hid::kPadA);
    auto second = input.GetState(1);
    REQUIRE(second.has_value());
    CHECK(second->state.buttons == rex::hid::kPadB);
  });
}

REX_TEST_CASE("one pad seen by two drivers appears once", "[hid]") {
  Run("fake_a,fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 0)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto first = input.GetState(0);
    REQUIRE(first.has_value());
    CHECK(first->state.buttons == rex::hid::kPadA);
    CHECK_FALSE(input.GetState(1).has_value());
    CHECK(input.GetState(1).error().category == rex::ErrorCategory::kNotFound);
  });
}

REX_TEST_CASE("a pad of the driver listed first wins", "[hid]") {
  Run("fake_b,fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 0)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto reading = input.GetState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == rex::hid::kPadB);
  });
}

REX_TEST_CASE("two pads with ids reversed against the slots keep their users", "[hid]") {
  Run("fake_a,fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 1), MakePad(2, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    g_fake[0].states[2] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(5, 0), MakePad(6, 1)};
    g_fake[1].states[5] = Buttons(rex::hid::kPadX);
    g_fake[1].states[6] = Buttons(rex::hid::kPadY);
    auto user0 = input.GetState(0);
    auto user1 = input.GetState(1);
    REQUIRE(user0.has_value());
    REQUIRE(user1.has_value());
    CHECK(user0->state.buttons == rex::hid::kPadA);
    CHECK(user1->state.buttons == rex::hid::kPadB);
    CHECK_FALSE(input.GetState(2).has_value());
  });
}

REX_TEST_CASE("guide masked when off", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadGuide | rex::hid::kPadA);
    auto masked = input.GetState(0);
    REQUIRE(masked.has_value());
    CHECK(masked->state.buttons == rex::hid::kPadA);
    auto caps = input.GetCapabilities(0);
    REQUIRE(caps.has_value());
    CHECK((caps->supported.buttons & rex::hid::kPadGuide) == 0);

    REQUIRE(input.GetSettings().guide_button.Set(true));
    auto shown = input.GetState(0);
    REQUIRE(shown.has_value());
    CHECK(shown->state.buttons == (rex::hid::kPadGuide | rex::hid::kPadA));
    CHECK((input.GetCapabilities(0)->supported.buttons & rex::hid::kPadGuide) != 0);
  });
}

REX_TEST_CASE("keystrokes respect the UI block", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());

    input.AcquireUIBlock();
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    CHECK(input.GetState(0)->state.buttons == 0);

    input.ReleaseUIBlock();
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    CHECK(input.GetState(0)->state.buttons == 0);

    g_fake[0].states[1] = Buttons(0);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    auto pressed = input.GetKeystroke(0, kAllSources);
    REQUIRE(pressed.has_value());
    CHECK((pressed->flags & 0x0001) != 0);
    CHECK(pressed->user == 0);
  });
}

REX_TEST_CASE("any user takes a keystroke from the user that has one", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1), MakePad(3, 2)};
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].states[2] = Buttons(0);
    g_fake[0].states[3] = Buttons(rex::hid::kPadStart);
    auto stroke = input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, kAllSources);
    REQUIRE(stroke.has_value());
    CHECK(stroke->user == 2);
  });
}

REX_TEST_CASE("packet never goes back", "[hid]") {
  Run("fake_a,fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, -1)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadA);
    const u32 first = input.GetState(0)->packet;
    CHECK(input.GetState(0)->packet == first);

    g_fake[0].devices.clear();
    g_fake[0].states.clear();
    g_fake[0].revision++;
    const u32 second = input.GetState(0)->packet;
    CHECK(second > first);

    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[0].revision++;
    g_fake[1].devices.clear();
    g_fake[1].states.clear();
    g_fake[1].revision++;
    CHECK(input.GetState(0)->packet > second);
  });
}

REX_TEST_CASE("unplug sends one disconnect", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    std::vector<std::pair<u32, bool>> events;
    auto watch = input.OnConnectionChange(
        [&](u32 user, bool connected) { events.emplace_back(user, connected); });
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    REQUIRE(events.size() == 1);
    CHECK(events[0] == std::pair<u32, bool>{0, true});

    g_fake[0].devices.clear();
    g_fake[0].states.clear();
    g_fake[0].revision++;
    REQUIRE(input.GetState(0).has_value());
    REQUIRE(input.GetState(0).has_value());
    REQUIRE(events.size() == 2);
    CHECK(events[1] == std::pair<u32, bool>{0, false});
  });
}

REX_TEST_CASE("idle pad answers user 0", "[hid]") {
  Run("none", [](rex::hid::IInputSystem& input) {
    auto reading = input.GetState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == 0);
    CHECK(reading->state.thumb_lx == 0);
    CHECK_FALSE(input.GetState(1).has_value());
    CHECK_FALSE(input.GetPadInfo(0).has_value());
    CHECK(input.GetCapabilities(0).has_value());
    CHECK(input.SetVibration(0, {}).has_value());
  });
}

REX_TEST_CASE("connection callback holds no lock", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    bool answered = false;
    auto watch = input.OnConnectionChange([&](u32 user, bool) {
      [[maybe_unused]] auto polled = input.GetState(user);
      answered = true;
    });
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    CHECK(answered);
  });
}

REX_TEST_CASE("a destroyed watch gets no more calls", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    int calls = 0;
    {
      auto watch = input.OnConnectionChange([&](u32, bool) { ++calls; });
    }
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    CHECK(calls == 0);
  });
}

REX_TEST_CASE("vibration follows the setting", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    rex::hid::PadVibration motors;
    motors.left_motor = 100;
    motors.right_motor = 200;
    REQUIRE(input.SetVibration(0, motors).has_value());
    REQUIRE(g_fake[0].vibrations.size() == 1);
    CHECK(g_fake[0].vibrations[0].left_motor == 100);

    REQUIRE(input.GetSettings().vibration.Set(false));
    REQUIRE(input.SetVibration(0, motors).has_value());
    CHECK(g_fake[0].vibrations.back().left_motor == 0);
  });
}

REX_TEST_CASE("a pad that refuses its motors is still connected", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    rex::hid::PadVibration motors;
    motors.left_motor = 100;

    g_fake[0].vibration_error = rex::Error{rex::ErrorCategory::kPlatform, "no motors"};
    CHECK(input.SetVibration(0, motors).has_value());
    CHECK(g_fake[0].vibrations.size() == 1);

    g_fake[0].vibration_error = rex::Error{rex::ErrorCategory::kNotFound, "gone"};
    auto gone = input.SetVibration(0, motors);
    REQUIRE_FALSE(gone.has_value());
    CHECK(gone.error().category == rex::ErrorCategory::kNotFound);
  });
}

REX_TEST_CASE("API serves the input system only while the app runs", "[hid]") {
  g_fake = {};
  InputApp app("none");
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == nullptr);
  REQUIRE(app.Start());
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == &app.GetInput());
  app.Finish();
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == nullptr);
}

REX_TEST_CASE("keyboard and mouse feed a pad when enabled", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.IsKeyDown(rex::VirtualKey::kW));
  auto reading = input.GetState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.thumb_ly == INT16_MAX);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK_FALSE(input.IsKeyDown(rex::VirtualKey::kW));
  CHECK(input.GetState(0)->state.thumb_ly == 0);
  app.Shutdown();
}

REX_TEST_CASE("an unfocused window makes a pad neutral and drops its presses by default", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  CHECK_FALSE(input.GetSettings().background_input.Get());
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK(input.GetState(0)->state.buttons == 0);
  g_fake[0].presses[1] = rex::hid::kPadB;
  g_fake[0].states[1] = Buttons(rex::hid::kPadA | rex::hid::kPadX);
  CHECK(*input.TakePadPresses(0) == 0);
  CHECK(input.GetState(0)->state.buttons == 0);
  app.Shutdown();
}

REX_TEST_CASE("an unfocused window keeps a pad while background_input is on", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().background_input.Set(true));
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  REQUIRE(input.TakePadPresses(0).has_value());

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  g_fake[0].presses[1] = rex::hid::kPadB;
  CHECK(*input.TakePadPresses(0) == (rex::hid::kPadA | rex::hid::kPadB));
  app.Shutdown();
}

REX_TEST_CASE("a pad button held through a focus return reads held immediately", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  REQUIRE(input.GetState(0).has_value());

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.GetState(0)->state.buttons == 0);

  rex::test_ui::DeliverFocus(true);
  app.Pump();
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  app.Shutdown();
}

REX_TEST_CASE("an unfocused window drops the keyboard while background_input is on", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(input.GetSettings().background_input.Set(true));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.GetState(0)->state.thumb_ly == INT16_MAX);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK(input.GetState(0)->state.thumb_ly == 0);
  app.Shutdown();
}

REX_TEST_CASE("hid.sdl.background_events writes hid.background_input", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    REQUIRE(REX_SETTINGS().SetText("hid.sdl.background_events", "true").has_value());
    CHECK(input.GetSettings().background_input.Get());
    REQUIRE(REX_SETTINGS().SetText("hid.sdl.background_events", "false").has_value());
    CHECK_FALSE(input.GetSettings().background_input.Get());
  });
}

REX_TEST_CASE("an overlay that asks for exclusive input blocks the pad before any event", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  rex::hid::IInputSystem& input = app.GetInput();
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  app.GetUI().ShowOverlay("console", true);
  CHECK(input.GetState(0)->state.buttons == 0);
  app.GetUI().ShowOverlay("console", false);
  CHECK(input.GetState(0)->state.buttons == 0);
  g_fake[0].states[1] = Buttons(0);
  CHECK(input.GetState(0)->state.buttons == 0);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  app.Shutdown();
}

REX_TEST_CASE("a passive overlay leaves the pad to the title", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  rex::hid::IInputSystem& input = app.GetInput();
  app.GetUI().ShowOverlay("debug", true);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  app.GetUI().ShowOverlay("debug", false);
  app.Shutdown();
}

REX_TEST_CASE("a pointer move without focus keeps the position and the moved flag", "[hid]") {
  Run("none", [](rex::hid::IInputSystem& input) {
    using Type = rex::InputEvent::Type;
    rex::InputEvent first{.type = Type::kMotion, .x = 10.0f, .y = 20.0f};
    input.OnInputEvent(first);
    CHECK(input.TakePointerMoved());
    rex::InputEvent lost{.type = Type::kFocusLost};
    input.OnInputEvent(lost);

    rex::InputEvent away{.type = Type::kMotion, .x = 50.0f, .y = 60.0f, .dx = 40.0f, .dy = 40.0f};
    input.OnInputEvent(away);
    rex::PointerState pointer = input.GetPointer();
    CHECK(pointer.x == 10.0f);
    CHECK(pointer.y == 20.0f);
    CHECK_FALSE(pointer.has_position);
    CHECK_FALSE(input.TakePointerMoved());

    rex::InputEvent gained{.type = Type::kFocusGained};
    input.OnInputEvent(gained);
    rex::InputEvent back{.type = Type::kMotion, .x = 70.0f, .y = 80.0f, .dx = 20.0f, .dy = 20.0f};
    input.OnInputEvent(back);
    pointer = input.GetPointer();
    CHECK(pointer.x == 70.0f);
    CHECK(pointer.y == 80.0f);
    CHECK(pointer.has_position);
    CHECK(input.TakePointerMoved());
  });
}

REX_TEST_CASE("a wheel turn without focus is not counted", "[hid]") {
  Run("none", [](rex::hid::IInputSystem& input) {
    using Type = rex::InputEvent::Type;
    rex::InputEvent lost{.type = Type::kFocusLost};
    input.OnInputEvent(lost);
    rex::InputEvent turn{.type = Type::kWheel, .scroll_y = 2.0f};
    input.OnInputEvent(turn);
    CHECK(input.TakeWheel() == 0);

    rex::InputEvent gained{.type = Type::kFocusGained};
    input.OnInputEvent(gained);
    turn.scroll_y = 1.0f;
    input.OnInputEvent(turn);
    CHECK(input.TakeWheel() == 1);
  });
}

REX_TEST_CASE("dropping the guard removes the pointer mode listener", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  int calls = 0;
  {
    auto listener_guard = input.SetPointerModeListener([&] { ++calls; });
    input.SetPointerMode(rex::PointerMode::kLocked);
    CHECK(calls == 1);
  }
  input.SetPointerMode(rex::PointerMode::kFree);
  CHECK(calls == 1);
  app.Shutdown();
}

REX_TEST_CASE("the pointer mode to apply is free while the UI block is held", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  input.SetPointerMode(rex::PointerMode::kLocked);
  REQUIRE(input.GetPointerModeToApply() == rex::PointerMode::kLocked);
  int calls = 0;
  auto listener_guard = input.SetPointerModeListener([&] { ++calls; });
  input.AcquireUIBlock();
  CHECK(calls == 1);
  CHECK(input.GetPointerModeToApply() == rex::PointerMode::kFree);
  input.ReleaseUIBlock();
  CHECK(calls == 2);
  CHECK(input.GetPointerModeToApply() == rex::PointerMode::kLocked);
  listener_guard.Reset();
  app.Shutdown();
}

REX_TEST_CASE("an old guard does not clear a newer pointer mode listener", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  int first_calls = 0;
  int second_calls = 0;
  auto first = input.SetPointerModeListener([&] { ++first_calls; });
  auto second = input.SetPointerModeListener([&] { ++second_calls; });
  first.Reset();
  input.SetPointerMode(rex::PointerMode::kLocked);
  CHECK(first_calls == 0);
  CHECK(second_calls == 1);
  second.Reset();
  app.Shutdown();
}

REX_TEST_CASE("a bad key binding warns and keeps the previous keys", "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  WarningSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_lstick_up",
                                 "Space,NoSuchKey"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  REX_LOGGER().Flush();
  sink_guard.Reset();

  const std::vector<std::string> lines = sink.Take();
  size_t warned = 0;
  for (const std::string& line : lines) {
    if (line.find("keybind_lstick_up") != std::string::npos &&
        line.find("NoSuchKey") != std::string::npos) {
      ++warned;
    }
  }
  CHECK(warned == 1);
  auto reading = input.GetState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.thumb_ly == INT16_MAX);
  app.Shutdown();
}

REX_TEST_CASE("a key binding written at run time moves the pad stick", "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_lstick_up", "Shift+G"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.GetState(0)->state.thumb_ly == 0);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kG);
  app.Pump();
  CHECK(input.GetState(0)->state.thumb_ly == INT16_MAX);
  app.Shutdown();
}

REX_TEST_CASE("a modifier bound alone presses its button and leaves other keys plain",
              "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_x", "Shift"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  auto reading = input.GetState(0);
  REQUIRE(reading.has_value());
  CHECK((reading->state.buttons & rex::hid::kPadX) != 0);
  CHECK(reading->state.thumb_ly == INT16_MAX);
  app.Shutdown();
}

REX_TEST_CASE("a modifier bound alone leaves the chords that name it to their own buttons",
              "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_x", "Shift"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_dpad_up", "Shift+Up"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_rstick_up", "Up"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kUp);
  app.Pump();
  auto reading = input.GetState(0);
  REQUIRE(reading.has_value());
  CHECK((reading->state.buttons & rex::hid::kPadDPadUp) != 0);
  CHECK((reading->state.buttons & rex::hid::kPadX) != 0);
  CHECK(reading->state.thumb_ry == 0);
  app.Shutdown();
}

REX_TEST_CASE("a pad keystroke stays queued while only the keyboard is asked for", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1), MakePad(3, 2)};
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].states[2] = Buttons(0);
    g_fake[0].states[3] = Buttons(rex::hid::kPadStart);
    CHECK_FALSE(
        input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, rex::hid::KeystrokeSource::kKeyboard)
            .has_value());
    auto stroke =
        input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, rex::hid::KeystrokeSource::kPad);
    REQUIRE(stroke.has_value());
    CHECK(stroke->user == 2);
  });
}

REX_TEST_CASE("a keyboard keystroke stays queued while only the pad is asked for", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_passthrough.Set(true));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK_FALSE(input.GetKeystroke(0, rex::hid::KeystrokeSource::kPad).has_value());
  auto stroke = input.GetKeystroke(0, rex::hid::KeystrokeSource::kKeyboard);
  REQUIRE(stroke.has_value());
  CHECK(stroke->virtual_key != 0);
  CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
  app.Shutdown();
}

REX_TEST_CASE("a modifier keystroke has the key of both sides and the HID code of its side",
              "[hid]") {
  struct Expected {
    rex::VirtualKey pressed;
    rex::VirtualKey reported;
    rex::u8 hid_code;
  };
  constexpr std::array<Expected, 7> kKeys = {{
      {rex::VirtualKey::kLControl, rex::VirtualKey::kControl, 0xE0},
      {rex::VirtualKey::kLShift, rex::VirtualKey::kShift, 0xE1},
      {rex::VirtualKey::kLMenu, rex::VirtualKey::kMenu, 0xE2},
      {rex::VirtualKey::kRControl, rex::VirtualKey::kControl, 0xE4},
      {rex::VirtualKey::kRShift, rex::VirtualKey::kShift, 0xE5},
      {rex::VirtualKey::kRMenu, rex::VirtualKey::kMenu, 0xE6},
      {rex::VirtualKey::kDecimal, rex::VirtualKey::kDecimal, 0x63},
  }};
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_passthrough.Set(true));
  for (const Expected& key : kKeys) {
    INFO(static_cast<int>(key.pressed));
    rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, key.pressed);
    app.Pump();
    auto stroke = input.GetKeystroke(0, rex::hid::KeystrokeSource::kKeyboard);
    REQUIRE(stroke.has_value());
    CHECK(stroke->virtual_key == static_cast<rex::u16>(key.reported));
    CHECK(stroke->hid_code == key.hid_code);
  }
  app.Shutdown();
}

REX_TEST_CASE("a pad press between two reads is kept once", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.TakePadPresses(0).has_value());

    g_fake[0].presses[1] = rex::hid::kPadA;
    auto pressed = input.TakePadPresses(0);
    REQUIRE(pressed.has_value());
    CHECK(*pressed == rex::hid::kPadA);
    CHECK(*input.TakePadPresses(0) == 0);
    CHECK_FALSE(input.TakePadPresses(1).has_value());
  });
}

REX_TEST_CASE("a held pad button is one press", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.TakePadPresses(0).has_value());

    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadB);
    CHECK(*input.TakePadPresses(0) == 0);
    REQUIRE(input.GetState(0).has_value());
    CHECK(*input.TakePadPresses(0) == 0);

    g_fake[0].states[1] = Buttons(0);
    CHECK(*input.TakePadPresses(0) == 0);
    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadB);
  });
}

REX_TEST_CASE("a press seen by a state read is still taken", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    g_fake[0].states[1] = Buttons(rex::hid::kPadX);
    REQUIRE(input.GetState(0).has_value());
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadX);
  });
}

REX_TEST_CASE("pad presses are dropped while a UI block is held", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.TakePadPresses(0).has_value());

    input.AcquireUIBlock();
    g_fake[0].presses[1] = rex::hid::kPadA;
    CHECK(*input.TakePadPresses(0) == 0);
    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    CHECK(*input.TakePadPresses(0) == 0);

    input.ReleaseUIBlock();
    CHECK(*input.TakePadPresses(0) == 0);
    g_fake[0].presses[1] = rex::hid::kPadY;
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadY);
  });
}

REX_TEST_CASE("ReadUIPad reads a pad that a UI block hides from the title", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.ReadUIPad(0).has_value());
    const rex::u32 packet = input.GetState(0)->packet;

    input.AcquireUIBlock();
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[0].presses[1] = rex::hid::kPadA | rex::hid::kPadDPadDown;
    // The title polls first and sees nothing.
    CHECK(input.GetState(0)->state.buttons == 0);
    CHECK(*input.TakePadPresses(0) == 0);
    auto reading = input.ReadUIPad(0);
    REQUIRE(reading);
    CHECK(reading->state.buttons == rex::hid::kPadA);
    CHECK(reading->presses == (rex::hid::kPadA | rex::hid::kPadDPadDown));
    CHECK(input.ReadUIPad(0)->presses == 0);
    CHECK(input.GetState(0)->packet == packet);

    // A held when the block ends stays hidden from the title until it is released.
    input.ReleaseUIBlock();
    CHECK(input.GetState(0)->state.buttons == 0);
    CHECK(*input.TakePadPresses(0) == 0);
    g_fake[0].states[1] = Buttons(0);
    CHECK(input.GetState(0)->state.buttons == 0);
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);
  });
}

REX_TEST_CASE("ReadUIPad leaves the title's presses alone", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.TakePadPresses(0).has_value());
    g_fake[0].presses[1] = rex::hid::kPadX | rex::hid::kPadGuide;
    CHECK(input.ReadUIPad(0)->presses == rex::hid::kPadX);
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadX);
  });
}

REX_TEST_CASE("ReadUIPad has no pad for a user without a controller", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    REQUIRE(input.GetSettings().mnk_mode.Set(true));
    // User 0 still reads for the title: the keyboard and the idle pad.
    CHECK(input.GetState(0).has_value());
    CHECK_FALSE(input.ReadUIPad(0).has_value());
    CHECK_FALSE(input.ReadUIPad(1).has_value());
    CHECK_FALSE(input.ReadUIPad(7).has_value());
  });
}

REX_TEST_CASE("ReadUIPad is neutral without focus, as GetState", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "fake_a";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  REQUIRE(input.ReadUIPad(0).has_value());
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.ReadUIPad(0)->state.buttons == rex::hid::kPadA);
  rex::test_ui::DeliverFocus(false);
  app.Pump();
  g_fake[0].presses[1] = rex::hid::kPadB;
  auto reading = input.ReadUIPad(0);
  REQUIRE(reading);
  CHECK(reading->state.buttons == 0);
  CHECK((reading->presses & rex::hid::kPadB) == 0);
  REQUIRE(input.GetSettings().background_input.Set(true));
  g_fake[0].states[1] = Buttons(0);
  CHECK(input.ReadUIPad(0)->state.buttons == 0);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.ReadUIPad(0)->state.buttons == rex::hid::kPadA);
  app.Shutdown();
}

REX_TEST_CASE("ReadUIPad leaves out what a second pad holds as it connects", "[hid]") {
  for (const bool shared : {false, true}) {
    Run(
        "fake_a",
        [](rex::hid::IInputSystem& input) {
          const auto read = [&input] {
            rex::hid::IInputSystem::UIPadReading all;
            for (rex::u32 user = 0; user < rex::hid::IInputSystem::kMaxUsers; ++user) {
              if (const auto reading = input.ReadUIPad(user)) {
                all.state.buttons |= reading->state.buttons;
                all.state.thumb_ly =
                    static_cast<i16>(all.state.thumb_ly + reading->state.thumb_ly);
                all.presses |= reading->presses;
              }
            }
            return all;
          };
          g_fake[0].devices = {MakePad(1, 0)};
          g_fake[0].states[1] = Buttons(0);
          CHECK(read().state.buttons == 0);

          g_fake[0].states[2] = Buttons(rex::hid::kPadA);
          g_fake[0].states[2].thumb_ly = -32000;
          g_fake[0].presses[2] = rex::hid::kPadA;
          g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1)};
          ++g_fake[0].revision;
          for (int i = 0; i < 3; ++i) {
            const auto held = read();
            CHECK(held.state.buttons == 0);
            CHECK(held.state.thumb_ly == 0);
            CHECK(held.presses == 0);
          }
          // Another button of that pad, and A on the first one, count.
          g_fake[0].states[2].buttons = rex::hid::kPadA | rex::hid::kPadB;
          CHECK(read().state.buttons == rex::hid::kPadB);
          g_fake[0].states[1] = Buttons(rex::hid::kPadA);
          auto other = read();
          CHECK(other.state.buttons == (rex::hid::kPadA | rex::hid::kPadB));
          CHECK(other.presses == rex::hid::kPadA);
          g_fake[0].states[1] = Buttons(0);

          // Let go and pressed again: first with no read in between, then with one.
          g_fake[0].states[2] = Buttons(rex::hid::kPadA);
          CHECK(read().state.buttons == 0);
          g_fake[0].presses[2] = rex::hid::kPadA;
          other = read();
          CHECK(other.state.buttons == rex::hid::kPadA);
          CHECK(other.presses == rex::hid::kPadA);
          g_fake[0].states[2] = Buttons(0);
          CHECK(read().state.buttons == 0);
          g_fake[0].states[2] = Buttons(rex::hid::kPadA);
          g_fake[0].states[2].thumb_ly = -32000;
          other = read();
          CHECK(other.state.buttons == rex::hid::kPadA);
          CHECK(other.state.thumb_ly == -32000);
          CHECK(other.presses == rex::hid::kPadA);
        },
        shared);
  }
}

REX_TEST_CASE("ReadUIPad leaves out what is held as the focus returns", "[hid]") {
  for (const bool read_without_focus : {false, true}) {
    rex::test_ui::UIApp app;
    app.input_drivers = "fake_a";
    REQUIRE(app.Start());
    rex::hid::IInputSystem& input = app.GetInput();
    g_fake[0] = {};
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.ReadUIPad(0).has_value());
    rex::test_ui::DeliverFocus(false);
    app.Pump();
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[0].presses[1] = rex::hid::kPadA;
    if (read_without_focus) {
      CHECK(input.ReadUIPad(0)->state.buttons == 0);
    }
    rex::test_ui::DeliverFocus(true);
    app.Pump();
    for (int i = 0; i < 2; ++i) {
      const auto held = input.ReadUIPad(0);
      CHECK(held->state.buttons == 0);
      CHECK(held->presses == 0);
    }
    // The title reads the pad as before.
    CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
    g_fake[0].states[1] = Buttons(0);
    CHECK(input.ReadUIPad(0)->state.buttons == 0);
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    const auto pressed = input.ReadUIPad(0);
    CHECK(pressed->state.buttons == rex::hid::kPadA);
    CHECK(pressed->presses == rex::hid::kPadA);

    // With background_input the pads never stopped counting.
    REQUIRE(input.GetSettings().background_input.Set(true));
    rex::test_ui::DeliverFocus(false);
    rex::test_ui::DeliverFocus(true);
    app.Pump();
    CHECK(input.ReadUIPad(0)->state.buttons == rex::hid::kPadA);
    app.Shutdown();
  }
}

REX_TEST_CASE("sticks and triggers held as a UI block ends stay at rest until let go", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.GetState(0).has_value());
    const auto keystroke = [&input] {
      return input.GetKeystroke(0, rex::hid::KeystrokeSource::kPad);
    };

    input.AcquireUIBlock();
    rex::hid::PadState held;
    held.thumb_ly = -32000;
    held.thumb_rx = 32000;
    held.left_trigger = 255;
    held.right_trigger = 255;
    g_fake[0].states[1] = held;
    input.ReleaseUIBlock();
    for (int i = 0; i < 2; ++i) {
      const rex::hid::PadState read = input.GetState(0)->state;
      CHECK(read.thumb_ly == 0);
      CHECK(read.thumb_rx == 0);
      CHECK(read.left_trigger == 0);
      CHECK(read.right_trigger == 0);
      CHECK_FALSE(keystroke().has_value());
    }

    // Each comes back on its own, once it has been at rest.
    g_fake[0].states[1].thumb_ly = 500;
    g_fake[0].states[1].left_trigger = 0;
    rex::hid::PadState read = input.GetState(0)->state;
    CHECK(read.thumb_ly == 500);
    CHECK(read.thumb_rx == 0);
    CHECK(read.right_trigger == 0);
    g_fake[0].states[1].thumb_ly = -32000;
    g_fake[0].states[1].left_trigger = 255;
    read = input.GetState(0)->state;
    CHECK(read.thumb_ly == -32000);
    CHECK(read.left_trigger == 255);
    CHECK(read.thumb_rx == 0);
    CHECK(read.right_trigger == 0);
    CHECK(keystroke().has_value());

    // A pad that disconnects takes what it held along.
    g_fake[0].devices.clear();
    ++g_fake[0].revision;
    (void)input.GetState(0);
    g_fake[0].devices = {MakePad(1, 0)};
    ++g_fake[0].revision;
    read = input.GetState(0)->state;
    CHECK(read.thumb_rx == 32000);
    CHECK(read.right_trigger == 255);
  });
}

// What a dialog takes for a direction is what stays hidden after it.
static_assert(rex::hid::detail::kHeldStickThreshold ==
              rex::launch::PadKeyReader::kStickThreshold);

namespace {

rex::hid::PadState LeftStick(int x, int y = 0) {
  rex::hid::PadState state;
  state.thumb_lx = static_cast<i16>(x);
  state.thumb_ly = static_cast<i16>(y);
  return state;
}

/** Ends a UI block with the pad in a state, and returns a function that moves the pad and reads. */
auto CloseDialogWith(rex::hid::IInputSystem& input, const rex::hid::PadState& state) {
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  REQUIRE(input.GetState(0).has_value());
  input.AcquireUIBlock();
  g_fake[0].states[1] = state;
  input.ReleaseUIBlock();
  return [&input](const rex::hid::PadState& next) {
    g_fake[0].states[1] = next;
    return input.GetState(0)->state;
  };
}

}  // namespace

REX_TEST_CASE("a worn stick or trigger still works after a UI block", "[hid]") {
  SECTION("a stick that rests past the deadzone is not held") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(8200));
      CHECK(read(LeftStick(8200)).thumb_lx == 8200);
      CHECK(read(LeftStick(32767)).thumb_lx == 32767);
    });
  }
  SECTION("a push that no dialog reads as a direction is not held") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(14000));
      CHECK(read(LeftStick(14000)).thumb_lx == 14000);
    });
  }
  SECTION("a stick that rests just over the release level comes back with the next push") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(32767));
      CHECK(read(LeftStick(12500)).thumb_lx == 0);
      CHECK(read(LeftStick(12500)).thumb_lx == 0);
      CHECK(read(LeftStick(32767)).thumb_lx == 32767);
      CHECK(read(LeftStick(12500)).thumb_lx == 12500);
    });
  }
  SECTION("the same when the block ended with a light push") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(16000));
      CHECK(read(LeftStick(12500)).thumb_lx == 0);
      (void)read(LeftStick(32767));
      CHECK(read(LeftStick(12500)).thumb_lx == 0);
      CHECK(read(LeftStick(32767)).thumb_lx == 32767);
    });
  }
  SECTION("triggers") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      rex::hid::PadState state;
      state.left_trigger = 60;
      state.right_trigger = 255;
      const auto read = CloseDialogWith(input, state);
      CHECK(read(state).left_trigger == 60);
      CHECK(read(state).right_trigger == 0);
      state.right_trigger = 60;
      CHECK(read(state).right_trigger == 0);
      state.left_trigger = 255;
      state.right_trigger = 255;
      CHECK(read(state).left_trigger == 255);
      CHECK(read(state).right_trigger == 255);
    });
  }
}

REX_TEST_CASE("a stick held as a UI block ends: on its way back, rolled round and flicked across",
              "[hid]") {
  SECTION("a wobble shows nothing") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(32700));
      for (const int x : {28500, 32700, 17000, 32700}) {
        CHECK(read(LeftStick(x)).thumb_lx == 0);
      }
    });
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      rex::hid::PadState state;
      state.left_trigger = 255;
      const auto read = CloseDialogWith(input, state);
      for (const int value : {220, 255, 90, 255}) {
        state.left_trigger = static_cast<rex::u8>(value);
        CHECK(read(state).left_trigger == 0);
      }
    });
  }
  SECTION("the way back to the centre shows nothing") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(0, -32000));
      for (const int y : {-31000, -24000, -20000, -14000}) {
        CHECK(read(LeftStick(0, y)).thumb_ly == 0);
      }
      CHECK(read(LeftStick(0, -3000)).thumb_ly == -3000);
    });
  }
  SECTION("rolled to a side it was not let go") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(32767));
      // Uneven, as a thumb does it, to just past a quarter turn.
      for (const auto& [x, y] : {std::pair{25000, 9000}, std::pair{20000, 20000},
                                 std::pair{9000, 30000}, std::pair{-5500, 31500}}) {
        const rex::hid::PadState state = read(LeftStick(x, y));
        CHECK(state.thumb_lx == 0);
        CHECK(state.thumb_ly == 0);
      }
    });
  }
  SECTION("flicked to the other side between two reads it was") {
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(-32000));
      CHECK(read(LeftStick(32000)).thumb_lx == 32000);
      CHECK(read(LeftStick(-32000)).thumb_lx == -32000);
    });
    // Not quite across.
    Run("fake_a", [](rex::hid::IInputSystem& input) {
      const auto read = CloseDialogWith(input, LeftStick(-32000));
      CHECK(read(LeftStick(22000, 24000)).thumb_lx == 22000);
    });
  }
}

REX_TEST_CASE("a button let go after a UI block counts whichever read sees it", "[hid]") {
  for (const bool ui_reads : {false, true}) {
    Run("fake_a", [ui_reads](rex::hid::IInputSystem& input) {
      rex::hid::PadState held = Buttons(rex::hid::kPadA);
      held.thumb_lx = 32000;
      const auto read = CloseDialogWith(input, held);
      CHECK(read(held).buttons == 0);

      g_fake[0].states[1] = Buttons(0);
      if (ui_reads) {
        (void)input.ReadUIPad(0);
      } else {
        CHECK(*input.TakePadPresses(0) == 0);
      }
      g_fake[0].states[1] = held;
      CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);
      CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
      CHECK(input.GetState(0)->state.thumb_lx == 32000);
    });
  }
  // Let go and pressed again with no read in between: the driver has the press.
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    const auto read = CloseDialogWith(input, Buttons(rex::hid::kPadA));
    CHECK(read(Buttons(rex::hid::kPadA)).buttons == 0);
    g_fake[0].presses[1] = rex::hid::kPadA;
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);
    CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  });
}

REX_TEST_CASE("a key that repeats after a dialog took its press is no pad button", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(input.TakePadPresses(0).has_value());
  const auto key = [&app](rex::InputEvent::Type type, bool repeat) {
    rex::test_ui::DeliverKey(type, rex::VirtualKey::kSpace, repeat);
    app.Pump();
  };

  key(rex::InputEvent::Type::kKeyDown, true);
  CHECK(input.GetState(0)->state.buttons == 0);
  CHECK(*input.TakePadPresses(0) == 0);
  key(rex::InputEvent::Type::kKeyUp, false);
  key(rex::InputEvent::Type::kKeyDown, false);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);
  key(rex::InputEvent::Type::kKeyDown, true);
  CHECK(input.GetState(0)->state.buttons == rex::hid::kPadA);
  CHECK(*input.TakePadPresses(0) == 0);
  app.Shutdown();
}

REX_TEST_CASE("pad presses mask guide when off", "[hid]") {
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].presses[1] = rex::hid::kPadGuide | rex::hid::kPadA;
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);
    REQUIRE(input.GetSettings().guide_button.Set(true));
    g_fake[0].presses[1] = rex::hid::kPadGuide;
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadGuide);
  });
}

REX_TEST_CASE("shared pads send every pad press to user 0", "[hid]") {
  Run(
      "fake_a",
      [](rex::hid::IInputSystem& input) {
        g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1)};
        g_fake[0].states[1] = Buttons(0);
        g_fake[0].states[2] = Buttons(0);
        g_fake[0].presses[2] = rex::hid::kPadStart;
        CHECK(*input.TakePadPresses(0) == rex::hid::kPadStart);
        CHECK_FALSE(input.TakePadPresses(1).has_value());
      },
      true);
}

REX_TEST_CASE("a driver that waits for the UI thread does not keep it from reading a pad",
              "[hid]") {
  // SDL's driver pumps the events on the UI thread. A title's thread waits there in its read, while
  // the UI thread itself reads a pad (the end of a UI block, a dialog).
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    REQUIRE(input.GetState(0).has_value());
    std::atomic<bool> waiting{false};
    std::atomic<bool> read{false};
    std::atomic<bool> timed_out{false};
    const std::thread::id here = std::this_thread::get_id();
    g_fake[0].on_pump = [&] {
      if (std::this_thread::get_id() == here) {
        return;
      }
      waiting = true;
      const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (!read && !timed_out) {
        timed_out = std::chrono::steady_clock::now() > until;
        std::this_thread::yield();
      }
    };
    std::thread title([&] { (void)input.GetState(0); });
    while (!waiting) {
      std::this_thread::yield();
    }
    input.AcquireUIBlock();
    input.ReleaseUIBlock();
    CHECK(input.GetState(0).has_value());
    read = true;
    title.join();
    g_fake[0].on_pump = nullptr;
    CHECK_FALSE(timed_out);
  });
}

REX_TEST_CASE("a keyboard tap between two reads is a pad press", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(input.TakePadPresses(0).has_value());

  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kSpace);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kSpace);
  app.Pump();
  CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);
  CHECK(*input.TakePadPresses(0) == 0);
  app.Shutdown();
}

REX_TEST_CASE("left and right modifier bindings stay distinct while generic bindings match either",
              "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().mnk_mode.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_x", "LShift"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_y", "RShift"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_b", "Control"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_a", "NumpadPeriod"));
  REQUIRE(input.TakePadPresses(0).has_value());

  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kLShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.IsKeyDown(rex::VirtualKey::kLShift));
  CHECK_FALSE(input.IsKeyDown(rex::VirtualKey::kRShift));
  CHECK(input.IsKeyDown(rex::VirtualKey::kShift));
  CHECK(input.GetModifiers() == rex::KeyModifiers::kShift);
  auto reading = input.GetState(0);
  REQUIRE(reading.has_value());
  CHECK((reading->state.buttons & rex::hid::kPadX) != 0);
  CHECK((reading->state.buttons & rex::hid::kPadY) == 0);
  CHECK(reading->state.thumb_ly == INT16_MAX);
  CHECK(*input.TakePadPresses(0) == rex::hid::kPadX);

  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kLShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kW);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kRControl);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kDecimal);
  app.Pump();
  CHECK(input.GetModifiers() == rex::KeyModifiers::kCtrl);
  reading = input.GetState(0);
  REQUIRE(reading.has_value());
  CHECK((reading->state.buttons & (rex::hid::kPadA | rex::hid::kPadB)) ==
        (rex::hid::kPadA | rex::hid::kPadB));
  CHECK(*input.TakePadPresses(0) == (rex::hid::kPadA | rex::hid::kPadB));
  app.Shutdown();
}
