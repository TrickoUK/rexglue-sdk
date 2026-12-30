/**
 * @file        tests/unit/ui/title_app_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "object_app.h"
#include "fixture_dir.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <chrono>
#include <filesystem>
#include <format>
#include <iterator>
#include <map>
#include <array>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/app/app.h>
#include <rex/path_settings.h>
#include <rex/cli.h>
#include <rex/filesystem/stfs.h>
#include <rex/logging/logger.h>
#include <rex/platform/thread.h>
#include <rex/app_info.h>
#include <rex/platform/sync.h>
#include <rex/apu/audio_system.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/overlay_renderer.h>
#include <rex/ui/ui_system.h>
#include <rex/xam/achievement_manager.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/user_profile.h>
#include <rex/app/title_app.h>
#include <rex/launch_menu.h>
#include <rex/logging/logger.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/title_runtime.h>
#include <rex/module.h>
#include <rex/platform/process.h>
#include <rex/string/path.h>

#include "app/game_files_check.h"
#include "xam/save_sets.h"
#include "app/lifecycle.h"
#include "kernel/title_entries.h"
#include "kernel/title_fakes.h"
#include "kernel/title_fixture.h"
#include "kernel/rexkernel_module.h"
#include "kernel/silent_failure_files.h"
#include "kernel/title_image.h"
#include "ui/ui_control.h"
#include "kernel/settings_access.h"
#include "kernel/title_state.h"
#include "scoped_env.h"
#include "temp_folder.h"
#include "ui/ui_harness.h"
#include "hid/input_harness.h"

namespace {

using rex::test_ui::g_ui;

std::atomic<rex::i32> g_overlays_constructed{0};
std::atomic<rex::i32> g_overlays_destroyed{0};
std::atomic<rex::i32> g_dialogs_destroyed{0};

class TestOverlay final : public rex::ui::DialogBase {
 public:
  TestOverlay() { ++g_overlays_constructed; }
  ~TestOverlay() override { ++g_overlays_destroyed; }

  bool Draw(ImGuiIO&) override { return true; }
};

std::unique_ptr<rex::ui::IDialog> CreateTestOverlay(rex::ui::IUISystem&) {
  return std::make_unique<TestOverlay>();
}

constexpr rex::ui::OverlayConfig kTestOverlays[] = {
    {"test", {rex::VirtualKey::kF9, rex::KeyModifiers::kCtrl}, &CreateTestOverlay},
};

class CountedDialog final : public rex::ui::DialogBase {
 public:
  ~CountedDialog() override { ++g_dialogs_destroyed; }

  bool Draw(ImGuiIO&) override { return true; }
};

class FooApp : private rex::test::CodeHolder, public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  explicit FooApp(bool display = true, const rex::ppc::PPCImage& image = {})
      : CodeHolder(image), ObjectApp("foo", GetCode()), display_(display) {
    rex::test::ResetTitleSettings();
    static_cast<rex::test_ui::FakeUIData&>(g_ui) = rex::test_ui::FakeUIData{};
    g_ui.has_display = display;
  }

  std::filesystem::path game_root;

 protected:
  rex::AppSysRequirements GetRequirements() const override {
    rex::AppSysRequirements needs;
    needs.ui = display_;
    return needs;
  }

  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    ObjectApp::OnRegisterModules(providers);
    providers.push_back(&provider_);
  }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, ""));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "saves.root_file", ""));
    REX_TRY_VOID(
        settings.SetText(rex::SettingLayer::kTitle, "saves.default_player_name_file", ""));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                  rex::string::PathToUTF8(game_root)));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle,
                                                      display_ ? "fake" : "none"));
    // Not the pads of this machine, which would answer a prompt.
    REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "none"));
    return rex::Ok();
  }

 private:
  bool display_;
  rex::test_ui::FakeUIProvider provider_;
};

bool Open(FooApp& app) {
  auto initialized = app.Init(rex::CLIArgList::Parse(std::span<const std::string>{}));
  if (!initialized) {
    WARN("Init failed: " << initialized.error().message);
    return false;
  }
  return true;
}

rex::ui::PromptConfig TestPrompt() {
  return {.title = "Test", .body = "Body"};
}

bool PumpUntil(FooApp& app, const std::function<bool()>& ready) {
  for (rex::i32 frame = 0; frame < 500 && !ready(); ++frame) {
    app.RunFrame();
  }
  return ready();
}

}  // namespace

REX_TEST_CASE("A title window opens and Shutdown closes it", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  CHECK(app.GetUI().HasWindow());
  CHECK(g_ui.window_open);
  REQUIRE(app.Shutdown() == 0);
  CHECK_FALSE(g_ui.window_open);
}

REX_TEST_CASE("LaunchTitle without a game directory fails", "[ui][title_app]") {
  const rex::u64 before = rex::platform::detail::GetThreadCount();
  {
    FooApp app;
    REQUIRE(Open(app));
    REQUIRE_FALSE(app.LaunchTitle());
    REQUIRE(app.Shutdown() == 1);
  }
  REQUIRE(rex::platform::detail::GetThreadCount() == before);
}

class RestartFooApp final : public FooApp {
 public:
  void Restart() { RestartTitle(); }
};

REX_TEST_CASE("A failed RestartTitle ends the run with 1", "[ui][title_app]") {
  RestartFooApp app;
  REQUIRE(Open(app));
  app.Restart();
  REQUIRE(app.Shutdown() == 1);
}

class ExitFooApp final : public FooApp {
 public:
  ExitFooApp() : FooApp(false) {}
  void Exit(rex::kernel::TitleExitReason reason) { OnTitleExit(reason); }
};

REX_TEST_CASE("A headless title exit ends the run with a code for its reason", "[ui][title_app]") {
  const std::pair<rex::kernel::TitleExitReason, int> cases[] = {
      {rex::kernel::TitleExitReason::kNormalExit, 0},
      {rex::kernel::TitleExitReason::kHardExit, 0},
      {rex::kernel::TitleExitReason::kTitleDataError, 1},
      {rex::kernel::TitleExitReason::kBugCheck, 1},
  };
  for (const auto& [reason, code] : cases) {
    ExitFooApp app;
    REQUIRE(Open(app));
    app.Exit(reason);
    CHECK(app.Shutdown() == code);
  }
}

REX_TEST_CASE("LaunchTitle finds an entrypoint whose file name differs in case",
              "[ui][title_app]") {
  const rex::test::TempFolder folder("rexglue_title_app_case_test_");
  const std::filesystem::path& root = folder.path;
  { std::ofstream(root / "DEFAULT.XEX", std::ios::binary) << "not an xex"; }
  const rex::ppc::PPCImage image = {
      .code_base = 0x82000000,
      .code_size = 0x1000,
      .image_base = 0x82000000,
      .image_size = 0x10000,
      .func_mappings = nullptr,
  };
  FooApp app(true, image);
  app.game_root = root;
  REQUIRE(Open(app));
  auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message.find("was not found") == std::string::npos);
  app.Shutdown();
}

REX_TEST_CASE("A prompt pending on a guest thread completes cancelled when Stop runs",
              "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  const std::chrono::milliseconds timeout(
      rex::kernel::GetRuntimeSettings().terminate_timeout_ms.Get());
  const auto ui_thread = std::this_thread::get_id();
  std::atomic<bool> completed{false};
  std::atomic<bool> cancelled{false};
  std::atomic<bool> on_ui{false};
  rex::platform::Fence fence;
  std::jthread app_thread([&] {
    app.GetUI().ShowPrompt(TestPrompt(), [&](const rex::ui::PromptResult& result) {
      cancelled = result.canceled;
      on_ui = std::this_thread::get_id() == ui_thread;
      completed = true;
      fence.Signal();
    });
    fence.Wait();
  });
  REQUIRE(PumpUntil(app, [&] { return app.GetUI().HasDialogs(); }));
  const auto start = std::chrono::steady_clock::now();
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(std::chrono::steady_clock::now() - start < timeout);
  app_thread.join();
  REQUIRE(completed);
  REQUIRE(cancelled);
  REQUIRE(on_ui);
}

REX_TEST_CASE("Prompt after Shutdown completes cancelled at once", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE(app.Shutdown() == 0);
  std::atomic<bool> completed{false};
  std::atomic<bool> cancelled{false};
  std::jthread worker([&] {
    ui.ShowPrompt(TestPrompt(), [&](const rex::ui::PromptResult& result) {
      cancelled = result.canceled;
      completed = true;
    });
  });
  worker.join();
  REQUIRE(completed);
  REQUIRE(cancelled);
  REQUIRE_FALSE(ui.HasDialogs());
}

REX_TEST_CASE("Stop destroys the prompts before the window closes", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  rex::ui::IUISystem& ui = app.GetUI();
  std::atomic<bool> completed{false};
  bool window_open_at_completion = false;
  ui.ShowPrompt(TestPrompt(), [&](const rex::ui::PromptResult&) {
    window_open_at_completion = g_ui.window_open;
    completed = true;
  });
  REQUIRE(PumpUntil(app, [&] { return ui.HasDialogs(); }));
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(completed);
  CHECK(window_open_at_completion);
  CHECK_FALSE(ui.HasDialogs());
}

REX_TEST_CASE("Closing the window leaves a dialog its owner holds to the owner",
              "[ui][title_app]") {
  g_dialogs_destroyed = 0;
  FooApp app;
  REQUIRE(Open(app));
  auto owned = std::make_unique<CountedDialog>();
  auto owned_guard = app.GetUI().AddDialog(*owned);
  REQUIRE(app.GetUI().HasDialogs());
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(g_dialogs_destroyed == 0);
  owned.reset();
  REQUIRE(g_dialogs_destroyed == 1);
}

REX_TEST_CASE("Overlays toggle without destroying and die with the app", "[ui][title_app]") {
  g_overlays_constructed = 0;
  g_overlays_destroyed = 0;
  FooApp app;
  REQUIRE(Open(app));
  REQUIRE(app.GetUI().AddOverlays(kTestOverlays));
  app.GetUI().ToggleOverlay("test");
  CHECK(app.GetUI().IsAnyOverlayVisible());
  app.GetUI().ToggleOverlay("test");
  CHECK_FALSE(app.GetUI().IsAnyOverlayVisible());
  REQUIRE(g_overlays_constructed == 1);
  REQUIRE(g_overlays_destroyed == 0);
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(g_overlays_destroyed == 1);
}

REX_TEST_CASE("RequestShutdown before Run ends Run at once", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  rex::app::RequestShutdown(4);
  app.Run();
  REQUIRE(app.Shutdown() == 4);
}

REX_TEST_CASE("A shutdown requested during Init skips the title", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  rex::app::RequestShutdown(6);
  REQUIRE(app.LaunchTitle());
  app.Run();
  REQUIRE(app.Shutdown() == 6);
}

REX_TEST_CASE(
    "A title app with no UI requirement and no display runs headless and Shutdown returns 0",
    "[ui][title_app][headless]") {
  FooApp app(false);
  REQUIRE(Open(app));
  REQUIRE_FALSE(app.GetUI().HasWindow());
  bool cancelled = false;
  app.GetUI().ShowPrompt(TestPrompt(),
                         [&](const rex::ui::PromptResult& result) { cancelled = result.canceled; });
  REQUIRE(cancelled);
  REQUIRE(app.RunFrame());
  rex::app::RequestShutdown(0);
  REQUIRE_FALSE(app.RunFrame());
  REQUIRE(app.Shutdown() == 0);
}

namespace {

using namespace std::chrono_literals;

class Watchdog {
 public:
  explicit Watchdog(std::chrono::seconds limit)
      : thread_([limit](const std::stop_token& stop) {
          std::mutex mutex;
          std::condition_variable_any wake;
          std::unique_lock lock(mutex);
          if (!wake.wait_for(lock, stop, limit, [] { return false; }) && !stop.stop_requested()) {
            std::fputs("the title app did not end in time\n", stderr);
            std::abort();
          }
        }) {}

 private:
  std::jthread thread_;
};

}  // namespace

namespace {

/** Joins a thread that draws overlays from OnTitleUnload, where the UI thread serves no posts. */
class DrawingFooApp final : public FooApp {
 public:
  DrawingFooApp(const rex::ppc::PPCImage& image) : FooApp(true, image) {}

