/**
 * @file        app/title_update.cpp
 * @brief       Which title update is installed, for the launch menu's "Title update" line
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "app/title_update.h"

#include <format>
#include <system_error>

#include <rex/kernel/types/xex.h>
#include <rex/string/text.h>

#include "app/xex_header.h"

namespace rex::app {

std::optional<u32> ReadTitleUpdateNumber(const std::filesystem::path& patch) {
  const auto descriptor = ReadXexOptHeader<kernel::XEXOptDeltaPatchDescriptor>(
      patch, kernel::kXEXHeaderDeltaPatchDescriptor);
  if (!descriptor) {
    return std::nullopt;
  }
  const u32 number = descriptor->GetTargetVersion().build;
  return number == 0 ? std::nullopt : std::optional<u32>(number);
}

std::string TitleUpdateText(const std::filesystem::path& game_root,
                            const std::filesystem::path& overlay, std::string_view entry,
                            const std::filesystem::path& update_root) {
  std::error_code ec;
  std::optional<std::filesystem::path> patch;
  // The overlay's files win over the game source's. One that is a package or disc image may hold
  // a patch that cannot be read from here, so no number is told then.
  bool known = true;
  if (!overlay.empty()) {
    const auto over = HostEntryFile(overlay, entry, "p");
    known = over.has_value();
    if (over && std::filesystem::exists(*over, ec)) {
      patch = over;
    }
  }
  if (known && !patch) {
    patch = HostEntryFile(game_root, entry, "p");
  }
  if (patch) {
    if (const auto number = ReadTitleUpdateNumber(*patch)) {
      return std::format("version {}", *number);
    }
  }
  return update_root.empty()
             ? std::string()
             : std::format("from {}", rex::string::PathToUTF8(update_root.filename()));
}

}  // namespace rex::app
