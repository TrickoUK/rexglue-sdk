/**
 * @remarks     Derived from Xenia's ui/windowed_app (Ben Vanik, 2020).
 */

#include <rex/app/title_app.h>
#include <rex/exit_code.h>

#include <filesystem>
#include <format>
#include <string>
#include <system_error>

#include <rex/launch_menu.h>
#include <rex/platform.h>
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/string/text.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_exit.h>
#include <rex/ui/ui_system.h>
#include <rex/xam/content_manager.h>

#include "app/lifecycle.h"
#include "ui/ui_control.h"

#if REX_PLATFORM_WIN32
#include <objbase.h>
#include <shellapi.h>
#endif

namespace rex {
namespace app::detail {

#if REX_PLATFORM_WIN32
bool InitializeCOM() {
  return SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
}

void ShutdownCOM() {
  CoUninitialize();
}
#else
bool InitializeCOM() {
  return false;
}

void ShutdownCOM() {}
#endif

}  // namespace app::detail
}  // namespace rex

namespace rex::app {

namespace {

ExitCode ExitCodeOf(rex::kernel::TitleExitReason reason) {
  switch (reason) {
    case rex::kernel::TitleExitReason::kNormalExit:
    case rex::kernel::TitleExitReason::kHardExit:
      return ExitCode::kSuccess;
    case rex::kernel::TitleExitReason::kTitleDataError:
    case rex::kernel::TitleExitReason::kBugCheck:
      return ExitCode::kFailure;
  }
  return ExitCode::kFailure;
}

std::string ExitMessage(rex::kernel::TitleExitReason reason) {
  switch (reason) {
    case rex::kernel::TitleExitReason::kNormalExit:
      return "The title has exited.";
    case rex::kernel::TitleExitReason::kHardExit:
      return "The title returned to the dashboard.";
    case rex::kernel::TitleExitReason::kTitleDataError:
      return "The title could not read its data from the disc.";
    case rex::kernel::TitleExitReason::kBugCheck:
      return "The title stopped with a system error.";
  }
  return "The title has exited.";
}

}  // namespace

struct TitleApp::State {
  explicit State(const ppc::PPCImage& image) : runtime(image) {}

