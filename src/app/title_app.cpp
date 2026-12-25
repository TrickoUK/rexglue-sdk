/**
 * @remarks     Derived from Xenia's ui/windowed_app (Ben Vanik, 2020).
 */

#include <rex/app/title_app.h>
#include <rex/assert.h>
#include <rex/exit_code.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <format>
#include <string>
#include <system_error>
#include <tuple>

#include <rex/launch_menu.h>
#include <rex/path_settings.h>
#include <rex/platform.h>
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/string/text.h>
#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_exit.h>
#include <rex/ui/ui_system.h>
#include <rex/xam/content_manager.h>

#include "app/lifecycle.h"
#include "base/module_loader.h"
#include "ui/ui_control.h"
#include "xam/save_sets.h"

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
  explicit State(rex::kernel::RecompiledModule& module) : single{&module}, variants(single) {}
  explicit State(std::span<rex::kernel::RecompiledModule* const> modules) : variants(modules) {}

  rex::kernel::TitleRuntime runtime;
  std::array<rex::kernel::RecompiledModule*, 1> single{};
  std::span<rex::kernel::RecompiledModule* const> variants;
  rex::kernel::RecompiledModule* added = nullptr;
  ScopeGuard exit_guard;
  ScopeGuard stopped_guard;
  bool com_initialized = false;
  bool unloading = false;
  bool stopped = false;
  // Both flags last as long as this app. A title restart (RestartTitle) keeps them: it goes
  // straight in. A reload (RequestReload) builds a new app, as a new run of the program, so the
  // install check and the launch menu run again; that is meant: a reload is a developer's fresh
  // start. The saves are not imported twice: an import consumes the packages it took.
  bool menu_done = false; /**< The launch menu ran or was skipped; a restart goes straight in. */
  bool saves_imported = false; /**< title.import_saves was acted on; a restart does not again. */
  /** Counts the launches. A title exit posted by an earlier launch is discarded. */
  std::atomic<u32> launch_count{0};
  std::atomic<bool> restart_queued{false};
};

TitleApp::TitleApp(std::string_view app_name, kernel::RecompiledModule& code)
    : App(app_name), state_(std::make_unique<State>(code)) {
  InstallImageSelector();
}

TitleApp::TitleApp(std::string_view app_name, std::span<kernel::RecompiledModule* const> variants)
    : App(app_name), state_(std::make_unique<State>(variants)) {
  REX_ASSERT(!variants.empty(), "TitleApp needs at least one recompiled module");
  InstallImageSelector();
}

void TitleApp::InstallImageSelector() {
  std::ignore = state_->runtime.SetImageSelector([this](const kernel::ImageQuery& query)
                                                     -> Result<kernel::IRecompiledImage*> {
    const auto name_of = [](const kernel::RecompiledModule& module) {
      const char* variant = module.GetImage().variant;
      return variant != nullptr ? std::string(variant) : std::string(module.GetName());
    };
    if (state_->variants.empty()) {
      return Err<kernel::IRecompiledImage*>(ErrorCategory::kRuntime,
                                            "TitleApp has no recompiled module");
    }
    kernel::RecompiledModule* selected = state_->variants.front();
    if (state_->variants.size() > 1) {
      const auto fail = [](std::string message) {
        return Err<kernel::IRecompiledImage*>(ErrorCategory::kRuntime, std::move(message));
      };
      const auto is_zero =
          std::ranges::all_of(query.section_digest, [](u8 byte) { return byte == 0; });
      if (query.digest_read_failed || !query.digest_error.empty()) {
        return fail(std::format("the variant cannot be selected, the section digest cannot be read, {}",
                                query.digest_error.empty() ? "no reason was given"
                                                           : query.digest_error));
      }
      if (is_zero) {
        return fail(
            "the variant cannot be selected, the game executable is missing or has no "
            "section digest");
      }
      selected = nullptr;
      for (kernel::RecompiledModule* module : state_->variants) {
        if (module->GetImage().section_digest == query.section_digest) {
          selected = module;
          break;
        }
      }
      if (selected == nullptr) {
        std::string listed;
        for (kernel::RecompiledModule* module : state_->variants) {
          listed += std::format("{}{} ({})", listed.empty() ? "" : ", ", name_of(*module),
                                rex::ppc::FormatSectionDigest(module->GetImage().section_digest));
        }
        return fail(std::format("no variant has the section digest {}, the variants are {}",
                                rex::ppc::FormatSectionDigest(query.section_digest), listed));
      }
      if (state_->added != nullptr && state_->added != selected) {
        return fail(std::format(
            "variant {} cannot load, variant {} was selected earlier in this run, request a "
            "reload to switch",
            name_of(*selected), name_of(*state_->added)));
      }
    }
    if (state_->added == nullptr) {
      IInterfaceFactory* controls = FindControlFactory();
      if (!controls) {
        return Err<kernel::IRecompiledImage*>(ErrorCategory::kRuntime, "the app is not running");
      }
      IModuleLoader* loader = controls->Get<IModuleLoader>();
      if (!loader) {
        return Err<kernel::IRecompiledImage*>(ErrorCategory::kRuntime,
                                              "the app serves no module loader");
      }
      if (auto added = loader->Add(*selected); !added) {
        return std::unexpected(added.error());
      }
      state_->added = selected;
    }
    return static_cast<kernel::IRecompiledImage*>(selected);
  });
  state_->com_initialized = ::rex::app::detail::InitializeCOM();
  RegisterLaunchMenuDefaults();
  RegisterInstallSettings();
}

