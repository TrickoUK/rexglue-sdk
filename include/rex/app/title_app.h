/**
 * @file        app/title_app.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include <rex/app/app.h>
#include <rex/install/install.h>
#include <rex/cli.h>
#include <rex/filesystem/file_system_provider.h>
#include <rex/platform.h>
#include <rex/result.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_exit.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

namespace rex::kernel {
class RecompiledModule;
}  // namespace rex::kernel

namespace rex::app {

/** Where the first-run install put the title's files. A folder that was not needed is empty. */
struct InstallPaths {
  std::filesystem::path dir;    /**< install.dir. */
  std::filesystem::path game;   /**< The game files. */
  std::filesystem::path update; /**< The title update's files. */
  std::filesystem::path addons; /**< The add-on packages. */
};

/**
 * Says how far a preparation step is: what it is doing and how many of its items are done.
 *
 * @return False when the player asked to stop.
 */
using PrepareReport = std::function<bool(std::string_view what, u64 done, u64 total)>;

/**
 * An app that runs a title. REX_TITLE_APP calls Init, LaunchTitle, Run and Shutdown in order. A
 * project with an installer or a launcher uses REX_TITLE_APP_MAIN, calling RunFrame until it is
 * ready to launch. LaunchTitle and UnloadTitle may run any number of times, each launch from a
 * fresh mapping. When the title exits on its own the app asks the user to restart it or exit, or
 * shuts down when headless. Every step and hook runs on the UI thread that called Init.
 */
class REX_APP_API TitleApp : public App {
 public:
  /**
   * @param app_name The app name.
   * @param code The recompiled module, such as the one GetRecompiledModule returns. It must have
   * static storage duration. The first Load adds it to the module group.
   */
  TitleApp(std::string_view app_name, kernel::RecompiledModule& code);

  /**
   * @param app_name The app name.
   * @param variants The recompiled module of each variant of the title, such as
   * GetRecompiledModules returns. The app keeps the span. The span and the modules must have static
   * storage duration. Load selects the module whose section digest equals the one of the
   * game executable and adds it to the module group. A later Load of another variant fails until a
   * reload.
   */
  TitleApp(std::string_view app_name, std::span<kernel::RecompiledModule* const> variants);
  ~TitleApp() override;

  /**
   * The launch phase. On the first launch of the process shows the launch menu when launch.menu is
   * on, then runs OnLaunchSettings, CreateGameSource, TitleRuntime::Load, OnTitleLaunch, then
   * TitleRuntime::Launch. Launch calls OnTitleLaunch of the modules that serve ITitleEvents. Call
   * on the UI thread after Init. Returns Ok and does nothing once shutdown is requested. When Load
   * refuses game files that do not match the recompiled code (TitleRuntime::GetImageMismatch),
   * tells the player which title update is needed, requests shutdown with
   * rex::ExitCode::kGameFilesMismatch and returns Ok.
   *
   * @return Ok, or an error. The app shows the error to the user.
   */
  [[nodiscard]] Result<void> LaunchTitle();

  /**
   * The unload phase. Runs TitleRuntime::Unload with TitleUnloadReason::kTitleExit and returns to
   * running. Does nothing while the app unloads the title, such as inside OnTitleUnload. Call on
   * the UI thread.
   */
  void UnloadTitle();

  /**
   * Returns the title runtime, loaded or not.
   */
  rex::kernel::TitleRuntime& GetTitleRuntime();

 protected:
  /**
   * Requires the Xenos graphics family, audio, input and UI.
   */
  AppSysRequirements GetRequirements() const override;

  /**
   * Returns the file tree that LaunchTitle mounts as the game, before TitleRuntime::Load. A tree
   * replaces title.game_root, which LaunchTitle then neither requires nor checks. A restart calls
   * it again.
   *
   * @return The file tree, null to mount title.game_root, or the error that stops the launch. The
   *         default returns null.
   */
  [[nodiscard]] virtual Result<std::shared_ptr<rex::filesystem::IFileSystemProvider>>
  CreateGameSource();