  rex::kernel::TitleRuntime runtime;
  ScopeGuard exit_guard;
  bool com_initialized = false;
  bool unloading = false;
  bool stopped = false;
  bool menu_done = false; /**< The launch menu ran or was skipped; a restart goes straight in. */
  bool saves_imported = false; /**< title.import_saves was acted on; a restart does not again. */
};

TitleApp::TitleApp(std::string_view app_name, const ppc::PPCImage& image)
    : App(app_name), state_(std::make_unique<State>(image)) {
  state_->com_initialized = ::rex::app::detail::InitializeCOM();
  RegisterLaunchMenuDefaults();
  RegisterInstallSettings();
}

TitleApp::~TitleApp() {
  // The registered rows and lines may refer to this app.
  launch::GetLaunchMenu().Clear();
  if (state_->com_initialized) {
    ::rex::app::detail::ShutdownCOM();
  }
}

rex::kernel::TitleRuntime& TitleApp::GetTitleRuntime() {
  return state_->runtime;
}

AppSysRequirements TitleApp::GetRequirements() const {
  AppSysRequirements needs;
  needs.graphics_family = GraphicsFamily::kXenos;
  needs.audio = true;
  needs.input = true;
  needs.ui = true;
  return needs;
}

void TitleApp::OnRun() {
  if (IsShutdownRequested()) {
    return;
  }
  while (RunFrame()) {}
}

Result<void> TitleApp::LaunchTitle() {
  if (IsShutdownRequested() || state_->unloading || state_->stopped) {
    return Ok();
  }
  const auto failure = [this](std::string_view message) {
    return Fail("title", Error(ErrorCategory::kRuntime, std::string(message)));
  };
  if (!state_->menu_done) {
    state_->menu_done = true;
    // Install first: the menu shows what is installed.
    if (!RunInstall() || !RunLaunchMenu() || IsShutdownRequested()) {
      return Ok();
    }
  }
  OnLaunchSettings();
  rex::kernel::TitleRuntime& title = state_->runtime;
  auto source = CreateGameSource();
  if (!source) {
    return failure(source.error().message);
  }
  if (!*source) {
    const std::filesystem::path game_root = title.GetTitlePaths().game_root.Get();
    if (game_root.empty()) {
      return failure("--game_data_root was not provided");
    }
    // A folder with the game files, or a package or disc image file.
    std::error_code exists_ec;
    if (!std::filesystem::exists(game_root, exists_ec)) {
      if (exists_ec) {
        return failure(std::format("--game_data_root {} cannot be checked, {}",
                                   rex::string::PathToUTF8(game_root), exists_ec.message()));
      }
      return failure(
          std::format("--game_data_root {} does not exist", rex::string::PathToUTF8(game_root)));
    }
  }
  if (auto set = title.SetGameSource(*std::move(source)); !set) {
    return failure(set.error().message);
  }

  SetPhase(AppPhase::kTitleLaunch);
  const auto launched = [&]() -> Result<void> {
    if (auto loaded = title.Load(); !loaded) {
      return failure(loaded.error().message);
    }
    state_->exit_guard = title.OnTitleExit([this](rex::kernel::TitleExitReason reason) {
      GetUI().PostTask([this, reason] { OnTitleExit(reason); });
    });
    ImportWaitingSaves(title);
    if (auto hooked = OnTitleLaunch(title); !hooked) {
      title.Unload();
      return Fail("OnTitleLaunch", hooked.error());
    }
    if (auto started = title.Launch(); !started) {
      title.Unload();
      return failure(started.error().message);
    }
    return Ok();
  }();
  SetPhase(launched ? AppPhase::kTitleRunning : AppPhase::kRunning);
  return launched;
}

void TitleApp::ImportWaitingSaves(rex::kernel::TitleRuntime& title) {
  if (state_->saves_imported || !title.GetTitlePaths().import_saves.Get()) {
    return;
  }
  state_->saves_imported = true;
  const std::filesystem::path folder = title.GetTitlePaths().save_import_dir.Get();
  if (folder.empty()) {
    return;
  }
  size_t failed = 0;
  bool left_in_backups = false;  // An old save that could not be put back.
  for (const rex::xam::SaveImportEntry& entry :
       title.GetContentManager().ImportSaves(folder, /*consume=*/true)) {
    if (entry.outcome == rex::xam::SaveImportEntry::Outcome::kFailed) {
      ++failed;
      left_in_backups = left_in_backups || !entry.backup.empty();
    }
  }
  if (failed == 0) {
    return;
  }
  if (rex::ui::IUISystem* ui = FindUI(); ui && ui->HasWindow()) {
    ui->ShowMessage(MessageType::kWarning, GetName(),
                    std::format("{} save(s) could not be imported; {}. See the log.", failed,
                                left_in_backups ? "an old save is left in the backups folder"
                                                : "your saves are as they were"));
  }
}

void TitleApp::UnloadTitle() {
  state_->unloading = true;
  SetPhase(AppPhase::kTitleStop);
  GetUI().CancelPrompts();
  state_->runtime.Unload();
  SetPhase(AppPhase::kRunning);
  state_->unloading = false;
}

void TitleApp::RestartTitle() {
  if (IsShutdownRequested() || state_->unloading || state_->stopped) {
    return;
  }
  UnloadTitle();
  if (auto launched = LaunchTitle(); !launched) {
    ::rex::app::RequestShutdown(static_cast<i32>(ExitCode::kFailure));
  }
}

Result<std::shared_ptr<rex::filesystem::IFileSystemProvider>> TitleApp::CreateGameSource() {
  return std::shared_ptr<rex::filesystem::IFileSystemProvider>();
}

std::optional<rex::install::Spec> TitleApp::GetInstallSpec() const {
  return std::nullopt;
}

void TitleApp::OnLaunchSettings() {}

Result<void> TitleApp::OnTitleLaunch(rex::kernel::TitleRuntime&) {
  return Ok();
}

void TitleApp::OnTitleExit(rex::kernel::TitleExitReason reason) {
  if (state_->unloading || state_->stopped) {
    return;
  }
  if (IsShutdownRequested() || !GetUI().HasWindow()) {
    ::rex::app::RequestShutdown(static_cast<i32>(ExitCodeOf(reason)));
    return;
  }
  GetUI().ShowPrompt(
      {.title = "Title exited", .body = ExitMessage(reason), .buttons = {"Restart", "Exit"}},
      [this](const ui::PromptResult& result) {
        if (result.canceled) {
          return;
        }
        if (result.button == 0) {
          GetUI().PostTask([this] { RestartTitle(); });
        } else {
          ::rex::app::RequestShutdown(0);
        }
      });
}

void TitleApp::ReportError(std::string_view message) {
  App::ReportError(message);
  if (rex::ui::IUISystem* ui = FindUI(); ui && ui->HasWindow()) {
    ui->ShowMessage(MessageType::kError, GetName(), message);
    return;
  }
  if (!IsHeadlessRequested()) {
    ShowMessageBox(MessageType::kError, std::format("{}\n\n{}", GetName(), message));
  }
}

platform::CrashReporterOptions TitleApp::GetCrashOptions() {
  const rex::ui::IUISystem* ui = FindUI();
  return {.show_dialog = (ui && ui->HasWindow()) || !IsHeadlessRequested()};
}

void TitleApp::OnStop() {
  state_->stopped = true;
  if (rex::ui::IUISystem* ui = FindUI()) {
    GetControlFactory().Get<ui::IUIControl>()->EndFrameLoop();
    ui->CancelPrompts();
  }
  state_->runtime.Unload();
  if (state_->runtime.HasAbandonedThreads()) {
    // A guest thread is still running on guest memory and the title's subsystems, which Unload
    // therefore kept. OnShutdown and the module teardown would free what it uses (the crash at
    // exit) or wait for it forever, so end the process here. runtime.terminate_abandon_ms=0 turns
    // this off (wait forever, as before).
    ExitWithoutTeardown("a guest thread did not stop (see the 'abandoned' warning above)");
  }
}

void TitleApp::OnRelease() {
  if (state_->com_initialized) {
    ::rex::app::detail::ShutdownCOM();
    state_->com_initialized = false;
  }
}

}  // namespace rex::app