TitleApp::~TitleApp() {
  // The registered rows and lines may refer to this app.
  launch::GetLaunchMenu().Clear();
  detail::ClearTitleRestart(this);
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
    // A save set switch cut off at the last start is finished before anything reads the saves.
    if (std::string stop = HoldSaveSets(); !stop.empty()) {
      return failure(stop);
    }
    // Install first: the menu shows what is installed.
    if (!RunInstall() || !RunLaunchMenu() || IsShutdownRequested()) {
      return Ok();
    }
    if (std::string stop = ApplySaveSetChoice(); !stop.empty()) {
      return failure(stop);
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
    if (!rex::platform::IsContentURI(game_root) && !std::filesystem::exists(game_root, exists_ec)) {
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
  ++state_->launch_count;
  bool wrong_files = false;
  const auto launched = [&]() -> Result<void> {
    if (auto loaded = title.Load(); !loaded) {
      if (title.GetImageMismatch()) {
        wrong_files = true;
        return Ok();
      }
      return failure(loaded.error().message);
    }
    state_->exit_guard = title.OnTitleExit([this](rex::kernel::TitleExitReason reason) {
      const u32 launch = state_->launch_count.load();
      GetUI().PostTask([this, reason, launch] {
        if (launch == state_->launch_count.load()) {
          OnTitleExit(reason);
        }
      });
    });
    // The gamertag of the save set being played, on every launch: with or without the menu, and
    // whether or not the store is held (PLAYER-NAME-PLAN.md).
    title.SetPlayerName(saves::ReadActivePlayerName(REX_PATHS().user_root.Get()));
    REXLOG_INFO("title: player name '{}'", title.GetPlayerName());
    ImportWaitingSaves(title);
    state_->stopped_guard = title.OnTitleStopped([this, &title] { OnTitleUnload(title); });
    if (auto hooked = OnTitleLaunch(title); !hooked) {
      title.Unload(rex::kernel::TitleUnloadReason::kLaunchFailed);
      return Fail("OnTitleLaunch", hooked.error());
    }
    if (auto started = title.Launch(); !started) {
      title.Unload(rex::kernel::TitleUnloadReason::kLaunchFailed);
      return failure(started.error().message);
    }
    return Ok();
  }();
  if (wrong_files) {
    // Load refused the game files before any guest code ran; the player is told which title
    // update the code needs, and the run ends.
    SetPhase(AppPhase::kRunning);
    StopForGameFiles(*title.GetImageMismatch());
    return Ok();
  }
  SetPhase(launched ? AppPhase::kTitleRunning : AppPhase::kRunning);
  if (launched) {
    detail::SetTitleRestart(this, [this] {
      if (state_->restart_queued.exchange(true)) {
        return false;
      }
      GetUI().PostTask([this] {
        state_->restart_queued = false;
        RestartTitle();
      });
      return true;
    });
  }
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
  UnloadTitle(rex::kernel::TitleUnloadReason::kTitleExit);
}

void TitleApp::UnloadTitle(rex::kernel::TitleUnloadReason reason) {
  if (state_->unloading) {
    return;
  }
  detail::ClearTitleRestart(this);
  state_->unloading = true;
  SetPhase(AppPhase::kTitleStop);
  if (rex::ui::IUISystem* ui = FindUI()) {
    ui->CancelPrompts();
  }
  state_->runtime.Unload(reason);
  SetPhase(AppPhase::kRunning);
  state_->unloading = false;
}

void TitleApp::RestartTitle() {
  if (IsShutdownRequested() || state_->unloading || state_->stopped) {
    return;
  }
  UnloadTitle(rex::kernel::TitleUnloadReason::kRestart);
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
  // The test harness fails a run on this line (tools/harness/lib/common.sh dialog_check).
  REXLOG_INFO("title exit prompt shown: {}", ExitMessage(reason));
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

void TitleApp::OnTitleUnload(rex::kernel::TitleRuntime&) {}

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
  detail::ClearTitleRestart(this);
  if (rex::ui::IUISystem* ui = FindUI()) {
    GetControlFactory().Get<ui::IUIControl>()->EndFrameLoop();
    ui->CancelPrompts();
  }
  state_->unloading = true;
  state_->runtime.Unload(detail::IsUnloaded() ? rex::kernel::TitleUnloadReason::kReload
                                              : rex::kernel::TitleUnloadReason::kAppStop);
  state_->unloading = false;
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