  void Restart() { RestartTitle(); }
  bool ServeUI() {
    return GetControlFactory().Get<rex::ui::IUIControl>()->ServePosts(std::chrono::milliseconds(2));
  }
  std::atomic<bool> stop{false};
  std::atomic<bool> finished{false};
  bool joined_in_time = false;

 protected:
  void OnTitleUnload(rex::kernel::TitleRuntime&) override {
    stop = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    joined_in_time = finished.load();
    while (!finished.load() && ServeUI()) {}
  }
};

struct CountingOverlayRenderer final : rex::IOverlayRenderer {
  void RenderOverlays(ImDrawData&) override { ++frames; }
  std::atomic<int> frames{0};
};

}  // namespace

REX_TEST_CASE("UnloadTitle finishes while a thread draws overlays and waits on the UI thread",
              "[ui][title_app]") {
  rex::test::g_entry.Reset();
  const rex::test::TempFolder folder("rex_title_app_draw_");
  rex::test::WriteTitle(folder.path);
  DrawingFooApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  app.game_root = folder.path;
  REQUIRE(Open(app));
  Watchdog watchdog(std::chrono::seconds(30));
  REQUIRE(app.LaunchTitle());
  {
    // A dialog the test holds survives CancelPrompts, so DrawOverlays has a frame to build.
    CountedDialog dialog;
    const rex::ScopeGuard added = app.GetUI().AddDialog(dialog);
    REQUIRE(app.GetUI().HasDialogs());
    std::thread drawer([&] {
      CountingOverlayRenderer renderer;
      while (!app.stop.load()) {
        app.GetUI().DrawOverlays(renderer);
      }
      app.finished = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    app.Restart();
    while (!app.finished.load() && app.ServeUI()) {}
    drawer.join();
    CHECK(app.joined_in_time);
    CountingOverlayRenderer after;
    app.GetUI().DrawOverlays(after);
    CHECK(after.frames == 1);
  }
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A title that exits on its own ends Run and unloads on the UI thread",
              "[ui][title_app]") {
  rex::test::g_entry.Reset();
  const rex::test::TempFolder folder("rex_title_app_exit_");
  rex::test::WriteTitle(folder.path);
  FooApp app(false, rex::test::MakeTitleImage(rex::test::kReturningEntry));
  app.game_root = folder.path;
  REQUIRE(Open(app));
  Watchdog watchdog(10s);
  REQUIRE(app.LaunchTitle());
  app.Run();
  CHECK(rex::test::g_entry.finished == 1);
  CHECK(app.Shutdown() == 0);
}

namespace {

class CountingExitApp final : public FooApp {
 public:
  explicit CountingExitApp(const rex::ppc::PPCImage& image) : FooApp(false, image) {}

  void Restart() { RestartTitle(); }
  std::atomic<int> exits{0};

 protected:
  void OnTitleExit(rex::kernel::TitleExitReason) override {
    // TitleApp::OnTitleExit ignores an exit while the title unloads.
    if (GetPhase() == rex::app::AppPhase::kTitleRunning) {
      ++exits;
    }
  }
};

/** Waits until the exit of the running title is reported, and until its callback returns. */
bool WaitForExitPost(CountingExitApp& app) {
  rex::kernel::TitleRuntime& runtime = app.GetTitleRuntime();
  if (!rex::test::WaitFor([&] { return !rex::kernel::StateOf(runtime).IsTitleLaunched(); })) {
    return false;
  }
  // Registering a callback waits for the one in progress to queue the exit.
  auto barrier = runtime.OnTitleExit([](rex::kernel::TitleExitReason) {});
  return true;
}

}  // namespace

REX_TEST_CASE("A title exit queued before a restart does not reach the new launch",
              "[ui][title_app]") {
  rex::test::g_entry.Reset();
  const rex::test::TempFolder folder("rex_title_app_stale_exit_");
  rex::test::WriteTitle(folder.path);
  CountingExitApp app(rex::test::MakeTitleImage(rex::test::kReturningEntry));
  app.game_root = folder.path;
  REQUIRE(Open(app));
  Watchdog watchdog(20s);
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.finished == 1; }));
  REQUIRE(WaitForExitPost(app));
  app.Restart();
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.finished == 2; }));
  REQUIRE(WaitForExitPost(app));
  for (rex::i32 frame = 0; frame < 20; ++frame) {
    app.RunFrame();
  }
  CHECK(app.exits == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A shutdown request from another thread unloads a title blocked in a wait",
              "[ui][title_app]") {
  rex::test::g_entry.Reset();
  const rex::test::TempFolder folder("rex_title_app_request_");
  rex::test::WriteTitle(folder.path);
  FooApp app(false, rex::test::MakeTitleImage(rex::test::kEventEntry));
  app.game_root = folder.path;
  REQUIRE(Open(app));
  Watchdog watchdog(10s);
  REQUIRE(app.LaunchTitle());
  std::jthread requester([] {
    while (rex::test::g_entry.handle == 0) {
      std::this_thread::sleep_for(1ms);
    }
    rex::app::RequestShutdown(0);
  });
  app.Run();
  CHECK(app.Shutdown() == 0);
}

namespace {

std::vector<std::string> g_steps;

class StepApp : public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  explicit StepApp(rex::kernel::RecompiledModule& code) : ObjectApp("title_steps", code) {
    rex::test::WriteTitle(folder_.path / "game");
  }

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::span<const std::string>{})); }

  /** What the game folder holds, a readable executable, one that cannot be read, or none. */
  enum class Game : rex::u8 { kReadable, kUnreadable, kMissing };

  StepApp(std::span<rex::kernel::RecompiledModule* const> variants,
          const std::array<rex::u8, 0x14>& digest, Game game = Game::kReadable)
      : ObjectApp("title_steps", variants) {
    if (game == Game::kReadable) {
      rex::test::WriteTitle(folder_.path / "game", digest);
    } else if (game == Game::kUnreadable) {
      std::filesystem::create_directories(folder_.path / "game");
      std::ofstream(folder_.path / "game" / "default.xex") << "not an executable";
    } else {
      std::filesystem::create_directories(folder_.path / "game");
    }
  }

  std::filesystem::path GetGameRoot() const { return folder_.path / "game"; }

  void Restart() { RestartTitle(); }

 protected:
  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    ObjectApp::OnRegisterModules(providers);
    providers.push_back(&provider_);
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "saves.root_file", ""));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "saves.default_player_name_file", ""));
    g_steps.push_back("configure");
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "kernel.user_language", "0"));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                  (folder_.path / "game").string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "app.user_root",
                                  (folder_.path / "user").string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "app.cache_root",
                                  (folder_.path / "cache").string()));
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle,
                                                 (folder_.path / "title_steps.toml").string()));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "count"));
    REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "count"));
    REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "count"));
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "count");
  }

  rex::Result<void> OnInit() override {
    g_steps.push_back("init");
    return rex::Ok();
  }

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    g_steps.push_back(title.IsLoaded() && !title.IsRunning() ? "launch" : "launch out of order");
    return rex::Ok();
  }

  void OnRun() override {
    g_steps.push_back("run");
    rex::app::TitleApp::OnRun();
  }

  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
    g_steps.push_back(title.IsLoaded() && rex::test::g_counts.graphics_attach >
                                              rex::test::g_counts.graphics_detach
                          ? "unload"
                          : "unload out of order");
  }

  void OnShutdown() override { g_steps.push_back("shutdown"); }

 private:
  rex::test::TempFolder folder_{"rex_title_steps_"};
  rex::test::CountingProvider provider_;
};

struct StepFixture {
  StepFixture() {
    g_steps.clear();
    rex::test::g_counts.Reset();
    rex::test::g_entry.Reset();
    rex::test::ResetTitleSettings();
    static_cast<rex::test_ui::FakeUIData&>(g_ui) = rex::test_ui::FakeUIData{};
  }
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "title app runs its steps in order", "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  CHECK(app.GetPhase() == rex::app::AppPhase::kTitleRunning);
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  rex::app::RequestShutdown(0);
  app.Run();
  CHECK(app.Shutdown() == 0);
  CHECK(g_steps ==
        std::vector<std::string>{"configure", "init", "launch", "run", "unload", "shutdown"});
  CHECK(rex::test::g_counts.graphics_attach == 1);
  CHECK(rex::test::g_counts.graphics_detach == 1);
}

REX_TEST_CASE_METHOD(StepFixture, "restart relaunches in process", "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.Restart();
  CHECK(app.GetPhase() == rex::app::AppPhase::kTitleRunning);
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 2; }));
  CHECK(rex::test::g_counts.graphics_detach == 1);
  CHECK(rex::test::g_counts.graphics_attach == 2);
  CHECK(std::ranges::count(g_steps, "unload") == 1);
  CHECK(app.GetTitleRuntime().IsRunning());
  CHECK(app.Shutdown() == 0);
  CHECK(std::ranges::count(g_steps, "unload") == 2);
  CHECK(rex::test::g_counts.graphics_detach == 2);
}

