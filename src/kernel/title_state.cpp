#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <format>
#include <set>
#include <system_error>
#include <utility>

#include <rex/chrono.h>
#include <rex/filesystem/mount.h>
#include <rex/filesystem/file_system.h>
#include "gpu/graphics_control.h"
#include <rex/kernel/types/thread.h>
#include <rex/ppc/mmio.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/seh.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/xam/achievement_manager.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/language.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/kernel/kernel_settings.h>
#include <rex/kernel/title_exit.h>
#include <rex/setting.h>
#include <rex/kernel/guest_allocator.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/platform/thread.h>

#include <rex/utility.h>

#include "kernel/thread_wait.h"
#include "kernel/title_context.h"
#include "kernel/apu.h"
#include <rex/assert.h>
#include <rex/kernel/object/object.h>
#include <rex/apu/audio_system.h>
#include <rex/kernel/thread_registry.h>
#include "base/settings/settings_control.h"
#include "ui/ui_control.h"
#include "kernel/thread_wait.h"
#include "kernel/kernel_init.h"
#include "kernel/shim/heap.h"
#include <rex/title.h>
#include <rex/ui/ui_system.h>
#include <rex/path_settings.h>

#include "kernel/rexkernel_module.h"
#include "kernel/dispatcher.h"
#include "kernel/title_state.h"
#include "kernel/module_registry.h"
#include "kernel/notification_broadcaster.h"
#include "kernel/object_table.h"
#include "kernel/thread_registry.h"
#include "kernel/settings_access.h"
#include "kernel/categories.h"
#include <rex/kernel/types/content.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/object/notification_broadcaster.h>
#include <rex/filesystem/file_system_factory.h>

namespace rex::kernel {

namespace {

rex::Error SetupError(X_STATUS status, std::string message) {
  return {ErrorCategory::kRuntime, std::move(message), static_cast<int>(status)};
}

rex::kernel::XLanguage ResolveUserLanguage(u32 value, rex::ui::IUISystem* ui) {
  if (value == 0) {
    const KernelServices* services = GetKernelServices();
    return ui && services && services->language ? services->language->DetectHostLanguage(*ui)
                                                : rex::kernel::XLanguage::kEnglish;
  }
  const rex::kernel::XLanguage language = rex::kernel::ToXLanguage(value);
  if (language == rex::kernel::XLanguage::kInvalid) {
    REXSYS_WARN("kernel.user_language {} is not a title language, using English", value);
    return rex::kernel::XLanguage::kEnglish;
  }
  return language;
}

std::atomic<TitleRuntime*> g_active{nullptr};

/** The title the kernel module serves, from before XAM attaches to after its subsystems end. */
std::atomic<TitleState*> g_serving{nullptr};
std::atomic<ui::IUIControl*> g_ui_control{nullptr};

}  // namespace

TitleState::TitleState(TitleRuntime& owner) : owner_(owner) {}

TitleState::~TitleState() {
  Unload(TitleUnloadReason::kAppStop);
  if (HasAbandonedThreads()) {
    // A guest thread still runs on this state: leak what it may use rather than free it under it.
    (void)memory_.release();
    (void)function_dispatcher_.release();
    (void)file_system_.release();
    (void)object_table_.release();
    (void)thread_registry_.release();
    (void)module_registry_.release();
    (void)notifier_.release();
    (void)title_context_.release();
    (void)dispatcher_.release();
    (void)workspace_.release();
    (void)apu_.release();
  }
}

void TitleState::ResolveRoots() {
  const TitlePaths& paths = GetTitlePaths();
  game_data_root_ = paths.game_root.Get();
  game_flags_ =
      paths.game_writable.Get() ? filesystem::MountFlags::kWritable : filesystem::MountFlags::kNone;
  game_vfs_overlay_root_ = paths.game_vfs_overlay.Get();
  game_vfs_write_overlay_root_ = paths.game_vfs_write_overlay.Get();
  user_data_root_ = REX_PATHS().user_root.Get();
  update_data_root_ = paths.update_root.Get();
  metadata_root_ = paths.metadata_root.Get();
}

filesystem::IFileSystem* TitleState::GetFileSystem() const {
  return file_system_.get();
}

bool ServeUI(std::chrono::milliseconds timeout) {
  ui::IUIControl* control = g_ui_control.load(std::memory_order_acquire);
  return control && control->ServePosts(timeout);
}

IInterface* TitleState::FindServedInterface(std::string_view name, u32 version) {
  TitleState* state = g_serving.load(std::memory_order_acquire);
  if (!state) {
    return nullptr;
  }
  const auto is = [&](const InterfaceType& type) {
    return type.version == version && name == type.name;
  };
  if (is(IObjectTable::kInterface)) {
    return static_cast<IObjectTable*>(state->object_table_.get());
  }
  if (is(IThreadRegistry::kInterface)) {
    return static_cast<IThreadRegistry*>(state->thread_registry_.get());
  }
  if (is(IModuleRegistry::kInterface)) {
    return static_cast<IModuleRegistry*>(state->module_registry_.get());
  }
  if (is(INotificationBroadcaster::kInterface)) {
    return static_cast<INotificationBroadcaster*>(state->notifier_.get());
  }
  if (is(IOverlappedDispatcher::kInterface)) {
    return static_cast<IOverlappedDispatcher*>(state->dispatcher_.get());
  }
  if (is(ITitleAudio::kInterface)) {
    return static_cast<ITitleAudio*>(state);
  }
  return nullptr;
}

void TitleState::SetFrameHook(AudioFrameHook hook) {
  if (apu_) {
    apu_->SetFrameHook(std::move(hook));
  }
}

void TitleState::BeginServing() {
  g_serving.store(this, std::memory_order_release);
  ::rex::detail::ForgetAppInterfaces();
}

void TitleState::EndServing() {
  TitleState* self = this;
  g_serving.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  ::rex::detail::ForgetAppInterfaces();
}

TitleRuntime* TitleState::GetActive() {
  return g_active.load(std::memory_order_acquire);
}

std::optional<std::filesystem::path> TitleState::FindMetadataPath(
    const std::filesystem::path& relative_path) const {
  if (!metadata_root_.empty()) {
    std::filesystem::path candidate = metadata_root_ / relative_path;
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
    return std::nullopt;
  }

  if (game_source_ && game_data_root_.empty()) {
    return std::nullopt;
  }
  const std::filesystem::path candidates[] = {
      game_data_root_ / "metadata" / relative_path,
      game_data_root_.parent_path() / "metadata" / relative_path,
      game_data_root_ / relative_path,
  };
  for (const auto& candidate : candidates) {
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
  }
  return std::nullopt;
}

Result<void> TitleState::LoadKernel() {
  if (GetActive() != nullptr) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "another runtime is active"));
  }
  const KernelServices* services = GetKernelServices();
  if (!services) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the kernel module is not running"));
  }
  if (!services->xam || !services->managers) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                          "the rexxam module is not loaded, a title cannot launch without it"));
  }
  ResolveRoots();

  auto fail = [this](X_STATUS status, std::string_view reason) -> Result<void> {
    Shutdown();
    return Err(SetupError(status, std::string(reason)));
  };

  rex::InitializeSEH();

  Clock::SetGuestTickFrequency(50000000);
  Clock::SetGuestSystemTimeBase(Clock::QueryHostSystemTime());
  Clock::SetGuestTimeScalar(1.0);

  platform::WidenProcessAffinity();
  MeasureWaitSpinBound();

  ui_ = nullptr;
  user_language_ = ResolveUserLanguage(GetKernelSettings().user_language.Get(), ui_);

  memory_ = std::make_unique<kernel::GuestAddressSpace>();
  if (!memory_->Initialize()) {
    return fail(X_STATUS_UNSUCCESSFUL, "memory init failed");
  }
  memory_->SetBudget(rex::kernel::GetRuntimeSettings().title_memory_mb.Get());
  guest_memory_ = new GuestMemory(*memory_);

  function_dispatcher_ = std::make_unique<kernel::FunctionDispatcher>(memory_.get());

  {
    std::lock_guard lock(disc_mutex_);
    inserted_disc_ = 0;
    launch_game_mount_.reset();
  }
  file_system_ = services->file_system->Create();

  if (auto created = CreateSubsystems(); !created) {
    return fail(X_STATUS_UNSUCCESSFUL, created.error().message);
  }

  if (auto initialized = kernel::InitializeKernel(owner_); !initialized) {
    return fail(X_STATUS_UNSUCCESSFUL, initialized.error().message);
  }

  if (game_data_root_.empty() && !game_source_) {
    REXSYS_WARN("TitleRuntime::Load: no game_data_root, the standard mounts are skipped");
  } else {
    const std::filesystem::path cache_root = REX_PATHS().cache_root.Get();
    const std::filesystem::path scratch_root =
        cache_root.empty() ? std::filesystem::path() : cache_root / "game_writes";
    std::vector<filesystem::MountSource> vfs_overlays;
    if (!game_vfs_overlay_root_.empty()) {
      vfs_overlays.push_back({game_vfs_overlay_root_, {}});
    }
    vfs_overlays.insert(vfs_overlays.end(), vfs_overlays_.begin(), vfs_overlays_.end());
    stfs_devices_.Reset();
    if (auto mounted = file_system_->ConfigureStandardMounts(
            {.game_root = game_data_root_,
             .provider = game_source_,
             .vfs_overlays = vfs_overlays,
             .vfs_write_overlay = game_vfs_write_overlay_root_,
             .scratch_root = scratch_root,
             .update_root = update_data_root_,
             .game_flags = game_flags_});
        !mounted) {
      return fail(X_STATUS_UNSUCCESSFUL, mounted.error().message);
    }
  }

  setup_complete_ = true;
  g_active.store(&owner_, std::memory_order_release);
  if (tool_mode_) {
    REXSYS_DEBUG("Runtime initialized in tool mode (no GPU)");
  }
  return Ok();
}

