/**
 * @file        kernel/title_runtime.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 * @remarks     Based on Xenia emulator.h/cc
 */

#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/utility.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/kernel/guest_memory.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/types/content.h>
#include <rex/types.h>
#include <rex/result.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/title_debug_output.h>
#include <rex/filesystem/image_digest.h>

struct PPCFuncMapping;

namespace rex {
class IGuestInterrupts;
class IPhysicalWriteWatch;
namespace filesystem {
class IFileSystem;
class IFileSystemProvider;
class IXDBFTitleData;
struct MountSource;
}  // namespace filesystem
}  // namespace rex

namespace rex::kernel {

class TitleRuntime;
class TitlePaths;
class RuntimeSettings;
class KernelSettings;
class TitleContext;
class IRecompiledImage;

class APU;
class FunctionDispatcher;
class ObjectTable;
class ThreadRegistry;
class ModuleRegistry;
class NotificationBroadcaster;
class Dispatcher;
class WorkspaceHeap;
class GuestAddressSpace;
class ISystemHeap;
class ITitleWorkspace;
class IObjectTable;
class IThreadRegistry;
class IModuleRegistry;
class INotificationBroadcaster;
class IDPCQueue;
class IOverlappedDispatcher;
class TitleState;

}  // namespace rex::kernel

namespace rex::xam {
class ContentManager;
class AchievementManager;
class AppManager;
class UserProfile;
class IContentManager;
class IAchievementManager;
}  // namespace rex::xam

namespace rex::kernel {

/** What Load knows about the game when it selects the recompiled code. */
struct ImageQuery {
  /** Section digest of the game executable, all 0 when it is missing or has none. */
  std::array<u8, 0x14> section_digest{};
  /** The text of the error that stopped the read of the digest. It can be empty when the read failed
   * (an error may carry no message): digest_read_failed tells whether it failed, not this. */
  std::string digest_error;
  /** True when the read of the digest failed, whatever its error says. */
  bool digest_read_failed = false;
};

/**
 * A game executable or DLL module whose section digest differs from the one its recompiled code was
 * built from, as a failed Load found it. A title built against a title update needs the patch
 * file beside each module that the update changes.
 */
struct ImageMismatch {
  /** Guest path of the module, such as game:\default.xex. */
  std::string path;
  /** Guest path of the title update patch that Load looked for, the module path with p appended. */
  std::string patch_path;
  /** True when the patch exists. file_digest is then that of the module with the patch applied. */
  bool patch_present = false;
  /** True for the executable that title.entry names, false for a DLL module of the project. */
  bool executable = true;
  /** Section digest of the module in the game files, all 0 when the read failed (read_failure is
   * not kNone). */
  std::array<u8, 0x14> file_digest{};
  /** Section digest the recompiled code was built from. */
  std::array<u8, 0x14> code_digest{};
  /** The text of the error that stopped the read, which can be empty even when the read failed:
   * read_failure tells whether it failed and which file stopped it. */
  std::string read_error;
  /** The file that stopped the read: the module, the patch, or applying the patch. */
  filesystem::ImageReadFailure read_failure = filesystem::ImageReadFailure::kNone;
  /** How the patch beside the module names its base, kNoPatch when there is none. A patch made
   * for another release still loads when the digest matches; this only tells what to blame. */
  filesystem::PatchBase patch_base = filesystem::PatchBase::kNoPatch;
  /** Section digest of the module without its patch, when its headers were read. Equal to
   * code_digest, it shows the module is the one the code was built from and the patch is to
   * blame. */
  std::optional<std::array<u8, 0x14>> base_digest = std::nullopt;
};

/** Returns the recompiled code that Load loads for a game. */
using ImageSelector = rex::MoveOnlyFunction<Result<IRecompiledImage*>(const ImageQuery& query)>;

/**
 * Load maps guest memory, selects the recompiled code and reads the image. Launch attaches the
 * title to the graphics, UI, input and audio systems of an App and starts the main thread. Unload
 * undoes both, so Load and Launch may run again. Tools call Load only. Only one TitleRuntime is
 * loaded at a time.
 *
 * The service accessors are valid from Load until Unload.
 */
class REX_KERNEL_API TitleRuntime final : public rex::NonCopyable {
 public:
  /** Creates an unloaded runtime with no image selector. */
  TitleRuntime();

