/**
 * @file        tests/unit/hid/sdl3_input_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <vector>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_joystick.h>

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/hid/input_driver.h>
#include <rex/logging/logger.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/utility.h>

#include "scoped_env.h"
#include "temp_folder.h"

#include "base/driver_context.h"
#include "base/module_group.h"
#include "base/module_registration.h"
#include "hid/sdl3/pad_path.h"

namespace {

class TrackingContext final : public rex::IDriverContext {
 public:
  rex::ISettingsRegistry& GetSettingsRegistry() override { return REX_SETTINGS(); }
  rex::ILogger& GetLogger() override { return REX_LOGGER(); }
  rex::Result<void> RunOnUIThread(rex::MoveOnlyFunction<void()> fn) override {
    ++ui_thread_calls;
    fn();
    return rex::Ok();
  }
  void PostToUIThread(rex::MoveOnlyFunction<void()> fn) override {
    posted.push_back(std::move(fn));
  }

  void RunPosted() {
    std::vector<rex::MoveOnlyFunction<void()>> run;
    run.swap(posted);
    for (auto& fn : run) {
      fn();
    }
  }

  std::vector<rex::MoveOnlyFunction<void()>> posted;
  int ui_thread_calls = 0;
};

struct Fixture {
  Fixture() {
    REQUIRE(group.Load("rexhid-sdl3").has_value());
    REQUIRE(group.Connect().has_value());
  }

  std::unique_ptr<rex::hid::IInputDriver> Create() {
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kInput)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> driver = registration->create();
        return std::unique_ptr<rex::hid::IInputDriver>(
            static_cast<rex::hid::IInputDriver*>(driver.release()));
      }
    }
    return nullptr;
  }

  rex::ModuleGroup group;
};

// The name the tests give their virtual pads, one no host pad has.
constexpr const char* kVirtualPadName = "rex sdl3 test virtual pad";

// Lists the driver's devices until one outside known with the virtual pad's name appears, and
// returns it. A pad of the host (a real one, or another program's uinput pad) is listed too, even
// one plugged in after known was taken, so a test finds its virtual pad as the device that was not
// there before it attached it and carries its name.
rex::hid::PadDeviceID FindNewPad(TrackingContext& context, rex::hid::IInputDriver& driver,
                                 const std::vector<rex::hid::PadDeviceID>& known) {
  std::vector<rex::hid::PadDevice> devices;
  for (int attempt = 0; attempt < 10; ++attempt) {
    context.RunPosted();
    driver.PumpDevices();
    driver.EnumerateDevices(devices);
    for (const rex::hid::PadDevice& device : devices) {
      if (std::ranges::find(known, device.id) == known.end() && device.name == kVirtualPadName) {
        return device.id;
      }
    }
  }
  return rex::hid::kInvalidPadDeviceID;
}

// The ids of the devices the driver lists now, the host's pads.
std::vector<rex::hid::PadDeviceID> ListPads(TrackingContext& context,
                                            rex::hid::IInputDriver& driver) {
  std::vector<rex::hid::PadDeviceID> ids;
  std::vector<rex::hid::PadDevice> devices;
  for (int attempt = 0; attempt < 3; ++attempt) {
    context.RunPosted();
    driver.PumpDevices();
    driver.EnumerateDevices(devices);
    for (const rex::hid::PadDevice& device : devices) {
      if (std::ranges::find(ids, device.id) == ids.end()) {
        ids.push_back(device.id);
      }
    }
  }
  return ids;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "sdl3 devices are live after Initialize", "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  const u64 before = driver->GetDeviceRevision();
  REQUIRE(driver->Initialize(context).has_value());
  CHECK(driver->GetDeviceRevision() > before);

  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture,
                     "mappings file setting is hid.sdl.mappings_file with alias from "
                     "hid.mappings_file",
                     "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());

  auto found = REX_SETTINGS().Find("hid.sdl.mappings_file");
  REQUIRE(found.has_value());
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "hid.mappings_file", "pads.txt")
              .has_value());
  CHECK((*found)->GetText() == "pads.txt");

  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a pad read returns the state of the poll it makes",
                     "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask = 0x7FFF;
  desc.axis_mask = 0x3F;
  desc.name = kVirtualPadName;
  const std::vector<rex::hid::PadDeviceID> host_pads = ListPads(context, *driver);
  const SDL_JoystickID instance = SDL_AttachVirtualJoystick(&desc);
  REQUIRE(instance != 0);
  SDL_Joystick* joystick = SDL_OpenJoystick(instance);
  REQUIRE(joystick != nullptr);

  const rex::hid::PadDeviceID id = FindNewPad(context, *driver, host_pads);
  REQUIRE(id != rex::hid::kInvalidPadDeviceID);

  auto before = driver->GetDeviceState(id);
  REQUIRE(before.has_value());
  CHECK((before->buttons & rex::hid::kPadA) == 0);

  REQUIRE(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true));
  driver->PumpDevices();
  auto after = driver->GetDeviceState(id);
  REQUIRE(after.has_value());
  CHECK((after->buttons & rex::hid::kPadA) != 0);

  SDL_CloseJoystick(joystick);
  SDL_DetachVirtualJoystick(instance);
  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 only PumpDevices waits for the UI thread", "[hid][sdl3]") {
  // The input system makes every other call with its lock held, which the UI thread may want.
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask = 0x7FFF;
  desc.axis_mask = 0x3F;
  desc.name = kVirtualPadName;
  const std::vector<rex::hid::PadDeviceID> host_pads = ListPads(context, *driver);
  const SDL_JoystickID instance = SDL_AttachVirtualJoystick(&desc);
  REQUIRE(instance != 0);
  const rex::hid::PadDeviceID id = FindNewPad(context, *driver, host_pads);
  REQUIRE(id != rex::hid::kInvalidPadDeviceID);

  const int before = context.ui_thread_calls;
  driver->PumpDevices();
  CHECK(context.ui_thread_calls > before);

  const int pumped = context.ui_thread_calls;
  (void)driver->GetDeviceRevision();
  std::vector<rex::hid::PadDevice> devices;
  driver->EnumerateDevices(devices);
  CHECK(driver->GetDeviceState(id).has_value());
  (void)driver->TakeDevicePresses(id);
  CHECK(driver->GetDeviceCapabilities(id).has_value());
  (void)driver->SetDeviceVibration(id, {});
  CHECK(context.ui_thread_calls == pumped);

  SDL_DetachVirtualJoystick(instance);
  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a press and release between two reads is a press",
                     "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask = 0x7FFF;
  desc.axis_mask = 0x3F;
  desc.name = kVirtualPadName;
  const std::vector<rex::hid::PadDeviceID> host_pads = ListPads(context, *driver);
  const SDL_JoystickID instance = SDL_AttachVirtualJoystick(&desc);
  REQUIRE(instance != 0);
  SDL_Joystick* joystick = SDL_OpenJoystick(instance);
  REQUIRE(joystick != nullptr);

  const rex::hid::PadDeviceID id = FindNewPad(context, *driver, host_pads);
  REQUIRE(id != rex::hid::kInvalidPadDeviceID);
  REQUIRE(driver->GetDeviceState(id).has_value());
  CHECK(driver->TakeDevicePresses(id) == 0);

  REQUIRE(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true));
  SDL_UpdateJoysticks();
  REQUIRE(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, false));
  driver->PumpDevices();
  auto after = driver->GetDeviceState(id);
  REQUIRE(after.has_value());
  CHECK((after->buttons & rex::hid::kPadA) == 0);
  CHECK(driver->TakeDevicePresses(id) == rex::hid::kPadA);
  CHECK(driver->TakeDevicePresses(id) == 0);

  SDL_CloseJoystick(joystick);
  SDL_DetachVirtualJoystick(instance);
  driver->Shutdown();
  context.RunPosted();
}

namespace {

// Attaches a virtual pad with A and the left stick (right) already held, before the driver opens
// it, and returns the state the driver reads first. This is a pad held through boot.
rex::hid::PadState FirstReadOfPadHeldBeforeOpen(u16* presses) {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexhid-sdl3").has_value());
  REQUIRE(group.Connect().has_value());
  std::unique_ptr<rex::hid::IInputDriver> driver;
  for (const rex::DriverRegistration* registration :
       rex::test::GetRegistrations(group, rex::DriverType::kInput)) {
    if (registration->name == "sdl3") {
      std::unique_ptr<rex::IDriver> created = registration->create();
      driver.reset(static_cast<rex::hid::IInputDriver*>(created.release()));
    }
  }
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask = 0x7FFF;
  desc.axis_mask = 0x3F;
  desc.name = kVirtualPadName;
  const std::vector<rex::hid::PadDeviceID> host_pads = ListPads(context, *driver);
  const SDL_JoystickID instance = SDL_AttachVirtualJoystick(&desc);
  REQUIRE(instance != 0);
  SDL_Joystick* joystick = SDL_OpenJoystick(instance);
  REQUIRE(joystick != nullptr);
  // Held before the driver has opened the pad: no event will follow for either.
  REQUIRE(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true));
  REQUIRE(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX, 20000));
  REQUIRE(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, 12000));

  const rex::hid::PadDeviceID id = FindNewPad(context, *driver, host_pads);
  REQUIRE(id != rex::hid::kInvalidPadDeviceID);
  driver->PumpDevices();
  auto state = driver->GetDeviceState(id);
  REQUIRE(state.has_value());
  const rex::hid::PadState result = *state;
  *presses = driver->TakeDevicePresses(id);

  SDL_CloseJoystick(joystick);
  SDL_DetachVirtualJoystick(instance);
  driver->Shutdown();
  context.RunPosted();
  return result;
}

}  // namespace

REX_TEST_CASE("sdl3 a button held before the pad is opened reads as held", "[hid][sdl3]") {
  u16 presses = 0xFFFF;
  const rex::hid::PadState state = FirstReadOfPadHeldBeforeOpen(&presses);
  CHECK((state.buttons & rex::hid::kPadA) != 0);
  CHECK(state.thumb_lx > 15000);
  CHECK(state.thumb_ly == static_cast<i16>(~12000));  // the y axis is inverted
  CHECK(presses == 0);  // held, not a press
}

REX_TEST_CASE("sdl3 REXHID_SDL_SEED_HELD=0 leaves a pad held before open unseeded",
              "[hid][sdl3]") {
  rex::test::ScopedEnv off("REXHID_SDL_SEED_HELD", "0");
  u16 presses = 0;
  const rex::hid::PadState state = FirstReadOfPadHeldBeforeOpen(&presses);
  CHECK((state.buttons & rex::hid::kPadA) == 0);
  CHECK(state.thumb_lx == 0);
}

REX_TEST_CASE("sdl3 PadPathMatches: an empty hid.sdl.only_device lets every pad through",
              "[hid][sdl3]") {
  using rex::hid::sdl3::PadPathMatches;
  CHECK(PadPathMatches("", "/dev/input/event16"));
  CHECK(PadPathMatches("", ""));
}

REX_TEST_CASE("sdl3 PadPathMatches: equal paths match, other paths and no path do not",
              "[hid][sdl3]") {
  using rex::hid::sdl3::PadPathMatches;
  CHECK(PadPathMatches("/dev/input/event16", "/dev/input/event16"));
  CHECK_FALSE(PadPathMatches("/dev/input/event16", "/dev/input/event17"));
  CHECK_FALSE(PadPathMatches("/dev/input/event1", "/dev/input/event16"));
  CHECK_FALSE(PadPathMatches("/dev/input/event16", ""));
  // Paths that do not exist are compared as written, after removing . and .. parts.
  CHECK(PadPathMatches("/no/such/dir/../event16", "/no/such/event16"));
}

REX_TEST_CASE("sdl3 PadPathMatches: a link matches the node it names, as realpath resolves it",
              "[hid][sdl3]") {
  using rex::hid::sdl3::PadPathMatches;
  rex::test::TempFolder folder("rex_padpath_");
  const std::filesystem::path node = folder.path / "event16";
  const std::filesystem::path other = folder.path / "event17";
  std::ofstream(node) << "pad";
  std::ofstream(other) << "pad";
  std::filesystem::create_directories(folder.path / "by-id");
  const std::filesystem::path link = folder.path / "by-id" / "usb-pad-event-joystick";
  std::error_code ec;
  std::filesystem::create_symlink("../event16", link, ec);
  REQUIRE_FALSE(ec);
  CHECK(PadPathMatches(link.string(), node.string()));
  CHECK(PadPathMatches(node.string(), link.string()));
  CHECK_FALSE(PadPathMatches(link.string(), other.string()));
}

namespace {

// Initializes the driver with hid.sdl.only_device set, attaches a virtual pad (SDL gives virtual
// pads no device path, so a set filter never matches one), and reports whether the driver lists it.
bool VirtualPadListedWithOnlyDevice(const char* only_device) {
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "hid.sdl.only_device", only_device)
              .has_value());
  // Cleared however this returns, so a failing REQUIRE below cannot leave the filter set for later tests.
  rex::ScopeGuard clear_setting(
      [] { (void)REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.sdl.only_device", ""); });
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexhid-sdl3").has_value());
  REQUIRE(group.Connect().has_value());
  std::unique_ptr<rex::hid::IInputDriver> driver;
  for (const rex::DriverRegistration* registration :
       rex::test::GetRegistrations(group, rex::DriverType::kInput)) {
    if (registration->name == "sdl3") {
      std::unique_ptr<rex::IDriver> created = registration->create();
      driver.reset(static_cast<rex::hid::IInputDriver*>(created.release()));
    }
  }
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());
  auto found = REX_SETTINGS().Find("hid.sdl.only_device");
  REQUIRE(found.has_value());
  CHECK((*found)->GetText() == only_device);

  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask = 0x7FFF;
  desc.axis_mask = 0x3F;
  desc.name = kVirtualPadName;
  const std::vector<rex::hid::PadDeviceID> host_pads = ListPads(context, *driver);
  const SDL_JoystickID instance = SDL_AttachVirtualJoystick(&desc);
  REQUIRE(instance != 0);
  const bool listed = FindNewPad(context, *driver, host_pads) != rex::hid::kInvalidPadDeviceID;

  SDL_DetachVirtualJoystick(instance);
  driver->Shutdown();
  context.RunPosted();
  return listed;
}

}  // namespace

REX_TEST_CASE("sdl3 hid.sdl.only_device keeps out a pad at another path", "[hid][sdl3]") {
  CHECK_FALSE(VirtualPadListedWithOnlyDevice("/dev/input/rex-test-no-such-pad"));
}

REX_TEST_CASE("sdl3 an empty hid.sdl.only_device opens the virtual pad", "[hid][sdl3]") {
  CHECK(VirtualPadListedWithOnlyDevice(""));
}

REX_TEST_CASE("sdl3 REXHID_SDL_ONLY_DEVICE=0 ignores hid.sdl.only_device", "[hid][sdl3]") {
  rex::test::ScopedEnv off("REXHID_SDL_ONLY_DEVICE", "0");
  CHECK(VirtualPadListedWithOnlyDevice("/dev/input/rex-test-no-such-pad"));
}

namespace {

// Refuses the UI thread once stopped, as an app does whose window system ended first.
class StoppedContext final : public rex::IDriverContext {
 public:
  rex::ISettingsRegistry& GetSettingsRegistry() override { return REX_SETTINGS(); }
  rex::ILogger& GetLogger() override { return REX_LOGGER(); }
  rex::Result<void> RunOnUIThread(rex::MoveOnlyFunction<void()> fn) override {
    if (stopped) {
      return rex::Err(rex::ErrorCategory::kRuntime, "the UI system stopped");
    }
    fn();
    return rex::Ok();
  }
  void PostToUIThread(rex::MoveOnlyFunction<void()>) override {}

  bool stopped = false;
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "sdl3 no event reaches the driver after a shutdown without UI thread",
                     "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  StoppedContext context;
  REQUIRE(driver->Initialize(context).has_value());
  context.stopped = true;
  driver->Shutdown();
  // The subsystems the shutdown could not stop.
  const rex::ScopeGuard quit([] {
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    SDL_QuitSubSystem(SDL_INIT_EVENTS);
  });

  // The driver flushes the queue of SDL every 64 events it sees, so all of them stay without it.
  constexpr int kEvents = 200;
  SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_FINGER_DOWN - 1);
  for (int i = 0; i < kEvents; ++i) {
    SDL_Event event{};
    event.type = SDL_EVENT_JOYSTICK_BALL_MOTION;
    REQUIRE(SDL_PushEvent(&event));
  }
  CHECK(SDL_PeepEvents(nullptr, 0, SDL_PEEKEVENT, SDL_EVENT_JOYSTICK_BALL_MOTION,
                       SDL_EVENT_JOYSTICK_BALL_MOTION) == kEvents);
  SDL_FlushEvents(SDL_EVENT_JOYSTICK_AXIS_MOTION, SDL_EVENT_FINGER_DOWN - 1);
}