Result<void> TitleState::AttachSystems(gpu::IGraphicsControl* graphics, rex::ui::IUISystem* ui,
                                       ui::IUIControl* ui_control, rex::hid::IInputSystem* input,
                                       rex::apu::IAudioSystem* audio, const VideoMode& video_mode) {
  if (!setup_complete_ || attached_) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the runtime is not loaded or is attached"));
  }
  auto fail = [this](X_STATUS status, std::string_view reason) -> Result<void> {
    Shutdown();
    return Err(SetupError(status, std::string(reason)));
  };

  video_mode_ = video_mode;
  ui_ = ui;
  ui_control_ = ui_control;
  if (ui_control_) {
    g_ui_control.store(ui_control_, std::memory_order_release);
  }
  user_language_ = ResolveUserLanguage(GetKernelSettings().user_language.Get(), ui_);

  xam_->SetTitleLanguage(user_language_);
  xam_->AttachSystems(ui_, input, video_mode_);

  if (!audio) {
    REXAPU_INFO("no audio system is attached, the title gets no audio clients");
  }
  apu_ = std::make_unique<kernel::APU>(owner_, audio);
  if (auto started = apu_->Setup(); !started) {
    REXAPU_WARN("the APU failed to start, audio is disabled, {}", started.error().message);
    apu_.reset();
  }

  title_context_ = std::make_unique<TitleContext>(owner_);
  graphics_ = graphics;
  if (graphics_) {
    if (auto status = graphics_->AttachTitle(GetTitleInfo(), *title_context_, *title_context_,
                                             *title_context_);
        !status) {
      graphics_ = nullptr;
      return fail(X_STATUS_UNSUCCESSFUL,
                  std::format("graphics attach failed, {}", status.error().message));
    }
    graphics_attached_ = true;
    rex::ppc::AttachMMIO(rex::ppc::MMIOBlock::kGPU, {this, GraphicsReadThunk, GraphicsWriteThunk});
  }
  REXSYS_DEBUG("GPU initialized");

  attached_ = true;
  REXSYS_DEBUG("Runtime initialized successfully");
  return Ok();
}