REX_TEST_CASE_METHOD(StepFixture, "RequestTitleRestart from another thread restarts the title once",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  bool first = false;
  bool second = true;
  std::thread requester([&] {
    first = rex::app::RequestTitleRestart();
    second = rex::app::RequestTitleRestart();
  });
  requester.join();
  CHECK(first);
  CHECK_FALSE(second);
  CHECK(rex::test::g_counts.graphics_attach == 1);
  for (int frame = 0; frame < 200 && rex::test::g_counts.graphics_attach < 2; ++frame) {
    app.RunFrame();
  }
  for (int frame = 0; frame < 10; ++frame) {
    app.RunFrame();
  }
  CHECK(rex::test::g_counts.graphics_attach == 2);
  CHECK(rex::test::g_counts.graphics_detach == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "RequestTitleRestart after a restart ran queues another",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  for (rex::i32 round = 1; round <= 2; ++round) {
    REQUIRE(rex::app::RequestTitleRestart());
    for (int frame = 0; frame < 200 && rex::test::g_counts.graphics_attach < round + 1; ++frame) {
      app.RunFrame();
    }
    CHECK(rex::test::g_counts.graphics_attach == round + 1);
  }
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "RequestTitleRestart after shutdown was requested does nothing",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  rex::app::RequestShutdown(0);
  CHECK_FALSE(rex::app::RequestTitleRestart());
  CHECK(app.Shutdown() == 0);
  CHECK(rex::test::g_counts.graphics_attach == 1);
}

REX_TEST_CASE_METHOD(StepFixture, "RequestTitleRestart with no running title app does nothing",
                     "[ui][title_app]") {
  CHECK_FALSE(rex::app::RequestTitleRestart());
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  CHECK_FALSE(rex::app::RequestTitleRestart());
  CHECK(app.Shutdown() == 0);
  CHECK_FALSE(rex::app::RequestTitleRestart());
}

REX_TEST_CASE("RequestTitleRestart after a failed LaunchTitle does nothing", "[ui][title_app]") {
  {
    FooApp app;
    REQUIRE(Open(app));
    REQUIRE_FALSE(app.LaunchTitle());
    CHECK_FALSE(rex::app::RequestTitleRestart());
    CHECK(app.Shutdown() == 1);
  }
  CHECK_FALSE(rex::app::RequestTitleRestart());
}

REX_TEST_CASE_METHOD(StepFixture, "the system accessor macros return what REX_INTERFACE returns",
                     "[ui][title_app]") {
  CHECK(REX_UI() == nullptr);
  CHECK(REX_INPUT() == nullptr);
  CHECK(REX_GRAPHICS() == nullptr);
  CHECK(REX_AUDIO() == nullptr);
  CHECK(REX_FILES() == nullptr);
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  CHECK(REX_UI() != nullptr);
  CHECK(REX_UI() == REX_INTERFACE(rex::ui::IUISystem));
  CHECK(REX_INPUT() != nullptr);
  CHECK(REX_INPUT() == REX_INTERFACE(rex::hid::IInputSystem));
  CHECK(REX_GRAPHICS() != nullptr);
  CHECK(REX_GRAPHICS() == REX_INTERFACE(rex::gpu::IGraphicsSystem));
  CHECK(REX_AUDIO() != nullptr);
  CHECK(REX_AUDIO() == REX_INTERFACE(rex::apu::IAudioSystem));
  CHECK(REX_FILES() != nullptr);
  CHECK(REX_FILES() == REX_INTERFACE(rex::filesystem::IFileSystemFactory));
  CHECK(app.Shutdown() == 0);
  CHECK(REX_UI() == nullptr);
  CHECK(REX_INPUT() == nullptr);
  CHECK(REX_GRAPHICS() == nullptr);
  CHECK(REX_AUDIO() == nullptr);
  CHECK(REX_FILES() == nullptr);
}

REX_TEST_CASE_METHOD(StepFixture, "title app main runs frames before launch", "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  for (int frame = 0; frame < 3; ++frame) {
    REQUIRE(app.RunFrame());
    CHECK(app.GetPhase() == rex::app::AppPhase::kRunning);
    CHECK(rex::test::g_counts.graphics_attach == 0);
  }
  REQUIRE(app.LaunchTitle());
  CHECK(rex::test::g_counts.graphics_attach == 1);
  CHECK(app.Shutdown() == 0);
}

namespace {

std::atomic<rex::i32> g_startup_boxes{0};

void CountStartupBox(rex::MessageType, std::string_view) {
  ++g_startup_boxes;
}

struct StartupBoxScope {
  StartupBoxScope() {
    g_startup_boxes = 0;
    previous = rex::detail::SetMessageBoxForTest(&CountStartupBox);
  }
  ~StartupBoxScope() { rex::detail::SetMessageBoxForTest(previous); }

  rex::detail::MessageBoxFunction previous;
};

class FailingStartApp : private rex::test::CodeHolder,
                        public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  FailingStartApp(bool missing_module, bool headless_setting)
      : CodeHolder({}),
        ObjectApp("failing_start", GetCode()),
        missing_module_(missing_module),
        headless_setting_(headless_setting) {}

  rex::Result<void> Start(std::vector<std::string> args) {
    return Init(rex::CLIArgList::Parse(std::span<const std::string>(args)));
  }

 protected:
  rex::AppSysRequirements GetRequirements() const override { return {}; }

  void OnModules(std::vector<std::string>& modules) override {
    ObjectApp::OnModules(modules);
    if (missing_module_) {
      modules.push_back("rexmissing");
    }
  }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, ""));
    if (headless_setting_) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
    }
    return rex::Err<void>(rex::ErrorCategory::kConfig, "configure failed");
  }

 private:
  bool missing_module_;
  bool headless_setting_;
};

}  // namespace

REX_TEST_CASE("A failed startup with ui.driver none shows no box", "[ui][title_app]") {
  StartupBoxScope scope;
  {
    FailingStartApp app(false, true);
    REQUIRE_FALSE(app.Start({}));
    CHECK(app.Shutdown() == 1);
  }
  CHECK(g_startup_boxes == 0);
}

REX_TEST_CASE("A module that fails to load with --ui.driver=none shows no box", "[ui][title_app]") {
  StartupBoxScope scope;
  {
    FailingStartApp app(true, false);
    REQUIRE_FALSE(app.Start({"--ui.driver=none"}));
    CHECK(app.Shutdown() == 1);
  }
  CHECK(g_startup_boxes == 0);
}

REX_TEST_CASE("A module that fails to load shows one box", "[ui][title_app]") {
  StartupBoxScope scope;
  {
    FailingStartApp app(true, false);
    REQUIRE_FALSE(app.Start({}));
    CHECK(app.Shutdown() == 1);
  }
  CHECK(g_startup_boxes == 1);
}

// ---- launch menu (LAUNCH-MENU-PLAN.md section 8) ----

namespace {

class MenuStepApp : private rex::test::CodeHolder,
                    public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  explicit MenuStepApp(const rex::ppc::PPCImage& image)
      : CodeHolder(image), ObjectApp("menu_steps", GetCode()) {
    rex::test::WriteTitle(folder_.path / "game");
  }

  rex::Result<void> Start(std::vector<std::string> args) {
    return Init(rex::CLIArgList::Parse(std::span<const std::string>(args)));
  }

  void Restart() { RestartTitle(); }

  std::filesystem::path Folder() const { return folder_.path; }

  std::function<void()> on_launch_settings;
  /** title.required_update, set in OnConfigure as a title does; empty sets nothing. */
  std::string required_update;
  /** saves.default_player_name_file; empty reads none. */
  std::string default_name_file;
  std::string input_driver = "count";

 protected:
  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    ObjectApp::OnRegisterModules(providers);
    providers.push_back(&provider_);
    providers.push_back(&pads_);
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "kernel.user_language", "0"));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                  (folder_.path / "game").string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "app.user_root",
                                  (folder_.path / "user").string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "app.cache_root",
                                  (folder_.path / "cache").string()));
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle,
                                                 (folder_.path / "menu_steps.toml").string()));
    // Never the home folder's own file of whoever runs the tests.
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "saves.root_file", ""));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "saves.default_player_name_file",
                                  default_name_file));
    if (!required_update.empty()) {
      REX_TRY_VOID(
          settings.SetText(rex::SettingLayer::kTitle, "title.required_update", required_update));
    }
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "count"));
    REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, input_driver));
    REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "count"));
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "count");
  }

  void OnLaunchSettings() override {
    g_steps.push_back(GetTitleRuntime().IsLoaded() ? "launch settings after load"
                                                   : "launch settings");
    if (on_launch_settings) {
      on_launch_settings();
    }
  }

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime&) override {
    g_steps.push_back("launch");
    return rex::Ok();
  }

 private:
  rex::test::TempFolder folder_{"rex_menu_steps_"};
  rex::test::CountingProvider provider_;
  rex::test_input::FakeProvider pads_;
};

std::vector<std::string> LaunchAndCaptureLog(MenuStepApp& app) {
  rex::log::LogCaptureSink sink;
  auto guard = REX_LOGGER().AddSink(sink);
  const bool launched = static_cast<bool>(app.LaunchTitle());
  guard.Reset();
  std::vector<rex::log::CapturedMessage> captured;
  sink.CopySince(0, captured);
  std::vector<std::string> lines;
  for (const auto& line : captured) {
    lines.push_back(line.text);
  }
  REQUIRE(launched);
  return lines;
}

bool AnyLine(const std::vector<std::string>& lines, std::string_view part) {
  return std::ranges::any_of(
      lines, [&](const std::string& line) { return line.find(part) != std::string::npos; });
}

}  // namespace