  /** Unloads a loaded title with TitleUnloadReason::kAppStop. */
  ~TitleRuntime();

  /**
   * Maps guest memory and loads default.xex, its modules, and its content and achievement data.
   *
   * @return Ok, or an error. Nothing stays mapped on an error.
   */
  [[nodiscard]] Result<void> Load();

  /**
   * Returns the module that made the last Load fail because its section digest differs from the
   * recompiled code, such as a game executable without the title update the code was built
   * against. Each Load clears it first, so it is empty after a Load that worked or failed for
   * another reason. The error of that Load names the same module.
   */
  [[nodiscard]] const std::optional<ImageMismatch>& GetImageMismatch() const;

  /**
   * Attaches the title to the graphics, UI, input and audio systems of the app, calls OnTitleLaunch
   * of every module that serves ITitleEvents, freezes the settings that cannot change after launch
   * and starts the main thread.
   *
   * @return Ok, or an error. A launch that fails after it began to attach the systems leaves the
   *         runtime unloaded, with TitleUnloadReason::kLaunchFailed unless a module unloaded it
   *         inside OnTitleLaunch. An earlier error changes nothing, such as the error of a Launch
   *         that runs during a Launch or an Unload of the runtime.
   */
  [[nodiscard]] Result<void> Launch();

  /**
   * Ends every guest thread, calls OnTitleUnload of the modules that got OnTitleLaunch, saves
   * content and frees guest memory. Does nothing when not loaded and when called during an Unload
   * of the runtime. After Launch it must run on the UI thread.
   *
   * @param reason Why the title unloads.
   */
  void Unload(TitleUnloadReason reason);

  /**
   * Sets the file tree that Load mounts as the game. It replaces title.game_root, which Load then
   * does not read.
   *
   * @param source The file tree, or null to mount title.game_root.
   * @return Ok, or kRuntime while a title is loaded.
   */
  [[nodiscard]] Result<void> SetGameSource(std::shared_ptr<filesystem::IFileSystemProvider> source);

  /**
   * Sets the VFS overlays that Load lays over the game, first wins. The folder of
   * title.game_vfs_overlay, when set, sits above them.
   *
   * @param overlays The sources, empty for none.
   * @return Ok, or kRuntime while a title is loaded.
   */
  [[nodiscard]] Result<void> SetVFSOverlays(std::vector<filesystem::MountSource> overlays);

  /**
   * Sets the function that Load calls to select the recompiled code. A runtime with no selector
   * loads in tool mode, with no function table.
   *
   * @param selector The function, or null for tool mode.
   * @return Ok, or kRuntime while a title is loaded.
   */
  [[nodiscard]] Result<void> SetImageSelector(ImageSelector selector);

  /**
   * @return True between Load and Unload.
   */
  bool IsLoaded() const;

  /**
   * @return True between Launch and Unload.
   */
  bool IsRunning() const;

  /**
   * @return The ID from the image, 0 when not loaded.
   */
  u32 GetTitleID() const;

  /**
   * Returns the XDBF data of the executable, which reports invalid when the executable has no XDBF
   * section.
   */
  [[nodiscard]] std::unique_ptr<rex::filesystem::IXDBFTitleData> GetTitleXDBF() const;

  /** Returns the language the kernel reports. English before Load. */
  rex::kernel::XLanguage GetUserLanguage() const;

  /**
   * Sets the folder of the signed in profile's saves, profile settings and achievements, before
   * Load. Add-ons and everything else stay under app.user_root. It is kept over Unload and Load.
   *
   * @param folder The folder; empty: app.user_root.
   */
  void SetSaveRoot(const std::filesystem::path& folder);

  /**
   * Sets the gamertag the title reads, between Load and Launch. It is kept over Unload and Load.
   */
  void SetPlayerName(std::string_view name);

  /** Returns the gamertag SetPlayerName gave, "User" before. */
  const std::string& GetPlayerName() const;

