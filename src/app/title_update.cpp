/**
 * @file        app/title_update.cpp
 * @brief       Which title update is installed, for the launch menu's "Title update" line
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "app/title_update.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <format>
#include <system_error>

#include <rex/kernel/types/xex.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>

namespace rex::app {

namespace {

// Patch headers are a few pages. A larger size in the file is damage, and is not read.
constexpr u32 kMaxHeaderSize = 1u << 20;

}  // namespace

std::optional<u32> ReadTitleUpdateNumber(const std::filesystem::path& patch) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(patch, ec)) {
    return std::nullopt;
  }
  const auto start = rex::platform::ReadHostFile(patch, 0, sizeof(kernel::XEXHeader));
  if (!start || start->size() < sizeof(kernel::XEXHeader)) {
    return std::nullopt;
  }
  const auto* fixed = reinterpret_cast<const kernel::XEXHeader*>(start->data());
  const u32 header_size = fixed->header_size;
  const u32 count = fixed->header_count;
  constexpr u64 kTable = offsetof(kernel::XEXHeader, headers);
  if (std::memcmp(start->data(), "XEX2", 4) != 0 || header_size > kMaxHeaderSize ||
      kTable + u64{count} * sizeof(kernel::XEXOptHeader) > header_size) {
    return std::nullopt;
  }
  const auto header = rex::platform::ReadHostFile(patch, 0, header_size);
  if (!header || header->size() < header_size) {
    return std::nullopt;
  }
  const auto* entries = reinterpret_cast<const kernel::XEXOptHeader*>(header->data() + kTable);
  for (u32 i = 0; i < count; ++i) {
    if (entries[i].key != kernel::kXEXHeaderDeltaPatchDescriptor) {
      continue;
    }
    // The entry holds the descriptor's offset in the header.
    const u32 offset = entries[i].offset;
    if (u64{offset} + sizeof(kernel::XEXOptDeltaPatchDescriptor) > header->size()) {
      return std::nullopt;
    }
    const auto* descriptor =
        reinterpret_cast<const kernel::XEXOptDeltaPatchDescriptor*>(header->data() + offset);
    const u32 number = descriptor->GetTargetVersion().build;
    return number == 0 ? std::nullopt : std::optional<u32>(number);
  }
  return std::nullopt;
}

std::string TitleUpdateText(const std::filesystem::path& game_root, std::string_view entry,
                            const std::filesystem::path& update_root) {
  std::error_code ec;
  if (!game_root.empty() && !entry.empty() && std::filesystem::is_directory(game_root, ec)) {
    std::string name(entry);
    std::ranges::replace(name, '\\', '/');
    const std::filesystem::path executable = game_root / name;
    // The patch is the executable's name and "p", in whatever case the game's files have it.
    const std::filesystem::path patch = rex::platform::ResolveEntryCase(
        executable.parent_path(), rex::string::PathToUTF8(executable.filename()) + "p");
    if (const auto number = ReadTitleUpdateNumber(patch)) {
      return std::format("version {}", *number);
    }
  }
  return update_root.empty()
             ? std::string()
             : std::format("from {}", rex::string::PathToUTF8(update_root.filename()));
}

}  // namespace rex::app