  /**
   * The packages this title installs from on first run. With install.dir set, the first launch
   * unpacks them before the launch menu and points title.game_root, title.update_root and
   * title.content_install_dir into that folder. The default, none, never installs.
   */
  [[nodiscard]] virtual std::optional<rex::install::Spec> GetInstallSpec() const;

  /**
   * Runs at every launch after the launch menu closed (or was skipped) and before
   * CreateGameSource: the place to derive settings from the ones the menu changes, such as a
   * frame-rate switch that sets the renderer's pacing. Write derived values at the title layer, so
   * a value from a settings file or the command line still wins. The default does nothing.
   */
  virtual void OnLaunchSettings();

  /**
   * Runs at every launch that has an install step, once the files are installed, on a worker
   * thread behind the install screen: the place to make what is built from them on the player's
   * machine, such as a shader cache. A step with nothing left to do returns at once. The default
   * does nothing.
   *
   * @param paths The installed folders.
   * @param report Progress for the screen; when it returns false, stop and return.
   * @return Ok, or an error to show with an offer to try again.
   */
  [[nodiscard]] virtual Result<void> PrepareInstall(const InstallPaths& paths,
                                                    const PrepareReport& report);

  /**
   * Runs after TitleRuntime::Load and before TitleRuntime::Launch, ahead of the OnTitleLaunch of
   * the modules that serve ITitleEvents.
   *
   * @param title The loaded runtime.
   * @return Ok, or an error that stops the launch.
   */
  [[nodiscard]] virtual Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title);

  /**
   * The title exited on its own. The default asks the player to restart or exit. With no window or
   * a shutdown requested it requests shutdown with 0 for kNormalExit and kHardExit, and 1 for
   * kTitleDataError and kBugCheck.
   */
  virtual void OnTitleExit(rex::kernel::TitleExitReason reason);

  /**
   * Runs each time a loaded title unloads, after every guest thread has stopped and the modules
   * that serve ITitleEvents got OnTitleUnload, before the drivers detach and guest memory is freed.
   * Guest memory is mapped, the runtime services work and REX_RUNTIME() returns the runtime. It
   * runs on the thread that unloads, the UI thread for UnloadTitle, RestartTitle and Shutdown. The
   * default does nothing.
   *
   * @param title The runtime that unloads.
   */
  virtual void OnTitleUnload(rex::kernel::TitleRuntime& title);

  /** Runs the title until it exits or shutdown is requested. */
  void OnRun() override;

  /**
   * Reports an error through the host.
   *
   * @param message The error text.
   */
  void ReportError(std::string_view message) override;

  /**
   * Returns the options the crash reporter starts with.
   */
  platform::CrashReporterOptions GetCrashOptions() override;

  /**
   * Ends the frame loop, cancels open prompts and unloads the title, with
   * TitleUnloadReason::kReload when Shutdown accepted a reload and kAppStop otherwise. An
   * override calls TitleApp::OnStop() first, so the guest threads are stopped and guest memory is
   * freed when the rest of the override runs. When Unload abandoned a guest thread that would not
   * stop (TitleRuntime::HasAbandonedThreads), it ends the process through ExitWithoutTeardown
   * instead of returning. Code that must run while guest memory is still mapped (a renderer that
   * reads it) registers with TitleRuntime::OnGuestThreadsStopped or OnTitleStopped, or overrides
   * OnTitleUnload, not OnShutdown: OnShutdown runs after guest memory is freed.
   */
  void OnStop() override;

  void OnRelease() override;

  void RestartTitle();

 private:
  /**
   * Shows the launch menu on the first launch when launch.menu is on (LAUNCH-MENU-PLAN.md), and
   * applies and saves what the player chose.
   *
   * @return False when the launch must not go on: shutdown, or a restart for a change that needs
   * the next start.
   */
  bool RunLaunchMenu();
  /**
   * At every first launch, menu or not (SAVE-MANAGEMENT-PLAN.md section 6): when the user folder
   * has save sets, opens them, finishing a switch that was cut off, and keeps their lock for the
   * whole run, so another game window cannot switch the saves under this one. A folder without
   * save sets is not read or written. With a central folder (saves.root) the sets there are always
   * opened, and the launch stops when they cannot be: the game must not start on other saves.
   *
   * @return Why the launch must stop (a cut-off switch that cannot be finished, or save sets that
   *         cannot be held: another game window has them), empty when it may go on.
   */
  std::string HoldSaveSets();
  /**
   * Makes the set saves.active names (the launch menu's row, or the command line) active before
   * the title loads, and notes it played. When no set was asked for and the menu did not show the
   * Save set row, nothing is switched: a held store only notes the active set played.
   *
   * @return Why the launch must stop (the set asked for is not active: no such set, the store
   *         cannot be opened, a switch that failed), empty when it may go on. Once it fails it
   *         keeps failing for this process.
   */
  std::string ApplySaveSetChoice();
  /**
   * Gives the title the folder of the active set when it is in the central folder (saves.root),
   * before Load.
   */
  void UseSaveFolder(rex::kernel::TitleRuntime& title);
  /** The player name of the active set. */
  std::string ActivePlayerName() const;
  /** Imports the waiting saves of the loaded title when title.import_saves asks for it, once. */
  void ImportWaitingSaves(rex::kernel::TitleRuntime& title);

  /**
   * Installs or updates the title's files when install.dir is set, showing progress and errors.
   *
   * @return False when the launch must not go on.
   */
  bool RunInstall();

  /**
   * Stops a launch whose game files do not match the recompiled code: logs one line that names
   * the needed title update (title.required_update) and both digests, shows a screen until any
   * button or key when the launch menu is on and there is a window, then requests shutdown with
   * rex::ExitCode::kGameFilesMismatch. Never waits without a screen.
   */
  void StopForGameFiles(const kernel::ImageMismatch& mismatch);

  /** Registers the install.* settings, so the command line can give them. */
  void RegisterInstallSettings();

  /** Registers the SDK's own rows and lines of the launch menu. */
  void RegisterLaunchMenuDefaults();

  void InstallImageSelector();
  void UnloadTitle(rex::kernel::TitleUnloadReason reason);
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace rex::app