// The made-up header of a title update patch, up to its delta descriptor's target version.
void WriteTitleUpdatePatch(const std::filesystem::path& file, rex::u32 number) {
  std::vector<rex::u8> bytes(0x100, 0);
  const auto put = [&bytes](size_t at, rex::u32 value) {
    for (size_t i = 0; i < 4; ++i) {
      bytes[at + i] = static_cast<rex::u8>(value >> (24 - 8 * i));
    }
  };
  put(0x00, 0x58455832);   // 'XEX2'
  put(0x08, 0x100);        // header size
  put(0x14, 1);            // one optional header:
  put(0x18, 0x000005FF);   // the delta patch descriptor,
  put(0x1C, 0x40);         // at this offset
  put(0x40, 0x5C);         // its size
  put(0x44, number << 8);  // target version 0.0.number.0
  std::ofstream(file, std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: the Title update line gives the update's number",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  const auto line = [] {
    for (const auto& [label, text] : rex::launch::GetLaunchMenu().GetInfoLines()) {
      if (label == "Title update") {
        return text;
      }
    }
    return std::string();
  };
  CHECK(line().empty());
  WriteTitleUpdatePatch(app.GetGameRoot() / "default.xexp", 4);
  CHECK(line() == "version 4");
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: off by default, OnLaunchSettings before the launch",
                     "[ui][title_app][launch_menu]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({}));
  const auto lines = LaunchAndCaptureLog(app);
  CHECK_FALSE(AnyLine(lines, "launch menu:"));
  CHECK(g_steps == std::vector<std::string>{"launch settings", "launch"});
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: shown with launch.menu, its countdown starts the game",
                     "[ui][title_app][launch_menu]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.menu_timeout=1"}));
  // Seen before: without the player's file the menu waits instead.
  const std::filesystem::path user_file = REX_PATHS().user_config_file.Get();
  REQUIRE_FALSE(user_file.empty());
  std::filesystem::create_directories(user_file.parent_path());
  std::ofstream(user_file).close();
  const auto start = std::chrono::steady_clock::now();
  const auto lines = LaunchAndCaptureLog(app);
  CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(900));
  CHECK(AnyLine(lines, "launch menu: shown"));
  CHECK(AnyLine(lines, "launch menu: started with"));
  CHECK(AnyLine(lines, "(countdown)"));
  CHECK(AnyLine(lines, "Show at start Yes"));
  CHECK(g_steps == std::vector<std::string>{"launch settings", "launch"});
  // A restart goes straight in and derives its settings again.
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  rex::log::LogCaptureSink sink;
  auto guard = REX_LOGGER().AddSink(sink);
  const auto shown_count = [&sink] {
    std::vector<rex::log::CapturedMessage> captured;
    sink.CopySince(0, captured);
    return std::ranges::count_if(captured, [](const auto& line) {
      return line.text.find("launch menu: shown") != std::string::npos;
    });
  };
  const auto before = shown_count();
  app.Restart();
  CHECK(shown_count() == before);
  guard.Reset();
  CHECK(g_steps ==
        std::vector<std::string>{"launch settings", "launch", "launch settings", "launch"});
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: the first time, it waits with no countdown",
                     "[ui][title_app][launch_menu]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.menu_timeout=1"}));
  // Longer than the countdown: only the shutdown request ends the menu.
  std::thread stop([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(1800));
    rex::app::RequestShutdown(0);
  });
  const auto lines = LaunchAndCaptureLog(app);
  stop.join();
  CHECK(AnyLine(lines, "countdown 0 s"));
  CHECK(AnyLine(lines, "launch menu: closed by a shutdown request"));
  CHECK_FALSE(AnyLine(lines, "launch menu: started with"));
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: what a second pad holds as it connects is no key",
                     "[ui][title_app][launch_menu]") {
  using rex::test_input::Buttons;
  using rex::test_input::g_fake;
  using rex::test_input::MakePad;
  g_fake = {};
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  app.input_driver = "fake_a";
  // The first time, so that no countdown starts the game: only A or Start does, on Play.
  REQUIRE(app.Start({"--launch.menu=true"}));
  std::atomic<bool> started{false};
  std::atomic<bool> pressed{false};
  // One step at a time on the UI thread, each once the menu has read the pads of the one before.
  const auto step = std::make_shared<std::function<void()>>([&app, &pressed, phase = 0,
                                                             seen = u64{0}]() mutable {
    std::map<u64, u64>& reads = g_fake[0].reads;
    if (phase == 0 && app.GetUI().HasDialogs()) {
      phase = 1;
      seen = reads[1];
    } else if (phase == 1 && reads[1] > seen) {
      phase = 2;
      seen = reads[2];
      g_fake[0].states[2] = Buttons(rex::hid::kPadA);
      g_fake[0].devices.push_back(MakePad(2, 1));
      ++g_fake[0].revision;
    } else if (phase == 2 && reads[2] > seen + 1) {
      phase = 3;
      seen = reads[2];
      g_fake[0].states[2] = Buttons(0);
    } else if (phase == 3 && reads[2] > seen) {
      phase = 4;
      pressed = true;
      g_fake[0].states[2] = Buttons(rex::hid::kPadA);
    }
  });
  std::thread player([&started, step] {
    // The limit only ends a run that is stuck.
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!started && std::chrono::steady_clock::now() < limit) {
      g_fake[0].context->PostToUIThread([step] { (*step)(); });
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!started) {
      rex::app::RequestShutdown(0);
    }
  });
  bool pressed_before_start = false;
  app.on_launch_settings = [&] {
    pressed_before_start = pressed;
    started = true;
  };
  const auto lines = LaunchAndCaptureLog(app);
  player.join();
  CHECK(started);
  CHECK(pressed_before_start);
  CHECK(AnyLine(lines, "launch menu: started with"));
  CHECK(app.Shutdown() == 0);
  g_fake = {};
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: launch.skip and show_at_start off skip it",
                     "[ui][title_app][launch_menu]") {
  {
    MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    REQUIRE(app.Start({"--launch.menu=true", "--launch.skip=true"}));
    const auto lines = LaunchAndCaptureLog(app);
    CHECK(AnyLine(lines, "launch menu: skipped for this start"));
    CHECK_FALSE(AnyLine(lines, "launch menu: shown"));
    CHECK(app.Shutdown() == 0);
  }
  g_steps.clear();
  {
    MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    REQUIRE(app.Start({"--launch.menu=true", "--launch.show_at_start=false",
                       "--launch.hold_check_ms=50"}));
    const auto lines = LaunchAndCaptureLog(app);
    CHECK(AnyLine(lines, "launch menu: not shown"));
    CHECK(g_steps == std::vector<std::string>{"launch settings", "launch"});
    CHECK(app.Shutdown() == 0);
  }
}

REX_TEST_CASE_METHOD(StepFixture,
                     "launch menu: open hooks run once as it shows, with the entry's title ID, "
                     "before the title loads",
                     "[ui][title_app][launch_menu]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.menu_timeout=1"}));
  const std::filesystem::path user_file = REX_PATHS().user_config_file.Get();
  REQUIRE_FALSE(user_file.empty());
  std::filesystem::create_directories(user_file.parent_path());
  std::ofstream(user_file).close();
  std::vector<std::string> opened;
  rex::launch::GetLaunchMenu().AddOpenHook(
      [&opened, &app](const rex::launch::LaunchMenuOpening& o) {
        opened.push_back(std::format("{} {}", o.title_id ? std::format("{:08X}", *o.title_id)
                                                         : std::string("none"),
                                     app.GetTitleRuntime().IsLoaded() ? "loaded" : "not loaded"));
        g_steps.push_back("menu open");
      });
  const auto lines = LaunchAndCaptureLog(app);
  CHECK(opened == std::vector<std::string>{std::format("{:08X} not loaded", rex::test::kTitleId)});
  CHECK(AnyLine(lines, std::format("launch menu: opening (title ID {:08X})", rex::test::kTitleId)));
  CHECK(g_steps == std::vector<std::string>{"menu open", "launch settings", "launch"});
  // A restart goes straight in: the hooks do not run again.
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.Restart();
  CHECK(opened.size() == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: open hooks do not run when it is skipped or hidden",
                     "[ui][title_app][launch_menu]") {
  const std::vector<std::vector<std::string>> starts = {
      {},
      {"--launch.menu=false"},
      {"--launch.menu=true", "--launch.skip=true"},
      {"--launch.menu=true", "--launch.show_at_start=false", "--launch.hold_check_ms=50"},
  };
  for (const auto& args : starts) {
    g_steps.clear();
    MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    REQUIRE(app.Start(args));
    int opened = 0;
    rex::launch::GetLaunchMenu().AddOpenHook(
        [&opened](const rex::launch::LaunchMenuOpening&) { ++opened; });
    const auto lines = LaunchAndCaptureLog(app);
    CHECK(opened == 0);
    CHECK_FALSE(AnyLine(lines, "launch menu: opening"));
    CHECK(g_steps == std::vector<std::string>{"launch settings", "launch"});
    CHECK(app.Shutdown() == 0);
  }
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: a skip check skips it with its reason",
                     "[ui][title_app][launch_menu]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--launch.menu=true"}));
  rex::launch::GetLaunchMenu().AddSkipCheck([] { return std::string("no presenter here"); });
  const auto lines = LaunchAndCaptureLog(app);
  CHECK(AnyLine(lines, "launch menu: skipped, no presenter here"));
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "launch menu: a shutdown during the menu loads no title",
                     "[ui][title_app][launch_menu]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.menu_timeout=0"}));
  std::jthread stopper([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    rex::app::RequestShutdown(0);
  });
  REQUIRE(app.LaunchTitle());
  stopper.join();
  CHECK(g_steps.empty());
  CHECK_FALSE(app.GetTitleRuntime().IsLoaded());
  app.Run();
  CHECK(app.Shutdown() == 0);
}

namespace {

class RefusingLaunchApp final : public StepApp {
 public:
  using StepApp::StepApp;

 protected:
  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime&) override {
    return rex::Err<void>(rex::ErrorCategory::kRuntime, "launch refused");
  }

  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
    g_steps.push_back(title.IsLoaded() && !title.IsRunning() ? "unload" : "unload out of order");
  }
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "a failed OnTitleLaunch unloads the title through OnTitleUnload",
                     "[ui]") {
  StartupBoxScope scope;
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  RefusingLaunchApp app(code);
  REQUIRE(app.Start());
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message == "launch refused");
  CHECK(std::ranges::count(g_steps, "unload") == 1);
  app.Shutdown();
  CHECK(std::ranges::count(g_steps, "unload") == 1);
}

namespace {

class CountedCode final : public rex::kernel::RecompiledModule {
 public:
  explicit CountedCode(const rex::ppc::PPCImage& image) : RecompiledModule("counted_code", image) {}

  rex::Result<void> Init() override {
    ++inits;
    if (fail_inits > 0) {
      --fail_inits;
      return rex::Err(rex::ErrorCategory::kRuntime, "init refused");
    }
    return rex::Ok();
  }

  void Shutdown() override { ++shutdowns; }

  rex::Result<void> AttachTitle(rex::kernel::TitleRuntime&) override {
    ++attaches;
    if (fail_attaches > 0) {
      --fail_attaches;
      return rex::Err(rex::ErrorCategory::kRuntime, "attach refused");
    }
    return rex::Ok();
  }

  void DetachTitle(rex::kernel::TitleRuntime&) override {
    ++detaches;
    g_steps.push_back("detach");
  }

  rex::i32 inits = 0;
  rex::i32 fail_inits = 0;
  rex::i32 fail_attaches = 0;
  rex::i32 shutdowns = 0;
  rex::i32 attaches = 0;
  rex::i32 detaches = 0;
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "TitleApp adds its recompiled module once across a restart",
                     "[ui]") {
  CountedCode code(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  CHECK(code.inits == 0);
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(code.inits == 1);
  app.Restart();
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 2; }));
  CHECK(code.inits == 1);
  CHECK(code.attaches == 2);
  CHECK(code.detaches == 1);
  CHECK(code.shutdowns == 0);
  CHECK(app.Shutdown() == 0);
  CHECK(code.shutdowns == 1);
  CHECK(code.detaches == 2);
}

REX_TEST_CASE_METHOD(StepFixture, "OnTitleUnload runs before DetachTitle", "[ui]") {
  CountedCode code(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(app.Shutdown() == 0);
  const auto unload = std::ranges::find(g_steps, "unload");
  const auto detach = std::ranges::find(g_steps, "detach");
  REQUIRE(unload != g_steps.end());
  REQUIRE(detach != g_steps.end());
  CHECK(unload < detach);
  CHECK(std::ranges::count(g_steps, "detach") == 1);
}

REX_TEST_CASE("A TitleApp that did not run Init reports an error from Load and does not stop",
              "[ui]") {
  rex::test::TitleBoot boot;
  FailingStartApp app(false, true);
  const auto loaded = app.GetTitleRuntime().Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("the app is not running") != std::string::npos);
  CHECK_FALSE(app.GetTitleRuntime().IsLoaded());
}

