/**
 * @file        kernel/disc_drive.cpp
 * @brief       Disc swaps of a multi disc title
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "kernel/title_state.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/types/xex.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/string/path.h>
#include <rex/string/text.h>

#include "kernel/categories.h"
#include "kernel/module_registry.h"
#include "kernel/object_table.h"
#include "kernel/rexkernel_module.h"
#include "kernel/settings_access.h"

namespace rex::kernel {

namespace {

/** Bytes of XEX headers read at most. Retail headers are a few pages. */
constexpr u32 kMaxHeaderSize = 0x100000;

Result<void> DiscError(std::string message) {
  return Err(ErrorCategory::kRuntime, std::move(message));
}

/** Reads the execution info from the headers of an executable of a mount table. */
Result<XEXOptExecutionInfo> ReadExecutionInfo(filesystem::IFileSystem& files,
                                              filesystem::IFileSystemFactory& factory,
                                              const std::string& path) {
  auto fail = [&](std::string_view cause) {
    return Err<XEXOptExecutionInfo>(ErrorCategory::kRuntime, std::format("{}: {}", path, cause));
  };
  auto opened = files.Open(path, {});
  if (!opened) {
    return fail(opened.error().message);
  }
  filesystem::IFile& file = *opened->file;
  alignas(4) std::array<u8, offsetof(XEXHeader, headers)> prefix{};
  auto got = file.Read(prefix, 0);
  if (!got || *got != prefix.size() || std::memcmp(prefix.data(), "XEX2", 4) != 0) {
    return fail("not an XEX2 executable");
  }
  const u32 size = reinterpret_cast<const XEXHeader*>(prefix.data())->header_size;
  if (size < prefix.size() || size > kMaxHeaderSize) {
    return fail("the header size is out of range");
  }
  std::vector<u8> header(size);
  got = file.Read(header, 0);
  if (!got || *got != header.size()) {
    return fail("the headers are cut short");
  }
  const auto entry = factory.FindXEXOptHeader(header, kXEXHeaderExecutionInfo);
  if (!entry || u64{entry->value} + sizeof(XEXOptExecutionInfo) > header.size()) {
    return fail("no execution info");
  }
  XEXOptExecutionInfo info;
  std::memcpy(&info, header.data() + entry->value, sizeof(info));
  return info;
}

/** The write overlay folder of another disc, beside the one of the executable's disc. */
std::filesystem::path DiscWriteOverlay(const std::filesystem::path& overlay, u32 disc_number) {
  // Made absolute first, so that "." or "x/.." name their folder.
  std::error_code ec;
  std::filesystem::path folder = std::filesystem::absolute(overlay, ec).lexically_normal();
  // A trailing separator would put the new folder inside the other disc's.
  if (!folder.has_filename()) {
    folder = folder.parent_path();
  }
  folder += std::format("_disc{}", disc_number);
  return folder;
}

}  // namespace

const XEXOptExecutionInfo* TitleState::GetExecutionInfo() const {
  if (!module_registry_) {
    return nullptr;
  }
  const auto executable = module_registry_->GetExecutable();
  if (!executable) {
    return nullptr;
  }
  auto module = object_table_->Get<ModuleObject>(*executable);
  XEXOptExecutionInfo* info = nullptr;
  if (module) {
    module->OptHeader(kXEXHeaderExecutionInfo, &info);
  }
  return info;
}

u32 TitleState::GetInsertedDisc() const {
  std::lock_guard lock(disc_mutex_);
  return InsertedDiscLocked();
}

u32 TitleState::InsertedDiscLocked() const {
  if (inserted_disc_) {
    return inserted_disc_;
  }
  const XEXOptExecutionInfo* info = GetExecutionInfo();
  return info && info->disc_number ? info->disc_number : 1;
}