std::optional<ppc::PPCCallUsage> TitleState::GetCallUsage(PPCFunc* host) const {
  if (func_mappings_ == nullptr || call_usage_ == nullptr || host == nullptr) {
    return std::nullopt;
  }
  for (u32 i = 0; i < slot_count_ && slot_callers_ != nullptr; ++i) {
    if (slot_callers_[i] == host) {
      host = slots_[i].load(std::memory_order_relaxed);
      break;
    }
  }
  for (const PPCFuncMapping* mapping = func_mappings_; mapping->address != 0; ++mapping) {
    if (mapping->host != host) {
      continue;
    }
    for (const ppc::PPCCallUsage* usage = call_usage_; usage->address != 0; ++usage) {
      if (usage->address == mapping->address) {
        return *usage;
      }
    }
    return std::nullopt;
  }
  return std::nullopt;
}

Result<void> TitleState::InstallImage() {
  const rex::ppc::PPCImage& image_info = image_->GetImage();

  codegen_flags_ = image_info.codegen_flags;
  func_mappings_ = image_info.func_mappings;
  call_usage_ = image_info.call_usage;
  slots_ = image_info.slots;
  slot_callers_ = image_info.slot_callers;
  slot_count_ = image_info.slot_count;
  unbound_call_ =
      image_info.unbound_call != nullptr ? image_info.unbound_call : &ppc::ReportUnboundCall;
  if (slots_ != nullptr && image_info.slot_functions != nullptr) {
    for (u32 i = 0; i < slot_count_; ++i) {
      slots_[i].store(image_info.slot_functions[i], std::memory_order_relaxed);
    }
  }
  addresses_ = image_info.addresses;
  address_count_ = image_info.address_count;
  if (addresses_ != nullptr && image_info.address_values != nullptr) {
    for (u32 i = 0; i < address_count_; ++i) {
      addresses_[i]->value.store(image_info.address_values[i], std::memory_order_relaxed);
    }
  }
  if (image_info.recompiled_code) {
    function_dispatcher_->AddRecompiledCode(image_info.recompiled_code());
  }

  if (!function_dispatcher_->InitializeFunctionTable(
          image_info.code_base, image_info.code_size, image_info.image_base, image_info.image_size,
          /*is_entrypoint=*/true, image_info.function_table_base)) {
    Shutdown();
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the function table cannot be initialized"));
  }

  if (image_info.func_mappings) {
    int count = 0;
    int duplicates = 0;
    int rejected = 0;
    for (int i = 0; image_info.func_mappings[i].address != 0; ++i) {
      u32 address = static_cast<u32>(image_info.func_mappings[i].address);
      auto* host = image_info.func_mappings[i].host;
      if (!host) {
        continue;
      }
      if (function_dispatcher_->GetFunction(address)) {
        REXSYS_WARN("func_mappings: duplicate guest address {:08X}", address);
        ++duplicates;
      }
      if (!function_dispatcher_->SetFunction(address, host)) {
        ++rejected;
      } else {
        ++count;
      }
    }
    REXSYS_DEBUG("Registered {} recompiled functions ({} duplicates, {} rejected)", count,
                 duplicates, rejected);
    if (rejected > 0) {
      Shutdown();
      return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                            std::format("{} func_mappings entries were rejected", rejected)));
    }
  }

  REXSYS_DEBUG("Runtime setup complete (code {:08X} to {:08X}, image {:08X} to {:08X})",
               image_info.code_base, image_info.code_base + image_info.code_size,
               image_info.image_base, image_info.image_base + image_info.image_size);

  const auto& flags = image_info.codegen_flags;
  REXSYS_DEBUG(
      "Codegen config skip_lr={} skip_msr={} ctr={} xer={} cr={} reserved={} "
      "non_argument={} non_volatile={}",
      flags.skip_lr, flags.skip_msr, flags.ctr_as_local, flags.xer_as_local, flags.cr_as_local,
      flags.reserved_as_local, flags.non_argument_as_local, flags.non_volatile_as_local);

  return Ok();
}

u32 TitleState::GraphicsReadThunk(void* context, u32 address) {
  return static_cast<TitleState*>(context)->graphics_->ReadRegister((address & 0xFFFF) / 4);
}

void TitleState::GraphicsWriteThunk(void* context, u32 address, u32 value) {
  static_cast<TitleState*>(context)->graphics_->WriteRegister((address & 0xFFFF) / 4, value);
}

void TitleState::InitializeGPURingBuffer(u32 address, u32 size_log2) {
  if (graphics_) {
    graphics_->InitializeRingBuffer(address, size_log2);
  }
}

void TitleState::EnableGPUReadPointerWriteBack(u32 address, u32 block_size_log2) {
  if (graphics_) {
    graphics_->EnableReadPointerWriteBack(address, block_size_log2);
  }
}

void TitleState::DetachSystems() {
  if (graphics_attached_) {
    rex::ppc::DetachMMIO(rex::ppc::MMIOBlock::kGPU, this);
    graphics_->DetachTitle();
    graphics_attached_ = false;
  }
  graphics_ = nullptr;
  if (ui_control_) {
    ui::IUIControl* control = ui_control_;
    g_ui_control.compare_exchange_strong(control, nullptr, std::memory_order_acq_rel);
    ui_control_ = nullptr;
  }
  title_context_.reset();
  if (apu_) {
    apu_->Shutdown();
    apu_.reset();
  }
  if (xam_) {
    xam_->DetachSystems();
  }
  attached_ = false;
}