/**
 * Defines main, and wWinMain on Windows, for a title app. An exception that escapes is printed to
 * stderr and the exit code is rex::ExitCode::kFailure.
 *
 * @param AppClass A class deriving from rex::app::TitleApp whose default constructor passes the app
 * name and the module GetRecompiledModule returns to TitleApp.
 *
 * @code
 * #include "generated/default/foo_init.h"
 *
 * class FooApp : public rex::app::TitleApp {
 *  public:
 *   FooApp() : TitleApp("foo", GetRecompiledModule()) {}
 * };
 * REX_TITLE_APP(FooApp)
 * @endcode
 */
#define REX_TITLE_APP(AppClass)                             \
  static int ReXTitleEntry(const ::rex::CLIArgList& args) { \
    AppClass rex_app;                                       \
    if (rex_app.Init(args) && rex_app.LaunchTitle()) {      \
      rex_app.Run();                                        \
    }                                                       \
    return rex_app.Shutdown();                              \
  }                                                         \
  REX_DETAIL_ENTRY_POINTS(ReXTitleEntry)

/**
 * Defines the entry point for a title app that calls its own steps, such as one with an installer.
 *
 * @param AppClass A class deriving from rex::app::TitleApp with a default constructor.
 * @param Function A function taking AppClass& and const rex::CLIArgList&, returning int.
 *
 * @code
 * int GameMain(Game& game, const rex::CLIArgList& args) {
 *   if (game.Init(args)) {
 *     while (game.NeedsInstall() && game.RunFrame()) {
 *     }
 *     if (game.LaunchTitle()) {
 *       game.Run();
 *     }
 *   }
 *   return game.Shutdown();
 * }
 * REX_TITLE_APP_MAIN(Game, GameMain)
 * @endcode
 */
#define REX_TITLE_APP_MAIN(AppClass, Function)              \
  static int ReXTitleEntry(const ::rex::CLIArgList& args) { \
    AppClass rex_app;                                       \
    return Function(rex_app, args);                         \
  }                                                         \
  REX_DETAIL_ENTRY_POINTS(ReXTitleEntry)