Result<void> TitleState::InsertDisc(u32 disc_number, const std::function<bool()>& commit) {
  std::lock_guard lock(disc_mutex_);
  if (unloading_.load()) {
    return DiscError("the title is unloading");
  }
  const XEXOptExecutionInfo* running = GetExecutionInfo();
  if (!running) {
    return DiscError("no executable is loaded");
  }
  if (disc_number < 1 || disc_number > std::max<u32>(running->disc_count, 1)) {
    return DiscError(std::format("the title has no disc {}", disc_number));
  }
  // The last point that can refuse the swap. Unload is checked again after the test hook.
  const std::function<bool()> proceed = [&] {
    if (disc_commit_hook_) {
      disc_commit_hook_();
    }
    return !unloading_.load() && (!commit || commit());
  };
  if (disc_number == InsertedDiscLocked()) {
    if (!proceed()) {
      return DiscError("the swap was not committed");
    }
    return Ok();
  }

  // The game mount of Load, noted before the first swap takes it out. Its path is what later swaps
  // go by: the title can remove the game: link.
  if (!launch_game_mount_) {
    const std::optional<std::string> game_path = file_system_->FindLink("game:");
    for (const filesystem::MountEntry& mount : file_system_->GetMounts()) {
      if (game_path && string::utf8_equal_case(mount.path, *game_path)) {
        launch_game_mount_ = mount;
      }
    }
  }
  if (!launch_game_mount_) {
    return DiscError("no game is mounted");
  }

  // The disc of the executable is always the source the title was loaded from, which keeps its
  // writes.
  const u32 executable_disc = running->disc_number ? running->disc_number : 1;
  filesystem::MountEntry entry = *launch_game_mount_;
  if (disc_number != executable_disc) {
    const std::filesystem::path root = GetTitlePaths().DiscRoot(disc_number);
    const std::string setting = std::format("title.disc{}_root", disc_number);
    if (disc_number > TitlePaths::kDiscRoots) {
      return DiscError(std::format(
          "disc {} has no setting, title.disc1_root to title.disc{}_root cover discs 1 to {}",
          disc_number, TitlePaths::kDiscRoots, TitlePaths::kDiscRoots));
    }
    if (root.empty()) {
      return DiscError(std::format("{} is not set", setting));
    }
    filesystem::IFileSystemFactory& factory = *GetKernelServices()->file_system;
    auto disc = factory.Create();
    filesystem::StandardMounts source;
    source.game_root = root;
    if (auto mounted = disc->ConfigureStandardMounts(source); !mounted) {
      return DiscError(std::format("{} '{}' cannot be read, {}", setting,
                                   string::PathToUTF8(root), mounted.error().message));
    }
    const std::string name = GetTitlePaths().entry.Get();
    auto info = ReadExecutionInfo(*disc, factory,
                                  "game:\\" + (name.empty() ? std::string("default.xex") : name));
    if (!info) {
      return DiscError(std::format("{} '{}' is not a disc of this title, {}", setting,
                                   string::PathToUTF8(root), info.error().message));
    }
    if (info->title_id != running->title_id || info->disc_count != running->disc_count ||
        info->disc_number != disc_number) {
      return DiscError(std::format(
          "{} '{}' holds title {:08X}, disc {} of {}, not title {:08X}, disc {} of {}", setting,
          string::PathToUTF8(root), static_cast<u32>(info->title_id), info->disc_number,
          info->disc_count, static_cast<u32>(running->title_id), disc_number,
          running->disc_count));
    }
    // Built from the settings of the title, not from the launch mount, whose flags the launch
    // source has changed (a package or image drops the writable flag).
    filesystem::MountEntry other;
    other.path = launch_game_mount_->path;
    for (const filesystem::MountEntry& mount : disc->GetMounts()) {
      if (string::utf8_equal_case(mount.path, launch_game_mount_->path)) {
        other.type = mount.type;
        other.source = mount.source;
      }
    }
    other.flags = game_flags_;
    if (!game_vfs_write_overlay_root_.empty()) {
      other.vfs_write_overlay = DiscWriteOverlay(game_vfs_write_overlay_root_, disc_number);
    }
    entry = std::move(other);
  }

  const std::filesystem::path cache_root = REX_PATHS().cache_root.Get();
  const std::filesystem::path scratch_parent = cache_root / "disc_writes";
  std::filesystem::path scratch;
  if (!cache_root.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(scratch_parent, ec);
    scratch = scratch_parent / std::format("disc{}", disc_number);
  }
  if (auto replaced = file_system_->Replace(entry, scratch, proceed); !replaced) {
    return DiscError(std::format("disc {} cannot be mounted, {}", disc_number,
                                 replaced.error().message));
  }
  inserted_disc_ = disc_number;
  REXSYS_INFO("Disc {} of {} inserted from '{}'", disc_number, running->disc_count,
              string::PathToUTF8(entry.source));
  return Ok();
}

}  // namespace rex::kernel