void TitleState::Shutdown() {
  title_launched_.store(false, std::memory_order_release);
  if (settings_control_) {
    settings_control_->Thaw(SettingMode::kLockedInGame);
    settings_control_ = nullptr;
  }
  rex::ScopeGuard clear_active(rex::MoveOnlyFunction<void()>([this] {
    TitleRuntime* self = &owner_;
    g_active.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  }));
  if (!setup_complete_ && !memory_) {
    return;
  }
  if (HasAbandonedThreads()) {
    // TerminateTitle already waited its full time for them; do not wait a second time.
    if (dispatcher_) {
      dispatcher_->RequestStop();
    }
  } else {
    StopThreads();
  }
  // Guest memory is still mapped here: hosts that read it from their own threads (a renderer
  // replaying guest commands, a report) stop now, before anything below frees it.
  RunGuestThreadsStopped();
  if (const u32 abandoned = abandoned_threads_.load(std::memory_order_acquire); abandoned != 0) {
    // A thread that never stopped may still use guest memory, the heap and the subsystems, so
    // none of them is freed. A later Unload retries the stop and the teardown; an app exits
    // without it (TitleApp::OnStop).
    REXSYS_WARN("{} guest thread(s) did not stop within runtime.terminate_abandon_ms; guest "
                "memory and the title's subsystems stay allocated",
                abandoned);
    return;
  }
  // Upstream's title events and TitleRuntime::OnTitleStopped run after the
  // OnGuestThreadsStopped callbacks, and only once every guest thread stopped.
  const std::vector<ITitleEvents*> title_events = std::move(title_events_);
  title_events_.clear();
  const TitleUnloadReason reason = unload_reason_;
  for (auto receiver = title_events.rbegin(); receiver != title_events.rend(); ++receiver) {
    (*receiver)->OnTitleUnload(owner_, reason);
  }
  const bool finished = load_finished_;
  load_finished_ = false;
  if (finished) {
    rex::MoveOnlyFunction<void()> stopped;
    {
      std::lock_guard lock(title_stopped_mutex_);
      stopped = std::move(title_stopped_callback_);
      title_stopped_callback_ = nullptr;
    }
    if (stopped) {
      stopped();
    }
    clear_active.Reset();
    if (image_) {
      image_->DetachTitle(owner_);
    }
  }
  clear_active.Reset();
  DetachSystems();
  DestroySubsystems();
  EndServing();
  function_dispatcher_.reset();
  if (file_system_) {
    file_system_->Clear();
    file_system_.reset();
  }
  delete guest_memory_;
  guest_memory_ = nullptr;
  heap.Shutdown();
  fiber_count = 0;
  audio_submit_logs = 0;
  memory_.reset();
  setup_complete_ = false;
  terminating_title_.store(false, std::memory_order_release);
  terminate_claimed_.store(false, std::memory_order_release);
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = nullptr;
    title_exit_reported_ = false;
  }
  {
    std::lock_guard lock(title_stopped_mutex_);
    title_stopped_callback_ = nullptr;
  }
  load_finished_ = false;
  image_ = nullptr;
  func_mappings_ = nullptr;
  call_usage_ = nullptr;
  if (slots_ != nullptr) {
    for (u32 i = 0; i < slot_count_; ++i) {
      slots_[i].store(unbound_call_, std::memory_order_relaxed);
    }
  }
  slots_ = nullptr;
  slot_callers_ = nullptr;
  slot_count_ = 0;
  if (addresses_ != nullptr) {
    for (u32 i = 0; i < address_count_; ++i) {
      addresses_[i]->value.store(0, std::memory_order_relaxed);
    }
  }
  addresses_ = nullptr;
  address_count_ = 0;
  codegen_flags_ = {};
}

void TitleState::SetAudioPaused(bool paused) {
  if (apu_) {
    apu_->SetPaused(paused);
  }
}

bool TitleState::IsAudioPaused() const {
  return apu_ && apu_->IsPaused();
}

Result<void> TitleState::LoadXEXImage(const std::string_view module_path) {
  REXSYS_DEBUG("Loading XEX image {}", std::string(module_path));

  const X_HANDLE handle = kernel::ModuleObject::CreateUserModule(owner_);
  if (!handle) {
    return Err(SetupError(X_STATUS_NO_MEMORY, "no module object for the image"));
  }
  auto module = object_table_->Get<kernel::ModuleObject>(handle);
  X_STATUS status = module->LoadFromFile(owner_, module_path);
  if (XFAILED(status)) {
    kernel::CloseOwned(*object_table_, handle);
    return Err(
        SetupError(status, std::format("cannot load {}, status {:08X}", module_path, status)));
  }

  SetExecutableModule(handle);
  XEXOptExecutionInfo* execution_info = nullptr;
  module->OptHeader(kXEXHeaderExecutionInfo, &execution_info);
  const u32 media_id = execution_info ? static_cast<u32>(execution_info->media_id) : 0;
  const u32 disc_number = execution_info ? execution_info->disc_number : 0;
  const u32 disc_count = execution_info ? execution_info->disc_count : 0;
  if (image_ != nullptr && image_->GetImage().variant != nullptr) {
    REXSYS_INFO("Variant {}, media ID {:08X}, disc {} of {}", image_->GetImage().variant, media_id,
                disc_number, disc_count);
  }
  REXSYS_DEBUG("  XEX image loaded successfully");
  return Ok();
}

X_HANDLE TitleState::PrepareModuleLaunch() {
  const std::optional<X_HANDLE> executable = module_registry_->GetExecutable();
  if (!executable) {
    REXSYS_FAIL(0, "TitleRuntime::PrepareModuleLaunch: No executable module loaded");
  }
  auto module = object_table_->Get<kernel::ModuleObject>(*executable);
  if (!module || !module->processor_module->IsExecutable()) {
    REXSYS_FAIL(0, "TitleRuntime::PrepareModuleLaunch: Failed to prepare module");
  }
  SetExecutableModule(*executable);
  REXSYS_DEBUG("Runtime: Preparing module launch...");
  auto thread = std::make_unique<kernel::KernelThread>(owner_, module->user.stack_size, 0,
                                                       module->user.entry_point, 0,
                                                       kernel::kXCreateSuspended, true, true);
  thread->SetName("Main XThread");
  Result<X_HANDLE> launched = thread_registry_->Launch(std::move(thread));
  if (!launched) {
    REXSYS_FAIL(0, "Could not create launch thread, {:08X}", kernel::ToXStatus(launched));
  }
  if (auto launch_thread = thread_registry_->FindByHandle(*launched)) {
    REXSYS_DEBUG("  Module prepared on thread '{}'", launch_thread->GetName());
  }
  return *launched;
}