  /**
   * Parks or resumes the audio worker and the XMA decoder.
   *
   * @param paused True to park.
   */
  void SetAudioPaused(bool paused);

  bool IsAudioPaused() const;

  /**
   * Sets the function called on the thread that exited the title.
   *
   * @param callback Function receiving the reason. A new callback replaces the earlier one.
   * @return The guard. Destroying it removes the callback. It must not be destroyed from inside
   *         the callback.
   */
  [[nodiscard]] rex::ScopeGuard OnTitleExit(rex::MoveOnlyFunction<void(TitleExitReason)> callback);

  /**
   * Adds a function Unload calls on its own thread once no guest thread runs title code (each one
   * stopped, or was abandoned, see HasAbandonedThreads), the dispatcher and the audio worker are
   * stopped, and before the title's subsystems and guest memory are freed. A host component that
   * reads guest memory from its own threads (a renderer replaying guest commands) stops them here.
   * The functions run in the order they were added, on every Unload, and must not add or remove
   * functions.
   *
   * @param callback The function.
   * @return The guard. Destroying it removes the function. Destroy it before the runtime.
   */
  [[nodiscard]] rex::ScopeGuard OnGuestThreadsStopped(rex::MoveOnlyFunction<void()> callback);

  /**
   * True when the last Unload, or a TerminateTitle, left a guest thread running past
   * runtime.terminate_abandon_ms. That Unload then frees no guest memory or subsystem (the thread
   * may still use them); an app should exit without its teardown (TitleApp::OnStop does).
   */
  [[nodiscard]] bool HasAbandonedThreads() const;

  /**
   * Sets the function Unload calls after every guest thread has stopped, the OnGuestThreadsStopped
   * functions ran and the modules that serve ITitleEvents got OnTitleUnload, before the drivers
   * detach and guest memory is freed. It runs on the thread that called Unload. Guest memory is
   * mapped and the service accessors work in it. Unload removes it after the call. A failed Load
   * does not call it, nor does an Unload that left a guest thread running (HasAbandonedThreads):
   * a later Unload that stops every thread does.
   *
   * @param callback The function. A new callback replaces the earlier one.
   * @return The guard. Destroying it removes the callback.
   */
  [[nodiscard]] rex::ScopeGuard OnTitleStopped(rex::MoveOnlyFunction<void()> callback);

  GuestMemory& GetGuestMemory() const;

  kernel::IModuleRegistry& GetModuleRegistry();

  rex::xam::IContentManager& GetContentManager();

  rex::xam::IAchievementManager& GetAchievementManager();

  /**
   * Returns the write watch of guest physical memory (rex/guest.h): a watched page is read only
   * in the CPU views until the title writes it, and the write calls the listeners first. It is
   * the watch the graphics driver gets at attach, for a host component that serves graphics
   * itself (a native renderer).
   *
   * @return The watch, valid from Launch until Unload frees the title's systems (it is still
   *         valid in OnGuestThreadsStopped callbacks, where a listener's guard must be destroyed),
   *         or null outside that time.
   */
  IPhysicalWriteWatch* GetPhysicalWriteWatch();

  /**
   * Returns the title's interrupt interface (rex/guest.h): host threads that may call into the
   * title, and the interrupts they raise. It is the one the graphics driver gets at attach, for a
   * host component that serves graphics itself (a native renderer raising GPU callbacks).
   *
   * @return The interface, valid from Launch until Unload frees the title's systems (still valid
   *         in OnGuestThreadsStopped callbacks, where the host threads it started must be
   *         stopped), or null outside that time.
   */
  IGuestInterrupts* GetGuestInterrupts();

  kernel::IObjectTable& GetObjectTable();

  kernel::IThreadRegistry& GetThreadRegistry();

  kernel::ISystemHeap& GetGuestHeap();

  kernel::ITitleWorkspace& GetGuestWorkspace();

  /** Returns the host base of the title guest memory. It is valid from Load until Unload. */
  rex::memory::GuestMembase GetMembase();

  kernel::ITitleExit& GetTitleExit();

  /**
   * Returns the output that logs the debug text of the title as lines.
   *
   * @return The output, valid from Load until Unload.
   */
  kernel::ITitleDebugOutput& GetDebugOutput();