REX_TEST_CASE_METHOD(StepFixture, "TitleApp adds its recompiled module again after a failed add",
                     "[ui]") {
  StartupBoxScope scope;
  CountedCode code(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  code.fail_inits = 1;
  StepApp app(code);
  REQUIRE(app.Start());
  const auto first = app.LaunchTitle();
  REQUIRE_FALSE(first);
  CHECK(first.error().message.find("init refused") != std::string::npos);
  CHECK(code.inits == 1);
  REQUIRE(app.LaunchTitle());
  CHECK(code.inits == 2);
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.Shutdown();
}

namespace {

// A made-up save of the test title, waiting in the app's default drop folder.
std::filesystem::path DropSave(const MenuStepApp& app) {
  const std::filesystem::path package = app.Folder() / "user" / "import" / "SLOT1";
  std::filesystem::create_directories(package.parent_path());
  std::filesystem::copy_file(rex::test::GetFixtureFolder() / "stfs_con.bin", package);
  std::fstream stream(package, std::ios::in | std::ios::out | std::ios::binary);
  rex::filesystem::XContentPackageHeader header;
  stream.read(reinterpret_cast<char*>(&header), sizeof(header));
  header.metadata.execution_info.title_id = rex::test::kTitleId;
  header.metadata.content_type = rex::kernel::XContentType::kSavedGame;
  stream.seekp(0);
  stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
  REQUIRE(stream);
  return package;
}

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "a waiting save is not imported unless the player asks",
                     "[ui][title_app][save]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.menu_timeout=1"}));
  const std::filesystem::path package = DropSave(app);
  // Seen before, so the menu counts down instead of waiting for the player.
  std::ofstream(app.Folder() / "user" / "settings.toml");
  const auto lines = LaunchAndCaptureLog(app);
  // Counted in the menu (the Save set row notes it; the import itself is on the Game management
  // page, SAVE-MANAGEMENT-PLAN.md), and the countdown leaves it where it is.
  CHECK(AnyLine(lines, "launch menu: 1 save(s) waiting to be imported"));
  CHECK(AnyLine(lines, "Save set Main save"));
  CHECK_FALSE(AnyLine(lines, "Import saves"));
  CHECK(std::filesystem::exists(app.Folder() / "user" / "saves" / "main" / "set.toml"));
  // A "Yes" picked in the menu must not end up in the player's settings file.
  const auto setting = REX_SETTINGS().Find("title.import_saves");
  REQUIRE(setting);
  CHECK((*setting)->GetConstraints().no_save);
  CHECK(std::filesystem::exists(package));
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "title.import_saves imports the waiting save once",
                     "[ui][title_app][save]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--title.import_saves=true"}));
  const std::filesystem::path package = DropSave(app);
  REQUIRE(app.LaunchTitle());
  CHECK_FALSE(std::filesystem::exists(package));
  const auto saves = app.GetTitleRuntime().GetContentManager().ListContent(
      1, 0xB13EBABEBABEBABE, rex::kernel::XContentType::kSavedGame, rex::test::kTitleId);
  REQUIRE(saves.size() == 1);
  CHECK(saves[0].GetFileName() == "SLOT1");

  const std::filesystem::path again = DropSave(app);
  app.Restart();
  CHECK(std::filesystem::exists(again));
  CHECK(app.Shutdown() == 0);
}

namespace {

std::array<rex::u8, 0x14> DigestOf(rex::u8 byte) {
  std::array<rex::u8, 0x14> digest{};
  digest.fill(byte);
  return digest;
}

rex::ppc::PPCImage VariantImage(const char* name, rex::u8 digest) {
  rex::ppc::PPCImage image = rex::test::MakeTitleImage(rex::test::kDelayingEntry, DigestOf(digest));
  image.variant = name;
  return image;
}

/** Two variants that differ in their section digest. */
struct TwoVariants {
  CountedCode first{VariantImage("alpha", 0x11)};
  CountedCode second{VariantImage("beta", 0x22)};
  std::array<rex::kernel::RecompiledModule*, 2> modules{&first, &second};
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "TitleApp selects the variant whose digest matches", "[ui]") {
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x22));
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(variants.first.inits == 0);
  CHECK(variants.second.inits == 1);
  CHECK(variants.second.attaches == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "Load logs the variant with the disc fields of the executable",
                     "[ui]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x22));
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(app.Shutdown() == 0);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  CHECK(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.text.contains("Variant beta, media ID ") && entry.text.contains(", disc 0 of 0");
  }));
}

REX_TEST_CASE_METHOD(StepFixture,
                     "TitleApp refuses an image that matches no variant and lists the variants",
                     "[ui]") {
  StartupBoxScope scope;
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x33));
  REQUIRE(app.Start());
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  const std::string message = launched.error().message;
  CHECK(message.contains("no variant has the section digest " + std::string(40, '3')));
  CHECK(message.contains("the variants are alpha (" + std::string(40, '1') + "), beta (" +
                         std::string(40, '2') + ")"));
  CHECK(variants.first.inits == 0);
  CHECK(variants.second.inits == 0);
  app.Shutdown();
}

REX_TEST_CASE_METHOD(
    StepFixture,
    "TitleApp with several variants refuses a game executable whose digest cannot be read",
    "[ui]") {
  StartupBoxScope scope;
  for (const auto game : {StepApp::Game::kUnreadable, StepApp::Game::kMissing}) {
    TwoVariants variants;
    StepApp app(variants.modules, DigestOf(0x11), game);
    REQUIRE(app.Start());
    const auto launched = app.LaunchTitle();
    REQUIRE_FALSE(launched);
    INFO(launched.error().message);
    CHECK(launched.error().message.contains("the variant cannot be selected, "));
    if (game == StepApp::Game::kMissing) {
      CHECK(launched.error().message.contains(
          "the game executable is missing or has no section digest"));
    }
    CHECK(variants.first.inits == 0);
    CHECK(variants.second.inits == 0);
    app.Shutdown();
  }
}

REX_TEST_CASE_METHOD(
    StepFixture,
    "TitleApp with several variants says the digest cannot be read when the failed read has no message",
    "[ui]") {
  StartupBoxScope scope;
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x11));
  REQUIRE(app.Start());
  auto* services = const_cast<rex::kernel::KernelServices*>(rex::kernel::GetKernelServices());
  REQUIRE(services != nullptr);
  rex::filesystem::IFileSystemFactory* real = services->file_system;
  rex::test::SilentFailureFiles silent(*real);
  services->file_system = &silent;
  const auto launched = app.LaunchTitle();
  services->file_system = real;
  REQUIRE_FALSE(launched);
  INFO(launched.error().message);
  CHECK(launched.error().message.contains("the section digest cannot be read"));
  CHECK_FALSE(launched.error().message.contains("missing or has no section digest"));
  CHECK(variants.first.inits == 0);
  CHECK(variants.second.inits == 0);
  app.Shutdown();
}

REX_TEST_CASE_METHOD(StepFixture, "TitleApp refuses a second Load of another variant", "[ui]") {
  StartupBoxScope scope;
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x11));
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.UnloadTitle();
  rex::test::WriteTitle(app.GetGameRoot(), DigestOf(0x22));
  const auto other = app.LaunchTitle();
  REQUIRE_FALSE(other);
  CHECK(other.error().message.contains(
      "variant beta cannot load, variant alpha was selected earlier in this run, request a "
      "reload to switch"));
  CHECK(variants.second.inits == 0);
  rex::test::WriteTitle(app.GetGameRoot(), DigestOf(0x11));
  REQUIRE(app.LaunchTitle());
  CHECK(variants.first.inits == 1);
  app.Shutdown();
}

REX_TEST_CASE_METHOD(StepFixture, "TitleApp refuses another variant after a Load that failed",
                     "[ui]") {
  StartupBoxScope scope;
  TwoVariants variants;
  variants.first.fail_attaches = 1;
  StepApp app(variants.modules, DigestOf(0x11));
  REQUIRE(app.Start());
  const auto failed = app.LaunchTitle();
  REQUIRE_FALSE(failed);
  CHECK(failed.error().message.contains("attach refused"));
  CHECK(variants.first.attaches == 1);
  rex::test::WriteTitle(app.GetGameRoot(), DigestOf(0x22));
  const auto other = app.LaunchTitle();
  REQUIRE_FALSE(other);
  CHECK(other.error().message.contains(
      "variant beta cannot load, variant alpha was selected earlier in this run, request a "
      "reload to switch"));
  CHECK(variants.second.inits == 0);
  app.Shutdown();
}

namespace {

/** Records the title events of a title app in the steps. */
class StepEvents final : public rex::Module, public rex::kernel::ITitleEvents {
 public:
  REX_MODULE_NAME("step_events")
  REX_SERVES(rex::kernel::ITitleEvents)

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime&) override {
    g_steps.emplace_back("module launch");
    if (fail_launch) {
      return rex::Err(rex::ErrorCategory::kRuntime, "module 'step_events' refused the launch");
    }
    return rex::Ok();
  }

  void OnTitleUnload(rex::kernel::TitleRuntime&, rex::kernel::TitleUnloadReason reason) override {
    g_steps.push_back(
        std::format("module unload {}", rex::kernel::GetTitleUnloadReasonName(reason)));
  }

  bool fail_launch = false;
};

class EventStepApp final : public StepApp {
 public:
  EventStepApp(rex::kernel::RecompiledModule& code, StepEvents& events)
      : StepApp(code), events_(events) {}

 protected:
  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    StepApp::OnRegisterModules(providers);
    providers.push_back(&events_);
  }

 private:
  StepEvents& events_;
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture,
                     "the title app hooks run before the module launch and after the module "
                     "unload",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepEvents events;
  EventStepApp app(code, events);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(app.Shutdown() == 0);
  CHECK(g_steps == std::vector<std::string>{"configure", "init", "launch", "module launch",
                                            "module unload app_stop", "unload", "shutdown"});
}

REX_TEST_CASE_METHOD(StepFixture, "a module gets the unload reason of each title app step",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepEvents events;
  EventStepApp app(code, events);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.UnloadTitle();
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 2; }));
  app.Restart();
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 3; }));
  CHECK(app.GetTitleRuntime().IsRunning());
  CHECK(app.Shutdown() == 0);
  std::vector<std::string> module_steps;
  std::ranges::copy_if(g_steps, std::back_inserter(module_steps),
                       [](const std::string& step) { return step.starts_with("module "); });
  CHECK(module_steps == std::vector<std::string>{"module launch", "module unload title_exit",
                                                 "module launch", "module unload restart",
                                                 "module launch", "module unload app_stop"});
}

REX_TEST_CASE_METHOD(StepFixture,
                     "a module that fails the title launch gets no unload and the app gets "
                     "OnTitleUnload",
                     "[ui][title_app]") {
  StartupBoxScope scope;
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepEvents events;
  events.fail_launch = true;
  EventStepApp app(code, events);
  REQUIRE(app.Start());
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message ==
        "a module failed the title launch, module 'step_events' refused the launch");
  app.Shutdown();
  CHECK(g_steps == std::vector<std::string>{"configure", "init", "launch", "module launch",
                                            "unload", "shutdown"});
}

namespace {

/** Unloads the title again from its own OnTitleUnload and records the phase around it. */
class NestedUnloadApp final : public StepApp {
 public:
  using StepApp::StepApp;

  std::vector<rex::app::AppPhase> phases;

 protected:
  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
    StepApp::OnTitleUnload(title);
    phases.push_back(GetPhase());
    UnloadTitle();
    phases.push_back(GetPhase());
  }
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture,
                     "UnloadTitle from OnTitleUnload keeps the title stop phase until the unload "
                     "ends",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  NestedUnloadApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.UnloadTitle();
  CHECK(app.phases == std::vector<rex::app::AppPhase>{rex::app::AppPhase::kTitleStop,
                                                      rex::app::AppPhase::kTitleStop});
  CHECK(app.GetPhase() == rex::app::AppPhase::kRunning);
  CHECK_FALSE(app.GetTitleRuntime().IsLoaded());
  CHECK(app.Shutdown() == 0);
  CHECK(g_steps == std::vector<std::string>{"configure", "init", "launch", "unload", "shutdown"});
}