IObjectTable& TitleState::GetObjectTable() {
  return *object_table_;
}

IThreadRegistry& TitleState::GetThreadRegistry() {
  return *thread_registry_;
}

WorkspaceHeap& TitleState::GetWorkspace() {
  return *workspace_;
}

Result<u32> TitleState::Allocate(u32 size, bool zero) {
  if (!workspace_) {
    return Err<u32>(ErrorCategory::kRuntime, "the title has no workspace");
  }
  return workspace_->Allocate(size, zero);
}

void TitleState::Free(u32 address) {
  if (workspace_) {
    workspace_->Free(address);
  }
}

IModuleRegistry& TitleState::GetModuleRegistry() {
  return *module_registry_;
}

INotificationBroadcaster& TitleState::GetNotificationBroadcaster() {
  return *notifier_;
}

rex::xam::IContentManager& TitleState::GetContentManager() {
  return xam_managers_->GetContentManager();
}

rex::xam::IAchievementManager& TitleState::GetAchievementManager() {
  return xam_managers_->GetAchievementManager();
}

IPhysicalWriteWatch* TitleState::GetPhysicalWriteWatch() {
  return title_context_.get();
}

IGuestInterrupts* TitleState::GetGuestInterrupts() {
  return title_context_.get();
}

IOverlappedDispatcher& TitleState::GetOverlappedDispatcher() {
  return *dispatcher_;
}

IDPCQueue& TitleState::GetDPCQueue() {
  return *dispatcher_;
}

rex::ScopeGuard TitleState::OnTitleExit(rex::MoveOnlyFunction<void(TitleExitReason)> callback) {
  u64 serial = 0;
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = std::move(callback);
    serial = ++title_exit_serial_;
  }
  return rex::ScopeGuard([this, serial] {
    std::lock_guard lock(title_exit_mutex_);
    if (title_exit_serial_ == serial) {
      title_exit_callback_ = nullptr;
    }
  });
}

rex::ScopeGuard TitleState::OnGuestThreadsStopped(rex::MoveOnlyFunction<void()> callback) {
  u64 serial = 0;
  {
    std::lock_guard lock(stopped_callbacks_mutex_);
    serial = ++stopped_callback_serial_;
    stopped_callbacks_.emplace_back(serial, std::move(callback));
  }
  return rex::ScopeGuard([this, serial] {
    std::lock_guard lock(stopped_callbacks_mutex_);
    std::erase_if(stopped_callbacks_, [serial](const auto& entry) { return entry.first == serial; });
  });
}

void TitleState::RunGuestThreadsStopped() {
  std::lock_guard lock(stopped_callbacks_mutex_);
  for (auto& [serial, callback] : stopped_callbacks_) {
    if (callback) {
      callback();
    }
  }
}

rex::ScopeGuard TitleState::OnTitleStopped(rex::MoveOnlyFunction<void()> callback) {
  u64 serial = 0;
  {
    std::lock_guard lock(title_stopped_mutex_);
    title_stopped_callback_ = std::move(callback);
    serial = ++title_stopped_serial_;
  }
  return rex::ScopeGuard([this, serial] {
    std::lock_guard lock(title_stopped_mutex_);
    if (title_stopped_serial_ == serial) {
      title_stopped_callback_ = nullptr;
    }
  });
}

KernelSettings& TitleState::GetKernelSettings() const {
  const KernelServices* services = GetKernelServices();
  REXSYS_CHECK(services, "the kernel settings exist while the kernel module is connected");
  return *services->kernel_settings;
}

void TitleState::ReportTitleLaunched() {
  if (!settings_control_) {
    const KernelServices* services = GetKernelServices();
    if (services && services->controls) {
      settings_control_ = services->controls->Get<ISettingsRegistryControl>();
      if (settings_control_) {
        settings_control_->Freeze(SettingMode::kLockedInGame);
      }
    }
  }
  title_launched_.store(true, std::memory_order_release);
}

bool TitleState::IsTitleLaunched() const {
  return title_launched_.load(std::memory_order_acquire);
}

void TitleState::ReportTitleExit(TitleExitReason reason) {
  std::lock_guard lock(title_exit_mutex_);
  if (title_exit_reported_) {
    return;
  }
  title_exit_reported_ = true;
  title_launched_.store(false, std::memory_order_release);
  if (title_exit_callback_) {
    title_exit_callback_(reason);
  }
}

namespace {

/**
 * A guest path with each of its names as the file system has it, for the game files check's log
 * line and screen: the title's paths may name a file or folder in another case than the disc
 * (media\default.xex for MEDIA\DEFAULT.XEX). A name that is not there, and every name after
 * it, stays as given. Only a mismatch calls it: one Stat per name.
 */
std::string NameAsFound(filesystem::IFileSystem& files, const std::string& path) {
  const size_t device = path.find(':');
  size_t start = device == std::string::npos ? 0 : device + 1;
  while (start < path.size() && (path[start] == '\\' || path[start] == '/')) {
    ++start;
  }
  std::string found = path.substr(0, start);
  while (start < path.size()) {
    size_t end = path.find_first_of("\\/", start);
    if (end == std::string::npos) {
      end = path.size();
    }
    const std::string given = path.substr(start, end - start);
    auto stat = files.Stat(found + given);
    if (!stat || stat->name.empty()) {
      return found + path.substr(start);
    }
    found += stat->name;
    if (end < path.size()) {
      found += path[end];
    }
    start = end + 1;
  }
  return found;
}

/**
 * The module and patch paths of a mismatch as found on disk. A patch that is not there is named
 * after its module as found, with p appended, the way title updates name it (DEFAULT.XEXp).
 */
std::pair<std::string, std::string> MismatchNames(filesystem::IFileSystem& files,
                                                  const std::string& path,
                                                  const std::string& patch_path,
                                                  bool patch_present) {
  std::string module = NameAsFound(files, path);
  std::string patch = patch_present ? NameAsFound(files, patch_path) : module + "p";
  return {std::move(module), std::move(patch)};
}

/**
 * Whether the game files check runs: the DLL modules checked before the launch, and the module
 * that does not match kept for the app's screen and exit code 65. REX_GAME_FILES_CHECK=0 turns it
 * off: Load then only refuses an executable whose digest differs, as upstream does. Read at each
 * Load.
 */
bool GameFilesCheckOn() {
  const char* value = std::getenv("REX_GAME_FILES_CHECK");
  return !(value && value[0] == '0');
}

/** The module's own digest from a read, when its headers were read. */
std::optional<std::array<u8, 0x14>> BaseDigest(const filesystem::ImageDigestRead& found) {
  if (found.failed == filesystem::ImageReadFailure::kExecutable) {
    return std::nullopt;
  }
  return found.base_digest;
}

}  // namespace

