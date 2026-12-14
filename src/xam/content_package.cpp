/**
 * @file        xam/content_package.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include <toml++/toml.hpp>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/stfs.h>
#include <rex/kernel/module.h>
#include <rex/kernel/types/content.h>
#include <rex/kernel/types/status.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/utility.h>
#include <rex/xam/device.h>
#include <rex/xam/user_profile.h>
#include <rex/filesystem/file_system_factory.h>

#include "xam/content_manager.h"

namespace rex::xam {

namespace {

constexpr std::string_view kManifestSuffix = ".package.toml";
constexpr std::string_view kEnableStateFileName = "content_state.toml";
constexpr std::string_view kInstalledXuidDirName = "0000000000000000";

bool IsFolderHeld(const std::error_code& ec) {
#if REX_PLATFORM_WIN32
  constexpr int kErrorAccessDenied = 5;
  constexpr int kErrorSharingViolation = 32;
  return ec.category() == std::system_category() &&
         (ec.value() == kErrorAccessDenied || ec.value() == kErrorSharingViolation);
#else
  (void)ec;
  return false;
#endif
}

template <typename Attempt>
std::error_code RetryWhileHeld(Attempt&& attempt) {
  constexpr std::chrono::seconds kLimit(2);
  constexpr std::chrono::milliseconds kStep(10);
  const auto deadline = std::chrono::steady_clock::now() + kLimit;
  for (;;) {
    const std::error_code ec = attempt();
    if (!ec || !IsFolderHeld(ec) || std::chrono::steady_clock::now() >= deadline) {
      return ec;
    }
    std::this_thread::sleep_for(kStep);
  }
}

struct PackageManifest {
  PackageInfo info;
  std::optional<std::filesystem::path> source;
};

}  // namespace

u32 detail::PackageLicenseMask(const filesystem::XContentHeader& header) {
  // Every entry's bits count, whatever its flags: packages ship entries with bits and flags 0 that
  // are meant to license their content (Xenia Canary and xenia-edge OR the bits of all 16 entries).
  // An unused entry (licensee type 0) has no bits. The licensee is not matched against a profile or
  // console: no console identity is modelled, so every entry is taken as the player's, as in Xenia.
  u32 mask = 0;
  for (const auto& license : header.licenses) {
    mask |= license.license_bits;
  }
  return mask;
}

namespace {

PackageInfo BuildPackageInfo(const filesystem::XContentPackageHeader& header) {
  const filesystem::XContentMetadata& metadata = header.metadata;
  PackageInfo info;
  info.title_id = metadata.execution_info.title_id;
  info.content_type = static_cast<kernel::XContentType>(metadata.content_type);
  for (u32 value = 1; value <= filesystem::XContentMetadata::kNumLanguagesV2; ++value) {
    const auto language = static_cast<kernel::XLanguage>(value);
    if (!filesystem::detail::FindLanguageSlot(language)) {
      continue;
    }
    std::u16string name = metadata.GetDisplayName(language);
    if (!name.empty()) {
      info.display_names.emplace(language, std::move(name));
    }
  }
  info.description = metadata.GetDescription(kernel::XLanguage::kEnglish);
  info.publisher = metadata.GetPublisher();
  std::copy(std::begin(header.header.content_id), std::end(header.header.content_id),
            info.content_id.begin());
  info.license_mask = detail::PackageLicenseMask(header.header);
  info.profile_id = metadata.profile_id;
  const u32 thumbnail_size =
      std::min<u32>(metadata.thumbnail_size, static_cast<u32>(sizeof(metadata.thumbnail)));
  info.thumbnail.assign(metadata.thumbnail, metadata.thumbnail + thumbnail_size);
  return info;
}

std::string WriteManifest(const PackageInfo& info,
                          const std::optional<std::filesystem::path>& source) {
  toml::table table;
  table.insert("title_id", static_cast<int64_t>(info.title_id));
  table.insert("content_type", static_cast<int64_t>(info.content_type));
  table.insert("license_mask", static_cast<int64_t>(info.license_mask));
  std::string content_id;
  for (const u8 byte : info.content_id) {
    content_id += std::format("{:02X}", byte);
  }
  table.insert("content_id", std::move(content_id));
  if (source) {
    table.insert("source", rex::string::PathToUTF8(*source));
  }
  table.insert("description", rex::string::ToUTF8(info.description));
  table.insert("publisher", rex::string::ToUTF8(info.publisher));
  toml::table names;
  for (const auto& [language, name] : info.display_names) {
    names.insert(std::to_string(static_cast<u32>(language)), rex::string::ToUTF8(name));
  }
  table.insert("display_names", std::move(names));
  std::ostringstream text;
  text << table;
  return text.str();
}

std::optional<toml::table> ParseHostToml(const std::filesystem::path& path,
                                         std::vector<std::string>& warnings) {
  auto bytes = platform::ReadHostFile(path);
  if (!bytes) {
    return std::nullopt;
  }
  try {
    return toml::parse(
        std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
  } catch (const toml::parse_error& error) {
    warnings.push_back(
        std::format("'{}' is not read, {}", rex::string::PathToUTF8(path), error.what()));
    return std::nullopt;
  }
}

std::optional<PackageManifest> ReadManifest(const std::filesystem::path& path) {
  std::vector<std::string> warnings;
  const std::optional<toml::table> table = ParseHostToml(path, warnings);
  detail::LogWarnings(warnings);
  if (!table) {
    return std::nullopt;
  }
  PackageManifest manifest;
  manifest.info.title_id = static_cast<u32>((*table)["title_id"].value_or<int64_t>(0));
  manifest.info.content_type =
      static_cast<kernel::XContentType>((*table)["content_type"].value_or<int64_t>(0));
  manifest.info.license_mask = static_cast<u32>((*table)["license_mask"].value_or<int64_t>(0));
  const std::string content_id = (*table)["content_id"].value_or<std::string>("");
  if (content_id.size() == manifest.info.content_id.size() * 2) {
    for (size_t i = 0; i < manifest.info.content_id.size(); ++i) {
      std::from_chars(content_id.data() + i * 2, content_id.data() + i * 2 + 2,
                      manifest.info.content_id[i], 16);
    }
  }
  manifest.info.description =
      rex::string::ToUTF16((*table)["description"].value_or<std::string_view>(""));
  manifest.info.publisher =
      rex::string::ToUTF16((*table)["publisher"].value_or<std::string_view>(""));
  if (const auto* names = (*table)["display_names"].as_table()) {
    for (const auto& [key, node] : *names) {
      u32 value = 0;
      const std::string_view text = key.str();
      const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
      if (parsed.ec != std::errc{} || !node.is_string()) {
        continue;
      }
      manifest.info.display_names.emplace(static_cast<kernel::XLanguage>(value),
                                          rex::string::ToUTF16(node.as_string()->get()));
    }
  }
  if (const auto source = (*table)["source"].value<std::string>()) {
    manifest.source = rex::string::to_path(*source);
  }
  return manifest;
}

// A host path in the form two names of one file compare equal in: absolute and normalised, links
// resolved where they exist.
std::filesystem::path HostPathKey(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::path key = std::filesystem::weakly_canonical(path, ec);
  if (ec) {
    key = std::filesystem::absolute(path, ec).lexically_normal();
  }
  return key;
}

// A content ID in upper case hex, the name the console gives content.
std::string ContentIdName(const std::array<u8, 20>& content_id) {
  std::string name;
  for (const u8 byte : content_id) {
    name += std::format("{:02X}", byte);
  }
  return name;
}

constexpr std::string_view kBackupsDirName = "backups";
constexpr std::string_view kImportDoneDirName = "done";
constexpr size_t kBackupsKept = 10;

// To the millisecond: a name freed by pruning must not be taken again, it would sort as the oldest.
std::string TimeStamp() {
  return std::format("{:%Y%m%d-%H%M%S}", std::chrono::floor<std::chrono::milliseconds>(
                                             std::chrono::system_clock::now()));
}

// parent/stamp, with a number added when it is taken.
std::filesystem::path NewStampedPath(const std::filesystem::path& parent) {
  const std::string stamp = TimeStamp();
  std::filesystem::path path = parent / stamp;
  std::error_code ec;
  for (int i = 2; std::filesystem::exists(path, ec); ++i) {
    path = parent / std::format("{}-{:03}", stamp, i);
  }
  return path;
}

std::error_code Rename(const std::filesystem::path& from, const std::filesystem::path& to) {
  std::error_code ec;
  std::filesystem::create_directories(to.parent_path(), ec);
  if (ec) {
    return ec;
  }
  return RetryWhileHeld([&] {
    std::error_code moved;
    std::filesystem::rename(from, to, moved);
    return moved;
  });
}

// Removes the oldest of a title's backup folders, whose names sort by time. `keep`, the folder of
// this run, stays whatever the clock said when it was named, and so does anything not named as a
// stamp.
void PruneBackups(const std::filesystem::path& title_backups, const std::filesystem::path& keep) {
  std::error_code ec;
  std::vector<std::filesystem::path> folders;
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(title_backups, ec); !ec && it != end;
       it.increment(ec)) {
    const std::string name = rex::string::PathToUTF8(it->path().filename());
    if (it->path() != keep && name.size() > 8 && name[8] == '-' &&
        std::ranges::all_of(name.substr(0, 8), [](char c) { return c >= '0' && c <= '9'; })) {
      folders.push_back(it->path());
    }
  }
  if (folders.size() < kBackupsKept) {
    return;
  }
  std::ranges::sort(folders);
  for (size_t i = 0; i <= folders.size() - kBackupsKept; ++i) {
    std::filesystem::remove_all(folders[i], ec);
  }
}

// Removes what imports cut off part way (a crash, a kill) left behind. An hour old, so another
// process's import is not taken from under it.
void RemoveStaleStaging(const std::filesystem::path& staging_root) {
  std::error_code ec;
  std::vector<std::filesystem::path> stale;
  const auto limit = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(staging_root, ec); !ec && it != end;
       it.increment(ec)) {
    std::error_code time_ec;
    if (it->last_write_time(time_ec) < limit && !time_ec) {
      stale.push_back(it->path());
    }
  }
  for (const std::filesystem::path& path : stale) {
    std::filesystem::remove_all(path, ec);
  }
}

// Every file of a folder of save packages but those in its done/, sorted.
std::vector<std::filesystem::path> ListDropFiles(const std::filesystem::path& folder) {
  const std::filesystem::path done_root = folder / kImportDoneDirName;
  std::vector<std::filesystem::path> files;
  std::error_code ec;
  const std::filesystem::recursive_directory_iterator end;
  for (std::filesystem::recursive_directory_iterator it(
           folder, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (it->path() == done_root) {
      it.disable_recursion_pending();
    } else if (it->is_regular_file(file_ec)) {
      files.push_back(it->path());
    }
  }
  if (ec && ec != std::errc::no_such_file_or_directory) {
    REXSYS_WARN("save import: listing of '{}' stopped, {}", rex::string::PathToUTF8(folder),
                ec.message());
  }
  std::ranges::sort(files);
  return files;
}

}  // namespace

void detail::LogWarnings(const std::vector<std::string>& warnings) {
  for (const std::string& warning : warnings) {
    REXSYS_WARN("{}", warning);
  }
}

Result<PackageInfo> ContentManager::InspectPackage(
    const std::filesystem::path& package_path) const {
  REX_TRY(filesystem::XContentPackageHeader header,
          title_.file_system_factory.ReadPackageHeader(package_path));
  return BuildPackageInfo(header);
}

Result<kernel::XCONTENT_AGGREGATE_DATA> ContentManager::InstallContent(
    const std::filesystem::path& package_path, const InstallOptions& options) {
  REX_TRY(filesystem::XContentPackageHeader header,
          title_.file_system_factory.ReadPackageHeader(package_path));
  const PackageInfo info = BuildPackageInfo(header);
  const std::string package_name = rex::string::PathToUTF8(package_path.filename());
  const std::string tree_name =
      options.file_name.empty() ? package_name : std::string(options.file_name);
  if (!options.file_name.empty() &&
      options.file_name.size() > sizeof(kernel::XCONTENT_AGGREGATE_DATA::file_name_raw)) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(
        ErrorCategory::kValidation,
        std::format("the name '{}' is longer than a content file name", options.file_name));
  }

  if (options.require_running_title) {
    const std::optional<u32> running = FindRunningTitleID();
    if (!running) {
      return Err<kernel::XCONTENT_AGGREGATE_DATA>(
          ErrorCategory::kValidation,
          std::format("'{}' cannot be matched to a title, no title is running", package_name));
    }
    if (info.title_id != *running) {
      return Err<kernel::XCONTENT_AGGREGATE_DATA>(
          ErrorCategory::kValidation,
          std::format("'{}' is content for title {:08X}, the running title is {:08X}", package_name,
                      info.title_id, *running));
    }
  }
  if (!options.extract && header.metadata.volume_type != filesystem::XContentVolumeType::kSTFS) {
    return Err<kernel::XCONTENT_AGGREGATE_DATA>(filesystem::BuildError(
        filesystem::FileSystemError::kUnsupported,
        std::format("'{}' is not a STFS package, only a STFS package installs in place",
                    package_name)));
  }

  kernel::XCONTENT_AGGREGATE_DATA content_data;
  content_data.device_id = std::to_underlying(rex::xam::DummyDeviceID::kHDD);
  content_data.content_type = info.content_type;
  content_data.title_id = info.title_id;
  content_data.xuid = 0;
  content_data.SetFileName(tree_name);
  const auto english = info.display_names.find(kernel::XLanguage::kEnglish);
  content_data.SetDisplayName(english != info.display_names.end() && !english->second.empty()
                                  ? english->second
                                  : rex::string::PathToUTF16(package_path.filename()));

  const std::filesystem::path install_path = ResolvePackagePath(0, content_data);

  std::vector<std::string> warnings;
  {
    const rex::ScopeGuard log_warnings([&warnings] { detail::LogWarnings(warnings); });
    {
      std::unique_lock lock(mutex_);
      install_done_.wait(lock, [&] { return !IsInstalling(install_path); });
      if (IsContentOpen(content_data)) {
        return Err<kernel::XCONTENT_AGGREGATE_DATA>(filesystem::BuildError(
            filesystem::FileSystemError::kExists, std::format("'{}' is open", package_name)));
      }
      installing_.push_back(install_path);
    }
    const rex::ScopeGuard finish_install([this, &install_path] {
      {
        std::lock_guard lock(mutex_);
        std::erase(installing_, install_path);
      }
      install_done_.notify_all();
    });

    std::error_code ec;
    if (options.extract) {
      REX_TRY(std::unique_ptr<filesystem::IContainerImage> container,
              title_.file_system_factory.OpenContainer(package_path));
      std::filesystem::path staging = install_path;
      staging += ".installing";
      std::filesystem::remove_all(staging, ec);
      REX_TRY_VOID(container->Extract(staging));
      std::filesystem::remove_all(install_path, ec);
      if (ec) {
        const std::error_code removed = ec;
        std::filesystem::remove_all(staging, ec);
        return Err<kernel::XCONTENT_AGGREGATE_DATA>(filesystem::BuildError(
            filesystem::FileSystemError::kIO,
            std::format("cannot remove '{}', {} ({})", rex::string::PathToUTF8(install_path),
                        removed.message(), removed.value())));
      }
      ec = RetryWhileHeld([&] {
        std::error_code moved;
        std::filesystem::rename(staging, install_path, moved);
        return moved;
      });
      if (ec) {
        const std::error_code moved = ec;
        std::filesystem::remove_all(staging, ec);
        return Err<kernel::XCONTENT_AGGREGATE_DATA>(filesystem::BuildError(
            filesystem::FileSystemError::kIO,
            std::format("cannot move the package into '{}', {} ({})",
                        rex::string::PathToUTF8(install_path), moved.message(), moved.value())));
      }
    } else {
      std::filesystem::remove_all(install_path, ec);
      std::filesystem::create_directories(install_path, ec);
      if (ec) {
        std::filesystem::remove_all(install_path, ec);
        return Err<kernel::XCONTENT_AGGREGATE_DATA>(filesystem::BuildError(
            filesystem::FileSystemError::kIO,
            std::format("cannot create '{}'", rex::string::PathToUTF8(install_path))));
      }
    }
    // An in place install that fails leaves nothing behind: a folder without a manifest would be
    // listed to the title empty and taken for a folder the title made.
    bool complete = false;
    const rex::ScopeGuard undo_in_place([&] {
      if (complete || options.extract) {
        return;
      }
      std::error_code undo_ec;
      std::filesystem::remove_all(install_path, undo_ec);
      std::filesystem::remove(ResolveHeaderPathFor(0, content_data), undo_ec);
      std::filesystem::remove(ResolveManifestPath(0, content_data), undo_ec);
    });

    if (!info.thumbnail.empty()) {
      if (auto written =
              platform::WriteHostFile(install_path / detail::kThumbnailFileName, info.thumbnail);
          !written) {
        warnings.push_back(
            std::format("the thumbnail write failed, {}", written.error().GetDescription()));
      }
    }

    if (!WriteContentHeaderFile(0, content_data, info.license_mask)) {
      return Err<kernel::XCONTENT_AGGREGATE_DATA>(filesystem::BuildError(
          filesystem::FileSystemError::kIO, std::format("cannot write the header file of '{}'",
                                                        rex::string::PathToUTF8(install_path))));
    }
    std::optional<std::filesystem::path> source;
    if (!options.extract) {
      source = std::filesystem::absolute(package_path, ec);
    }
    if (auto written = platform::WriteHostFile(ResolveManifestPath(0, content_data),
                                               WriteManifest(info, source));
        !written) {
      return Err<kernel::XCONTENT_AGGREGATE_DATA>(filesystem::BuildError(
          filesystem::FileSystemError::kIO,
          std::format("cannot write the package manifest of '{}'", package_name)));
    }
    complete = true;
  }
  NotifyContentChanged();
  return content_data;
}

std::vector<FolderInstallEntry> ContentManager::InstallContentFolder(
    const std::filesystem::path& folder, u32 title_id) {
  using Outcome = FolderInstallEntry::Outcome;
  std::vector<FolderInstallEntry> result;
  if (title_id == kernel::kRunningTitleID) {
    const std::optional<u32> running = FindRunningTitleID();
    if (!running) {
      REXSYS_WARN("content folder '{}' is not installed, no title is running",
                  rex::string::PathToUTF8(folder));
      return result;
    }
    title_id = *running;
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(folder, ec)) {
    if (ec) {
      REXSYS_WARN("content folder '{}' is not read, {}", rex::string::PathToUTF8(folder),
                  ec.message());
    } else {
      REXSYS_WARN("content folder '{}' is not a folder", rex::string::PathToUTF8(folder));
    }
    return result;
  }
  // libstdc++'s recursive listing with skip_permission_denied lists nothing and reports no error
  // for a folder it cannot open, so the folder is opened once first.
  if (std::filesystem::directory_iterator probe(folder, ec); ec) {
    REXSYS_WARN("content folder '{}' is not read, {}", rex::string::PathToUTF8(folder),
                ec.message());
    return result;
  }
  const std::filesystem::path root = HostPathKey(folder);
  const auto is_inside = [&root](const std::filesystem::path& path) {
    const std::filesystem::path inside = path.lexically_relative(root);
    return !inside.empty() && *inside.begin() != "..";
  };

  std::vector<std::filesystem::path> files;
  const std::filesystem::recursive_directory_iterator end;
  for (std::filesystem::recursive_directory_iterator it(
           folder, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (it->is_regular_file(file_ec)) {
      files.push_back(it->path());
    }
  }
  if (ec) {
    REXSYS_WARN("content folder listing of '{}' stopped, {}", rex::string::PathToUTF8(folder),
                ec.message());
  }
  std::ranges::sort(files);

  const std::vector<InstalledPackage> installed = ListInstalledPackages(title_id);
  // The file each in place install of the title reads.
  std::map<std::string, std::filesystem::path> registered_sources;
  for (const InstalledPackage& package : installed) {
    if (package.in_place) {
      if (const auto was = FindInPlaceSource(0, package.data)) {
        registered_sources.emplace(package.data.GetFileName(), HostPathKey(*was));
      }
    }
  }
  const auto source_of = [&](const InstalledPackage& package) -> std::filesystem::path {
    const auto found = registered_sources.find(package.data.GetFileName());
    return found != registered_sources.end() ? found->second : std::filesystem::path{};
  };

  // Every regular file read: file -> what it holds. An empty content ID is not a package.
  struct Held {
    std::string content_id;
    u32 title_id = 0;
    kernel::XContentType content_type{};
  };
  std::map<std::filesystem::path, Held> seen;
  struct Found {
    FolderInstallEntry entry;
    std::filesystem::path source;
    std::string content_id;
  };
  std::vector<Found> found;
  for (const std::filesystem::path& file : files) {
    const std::filesystem::path source = HostPathKey(file);
    // A file that cannot be read now (permissions, a drive that went away) says nothing about
    // what it holds: it stays out of seen, so an install that reads it is kept.
    if (std::ifstream probe(file, std::ios::binary); !probe.is_open()) {
      REXSYS_WARN("content folder file '{}' cannot be opened, skipped",
                  rex::string::PathToUTF8(file));
      continue;
    }
    auto inspected = InspectPackage(file);
    if (!inspected) {
      seen.insert_or_assign(source, Held{});
      REXSYS_DEBUG("content folder file '{}' is not a content package, {}",
                   rex::string::PathToUTF8(file), inspected.error().GetDescription());
      continue;
    }
    Found item;
    item.entry.path = file;
    item.entry.info = std::move(*inspected);
    item.source = source;
    item.content_id = ContentIdName(item.entry.info.content_id);
    seen.insert_or_assign(source, Held{item.content_id, item.entry.info.title_id,
                                       item.entry.info.content_type});
    found.push_back(std::move(item));
  }
  // Of two copies of one package, the one an install reads already goes first, so that a second
  // copy does not move the install to itself.
  std::ranges::stable_partition(found, [&](const Found& item) {
    return std::ranges::any_of(registered_sources,
                               [&](const auto& entry) { return entry.second == item.source; });
  });

  // The packages installed or found installed in this pass: content ID -> content tree name.
  std::map<std::string, std::string> placed;
  // The file each placed package came from: content ID -> file.
  std::map<std::string, std::filesystem::path> placed_files;
  for (Found& item : found) {
    FolderInstallEntry& entry = item.entry;
    const std::string& id = item.content_id;
    // The console names content by its content ID, which also keeps the name within the 42 bytes
    // of a content file name whatever the host file is called. The same package installed under
    // another name (by the title, a tool or an older version of this function) keeps that name.
    std::string name = id;
    kernel::XCONTENT_AGGREGATE_DATA data;
    data.content_type = entry.info.content_type;
    data.title_id = entry.info.title_id;
    data.xuid = 0;

    if (entry.info.title_id != title_id) {
      entry.reason = std::format("content for title {:08X}", entry.info.title_id);
    } else if (entry.info.content_type != kernel::XContentType::kMarketplaceContent) {
      entry.reason = std::format("type {:08X} is not an add-on, only marketplace content (type "
                                 "00000002) installs from the folder",
                                 static_cast<u32>(entry.info.content_type));
    } else if (const auto first = placed_files.find(id); first != placed_files.end()) {
      entry.reason =
          std::format("the same package (content ID) as '{}'",
                      rex::string::PathToUTF8(first->second.lexically_relative(folder)));
    } else {
      const auto same_type = [&](const InstalledPackage& package) {
        return package.data.content_type == data.content_type;
      };
      bool kept_elsewhere = false;
      auto present = std::ranges::find_if(installed, [&](const InstalledPackage& package) {
        return same_type(package) && rex::string::utf8_equal_case(package.data.GetFileName(), id);
      });
      if (present == installed.end()) {
        // The same package under another name: an extracted copy or an in place install of a
        // file outside the folder that still exists (both left as they are), else the in place
        // install that reads this file, else one that read a file under the folder or a file
        // that is gone (pointed at this file).
        const auto same_package = [&](const InstalledPackage& package) {
          return same_type(package) && package.info.content_id == entry.info.content_id;
        };
        const auto reads_kept_file = [&](const InstalledPackage& package) {
          if (!package.in_place) {
            return true;
          }
          const std::filesystem::path was = source_of(package);
          std::error_code exists_ec;
          return !was.empty() && !is_inside(was) && std::filesystem::exists(was, exists_ec);
        };
        present = std::ranges::find_if(installed, [&](const InstalledPackage& package) {
          return same_package(package) && reads_kept_file(package);
        });
        if (present != installed.end()) {
          kept_elsewhere = true;
        }
        if (present == installed.end()) {
          present = std::ranges::find_if(installed, [&](const InstalledPackage& package) {
            return same_package(package) && source_of(package) == item.source;
          });
        }
        if (present == installed.end()) {
          present = std::ranges::find_if(installed, same_package);
        }
      }
      if (present != installed.end()) {
        name = present->data.GetFileName();
      }
      data.SetFileName(name);
      std::string change;
      if (present != installed.end() && present->in_place && !kept_elsewhere) {
        const std::filesystem::path was = source_of(*present);
        if (was != item.source) {
          change = std::format("its file was '{}'", rex::string::PathToUTF8(was));
        } else if (present->info.content_id != entry.info.content_id) {
          change = "its file changed";
        } else if (present->info.license_mask != entry.info.license_mask) {
          change = std::format("its license mask was {:08X}", present->info.license_mask);
        }
      }
      if (present != installed.end() && change.empty()) {
        entry.outcome = Outcome::kAlreadyInstalled;
        if (present->info.license_mask != entry.info.license_mask) {
          // An extracted install, or one reading another file, keeps the mask it was made with.
          entry.reason = std::format(
              "but its install keeps license mask {:08X} and this file's is {:08X}; delete the "
              "install to take this file's mask",
              present->info.license_mask, entry.info.license_mask);
        }
      } else if (std::error_code exists_ec;
                 present == installed.end() &&
                 std::filesystem::exists(ResolvePackagePath(0, data), exists_ec)) {
        entry.reason =
            "the content tree has a folder of that name that InstallContent did not make";
      } else if (auto done = InstallContent(entry.path, {.require_running_title = false,
                                                      .extract = false,
                                                      .file_name = name});
                 !done) {
        entry.outcome = Outcome::kFailed;
        entry.reason = done.error().GetDescription();
        if (std::error_code kept_ec; present != installed.end()) {
          entry.reason += std::format(
              "; its install from '{}' is {}", rex::string::PathToUTF8(source_of(*present)),
              std::filesystem::exists(ResolveManifestPath(0, data), kept_ec) ? "kept"
                                                                              : "removed");
        }
      } else {
        entry.outcome = Outcome::kInstalled;
        entry.reason = change;
      }
      if (entry.outcome == Outcome::kInstalled || entry.outcome == Outcome::kAlreadyInstalled) {
        placed.emplace(id, name);
        placed_files.emplace(id, entry.path);
      }
    }

    const auto english = entry.info.display_names.find(kernel::XLanguage::kEnglish);
    const std::string display_name =
        english != entry.info.display_names.end() ? rex::string::ToUTF8(english->second) : "";
    const std::string line = std::format(
        "content package '{}' ({}) type {:08X} title {:08X} \"{}\"",
        rex::string::PathToUTF8(entry.path.lexically_relative(folder)), name,
        static_cast<u32>(entry.info.content_type), entry.info.title_id, display_name);
    switch (entry.outcome) {
      case Outcome::kInstalled:
        REXSYS_INFO("{} installed in place{}, license mask {:08X}", line,
                    entry.reason.empty() ? "" : std::format(" again ({})", entry.reason),
                    entry.info.license_mask);
        break;
      case Outcome::kAlreadyInstalled:
        if (entry.reason.empty()) {
          REXSYS_INFO("{} already installed", line);
        } else {
          REXSYS_WARN("{} already installed, {}", line, entry.reason);
        }
        break;
      case Outcome::kSkipped:
        REXSYS_INFO("{} skipped, {}", line, entry.reason);
        break;
      case Outcome::kFailed:
        REXSYS_WARN("{} not installed, {}", line, entry.reason);
        break;
    }
    result.push_back(std::move(entry));
  }
  std::ranges::sort(result, {}, &FolderInstallEntry::path);

  // An in place install that reads a file under this folder is removed when the file is gone or
  // holds something else now, when its package is installed under another name, or when it is
  // not an add-on (an older version of this function installed every type). Only its header and
  // manifest go, the folder's files stay. Installs that read files elsewhere are left alone.
  for (const InstalledPackage& package : installed) {
    if (!package.in_place) {
      continue;
    }
    const std::string id = ContentIdName(package.info.content_id);
    if (const auto kept = placed.find(id);
        kept != placed.end() &&
        rex::string::utf8_equal_case(kept->second, package.data.GetFileName())) {
      continue;
    }
    const std::filesystem::path source = source_of(package);
    if (source.empty()) {
      continue;
    }
    if (!is_inside(source)) {
      continue;
    }
    const std::string file = rex::string::PathToUTF8(source.lexically_relative(root));
    std::string why;
    if (const auto now = seen.find(source); now != seen.end()) {
      const Held& held = now->second;
      if (held.content_id.empty()) {
        why = std::format("its file '{}' is not a content package now", file);
      } else if (held.content_id != id || held.title_id != package.data.title_id ||
                 held.content_type != package.data.content_type.Get()) {
        why = std::format("its file '{}' now holds package {} type {:08X} title {:08X}", file,
                          held.content_id, static_cast<u32>(held.content_type), held.title_id);
      } else if (const auto kept = placed.find(id); kept != placed.end()) {
        why = std::format("the same package is installed as {}", kept->second);
      } else if (package.data.content_type != kernel::XContentType::kMarketplaceContent &&
                 (rex::string::utf8_equal_case(package.data.GetFileName(), id) ||
                  rex::string::utf8_equal_case(package.data.GetFileName(),
                                               rex::string::PathToUTF8(source.filename())))) {
        // Named as this function or an older version names folder installs.
        why = std::format("type {:08X} is not an add-on",
                          static_cast<u32>(package.data.content_type.Get()));
      } else {
        continue;
      }
    } else if (std::error_code exists_ec;
               !std::filesystem::exists(source, exists_ec) && !exists_ec) {
      why = std::format("its file '{}' is gone", file);
    } else {
      continue;
    }
    if (auto removed = DeleteContent(0, package.data); !removed) {
      REXSYS_WARN("content package {} cannot open, {}; not removed, {}",
                  package.data.GetFileName(), why, removed.error().GetDescription());
    } else {
      REXSYS_INFO("content package {} removed, {}", package.data.GetFileName(), why);
    }
  }
  return result;
}

Result<void> ContentManager::SetContentEnabled(const kernel::XCONTENT_AGGREGATE_DATA& data,
                                               bool enabled, std::optional<u64> xuid) {
  kernel::XCONTENT_AGGREGATE_DATA resolved = data;
  if (resolved.title_id == kernel::kRunningTitleID) {
    const std::optional<u32> running = FindRunningTitleID();
    if (!running) {
      return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
    resolved.title_id = *running;
  }
  std::vector<std::string> warnings;
  {
    const rex::ScopeGuard log_warnings([&warnings] { detail::LogWarnings(warnings); });
    std::unique_lock lock(mutex_);
    install_done_.wait(lock, [&] { return !IsInstalling(ResolvePackagePath(0, resolved)); });
    std::error_code exists_ec;
    if (!std::filesystem::exists(ResolvePackagePath(0, resolved), exists_ec)) {
      return Err(kernel::XResultError(kernel::X_ERROR_FILE_NOT_FOUND));
    }
    std::vector<EnableEntry>& entries = LoadEnableEntriesLocked(warnings);
    const std::string file_name = resolved.GetFileName();
    auto entry = std::ranges::find_if(entries, [&](const EnableEntry& candidate) {
      return candidate.title_id == resolved.title_id &&
             candidate.content_type == resolved.content_type && candidate.file_name == file_name &&
             candidate.xuid == xuid;
    });
    if (entry != entries.end()) {
      if (entry->enabled == enabled) {
        return Ok();
      }
      entry->enabled = enabled;
    } else {
      entries.push_back({resolved.title_id, resolved.content_type, file_name, xuid, enabled});
    }
    SaveEnableEntriesLocked(warnings);
  }
  NotifyContentChanged();
  return Ok();
}

std::vector<InstalledPackage> ContentManager::ListInstalledPackages(u32 title_id) const {
  if (title_id == kernel::kRunningTitleID) {
    const std::optional<u32> running = FindRunningTitleID();
    if (!running) {
      return {};
    }
    title_id = *running;
  }
  WaitForInstalls();
  std::vector<InstalledPackage> result;
  const std::filesystem::path headers_root =
      detail::ResolveChain(root_path_, kInstalledXuidDirName, std::format("{:08X}", title_id),
                           detail::kGameContentHeaderDirName);
  std::error_code list_ec;
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator type_it(headers_root, list_ec);
       !list_ec && type_it != end; type_it.increment(list_ec)) {
    const std::filesystem::directory_entry& type_dir = *type_it;
    std::error_code type_ec;
    if (!type_dir.is_directory(type_ec)) {
      continue;
    }
    std::error_code entry_ec;
    for (std::filesystem::directory_iterator it(type_dir.path(), entry_ec); !entry_ec && it != end;
         it.increment(entry_ec)) {
      const std::filesystem::directory_entry& entry = *it;
      const std::string name = rex::string::PathToUTF8(entry.path().filename());
      if (!name.ends_with(kManifestSuffix)) {
        continue;
      }
      const std::string file_name = name.substr(0, name.size() - kManifestSuffix.size());
      std::optional<PackageManifest> manifest = ReadManifest(entry.path());
      if (!manifest) {
        continue;
      }
      auto header = ReadContentHeaderFile(file_name, 0, title_id, manifest->info.content_type);
      if (!header) {
        continue;
      }
      InstalledPackage package;
      package.data = *header;
      package.info = std::move(manifest->info);
      package.in_place = manifest->source.has_value();
      package.enabled = IsContentEnabled(title_id, package.info.content_type, file_name);
      if (auto thumbnail =
              platform::ReadHostFile(ResolvePackagePath(0, *header) / detail::kThumbnailFileName)) {
        package.info.thumbnail = std::move(*thumbnail);
      }
      result.push_back(std::move(package));
    }
    if (entry_ec && entry_ec != std::errc::no_such_file_or_directory &&
        entry_ec != std::errc::not_a_directory) {
      REXSYS_WARN("installed package listing of '{}' stopped, {}",
                  rex::string::PathToUTF8(type_dir.path()), entry_ec.message());
    }
  }
  if (list_ec && list_ec != std::errc::no_such_file_or_directory &&
      list_ec != std::errc::not_a_directory) {
    REXSYS_WARN("installed package listing of '{}' stopped, {}",
                rex::string::PathToUTF8(headers_root), list_ec.message());
  }
  std::ranges::sort(result, [](const InstalledPackage& a, const InstalledPackage& b) {
    return a.data.GetFileName() < b.data.GetFileName();
  });
  return result;
}

rex::ScopeGuard ContentManager::OnContentChanged(rex::MoveOnlyFunction<void()> callback) {
  auto shared = std::make_shared<rex::MoveOnlyFunction<void()>>(std::move(callback));
  u64 serial = 0;
  {
    std::lock_guard lock(mutex_);
    serial = ++listener_serial_;
    listeners_.emplace_back(serial, std::move(shared));
  }
  return rex::ScopeGuard([this, serial] {
    std::lock_guard lock(mutex_);
    std::erase_if(listeners_, [serial](const auto& listener) { return listener.first == serial; });
  });
}

void ContentManager::NotifyContentChanged() {
  std::vector<std::shared_ptr<rex::MoveOnlyFunction<void()>>> callbacks;
  {
    std::lock_guard lock(mutex_);
    for (const auto& listener : listeners_) {
      callbacks.push_back(listener.second);
    }
  }
  for (const auto& callback : callbacks) {
    (*callback)();
  }
}

std::filesystem::path ContentManager::ResolveManifestPath(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  return ResolveHeaderPathFor(xuid, data).parent_path() /
         (data.GetFileName() + std::string(kManifestSuffix));
}

std::optional<std::filesystem::path> ContentManager::FindInPlaceSource(
    u64 xuid, const kernel::XCONTENT_AGGREGATE_DATA& data) const {
  const std::optional<PackageManifest> manifest = ReadManifest(ResolveManifestPath(xuid, data));
  if (!manifest) {
    return std::nullopt;
  }
  return manifest->source;
}

std::optional<u32> ContentManager::FindRunningTitleID() const {
  if (!title_.modules.GetExecutable()) {
    return std::nullopt;
  }
  return GetTitleID();
}

bool ContentManager::IsContentEnabled(u32 title_id, kernel::XContentType content_type,
                                      std::string_view file_name) const {
  std::vector<std::string> warnings;
  bool enabled;
  {
    std::lock_guard lock(mutex_);
    enabled = IsContentEnabledLocked(title_id, content_type, file_name, warnings);
  }
  detail::LogWarnings(warnings);
  return enabled;
}

bool ContentManager::IsContentEnabledLocked(u32 title_id, kernel::XContentType content_type,
                                            std::string_view file_name,
                                            std::vector<std::string>& warnings) const {
  const std::vector<EnableEntry>& entries = LoadEnableEntriesLocked(warnings);
  const u64 profile = user_profile_.GetXUID();
  std::optional<bool> all_profiles;
  for (const EnableEntry& entry : entries) {
    if (entry.title_id != title_id || entry.content_type != content_type ||
        entry.file_name != file_name) {
      continue;
    }
    if (!entry.xuid) {
      all_profiles = entry.enabled;
    } else if (*entry.xuid == profile) {
      return entry.enabled;
    }
  }
  return all_profiles.value_or(true);
}

std::filesystem::path ContentManager::GetEnableStatePath() const {
  return root_path_.empty() ? std::filesystem::path{} : root_path_ / kEnableStateFileName;
}

std::vector<ContentManager::EnableEntry>& ContentManager::LoadEnableEntriesLocked(
    std::vector<std::string>& warnings) const {
  if (enable_entries_) {
    return *enable_entries_;
  }
  std::vector<EnableEntry>& entries = enable_entries_.emplace();
  const std::filesystem::path path = GetEnableStatePath();
  if (path.empty()) {
    return entries;
  }
  const std::optional<toml::table> table = ParseHostToml(path, warnings);
  if (!table) {
    return entries;
  }
  const auto* packages = (*table)["package"].as_array();
  if (!packages) {
    return entries;
  }
  for (const auto& node : *packages) {
    const auto* entry = node.as_table();
    if (!entry) {
      continue;
    }
    EnableEntry loaded;
    loaded.title_id = static_cast<u32>((*entry)["title_id"].value_or<int64_t>(0));
    loaded.content_type =
        static_cast<kernel::XContentType>((*entry)["content_type"].value_or<int64_t>(0));
    loaded.file_name = (*entry)["file_name"].value_or<std::string>("");
    loaded.enabled = (*entry)["enabled"].value_or(true);
    if (const auto xuid = (*entry)["xuid"].value<std::string>()) {
      u64 value = 0;
      const auto parsed = std::from_chars(xuid->data(), xuid->data() + xuid->size(), value, 16);
      if (parsed.ec != std::errc{}) {
        continue;
      }
      loaded.xuid = value;
    }
    if (!loaded.file_name.empty()) {
      entries.push_back(std::move(loaded));
    }
  }
  return entries;
}

void ContentManager::SaveEnableEntriesLocked(std::vector<std::string>& warnings) const {
  const std::filesystem::path path = GetEnableStatePath();
  if (path.empty() || !enable_entries_) {
    return;
  }
  toml::array packages;
  for (const EnableEntry& entry : *enable_entries_) {
    toml::table node;
    node.insert("title_id", static_cast<int64_t>(entry.title_id));
    node.insert("content_type", static_cast<int64_t>(entry.content_type));
    node.insert("file_name", entry.file_name);
    if (entry.xuid) {
      node.insert("xuid", std::format("{:016X}", *entry.xuid));
    }
    node.insert("enabled", entry.enabled);
    packages.push_back(std::move(node));
  }
  toml::table table;
  table.insert("package", std::move(packages));
  std::ostringstream text;
  text << table;
  if (auto written = platform::WriteHostFile(path, text.str()); !written) {
    warnings.push_back(
        std::format("the content state is not saved, {}", written.error().GetDescription()));
  }
}

Result<void> ContentManager::ImportSavePackage(const std::filesystem::path& package_path,
                                               const PackageInfo& info,
                                               kernel::XCONTENT_AGGREGATE_DATA data,
                                               const std::filesystem::path& backup_dir,
                                               std::filesystem::path& backup) {
  const u64 xuid = user_profile_.GetXUID();
  const std::filesystem::path save_path = ResolvePackagePath(xuid, data);
  const std::filesystem::path header_path = ResolveHeaderPathFor(xuid, data);
  {
    std::unique_lock lock(mutex_);
    install_done_.wait(lock, [&] { return !IsInstalling(save_path); });
    if (IsContentOpen(data)) {
      return Err(filesystem::BuildError(filesystem::FileSystemError::kExists, "the save is open"));
    }
    installing_.push_back(save_path);
  }
  const rex::ScopeGuard finish_import([this, &save_path] {
    {
      std::lock_guard lock(mutex_);
      std::erase(installing_, save_path);
    }
    install_done_.notify_all();
  });
  const auto failed = [](std::string_view what, const std::error_code& ec) {
    return Err(filesystem::BuildError(filesystem::FileSystemError::kIO,
                                      std::format("{}, {}", what, ec.message())));
  };

  // Extracted outside the save tree, so a half written folder is never listed as a save.
  const std::filesystem::path staging = NewStampedPath(root_path_ / kBackupsDirName / "staging");
  std::error_code ec;
  const rex::ScopeGuard remove_staging([&staging] {
    std::error_code removed;
    std::filesystem::remove_all(staging, removed);
  });
  REX_TRY(std::unique_ptr<filesystem::IContainerImage> container,
          title_.file_system_factory.OpenContainer(package_path));
  std::filesystem::create_directories(staging.parent_path(), ec);
  REX_TRY_VOID(container->Extract(staging));
  if (!info.thumbnail.empty()) {
    if (auto written =
            platform::WriteHostFile(staging / detail::kThumbnailFileName, info.thumbnail);
        !written) {
      REXSYS_WARN("the thumbnail write failed, {}", written.error().GetDescription());
    }
  }

  const std::filesystem::path old_save = backup_dir / "00000001" / save_path.filename();
  const std::filesystem::path old_header = backup_dir / detail::kGameContentHeaderDirName /
                                           "00000001" / header_path.filename();
  bool save_moved = false;
  bool header_moved = false;
  bool placed = false;
  bool complete = false;
  const rex::ScopeGuard restore([&] {
    if (complete) {
      return;
    }
    std::error_code undo_ec;
    if (placed) {
      std::filesystem::remove_all(save_path, undo_ec);
      std::filesystem::remove(header_path, undo_ec);
    }
    if (save_moved && !Rename(old_save, save_path)) {
      backup.clear();
    }
    if (header_moved) {
      (void)Rename(old_header, header_path);
    }
  });
  if (std::filesystem::exists(save_path, ec)) {
    if (const auto moved = Rename(save_path, old_save)) {
      return failed("the old save cannot be moved to the backups", moved);
    }
    save_moved = true;
    backup = old_save;
  }
  if (std::filesystem::exists(header_path, ec)) {
    if (const auto moved = Rename(header_path, old_header)) {
      return failed("the old save's header cannot be moved to the backups", moved);
    }
    header_moved = true;
  }
  if (const auto moved = Rename(staging, save_path)) {
    return failed("the save cannot be moved into place", moved);
  }
  placed = true;
  if (auto written = WriteContentHeaderFile(xuid, data); !written) {
    return Err(filesystem::BuildError(filesystem::FileSystemError::kIO,
                                      "cannot write the save's header file"));
  }
  complete = true;
  return Ok();
}

std::vector<SaveImportEntry> ContentManager::ImportSaves(const std::filesystem::path& source,
                                                         bool consume, u32 title_id) {
  using Outcome = SaveImportEntry::Outcome;
  std::vector<SaveImportEntry> result;
  std::error_code ec;
  const std::filesystem::file_status status = std::filesystem::status(source, ec);
  if (!std::filesystem::exists(status)) {
    if (!consume) {
      REXSYS_WARN("save import: '{}' does not exist", rex::string::PathToUTF8(source));
    }
    return result;
  }
  if (title_id == kernel::kRunningTitleID) {
    const std::optional<u32> running = FindRunningTitleID();
    if (!running) {
      REXSYS_WARN("save import: '{}' is not imported, no title is running",
                  rex::string::PathToUTF8(source));
      return result;
    }
    title_id = *running;
  }

  const bool is_folder = std::filesystem::is_directory(status);
  const std::filesystem::path base = is_folder ? source : source.parent_path();
  const std::filesystem::path done_root = base / kImportDoneDirName;
  const std::vector<std::filesystem::path> files =
      is_folder ? ListDropFiles(source) : std::vector<std::filesystem::path>{source};

  const std::filesystem::path title_backups =
      root_path_ / kBackupsDirName / std::format("{:08X}", title_id);
  std::optional<std::filesystem::path> backup_dir;
  std::optional<std::filesystem::path> done_dir;
  RemoveStaleStaging(root_path_ / kBackupsDirName / "staging");
  // The saves imported in this run, name and file: two profiles' saves share a name.
  std::vector<std::pair<std::string, std::filesystem::path>> taken;
  bool changed = false;
  for (const std::filesystem::path& file : files) {
    auto inspected = InspectPackage(file);
    if (!inspected) {
      continue;
    }
    SaveImportEntry entry;
    entry.path = file;
    entry.info = std::move(*inspected);
    const std::string name = rex::string::PathToUTF8(file.filename());
    const auto first = std::ranges::find_if(taken, [&](const auto& save) {
      return rex::string::utf8_equal_case(save.first, name);
    });

    // Moves a package of the drop folder into done/, so that no later launch imports it.
    std::filesystem::path package = file;
    const auto consume_package = [&] {
      if (!consume) {
        return std::error_code();
      }
      if (!done_dir) {
        done_dir = NewStampedPath(done_root);
      }
      package = *done_dir / (is_folder ? file.lexically_relative(source) : file.filename());
      return Rename(file, package);
    };

    if (entry.info.title_id != title_id) {
      entry.reason = std::format("it belongs to title {:08X}", entry.info.title_id);
    } else if (entry.info.content_type != kernel::XContentType::kSavedGame) {
      entry.reason = std::format("type {:08X} is not a saved game",
                                 static_cast<u32>(entry.info.content_type));
    } else if (name.size() > sizeof(kernel::XCONTENT_AGGREGATE_DATA::file_name_raw)) {
      entry.reason = "its file name is longer than a save name";
    } else if (first != taken.end()) {
      // Left in the drop folder it would be imported next launch, over the progress made since.
      entry.reason = std::format("'{}' has the same save name and was imported",
                                 rex::string::PathToUTF8(first->second));
      (void)consume_package();
    } else {
      kernel::XCONTENT_AGGREGATE_DATA data;
      data.device_id = std::to_underlying(rex::xam::DummyDeviceID::kHDD);
      data.content_type = kernel::XContentType::kSavedGame;
      data.title_id = title_id;
      data.xuid = 0;
      data.SetFileName(name);
      const auto english = entry.info.display_names.find(kernel::XLanguage::kEnglish);
      data.SetDisplayName(english != entry.info.display_names.end() && !english->second.empty()
                              ? english->second
                              : rex::string::PathToUTF16(file.filename()));

      // Moved out of the drop folder first: a file that cannot be moved would be imported again
      // at every launch, over the progress made since.
      if (const std::error_code moved = consume_package()) {
        entry.reason = std::format("it cannot be moved to '{}', {}",
                                   rex::string::PathToUTF8(done_root), moved.message());
      } else {
        if (!backup_dir) {
          backup_dir = NewStampedPath(title_backups);
        }
        if (auto imported =
                ImportSavePackage(package, entry.info, data, *backup_dir, entry.backup)) {
          entry.outcome = Outcome::kImported;
          taken.emplace_back(name, file);
          changed = true;
        } else {
          entry.outcome = Outcome::kFailed;
          entry.reason = imported.error().GetDescription();
          // Set only when the old save could not be put back.
          if (!entry.backup.empty()) {
            entry.reason += std::format("; the old save is in '{}'",
                                        rex::string::PathToUTF8(entry.backup));
          }
          if (consume) {
            (void)Rename(package, file);
          }
        }
      }
    }

    const std::string line = std::format(
        "save import: '{}' title {:08X} profile {:016X}", rex::string::PathToUTF8(file),
        entry.info.title_id, entry.info.profile_id);
    switch (entry.outcome) {
      case Outcome::kImported:
        REXSYS_INFO("{} imported{}", line,
                    entry.backup.empty()
                        ? ""
                        : std::format(", the old save is in '{}'",
                                      rex::string::PathToUTF8(entry.backup)));
        break;
      case Outcome::kSkipped:
        REXSYS_INFO("{} skipped, {}", line, entry.reason);
        break;
      case Outcome::kFailed:
        REXSYS_WARN("{} failed, {}", line, entry.reason);
        break;
    }
    result.push_back(std::move(entry));
  }
  // A package that failed goes too once another of its name is in: retried at a later launch, it
  // would replace the save with the progress made since.
  for (SaveImportEntry& entry : result) {
    if (!consume || entry.outcome != Outcome::kFailed) {
      continue;
    }
    const std::string name = rex::string::PathToUTF8(entry.path.filename());
    if (std::ranges::any_of(taken, [&](const auto& save) {
          return rex::string::utf8_equal_case(save.first, name);
        })) {
      if (!done_dir) {
        done_dir = NewStampedPath(done_root);
      }
      const std::filesystem::path to =
          *done_dir / (is_folder ? entry.path.lexically_relative(source) : entry.path.filename());
      if (const std::error_code moved = Rename(entry.path, to)) {
        REXSYS_WARN("save import: '{}' cannot be moved away, {}",
                    rex::string::PathToUTF8(entry.path), moved.message());
      }
    }
  }
  if (changed) {
    if (std::error_code ec_backup; std::filesystem::exists(*backup_dir, ec_backup)) {
      PruneBackups(title_backups, *backup_dir);
    }
    NotifyContentChanged();
  }
  return result;
}

}  // namespace rex::xam