REX_TEST_CASE_METHOD(StepFixture,
                     "UnloadTitle from OnTitleUnload during Shutdown keeps the shutdown phase",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  NestedUnloadApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(app.Shutdown() == 0);
  CHECK(app.phases == std::vector<rex::app::AppPhase>{rex::app::AppPhase::kShutdown,
                                                      rex::app::AppPhase::kShutdown});
  CHECK(app.GetPhase() == rex::app::AppPhase::kShutdown);
  CHECK(g_steps == std::vector<std::string>{"configure", "init", "launch", "unload", "shutdown"});
}

// ---- the game files check (a title update missing or another one) ----

namespace {

using Digest = std::array<rex::u8, 0x14>;

Digest MadeUpDigest(rex::u8 first) {
  Digest digest{};
  for (size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<rex::u8>(first + i);
  }
  return digest;
}

constexpr std::string_view kRequired = "Made-up Update 7 (XEX 0.0.7.0)";

std::vector<std::string> CaptureLaunch(MenuStepApp& app, std::chrono::milliseconds* took) {
  rex::log::LogCaptureSink sink;
  auto guard = REX_LOGGER().AddSink(sink);
  const auto start = std::chrono::steady_clock::now();
  const bool launched = static_cast<bool>(app.LaunchTitle());
  *took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                start);
  guard.Reset();
  std::vector<rex::log::CapturedMessage> captured;
  sink.CopySince(0, captured);
  std::vector<std::string> lines;
  for (const auto& line : captured) {
    lines.push_back(line.text);
  }
  CHECK(launched);
  return lines;
}

/** The longest any wait on the game files screen may take, so a screen that never answers
 * fails the test instead of hanging it. Generous: it is only reached by a failure. */
constexpr auto kScreenWait = std::chrono::seconds(30);

/**
 * Waits until the game files screen has sampled the pads frames more times than from, so it has
 * seen what the test set before. False when the run shut down first (the screen quit) or the wait
 * ran out.
 */
bool ScreenSampled(rex::u64 from, rex::u64 frames) {
  const auto end = std::chrono::steady_clock::now() + kScreenWait;
  while (rex::app::GameFilesScreenSamples() < from + frames) {
    if (rex::app::IsShutdownRequested() || std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return !rex::app::IsShutdownRequested();
}

/** Waits until the run has asked to shut down. False when the wait ran out. */
bool ShutdownSeen() {
  const auto end = std::chrono::steady_clock::now() + kScreenWait;
  while (!rex::app::IsShutdownRequested()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

/**
 * Runs a test's pad actions on a thread while the app shows the screen. A wait that runs out
 * shuts the run down, so the launch returns, and is reported in timed_out.
 */
class ScreenDriver {
 public:
  explicit ScreenDriver(std::function<bool()> actions)
      : thread_([this, actions = std::move(actions)] {
          if (!actions() && !rex::app::IsShutdownRequested()) {
            timed_out = true;
            rex::app::RequestShutdown(0);
          }
        }) {}
  ~ScreenDriver() { Join(); }
  void Join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  std::atomic<bool> timed_out{false};

 private:
  std::thread thread_;
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture,
                     "game files check: without the launch menu a missing update ends the run at "
                     "once with one line",
                     "[ui][title_app][game_files]") {
  const Digest base = MadeUpDigest(0x01);
  const Digest updated = MadeUpDigest(0x61);
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, updated));
  app.required_update = std::string(kRequired);
  REQUIRE(app.Start({}));
  rex::test::WriteTitle(app.Folder() / "game", base);
  std::chrono::milliseconds took{};
  const auto lines = CaptureLaunch(app, &took);
  CHECK(took < std::chrono::seconds(5));
  CHECK(rex::app::IsShutdownRequested());
  CHECK(g_steps == std::vector<std::string>{"launch settings"});
  const auto line = std::ranges::find_if(lines, [](const std::string& text) {
    return text.find("game files check: Title update needed") != std::string::npos;
  });
  REQUIRE(line != lines.end());
  CHECK(line->find(kRequired) != std::string::npos);
  CHECK(line->find(rex::ppc::FormatSectionDigest(base)) != std::string::npos);
  CHECK(line->find(rex::ppc::FormatSectionDigest(updated)) != std::string::npos);
  CHECK_FALSE(AnyLine(lines, "the screen is shown"));
  CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kGameFilesMismatch));
}

REX_TEST_CASE_METHOD(StepFixture,
                     "game files check: with the launch menu and a window, the screen waits for "
                     "a pad button",
                     "[ui][title_app][game_files]") {
  const Digest base = MadeUpDigest(0x01);
  const Digest updated = MadeUpDigest(0x61);
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, updated));
  app.required_update = std::string(kRequired);
  // launch.skip: no launch menu this start, the screen still shows.
  REQUIRE(app.Start({"--launch.menu=true", "--launch.skip=true"}));
  rex::test::WriteTitle(app.Folder() / "game", base);
  rex::test::WriteDigestPatch(app.Folder() / "game" / "default.xex", MadeUpDigest(0x81));
  rex::test::g_pads = {rex::test::MakePad(1, 0)};
  ++rex::test::g_pad_revision;
  // A held button when the screen opens is not an answer; a later press is.
  rex::test::g_pad_buttons = rex::hid::kPadA;
  const rex::u64 frames = rex::app::GameFilesScreenSamples();
  std::atomic<bool> quit_early{false};
  ScreenDriver driver([&] {
    // The screen has seen A held for some frames, then let go: still no answer.
    if (!ScreenSampled(frames, 10)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    rex::test::g_pad_buttons = 0;
    if (!ScreenSampled(rex::app::GameFilesScreenSamples(), 3)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    // B, held until the screen answers.
    rex::test::g_pad_buttons = rex::hid::kPadB;
    const bool answered = ShutdownSeen();
    rex::test::g_pad_buttons = 0;
    return answered;
  });
  std::chrono::milliseconds took{};
  const auto lines = CaptureLaunch(app, &took);
  driver.Join();
  rex::test::g_pad_buttons = 0;
  rex::test::g_pads.clear();
  ++rex::test::g_pad_revision;
  CHECK_FALSE(quit_early);
  CHECK_FALSE(driver.timed_out);
  CHECK(AnyLine(lines, "game files check: Wrong title update"));
  CHECK(AnyLine(lines, "the screen is shown"));
  CHECK(AnyLine(lines, rex::ppc::FormatSectionDigest(MadeUpDigest(0x81))));
  CHECK(g_steps == std::vector<std::string>{"launch settings"});
  CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kGameFilesMismatch));
}

REX_TEST_CASE_METHOD(StepFixture,
                     "game files check: a direction held when the screen opens never quits it",
                     "[ui][title_app][game_files]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, MadeUpDigest(0x61)));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.skip=true"}));
  rex::test::WriteTitle(app.Folder() / "game", MadeUpDigest(0x01));
  rex::test::g_pads = {rex::test::MakePad(1, 0)};
  ++rex::test::g_pad_revision;
  // Held for over a second of the screen's frames, past the menus' key repeat (0.4 s), then let
  // go: only the later press of B is an answer.
  rex::test::g_pad_buttons = rex::hid::kPadDPadDown;
  const rex::u64 base = rex::app::GameFilesScreenSamples();
  std::atomic<bool> quit_early{false};
  std::chrono::milliseconds held{};
  ScreenDriver driver([&] {
    if (!ScreenSampled(base, 1)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    // Measured from the screen's first frame: at least 1.2 s and 10 frames of it.
    const auto shown = std::chrono::steady_clock::now();
    const rex::u64 first = rex::app::GameFilesScreenSamples();
    while (std::chrono::steady_clock::now() - shown < std::chrono::milliseconds(1200)) {
      if (rex::app::IsShutdownRequested()) {
        quit_early = true;
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!ScreenSampled(first, 10)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    held = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 shown);
    rex::test::g_pad_buttons = 0;
    if (!ScreenSampled(rex::app::GameFilesScreenSamples(), 3)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    rex::test::g_pad_buttons = rex::hid::kPadB;
    const bool answered = ShutdownSeen();
    rex::test::g_pad_buttons = 0;
    return answered;
  });
  std::chrono::milliseconds took{};
  const auto lines = CaptureLaunch(app, &took);
  driver.Join();
  rex::test::g_pad_buttons = 0;
  rex::test::g_pads.clear();
  ++rex::test::g_pad_revision;
  CHECK_FALSE(quit_early);
  CHECK_FALSE(driver.timed_out);
  CHECK(held >= std::chrono::milliseconds(1200));
  CHECK(AnyLine(lines, "the screen is shown"));
  CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kGameFilesMismatch));
}

REX_TEST_CASE_METHOD(StepFixture,
                     "game files check: closing the window on the screen still ends with the code",
                     "[ui][title_app][game_files]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, MadeUpDigest(0x61)));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.skip=true"}));
  rex::test::WriteTitle(app.Folder() / "game", MadeUpDigest(0x01));
  const rex::u64 base = rex::app::GameFilesScreenSamples();
  std::atomic<bool> quit_early{false};
  ScreenDriver driver([&] {
    // The window closes while the screen waits.
    if (!ScreenSampled(base, 3)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    rex::app::RequestShutdown(0);
    return true;
  });
  std::chrono::milliseconds took{};
  const auto lines = CaptureLaunch(app, &took);
  driver.Join();
  CHECK_FALSE(quit_early);
  CHECK_FALSE(driver.timed_out);
  CHECK(AnyLine(lines, "the screen is shown"));
  CHECK(AnyLine(lines, "game files check: Game files do not match"));
  CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kGameFilesMismatch));
}

REX_TEST_CASE_METHOD(StepFixture,
                     "game files check: a restart that finds other game files shows the screen "
                     "and ends with the code",
                     "[ui][title_app][game_files]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, MadeUpDigest(0x01)));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.skip=true"}));
  rex::test::WriteTitle(app.Folder() / "game", MadeUpDigest(0x01));
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  // The game files change while the title runs; the restart, a posted UI task, finds them.
  rex::test::WriteTitle(app.Folder() / "game", MadeUpDigest(0x41));
  rex::test::g_pads = {rex::test::MakePad(1, 0)};
  ++rex::test::g_pad_revision;
  rex::log::LogCaptureSink sink;
  auto guard = REX_LOGGER().AddSink(sink);
  const rex::u64 base = rex::app::GameFilesScreenSamples();
  std::atomic<bool> quit_early{false};
  ScreenDriver driver([&] {
    // Pressed once the restart's screen reads the pad, held until it answers.
    if (!ScreenSampled(base, 3)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    rex::test::g_pad_buttons = rex::hid::kPadB;
    const bool answered = ShutdownSeen();
    rex::test::g_pad_buttons = 0;
    return answered;
  });
  REQUIRE(rex::app::RequestTitleRestart());
  app.Run();
  driver.Join();
  rex::test::g_pad_buttons = 0;
  guard.Reset();
  rex::test::g_pads.clear();
  ++rex::test::g_pad_revision;
  std::vector<rex::log::CapturedMessage> captured;
  sink.CopySince(0, captured);
  std::vector<std::string> lines;
  for (const auto& line : captured) {
    lines.push_back(line.text);
  }
  CHECK_FALSE(quit_early);
  CHECK_FALSE(driver.timed_out);
  CHECK(std::ranges::count_if(lines, [](const std::string& line) {
          return line.find("game files check: Game files do not match") != std::string::npos;
        }) == 1);
  CHECK(AnyLine(lines, "the screen is shown"));
  CHECK_FALSE(app.GetTitleRuntime().IsRunning());
  CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kGameFilesMismatch));
}