Result<void> TitleState::CheckModuleDigests() {
  // The DLL modules load later, from guest code (XexLoadImage), which refuses one whose digest
  // differs. Checking them here stops the launch before any guest code runs, so the app can tell
  // the player which files are wrong. A module whose file is missing is left to the game.
  for (const ModuleRegistry::RecompiledDigest& module :
       module_registry_->ReadRecompiledDigests()) {
    std::string path = std::format("game:\\{}", module.guest_path);
    std::ranges::replace(path, '/', '\\');
    if (!GetFileSystem()->Stat(path)) {
      continue;
    }
    const filesystem::ImageDigestRead found =
        GetKernelServices()->file_system->InspectImageDigest(*file_system_, path);
    if (found.ok() && found.digest == module.digest) {
      continue;
    }
    const bool patch_present = GetFileSystem()->Stat(path + "p").has_value();
    auto [found_path, found_patch] =
        MismatchNames(*GetFileSystem(), path, path + "p", patch_present);
    image_mismatch_ = ImageMismatch{.path = std::move(found_path),
                                    .patch_path = std::move(found_patch),
                                    .patch_present = patch_present,
                                    .executable = false,
                                    .file_digest = found.ok() ? found.digest
                                                              : std::array<u8, 0x14>{},
                                    .code_digest = module.digest,
                                    .read_error = found.ok() ? std::string() : found.error.message,
                                    .read_failure = found.failed,
                                    .patch_base = found.patch_base,
                                    .base_digest = BaseDigest(found)};
    if (!found.ok()) {
      return Err(ErrorCategory::kRuntime,
                 std::format("the section digest of the module {} cannot be read, {}", path,
                             found.error.message));
    }
    return Err(ErrorCategory::kRuntime,
               std::format("the game module {} does not match its recompiled library '{}', its "
                           "section digest is {} and the library was built from {}",
                           path, module.pe_name, ppc::FormatSectionDigest(found.digest),
                           ppc::FormatSectionDigest(module.digest)));
  }
  return Ok();
}

Result<void> TitleState::Load() {
  if (setup_complete_) {
    return Err(ErrorCategory::kRuntime, "the title is already loaded");
  }
  auto fail = [this](std::string message) -> Result<void> {
    Shutdown();
    return Err(ErrorCategory::kRuntime, std::move(message));
  };

  tool_mode_ = !selector_;
  image_mismatch_.reset();
  if (auto loaded = LoadKernel(); !loaded) {
    return fail(std::format("runtime load failed, {}", loaded.error().message));
  }
  if (!tool_mode_) {
    ImageQuery query;
    std::string digest_path;
    std::string digest_error;
    bool digest_failed = false;
    filesystem::ImageDigestRead found;
    if (const std::string entry = GetTitlePaths().entry.Get(); !entry.empty()) {
      const std::string path = std::format("game:\\{}", entry);
      if (GetFileSystem()->Stat(path)) {
        digest_path = path;
        found = GetKernelServices()->file_system->InspectImageDigest(*file_system_, path);
        if (found.ok()) {
          query.section_digest = found.digest;
        } else {
          // The failure is the result's, not the message's: an error can carry an empty message.
          digest_failed = true;
          digest_error = found.error.message;
        }
      }
    }
    query.digest_error = digest_error;
    query.digest_read_failed = digest_failed;
    auto selected = selector_(query);
    if (!selected) {
      return fail(
          std::format("selecting the recompiled code failed, {}", selected.error().message));
    }
    if (*selected == nullptr) {
      return fail("the image selector returned no recompiled code");
    }
    image_ = *selected;
    const std::array<u8, 0x14>& code_digest = image_->GetImage().section_digest;
    if (image_->GetImage().code_size != 0 && !digest_path.empty() &&
        std::ranges::any_of(code_digest, [](u8 byte) { return byte != 0; })) {
      if (GameFilesCheckOn() && (digest_failed || query.section_digest != code_digest)) {
        // Kept for the app, which tells the player which title update is needed.
        const std::string patch_path = digest_path + "p";
        const bool patch_present = GetFileSystem()->Stat(patch_path).has_value();
        auto [found_path, found_patch] =
            MismatchNames(*GetFileSystem(), digest_path, patch_path, patch_present);
        image_mismatch_ = ImageMismatch{
            .path = std::move(found_path),
            .patch_path = std::move(found_patch),
            .patch_present = patch_present,
            .executable = true,
            .file_digest = found.ok() ? query.section_digest : std::array<u8, 0x14>{},
            .code_digest = code_digest,
            .read_error = digest_error,
            .read_failure = found.failed,
            .patch_base = found.patch_base,
            .base_digest = BaseDigest(found)};
      }
      if (digest_failed) {
        return fail(std::format("the section digest of {} cannot be read, {}", digest_path,
                                digest_error.empty() ? "no reason was given" : digest_error));
      }
      if (query.section_digest != code_digest) {
        return fail(std::format(
            "the game executable {} does not match the recompiled code, its section digest is {} "
            "and the code was built from {}",
            digest_path, ppc::FormatSectionDigest(query.section_digest),
            ppc::FormatSectionDigest(code_digest)));
      }
    }
    if (image_->GetImage().code_size != 0) {
      if (auto installed = InstallImage(); !installed) {
        return fail(std::format("runtime load failed, {}", installed.error().message));
      }
    }
    if (const auto register_modules = image_->GetImage().register_modules) {
      register_modules(GetModuleRegistry());
      if (GameFilesCheckOn()) {
        if (auto checked = CheckModuleDigests(); !checked) {
          return fail(checked.error().message);
        }
      }
    }
  }
  const TitlePaths& paths = GetTitlePaths();
  const std::string imports = paths.imports.Get();
  for (size_t start = 0; start < imports.size();) {
    const size_t end = imports.find('|', start);
    const std::string_view candidate =
        std::string_view(imports).substr(start, end == std::string::npos ? end : end - start);
    if (!candidate.empty()) {
      GetModuleRegistry().AddImportCandidate(std::format("game:\\{}", candidate));
    }
    start = end == std::string::npos ? imports.size() : end + 1;
  }
  if (const std::string entry = paths.entry.Get(); !entry.empty()) {
    const std::string image = std::format("game:\\{}", entry);
    if (!GetFileSystem()->Stat(image)) {
      return fail(std::format("Entrypoint XEX {} was not found", image));
    }
    if (auto loaded = LoadXEXImage(image); !loaded) {
      return fail(std::format("Failed to load XEX ({}), {}", image, loaded.error().message));
    }
  }
  if (const u32 disc = GetTitlePaths().disc.Get(); disc) {
    if (auto inserted = InsertDisc(disc, {}); !inserted) {
      return fail(std::format("title.disc is {} but {}", disc, inserted.error().message));
    }
  }
  if (image_ && image_->GetImage().shim_heap &&
      !kernel::shim::InitHeap(rex::kernel::GetRuntimeSettings().heap_size_mb.Get(),
                              GetAddressSpace())) {
    return fail("shim heap initialization failed");
  }
  if (image_) {
    if (auto attached = image_->AttachTitle(owner_); !attached) {
      return fail(std::format("AttachTitle failed, {}", attached.error().message));
    }
  }
  load_finished_ = true;
  return Ok();
}

