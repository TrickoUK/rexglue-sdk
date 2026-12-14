/**
 * @file        tests/unit/kernel/title_launch_test.cpp
 * @brief       Title launch attaches every system and unload detaches them
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "body_failure.h"
#include "object_app.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>
#include <rex/app/app.h>
#include <rex/apu/audio_system.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/driver.h>
#include <rex/guest.h>
#include <rex/app_info.h>
#include <rex/kernel/export.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/title_runtime.h>
#include <rex/setting.h>

#include "kernel/apu.h"
#include "kernel/title_entries.h"
#include "kernel/title_fakes.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "kernel/title_state.h"
#include "fixture_dir.h"
#include "temp_folder.h"
#include "test_memory.h"
#include "ui/ui_harness.h"
#include <rex/kernel/types/content.h>
#include <rex/filesystem/stfs.h>
#include <rex/xam/content_manager.h>

namespace {

using namespace std::chrono_literals;
using rex::test::CountingProvider;
using rex::test::g_counts;
using rex::test::g_pad_revision;
using rex::test::g_pads;
using rex::test::MakePad;
using rex::test::UnloadWithin;
using rex::test::WaitFor;

class LaunchApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  LaunchApp() : ObjectApp("launch_test") { rex::test::WriteTitle(folder_.path / "game"); }

  std::function<void(LaunchApp&)> body;

  std::string audio_driver = "count";
  std::filesystem::path content_install_dir;
  std::filesystem::path import_save;

  rex::test::BodyFailure failure;

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

  int Finish() {
    const int code = Shutdown();
    failure.Report();
    return code;
  }

 protected:
  rex::AppSysRequirements GetRequirements() const override {
    rex::AppSysRequirements needs;
    needs.graphics_family = rex::GraphicsFamily::kXenos;
    needs.ui = true;
    needs.audio = !audio_driver.empty();
    return needs;
  }

  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    ObjectApp::OnRegisterModules(providers);
    providers.push_back(&provider_);
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "kernel.user_language", "0"));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                  (folder_.path / "game").string()));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "count"));
    REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "count"));
    REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, audio_driver));
    if (!content_install_dir.empty()) {
      REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.content_install_dir",
                                    content_install_dir.string()));
    }
    if (!import_save.empty()) {
      REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.import_save",
                                    import_save.string()));
    }
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "count");
  }

  rex::Result<void> OnInit() override {
    try {
      if (body) {
        body(*this);
      }
    } catch (...) {
      failure.Capture();
      return rex::Err(rex::ErrorCategory::kRuntime, "the test body threw");
    }
    return rex::Ok();
  }

 private:
  rex::test::TempFolder folder_{"rex_title_launch_"};
  CountingProvider provider_;
};

struct Fixture {
  Fixture() {
    // The window opens through the fake UI, whose state another test may have left behind.
    static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
    rex::test::ReleaseTestMemory();
    g_counts.Reset();
    g_pads.clear();
    g_pad_revision = 1;
    rex::test::g_entry.Reset();
    rex::test::ResetTitleSettings();
  }
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "launch attaches every system", "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kReturningEntry));
    REQUIRE(title.Load());
    CHECK(g_counts.graphics_attach == 0);
    REQUIRE(title.Launch());
    CHECK(title.IsRunning());
    CHECK(g_counts.graphics_attach == 1);
    CHECK(WaitFor([] { return rex::test::g_entry.finished == 1; }));
    title.Unload();
    CHECK(g_counts.graphics_detach == 1);
    CHECK_FALSE(title.IsLoaded());
    CHECK_FALSE(title.IsRunning());
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

namespace {
struct NullListener final : rex::IPhysicalWriteListener {
  rex::PhysicalRange OnPhysicalWrite(rex::PhysicalRange range, bool) override { return range; }
};
}  // namespace

// A host that serves graphics itself (rexrender) watches guest writes through the runtime: the
// watch exists from Launch, is still there when the guest threads have stopped, where the host
// removes its listener, and Unload then finishes (the context waits for its listeners).
REX_TEST_CASE_METHOD(Fixture, "the physical write watch is served from launch until unload",
                     "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kReturningEntry));
    CHECK(title.GetPhysicalWriteWatch() == nullptr);
    REQUIRE(title.Load());
    CHECK(title.GetPhysicalWriteWatch() == nullptr);
    NullListener listener;
    std::optional<rex::ScopeGuard> listening;
    rex::IPhysicalWriteWatch* at_stop = nullptr;
    rex::ScopeGuard stopped = title.OnGuestThreadsStopped([&] {
      at_stop = title.GetPhysicalWriteWatch();
      listening.reset();
    });
    REQUIRE(title.Launch());
    rex::IPhysicalWriteWatch* watch = title.GetPhysicalWriteWatch();
    REQUIRE(watch != nullptr);
    listening.emplace(watch->AddWriteListener(listener));
    UnloadWithin(title, 5s);
    CHECK(at_stop == watch);
    CHECK_FALSE(listening.has_value());
    CHECK(title.GetPhysicalWriteWatch() == nullptr);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

// A host that serves the GPU itself raises GPU callbacks from its own host thread: the interrupt
// interface exists from Launch, a host thread started through it and stopped when the guest
// threads have stopped lets Unload finish (the context waits for its threads), and it is gone
// after Unload.
REX_TEST_CASE_METHOD(Fixture, "the guest interrupts are served from launch until unload",
                     "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kReturningEntry));
    CHECK(title.GetGuestInterrupts() == nullptr);
    REQUIRE(title.Load());
    CHECK(title.GetGuestInterrupts() == nullptr);
    std::optional<rex::ScopeGuard> thread;
    rex::IGuestInterrupts* at_stop = nullptr;
    rex::ScopeGuard stopped = title.OnGuestThreadsStopped([&] {
      at_stop = title.GetGuestInterrupts();
      thread.reset();
    });
    REQUIRE(title.Launch());
    rex::IGuestInterrupts* interrupts = title.GetGuestInterrupts();
    REQUIRE(interrupts != nullptr);
    std::atomic<bool> running{false};
    auto started = interrupts->StartHostThread("launch test", [&](std::stop_token stop) {
      running = true;
      while (!stop.stop_requested()) {
        std::this_thread::sleep_for(1ms);
      }
    });
    REQUIRE(started.has_value());
    thread.emplace(std::move(*started));
    REQUIRE(WaitFor([&] { return running.load(); }));
    UnloadWithin(title, 5s);
    CHECK(at_stop == interrupts);
    CHECK_FALSE(thread.has_value());
    CHECK(title.GetGuestInterrupts() == nullptr);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "a language of 0 follows the host at launch", "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::test_ui::g_ui.locales = {{"da", "DK"}, {"ja", "JP"}};
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kReturningEntry));
    REQUIRE(title.Load());
    CHECK(title.GetUserLanguage() == rex::kernel::XLanguage::kEnglish);
    REQUIRE(title.Launch());
    CHECK(title.GetUserLanguage() == rex::kernel::XLanguage::kJapanese);
    title.Unload();
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "unload ends a guest thread blocked in a wait", "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    REQUIRE(WaitFor([] { return rex::test::g_entry.entered == 1; }));
    UnloadWithin(title, 5s);
    CHECK(g_counts.graphics_detach == 1);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "a title launches again after unload with a waiting guest thread",
                     "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    for (int round = 1; round <= 2; ++round) {
      REQUIRE(title.Load());
      REQUIRE(title.Launch());
      REQUIRE(WaitFor([&] { return rex::test::g_entry.entered == round; }));
      UnloadWithin(title, 5s);
      CHECK(g_counts.graphics_attach == round);
      CHECK(g_counts.graphics_detach == round);
    }
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "unload ends a guest thread waiting on an event nobody signals",
                     "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kEventEntry));
    rex::u32 first_handle = 0;
    for (int round = 1; round <= 2; ++round) {
      REQUIRE(title.Load());
      REQUIRE(title.Launch());
      REQUIRE(WaitFor(
          [&] { return rex::test::g_entry.entered == round && rex::test::g_entry.handle != 0; }));
      UnloadWithin(title, 5s);
      CHECK_FALSE(title.IsLoaded());
      if (round == 1) {
        first_handle = rex::test::g_entry.handle;
      } else {
        CHECK(rex::test::g_entry.handle == first_handle);
      }
      rex::test::g_entry.handle = 0;
    }
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "device change notification sent once", "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp& self) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kListeningEntry));
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    REQUIRE(WaitFor([] { return rex::test::g_entry.listening.load(); }));
    REQUIRE(WaitFor([] { return rex::test::g_entry.devices_changed >= 2; }));
    const int baseline = rex::test::g_entry.devices_changed;
    CHECK(baseline == 2);
    auto settles_at = [&self, baseline](int expected_changes) {
      const int expected = baseline + expected_changes;
      REQUIRE(WaitFor([&] {
        [[maybe_unused]] auto polled = self.GetInput().GetState(0);
        return rex::test::g_entry.devices_changed == expected;
      }));
      CHECK(rex::test::g_entry.devices_changed == expected);
    };
    g_pads = {MakePad(1, 0)};
    ++g_pad_revision;
    settles_at(1);
    g_pads.clear();
    ++g_pad_revision;
    settles_at(2);
    UnloadWithin(title, 5s);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

namespace {
rex::u32 ReadSpeakerConfig(LaunchApp& app, rex::u32 expected_channels) {
  CHECK(app.GetAudio().GetOutputChannels() == expected_channels);
  rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kSpeakerEntry));
  REQUIRE(title.Load());
  REQUIRE(title.Launch());
  CHECK(StateOf(title).GetAPU() != nullptr);
  CHECK(WaitFor([] { return rex::test::g_entry.finished == 1; }));
  title.Unload();
  return rex::test::g_entry.speaker_config;
}
}  // namespace

REX_TEST_CASE_METHOD(Fixture, "the speaker config is surround for a 6 channel device",
                     "[kernel][title]") {
  LaunchApp app;
  g_counts.audio_channels = 6;
  app.body = [](LaunchApp& launched) { CHECK(ReadSpeakerConfig(launched, 6) == 0x00010001); };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "the speaker config is analog surround for a stereo device",
                     "[kernel][title]") {
  LaunchApp app;
  g_counts.audio_channels = 2;
  app.body = [](LaunchApp& launched) { CHECK(ReadSpeakerConfig(launched, 2) == 0x00000001); };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "the speaker config is analog surround with no audio driver",
                     "[kernel][title]") {
  LaunchApp app;
  app.audio_driver = "";
  app.body = [](LaunchApp& launched) { CHECK(ReadSpeakerConfig(launched, 2) == 0x00000001); };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

namespace {
std::atomic<rex::kernel::TitleRuntime*> g_terminating_title{nullptr};
std::atomic<int> g_silenced_in_notification{-1};

void RecordSilenceRoutine(PPCContext& ctx, rex::u8*) {
  rex::kernel::TitleRuntime* title = g_terminating_title.load();
  const rex::kernel::APU* apu = title ? StateOf(*title).GetAPU() : nullptr;
  g_silenced_in_notification = apu ? static_cast<int>(apu->IsSilenced()) : -1;
  ctx.r3.u64 = 0;
}
}  // namespace

REX_TEST_CASE_METHOD(Fixture,
                     "a terminating title is silenced before its terminate notifications run",
                     "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kSpeakerEntry));
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    REQUIRE(WaitFor([] { return rex::test::g_entry.finished == 1; }));
    rex::kernel::TitleState& state = StateOf(title);
    REQUIRE(state.GetAPU() != nullptr);
    CHECK_FALSE(state.GetAPU()->IsSilenced());
    const rex::u32 routine = state.GetFunctionDispatcher()->AllocateThunk(&RecordSilenceRoutine, 0);
    REQUIRE(routine != 0);
    const rex::u32 registration = state.GetAddressSpace()->SystemHeapAlloc(0x10);
    REQUIRE(registration != 0);
    auto* fields =
        state.GetAddressSpace()->TranslateVirtual<rex::kernel::X_EX_TITLE_TERMINATE_REGISTRATION*>(
            registration);
    fields->notification_routine = routine;
    fields->priority = 1;
    state.RegisterTitleTerminateNotification(registration);
    g_silenced_in_notification = -1;
    g_terminating_title = &title;
    title.Unload();
    g_terminating_title = nullptr;
    CHECK(g_silenced_in_notification == 1);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "launch installs the add-ons of title.content_install_dir in place",
                     "[kernel][title][content]") {
  rex::test::TempFolder packages{"rex_content_install_"};
  LaunchApp app;
  app.content_install_dir = packages.path;
  app.body = [&](LaunchApp&) {
    rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kReturningEntry));
    REQUIRE(title.Load());
    const rex::u32 title_id = title.GetTitleID();
    // A made-up add-on of the test title.
    const std::filesystem::path package = packages.path / "add-on";
    std::filesystem::copy_file(rex::test::GetFixtureFolder() / "stfs_con.bin", package);
    {
      std::fstream stream(package, std::ios::in | std::ios::out | std::ios::binary);
      REQUIRE(stream.is_open());
      rex::filesystem::XContentPackageHeader header;
      stream.read(reinterpret_cast<char*>(&header), sizeof(header));
      REQUIRE(stream);
      header.metadata.execution_info.title_id = title_id;
      header.metadata.content_type = rex::kernel::XContentType::kMarketplaceContent;
      stream.seekp(0);
      stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
      REQUIRE(stream);
    }
    CHECK(title.GetContentManager().ListInstalledPackages(title_id).empty());
    REQUIRE(title.Launch());
    const auto installed = title.GetContentManager().ListInstalledPackages(title_id);
    REQUIRE(installed.size() == 1);
    CHECK(installed[0].in_place);
    title.Unload();
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "launch imports title.import_save once per process",
                     "[kernel][title][content][save]") {
  rex::test::TempFolder source{"rex_save_once_"};
  LaunchApp app;
  app.import_save = source.path / "SLOT1";
  app.body = [&](LaunchApp&) {
    for (const bool first : {true, false}) {
      rex::kernel::TitleRuntime title(rex::test::MakeTitleImage(rex::test::kReturningEntry));
      REQUIRE(title.Load());
      if (first) {
        // A made-up save of the test title.
        std::filesystem::copy_file(rex::test::GetFixtureFolder() / "stfs_con.bin", app.import_save);
        std::fstream stream(app.import_save, std::ios::in | std::ios::out | std::ios::binary);
        rex::filesystem::XContentPackageHeader header;
        stream.read(reinterpret_cast<char*>(&header), sizeof(header));
        header.metadata.execution_info.title_id = title.GetTitleID();
        header.metadata.content_type = rex::kernel::XContentType::kSavedGame;
        stream.seekp(0);
        stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
        REQUIRE(stream);
      }
      REQUIRE(title.Launch());
      const auto saves = title.GetContentManager().ListContent(
          1, 0xB13EBABEBABEBABE, rex::kernel::XContentType::kSavedGame, title.GetTitleID());
      // The second launch finds the save deleted and does not bring it back.
      CHECK(saves.size() == (first ? 1u : 0u));
      if (first) {
        REQUIRE(title.GetContentManager().DeleteContent(0xB13EBABEBABEBABE, saves.at(0)));
      }
      title.Unload();
    }
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