REX_TEST_CASE_METHOD(StepFixture, "game files check: a tap shorter than a frame quits the screen",
                     "[ui][title_app][game_files]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, MadeUpDigest(0x61)));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.skip=true"}));
  rex::test::WriteTitle(app.Folder() / "game", MadeUpDigest(0x01));
  rex::test::g_pads = {rex::test::MakePad(1, 0)};
  ++rex::test::g_pad_revision;
  const rex::u64 base = rex::app::GameFilesScreenSamples();
  std::atomic<bool> quit_early{false};
  ScreenDriver driver([&] {
    if (!ScreenSampled(base, 3)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    // Down and up between two reads: the pad never reads as held.
    rex::test::g_pad_presses = rex::hid::kPadB;
    return ShutdownSeen();
  });
  std::chrono::milliseconds took{};
  const auto lines = CaptureLaunch(app, &took);
  driver.Join();
  rex::test::g_pad_presses = 0;
  rex::test::g_pads.clear();
  ++rex::test::g_pad_revision;
  CHECK_FALSE(quit_early);
  CHECK_FALSE(driver.timed_out);
  CHECK(AnyLine(lines, "the screen is shown"));
  CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kGameFilesMismatch));
}

REX_TEST_CASE_METHOD(StepFixture,
                     "game files check: a pad that connects holding a button does not quit the "
                     "screen",
                     "[ui][title_app][game_files]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, MadeUpDigest(0x61)));
  REQUIRE(app.Start({"--launch.menu=true", "--launch.skip=true"}));
  rex::test::WriteTitle(app.Folder() / "game", MadeUpDigest(0x01));
  rex::test::g_pads.clear();
  ++rex::test::g_pad_revision;
  rex::test::g_pad_buttons = rex::hid::kPadB;
  const rex::u64 base = rex::app::GameFilesScreenSamples();
  std::atomic<bool> quit_early{false};
  ScreenDriver driver([&] {
    // No pad while the screen opens; then one connects with B held.
    if (!ScreenSampled(base, 3)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    rex::test::g_pads = {rex::test::MakePad(1, 0)};
    ++rex::test::g_pad_revision;
    if (!ScreenSampled(rex::app::GameFilesScreenSamples(), 10)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    rex::test::g_pad_buttons = 0;
    if (!ScreenSampled(rex::app::GameFilesScreenSamples(), 3)) {
      quit_early = rex::app::IsShutdownRequested();
      return quit_early.load();
    }
    // A new press: held until the screen answers it.
    rex::test::g_pad_buttons = rex::hid::kPadB;
    const bool answered = ShutdownSeen();
    rex::test::g_pad_buttons = 0;
    return answered;
  });
  std::chrono::milliseconds took{};
  const auto lines = CaptureLaunch(app, &took);
  driver.Join();
  rex::test::g_pad_buttons = 0;
  rex::test::g_pads.clear();
  ++rex::test::g_pad_revision;
  CHECK_FALSE(quit_early);
  CHECK_FALSE(driver.timed_out);
  CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kGameFilesMismatch));
}

REX_TEST_CASE_METHOD(StepFixture,
                     "game files check: REX_GAME_FILES_CHECK=0 leaves only the plain refusal of "
                     "Load, with no screen and no exit code 65",
                     "[ui][title_app][game_files]") {
  const Digest base = MadeUpDigest(0x01);
  const Digest updated = MadeUpDigest(0x61);
  // On (1, as unset): the check's line and exit code, without the launch menu so it does not wait.
  {
    rex::test::ScopedEnv on("REX_GAME_FILES_CHECK", "1");
    MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, updated));
    app.required_update = std::string(kRequired);
    REQUIRE(app.Start({}));
    rex::test::WriteTitle(app.Folder() / "game", base);
    std::chrono::milliseconds took{};
    const auto lines = CaptureLaunch(app, &took);
    CHECK(AnyLine(lines, "game files check: Title update needed"));
    CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kGameFilesMismatch));
  }
  // Off: with the launch menu and a window, where the check would show its screen and wait, the
  // launch fails with Load's own error at once.
  rex::test::ScopedEnv off("REX_GAME_FILES_CHECK", "0");
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry, updated));
  app.required_update = std::string(kRequired);
  REQUIRE(app.Start({"--launch.menu=true", "--launch.skip=true"}));
  rex::test::WriteTitle(app.Folder() / "game", base);
  const rex::u64 frames = rex::app::GameFilesScreenSamples();
  rex::log::LogCaptureSink sink;
  auto guard = REX_LOGGER().AddSink(sink);
  // Watches while the launch runs: a screen that appears (the check is not off) ends the run at
  // once, so the test fails in a moment and does not wait for the runner's timeout.
  std::atomic<bool> launch_done{false};
  std::atomic<bool> screen_seen{false};
  ScreenDriver watcher([&] {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!launch_done && std::chrono::steady_clock::now() < end) {
      if (rex::app::GameFilesScreenSamples() > frames) {
        screen_seen = true;
        rex::app::RequestShutdown(0);
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  });
  const auto launched = app.LaunchTitle();
  launch_done = true;
  watcher.Join();
  guard.Reset();
  CHECK_FALSE(screen_seen);
  std::vector<rex::log::CapturedMessage> captured;
  sink.CopySince(0, captured);
  std::vector<std::string> lines;
  for (const auto& line : captured) {
    lines.push_back(line.text);
  }
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message.find("does not match the recompiled code") != std::string::npos);
  CHECK_FALSE(AnyLine(lines, "game files check:"));
  CHECK(rex::app::GameFilesScreenSamples() == frames);
  CHECK(app.Shutdown() != static_cast<int>(rex::ExitCode::kGameFilesMismatch));
}

namespace {

// A user folder with save sets: "Main save" live (its marker says "main") and "Other" parked
// (its marker says "other"). The store is closed again.
std::string MakeTwoSets(const std::filesystem::path& user) {
  const std::filesystem::path marker = std::filesystem::path("B13EBABEBABEBABE") / "marker.txt";
  std::filesystem::create_directories((user / marker).parent_path());
  std::ofstream(user / marker) << "main";
  auto store = rex::saves::SaveSetStore::Open(user);
  REQUIRE(store);
  auto other = (*store)->Create("Other");
  REQUIRE(other);
  const std::filesystem::path parked = user / "saves" / *other / "data" / marker;
  std::filesystem::create_directories(parked.parent_path());
  std::ofstream(parked) << "other";
  return *other;
}

std::string LiveMarker(const std::filesystem::path& user) {
  std::ifstream file(user / "B13EBABEBABEBABE" / "marker.txt");
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// Every entry under a folder with its contents.
std::map<std::string, std::string> Tree(const std::filesystem::path& root) {
  std::map<std::string, std::string> tree;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    std::string text;
    if (entry.is_regular_file()) {
      std::ifstream file(entry.path(), std::ios::binary);
      text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    tree[entry.path().lexically_relative(root).generic_string()] = text;
  }
  return tree;
}

}  // namespace

REX_TEST_CASE_METHOD(StepFixture,
                     "save sets: a start without the menu leaves a folder without sets as it is",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({}));
  const std::filesystem::path user = app.Folder() / "user";
  std::filesystem::create_directories(user / "B13EBABEBABEBABE");
  std::ofstream(user / "B13EBABEBABEBABE" / "marker.txt") << "main";
  const auto before = Tree(user);
  const auto lines = LaunchAndCaptureLog(app);
  CHECK_FALSE(AnyLine(lines, "save sets:"));
  CHECK_FALSE(std::filesystem::exists(user / "saves"));
  CHECK(Tree(user) == before);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "save sets: saves.active switches before the title loads",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--saves.active=Other"}));
  const std::filesystem::path user = app.Folder() / "user";
  const std::string other = MakeTwoSets(user);
  std::string seen;
  app.on_launch_settings = [&] { seen = LiveMarker(user); };
  const auto lines = LaunchAndCaptureLog(app);
  CHECK(seen == "other");  // live before OnLaunchSettings, so before the title loads
  CHECK(AnyLine(lines, std::format("save sets: switched main -> {}", other)));
  CHECK(AnyLine(lines, std::format("save sets: playing 'Other' ({})", other)));
  // The store stays locked while the title runs.
  CHECK_FALSE(rex::saves::SaveSetStore::Open(user));
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "save sets: a set that cannot be made active stops the start",
                     "[ui][title_app][savesets]") {
  for (const bool fault : {false, true}) {
    g_steps.clear();
    MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    REQUIRE(app.Start({fault ? "--saves.active=Other" : "--saves.active=Nope"}));
    const std::filesystem::path user = app.Folder() / "user";
    MakeTwoSets(user);
    // A switch that stops before its journal leaves the old set live.
    rex::saves::testing::SetFaultAfterSteps(fault ? 0 : -1);
    const auto launched = app.LaunchTitle();
    rex::saves::testing::SetFaultAfterSteps(-1);
    REQUIRE_FALSE(launched);
    CHECK(launched.error().message.contains("could not be made active"));
    if (!fault) {
      CHECK(launched.error().message.contains("no save set 'Nope'"));
    }
    CHECK(std::ranges::find(g_steps, std::string("launch")) == g_steps.end());
    CHECK(LiveMarker(user) == "main");
    (void)app.Shutdown();
  }
}

REX_TEST_CASE_METHOD(StepFixture,
                     "save sets: a cut-off switch is finished at a start without the menu",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({}));
  const std::filesystem::path user = app.Folder() / "user";
  const std::string other = MakeTwoSets(user);
  {
    auto store = rex::saves::SaveSetStore::Open(user);
    REQUIRE(store);
    rex::saves::testing::SetFaultAfterSteps(2);  // the journal and the first park move
    CHECK_FALSE((*store)->Switch(other));
    rex::saves::testing::SetFaultAfterSteps(-1);
  }
  REQUIRE(std::filesystem::exists(user / "saves" / "switch.toml"));
  std::string seen;
  app.on_launch_settings = [&] { seen = LiveMarker(user); };
  const auto lines = LaunchAndCaptureLog(app);
  CHECK(AnyLine(lines, "finished the switch from 'main'"));
  CHECK(seen == "other");
  CHECK_FALSE(std::filesystem::exists(user / "saves" / "switch.toml"));
  CHECK_FALSE(rex::saves::SaveSetStore::Open(user));  // held for the run, menu or not
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "save sets: an unreadable switch journal stops the start",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({}));
  const std::filesystem::path user = app.Folder() / "user";
  MakeTwoSets(user);
  std::ofstream(user / "saves" / "switch.toml") << "step = 3";
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message.contains("cannot be finished"));
  CHECK(std::ranges::find(g_steps, std::string("launch")) == g_steps.end());
  CHECK(std::filesystem::exists(user / "saves" / "switch.toml"));
  (void)app.Shutdown();
}