Result<void> TitleState::Launch() {
  if (launching_ || unloading_.load()) {
    return Err(ErrorCategory::kRuntime, "the title is launching or unloading");
  }
  if (!IsLoaded() || running_) {
    return Err(ErrorCategory::kRuntime, "the title is not loaded or is running");
  }
  launching_ = true;
  const ScopeGuard launched_guard([this] { launching_ = false; });
  const KernelServices* services = GetKernelServices();
  if (!services || !services->controls) {
    return Err(ErrorCategory::kRuntime, "the kernel was given no controls");
  }
  IInterfaceFactory& controls = *services->controls;
  rex::ui::IUISystem* ui = controls.Get<rex::ui::IUISystem>();
  ui::IUIControl* ui_control = controls.Get<ui::IUIControl>();
  if (!ui || !ui_control) {
    return Err(ErrorCategory::kRuntime, "the app serves no UI system");
  }
  if (!controls.Get<ISettingsRegistryControl>()) {
    return Err(ErrorCategory::kRuntime, "the app serves no settings control");
  }
  rex::hid::IInputSystem* input = controls.Get<rex::hid::IInputSystem>();
  rex::apu::IAudioSystem* audio = controls.Get<rex::apu::IAudioSystem>();
  if (auto attached = AttachSystems(controls.Get<gpu::IGraphicsControl>(), ui, ui_control, input,
                                    audio, ui->GetVideoMode());
      !attached) {
    Unload(TitleUnloadReason::kLaunchFailed);
    return Err(ErrorCategory::kRuntime,
               std::format("runtime attach failed, {}", attached.error().message));
  }
  attached_ui_ = ui;
  if (auto attached = ui_control->AttachTitle(GetTitleInfo(), *title_context_); !attached) {
    attached_ui_ = nullptr;
    Unload(TitleUnloadReason::kLaunchFailed);
    return attached;
  }
  for (ITitleEvents* receiver : controls.FindAll<ITitleEvents>()) {
    const Result<void> launched = receiver->OnTitleLaunch(owner_);
    if (!IsLoaded()) {
      return Err(ErrorCategory::kRuntime, "the title was unloaded during the launch");
    }
    if (!launched) {
      Unload(TitleUnloadReason::kLaunchFailed);
      return Err(ErrorCategory::kRuntime,
                 std::format("a module failed the title launch, {}", launched.error().message));
    }
    title_events_.push_back(receiver);
  }

  if (const std::filesystem::path folder = GetTitlePaths().content_install_dir.Get();
      !folder.empty()) {
    (void)xam_managers_->GetContentManager().InstallContentFolder(folder);
  }
  // Once per process: a restart of the title must not put the save back over the progress made
  // since. Launch runs on the UI thread only.
  static std::set<std::filesystem::path> imported_sources;
  if (const std::filesystem::path source = GetTitlePaths().import_save.Get();
      !source.empty() && imported_sources.insert(source).second) {
    (void)xam_managers_->GetContentManager().ImportSaves(source, /*consume=*/false);
  }

  const X_HANDLE main_thread = PrepareModuleLaunch();
  if (!main_thread) {
    Unload(TitleUnloadReason::kLaunchFailed);
    return Err(ErrorCategory::kRuntime, "the title's main thread could not be created");
  }
  ReportTitleLaunched();
  running_ = true;
  GetThreadRegistry().FindByHandle(main_thread)->Resume();
  monitor_ = platform::Spawn("Title Monitor", [this, main_thread](const std::stop_token&) {
    GetThreadRegistry().GetObjectWaiter().WaitGuestObject(main_thread, 0, 0, 0, nullptr);
    kernel::CloseOwned(GetObjectTable(), main_thread);
    ReportTitleExit(TitleExitReason::kNormalExit);
  });
  return Ok();
}