  kernel::INotificationBroadcaster& GetNotificationBroadcaster();

  filesystem::IFileSystem& GetFileSystem();

  /**
   * Finds the recompiled function registered at a guest address.
   *
   * @return The function, valid from Load until Unload, or kNotFound when none is registered at
   *         the address.
   */
  [[nodiscard]] Result<::PPCFunc*> FindFunction(u32 address) const;

  /**
   * Gives a host function a guest address in the thunk pool after the executable's code, so guest
   * code can call it through a function pointer.
   *
   * @return The address, valid from Load until Unload, or kRuntime when no thunk could be
   *         allocated, such as before Load or with the pool full.
   */
  [[nodiscard]] Result<u32> AllocateThunk(::PPCFunc* func);

  /**
   * @return The settings, scope "title".
   */
  TitlePaths& GetTitlePaths();

  /**
   * @return The settings, scope "runtime".
   */
  RuntimeSettings& GetRuntimeSettings();

  /**
   * @return The settings, scope "kernel".
   */
  KernelSettings& GetKernelSettings() const;

  friend TitleState& StateOf(const TitleRuntime& runtime);

 private:
  std::unique_ptr<kernel::TitleState> state_;
};

/**
 * The title launch and unload of every module that serves it. TitleRuntime::Launch calls the
 * modules in start order and TitleRuntime::Unload calls them in reverse start order, on the thread
 * that launches or unloads. Derive TitleEvents to override only the events a module uses.
 */
REX_DECLARE_INTERFACE(ITitleEvents, 1)
/**
 * Runs in TitleRuntime::Launch after the systems attach and before the main thread starts. Guest
 * memory is mapped and REX_RUNTIME() returns the runtime. A Launch from inside it returns an error.
 * An Unload from inside it ends the launch with an error, and the modules launched before get
 * OnTitleUnload with the reason of that Unload.
 *
 * @param title The runtime that launches.
 * @return Ok, or an error that stops the launch. The modules launched before get OnTitleUnload
 *         with TitleUnloadReason::kLaunchFailed, and this module and the modules after it get no
 *         call.
 */
  [[nodiscard]] virtual Result<void> OnTitleLaunch(TitleRuntime& title) = 0;

  /**
   * Runs in TitleRuntime::Unload for a module whose OnTitleLaunch returned Ok, after every guest
   * thread has stopped and before the OnTitleStopped function. The UI system has detached the
   * title. Guest memory is mapped and REX_RUNTIME() returns the runtime. A Launch from inside it
   * returns an error, and an Unload from inside it does nothing.
   *
   * @param title The runtime that unloads.
   * @param reason Why the title unloads.
   */
  virtual void OnTitleUnload(TitleRuntime& title, TitleUnloadReason reason) = 0;
};

/** An ITitleEvents whose events do nothing. A module overrides the events it uses. */
class TitleEvents : public ITitleEvents {
 public:
  [[nodiscard]] Result<void> OnTitleLaunch(TitleRuntime&) override { return Ok(); }
  void OnTitleUnload(TitleRuntime&, TitleUnloadReason) override {}
};

/**
 * Returns the runtime of the process, from any thread, null before Load completes and from the
 * image DetachTitle of Shutdown on.
 *
 * Valid only until the title stopped callback of Shutdown returns. The call does not keep the
 * runtime alive. Unlike GetCurrent(), it needs no title or worker thread and never aborts.
 */
[[nodiscard]] REX_KERNEL_API TitleRuntime* GetProcessRuntime();

#define REX_RUNTIME() ::rex::kernel::GetProcessRuntime()

namespace detail {

[[nodiscard]] inline GuestMemory* GetProcessGuestMemory() {
  TitleRuntime* runtime = GetProcessRuntime();
  return runtime ? &runtime->GetGuestMemory() : nullptr;
}

}  // namespace detail

/** The guest memory of the process runtime, null when there is no runtime. */
#define REX_GUEST_MEMORY() ::rex::kernel::detail::GetProcessGuestMemory()

}  // namespace rex::kernel
