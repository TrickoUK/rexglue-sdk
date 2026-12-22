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

bool SamePath(const std::filesystem::path& a, const std::filesystem::path& b) {
  std::error_code ec;
  return std::filesystem::equivalent(a, b, ec);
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

Result<void> TitleState::InsertDisc(u32 disc_number) {
  std::lock_guard lock(disc_mutex_);
  const XEXOptExecutionInfo* running = GetExecutionInfo();
  if (!running) {
    return DiscError("no executable is loaded");
  }
  if (disc_number < 1 || disc_number > std::max<u32>(running->disc_count, 1)) {
    return DiscError(std::format("the title has no disc {}", disc_number));
  }
  const u32 inserted = InsertedDiscLocked();
  if (disc_number == inserted) {
    return Ok();
  }

  // The game mount of Load, noted before the first swap takes it out.
  const std::vector<filesystem::MountEntry> mounts = file_system_->GetMounts();
  const std::optional<std::string> game_path = file_system_->FindLink("game:");
  const auto current = std::ranges::find_if(mounts, [&](const filesystem::MountEntry& mount) {
    return game_path && string::utf8_equal_case(mount.path, *game_path);
  });
  if (current == mounts.end()) {
    return DiscError("no game is mounted");
  }
  if (!launch_game_mount_) {
    launch_game_mount_ = *current;
  }

  const u32 executable_disc = running->disc_number ? running->disc_number : 1;
  const std::filesystem::path root = GetTitlePaths().DiscRoot(disc_number);
  const std::string setting = std::format("title.disc{}_root", disc_number);
  filesystem::MountEntry entry = *launch_game_mount_;
  const bool from_launch =
      disc_number == executable_disc &&
      (root.empty() || (!entry.provider && SamePath(root, entry.source)));
  if (!from_launch) {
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
    for (const filesystem::MountEntry& mount : disc->GetMounts()) {
      if (string::utf8_equal_case(mount.path, *game_path)) {
        entry.type = mount.type;
        entry.source = mount.source;
      }
    }
    entry.provider = nullptr;
    if (!entry.vfs_write_overlay.empty() && disc_number != executable_disc) {
      entry.vfs_write_overlay += std::format("_disc{}", disc_number);
    }
  }
  // Overlays added or removed while another disc was in stay as they are now.
  entry.vfs_overlays = current->vfs_overlays;

  const std::filesystem::path cache_root = REX_PATHS().cache_root.Get();
  const std::filesystem::path scratch_parent = cache_root / "disc_writes";
  std::filesystem::path scratch;
  if (!cache_root.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(scratch_parent, ec);
    scratch = scratch_parent / std::format("disc{}", disc_number);
  }
  if (auto replaced = file_system_->Replace(entry, scratch); !replaced) {
    return DiscError(std::format("disc {} cannot be mounted, {}", disc_number,
                                 replaced.error().message));
  }
  inserted_disc_ = disc_number;
  REXSYS_INFO("Disc {} of {} inserted from '{}'", disc_number, running->disc_count,
              string::PathToUTF8(entry.source));
  return Ok();
}

}  // namespace rex::kernel