void TitleState::Unload(TitleUnloadReason reason) {
  REX_ASSERT(!attached_ui_ || attached_ui_->IsUIThread(), "Unload runs on the UI thread");
  if (!setup_complete_ && !memory_) {
    return;
  }
  if (unloading_.exchange(true)) {
    return;
  }
  // A disc swap that runs ends before the title is taken down, and a later one is refused.
  { const std::lock_guard swap(disc_mutex_); }
  const ScopeGuard unloaded([this] { unloading_.store(false); });
  unload_reason_ = reason;
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = nullptr;
  }
  ui::IUIControl* const ui_control = ui_control_;
  if (ui_control) {
    ui_control->SetTitleStopping(true);
  }
  const ScopeGuard title_stopped([ui_control] {
    if (ui_control) {
      ui_control->SetTitleStopping(false);
    }
  });
  if (attached_ui_) {
    ui_control_->DetachTitle();
    attached_ui_ = nullptr;
  }
  // A thread abandoned by an earlier Unload gets a new chance to stop.
  abandoned_threads_.store(0, std::memory_order_release);
  if (running_ && setup_complete_) {
    TerminateTitle();
  }
  if (HasAbandonedThreads() && monitor_.joinable()) {
    // The monitor waits for the main thread, which may be the one left running.
    monitor_.detach();
  }
  monitor_ = {};
  running_ = false;
  Shutdown();
}

Result<void> TitleState::SetGameSource(std::shared_ptr<filesystem::IFileSystemProvider> source) {
  if (IsLoaded()) {
    return Err(ErrorCategory::kRuntime, "the game source cannot change while a title is loaded");
  }
  game_source_ = std::move(source);
  return Ok();
}

Result<void> TitleState::SetImageSelector(ImageSelector selector) {
  if (IsLoaded()) {
    return Err(ErrorCategory::kRuntime, "the image selector cannot change while a title is loaded");
  }
  selector_ = std::move(selector);
  return Ok();
}

Result<void> TitleState::SetVFSOverlays(std::vector<filesystem::MountSource> overlays) {
  if (IsLoaded()) {
    return Err(ErrorCategory::kRuntime, "VFS overlays cannot change while a title is loaded");
  }
  vfs_overlays_ = std::move(overlays);
  return Ok();
}

bool TitleState::IsLoaded() const {
  return setup_complete_;
}

bool TitleState::IsRunning() const {
  return running_;
}

TitleInfo TitleState::GetTitleInfo() {
  TitleInfo info;
  info.video_mode = video_mode_;
  if (GetModuleRegistry().GetExecutable()) {
    info.title_id = xam_managers_->GetTitleID();
  }
  return info;
}

u32 TitleState::GetTitleID() const {
  return setup_complete_ ? xam_managers_->GetTitleID() : 0;
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> TitleState::GetTitleXDBF() const {
  return xam_managers_->GetTitleXDBF();
}

void TitleState::LoadAchievements() {
  std::vector<Achievement> achievements;

  const std::unique_ptr<rex::filesystem::IXDBFTitleData> db = xam_managers_->GetTitleXDBF();
  if (db->IsValid()) {
    const rex::kernel::XLanguage language = db->GetSupportedLanguage(user_language_);
    for (const auto& entry : db->GetAchievements()) {
      Achievement info;
      info.id = entry.id;
      info.label = db->GetStringTableEntry(language, entry.label_id);
      info.description = db->GetStringTableEntry(language, entry.description_id);
      info.unachieved_description = db->GetStringTableEntry(language, entry.unachieved_id);
      info.image_id = entry.image_id;
      info.gamerscore = entry.gamerscore;
      info.flags = entry.flags;
      achievements.push_back(std::move(info));
    }
  }

  xam_managers_->GetAchievementManager().ReplaceAchievements(std::move(achievements));
  if (auto metadata_path = FindMetadataPath("achievements.toml")) {
    if (auto loaded = xam_managers_->GetAchievementManager().LoadMetadataFile(*metadata_path);
        !loaded) {
      REXSYS_WARN("achievements metadata {} ignored, {}", rex::string::PathToUTF8(*metadata_path),
                  loaded.error().message);
    }
  }

  const std::filesystem::path& save_root = save_root_.empty() ? user_data_root_ : save_root_;
  if (!save_root.empty()) {
    xam_managers_->GetAchievementManager().LoadUnlockStateFrom(save_root,
                                                               xam_managers_->GetTitleID());
  }
}

Result<void> TitleState::CreateXAM() {
  std::filesystem::path user_data_root = user_data_root_;
  if (!user_data_root.empty()) {
    std::error_code ec;
    user_data_root = std::filesystem::absolute(user_data_root, ec);
    if (ec) {
      return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                            std::format("user data root cannot be resolved, {}", ec.message())));
    }
  }
  std::filesystem::path save_root = user_data_root;
  if (!save_root_.empty()) {
    std::error_code ec;
    save_root = std::filesystem::absolute(save_root_, ec);
    if (ec) {
      return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                            std::format("save root cannot be resolved, {}", ec.message())));
    }
  }
  xam_ = GetKernelServices()->xam;
  xam_managers_ = GetKernelServices()->managers;
  if (auto attached = xam_->AttachTitle(rex::xam::XAMKernelInterfaces{
          .exit = *this,
          .debug = *this,
          .heap = *memory_,
          .workspace = *this,
          .disc_drive = *this,
          .file_system = *file_system_,
          .file_system_factory = *GetKernelServices()->file_system,
          .membase = memory_->GetMembase(),
          .user_data_root = std::move(user_data_root),
          .save_root = std::move(save_root),
      });
      !attached) {
    return attached;
  }
  xam_->SetTitleLanguage(user_language_);
  xam_->SetPlayerName(player_name_);
  return {};
}

void TitleState::SetPlayerName(std::string_view name) {
  player_name_ = name;
  if (xam_) {
    xam_->SetPlayerName(player_name_);
  }
}

void TitleState::ReleaseXAMApps() {
  if (xam_) {
    xam_->DestroyApps();
  }
}

void TitleState::DestroyXAM() {
  if (xam_) {
    xam_->DetachTitle();
    xam_ = nullptr;
    xam_managers_ = nullptr;
  }
}

}  // namespace rex::kernel