REX_TEST_CASE_METHOD(StepFixture, "save sets: a start refuses sets another game window holds",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({}));
  const std::filesystem::path user = app.Folder() / "user";
  MakeTwoSets(user);
  auto other_window = rex::saves::SaveSetStore::Open(user);  // another window, in its menu
  REQUIRE(other_window);
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message.contains("in use by another game window"));
  CHECK(std::ranges::find(g_steps, std::string("launch")) == g_steps.end());
  CHECK(LiveMarker(user) == "main");
  (void)app.Shutdown();
}

REX_TEST_CASE_METHOD(StepFixture,
                     "save sets: sets that cannot be used at all are left, the game runs",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({}));
  const std::filesystem::path user = app.Folder() / "user";
  MakeTwoSets(user);
  const std::filesystem::path lock = user / "saves" / ".lock";
  REQUIRE(std::filesystem::exists(lock));
  std::filesystem::permissions(lock, std::filesystem::perms::owner_read);
  if (std::ofstream(lock, std::ios::app).is_open()) {
    std::filesystem::permissions(
        lock, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    SKIP("permissions are not enforced for this user");
  }
  rex::log::LogCaptureSink sink;
  auto guard = REX_LOGGER().AddSink(sink);
  const auto launched = app.LaunchTitle();
  guard.Reset();
  std::filesystem::permissions(
      lock, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
  std::vector<rex::log::CapturedMessage> captured;
  sink.CopySince(0, captured);
  std::vector<std::string> lines;
  lines.reserve(captured.size());
  for (const auto& line : captured) {
    lines.push_back(line.text);
  }
  REQUIRE(launched);  // no other window can hold them either: the live saves are played
  CHECK(AnyLine(lines, "cannot be used"));
  CHECK(AnyLine(lines, (user / "saves").string()));
  CHECK(std::ranges::find(g_steps, std::string("launch")) != g_steps.end());
  CHECK(LiveMarker(user) == "main");
  CHECK(app.Shutdown() == 0);
}

// PLAYER-NAME-PLAN.md: the active set's player name is set at every launch, menu or not.

REX_TEST_CASE_METHOD(StepFixture, "player name: a start without the menu uses the active set's",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--saves.active=Named"}));
  const std::filesystem::path user = app.Folder() / "user";
  MakeTwoSets(user);
  {
    auto store = rex::saves::SaveSetStore::Open(user);
    REQUIRE(store);
    REQUIRE((*store)->Create("Named", "Max Power"));
  }
  const auto lines = LaunchAndCaptureLog(app);
  CHECK(app.GetTitleRuntime().GetPlayerName() == "Max Power");
  CHECK(AnyLine(lines, "player name 'Max Power'"));
  // Kept over a restart in the same process.
  app.Restart();
  CHECK(app.GetTitleRuntime().IsRunning());
  CHECK(app.GetTitleRuntime().GetPlayerName() == "Max Power");
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "player name: the active set is marked played without the menu",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({}));
  const std::filesystem::path user = app.Folder() / "user";
  std::string named;
  {
    auto store = rex::saves::SaveSetStore::Open(user);
    REQUIRE(store);
    auto made = (*store)->Create("Named", "Max");
    REQUIRE(made);
    named = *made;
    REQUIRE((*store)->Switch(named));  // active, never played
    REQUIRE((*store)->Find(named)->last_played.empty());
  }
  std::string seen;
  app.on_launch_settings = [&] {
    std::ifstream file(user / "saves" / named / "set.toml");
    seen.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  };
  (void)LaunchAndCaptureLog(app);
  CHECK(seen.contains("last_played"));  // before the title loads
  CHECK(app.GetTitleRuntime().GetPlayerName() == "Max");
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "player name: a set first played gets the default name's file",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  const std::filesystem::path file = app.Folder() / "default-name";
  std::ofstream(file) << "Night Rider\n";
  app.default_name_file = file.string();
  REQUIRE(app.Start({}));
  const std::filesystem::path user = app.Folder() / "user";
  REQUIRE(rex::saves::SaveSetStore::Open(user));  // Main save, empty, as the menu registers it
  (void)LaunchAndCaptureLog(app);
  CHECK(app.GetTitleRuntime().GetPlayerName() == "Night Rider");
  CHECK(rex::saves::ReadActivePlayerName(user) == "Night Rider");  // written, for the next start
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "save sets: saves.root gives the title its set's folder",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  const std::filesystem::path root = app.Folder() / "central";
  REQUIRE(app.Start({"--saves.root=" + root.string(), "--saves.game_name=My: Game"}));
  const std::filesystem::path user = app.Folder() / "user";
  const auto lines = LaunchAndCaptureLog(app);
  std::vector<std::filesystem::path> sets;
  for (const auto& entry : std::filesystem::directory_iterator(root / "My Game")) {
    sets.push_back(entry.path());
  }
  REQUIRE(sets.size() == 1);
  const std::filesystem::path set = sets[0];
  CHECK(set.filename().string().starts_with("Main save ["));
  CHECK(AnyLine(lines, "title: saves in"));
  rex::xam::IContentManager& content = app.GetTitleRuntime().GetContentManager();
  const auto create = [&](rex::kernel::XContentType type, const char* name) {
    rex::kernel::XCONTENT_AGGREGATE_DATA data{};
    data.device_id = 1;
    data.content_type = type;
    data.title_id = rex::kernel::kRunningTitleID;
    data.SetFileName(name);
    REQUIRE(content.CreateContent(name, rex::xam::kSignedInXuid, data));
    REQUIRE(content.CloseContent(name));
  };
  create(rex::kernel::XContentType::kSavedGame, "SAVE1");
  create(rex::kernel::XContentType::kMarketplaceContent, "PACK1");
  const auto has = [](const std::filesystem::path& folder, const char* name) {
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(folder, ec), end; !ec && it != end;
         it.increment(ec)) {
      if (it->path().filename() == name) {
        return true;
      }
    }
    return false;
  };
  CHECK(has(set, "SAVE1"));
  CHECK_FALSE(has(user, "SAVE1"));
  CHECK(has(user / "0000000000000000", "PACK1"));  // add-ons stay local
  CHECK_FALSE(has(root, "PACK1"));
  CHECK(content.ResolveGameUserContentPath().string().starts_with(set.string()));
  rex::Achievement achievement;
  achievement.id = 7;
  auto& achievements = app.GetTitleRuntime().GetAchievementManager();
  REQUIRE(achievements.RegisterAchievement(achievement));
  (void)achievements.UnlockAchievement(7);
  CHECK(std::filesystem::exists(set / "achievements"));
  CHECK_FALSE(std::filesystem::exists(user / "achievements"));
  app.Restart();
  CHECK(app.GetTitleRuntime().IsRunning());
  CHECK(app.GetTitleRuntime().GetContentManager().ResolveGameUserContentPath().string().starts_with(
      set.string()));
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "save sets: several sets and none played here stop the start",
                     "[ui][title_app][savesets]") {
  for (const bool named : {false, true}) {
    CAPTURE(named);
    MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    const std::filesystem::path root = app.Folder() / "central";
    for (const char* name : {"Ann", "Bob"}) {
      std::filesystem::create_directories(root / "Game" / name);
      std::ofstream(root / "Game" / name / "profile.toml")
          << "name = \"" << name << "\"\nsource = \"new\"\n";
    }
    std::vector<std::string> args{"--saves.root=" + root.string(), "--saves.game_name=Game"};
    if (named) {
      args.push_back("--saves.active=Bob");
    }
    REQUIRE(app.Start(args));
    const auto launched = app.LaunchTitle();
    CHECK(static_cast<bool>(launched) == named);
    if (named) {
      auto& content = app.GetTitleRuntime().GetContentManager();
      CHECK(content.ResolveGameUserContentPath().string().starts_with(
          (root / "Game" / "Bob").string()));
    } else {
      CHECK(launched.error().message.contains("played on this machine yet"));
    }
    (void)app.Shutdown();
  }
}

REX_TEST_CASE_METHOD(StepFixture, "save sets: a hidden menu opens and waits when one has to be chosen",
                     "[ui][title_app][savesets][launch_menu]") {
  for (const bool named : {false, true}) {
    CAPTURE(named);
    g_steps.clear();
    MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    const std::filesystem::path root = app.Folder() / "central";
    std::filesystem::create_directories(root / "Game" / "Ann");
    std::ofstream(root / "Game" / "Ann" / "profile.toml") << "name = \"Ann\"\nsource = \"new\"\n";
    std::vector<std::string> args{"--saves.root=" + root.string(), "--saves.game_name=Game",
                                  "--launch.menu=true", "--launch.show_at_start=false",
                                  "--launch.hold_check_ms=0", "--launch.menu_timeout=1"};
    if (named) {
      args.emplace_back("--saves.active=Ann");
    }
    REQUIRE(app.Start(args));
    const std::filesystem::path user_file = REX_PATHS().user_config_file.Get();
    std::filesystem::create_directories(user_file.parent_path());
    std::ofstream(user_file).close();  // seen before: only the choice keeps the menu waiting
    std::jthread quit;
    if (!named) {
      quit = std::jthread([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        rex::app::RequestShutdown(0);
      });
    }
    const auto lines = LaunchAndCaptureLog(app);
    CHECK(AnyLine(lines, "launch menu: not shown") == named);
    CHECK(AnyLine(lines, "countdown 0 s") == !named);
    CHECK((std::ranges::find(g_steps, std::string("launch")) != g_steps.end()) == named);
    (void)app.Shutdown();
  }
}

REX_TEST_CASE_METHOD(StepFixture, "save sets: a saves.root that is not there stops the start",
                     "[ui][title_app][savesets]") {
  MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  REQUIRE(app.Start({"--saves.root=" + (app.Folder() / "nas" / "saves").string()}));
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message.contains("Nothing was started"));
  CHECK(std::ranges::find(g_steps, std::string("launch")) == g_steps.end());
  CHECK_FALSE(std::filesystem::exists(app.Folder() / "nas"));
  (void)app.Shutdown();
}

REX_TEST_CASE_METHOD(StepFixture, "player name: User with no save sets or unreadable ones",
                     "[ui][title_app][savesets]") {
  for (const bool broken : {false, true}) {
    CAPTURE(broken);
    MenuStepApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    REQUIRE(app.Start({}));
    // Must not keep what was there: the launch sets it.
    app.GetTitleRuntime().SetPlayerName("Stale");
    if (broken) {
      // A store that cannot be opened: store.toml is a folder.
      std::filesystem::create_directories(app.Folder() / "user" / "saves" / "store.toml");
    }
    (void)LaunchAndCaptureLog(app);
    CHECK(app.GetTitleRuntime().GetPlayerName() == "User");
    if (!broken) {
      // Reading the name, without the menu, makes no saves folder.
      CHECK_FALSE(std::filesystem::exists(app.Folder() / "user" / "saves"));
    }
    CHECK(app.Shutdown() == 0);
  }
}
