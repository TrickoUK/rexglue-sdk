/**
 * @file        app/xex_header.cpp
 * @brief       What the launch menu reads from the headers of a game's XEX files before anything
 *              loads them
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "app/xex_header.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <system_error>

#include <rex/platform/file.h>
#include <rex/string/text.h>

namespace rex::app {

namespace {

// XEX headers are a few pages. A larger size in the file is damage, and is not read.
constexpr u32 kMaxHeaderSize = 1u << 20;

}  // namespace

std::optional<std::filesystem::path> HostEntryFile(const std::filesystem::path& root,
                                                   std::string_view entry,
                                                   std::string_view suffix) {
  std::error_code ec;
  if (root.empty() || entry.empty() || !std::filesystem::is_directory(root, ec)) {
    return std::nullopt;
  }
  std::string name(entry);
  std::ranges::replace(name, '\\', '/');
  const std::filesystem::path file = root / name;
  return rex::platform::ResolveEntryCase(
      file.parent_path(), rex::string::PathToUTF8(file.filename()) + std::string(suffix));
}

bool ReadXexOptHeader(const std::filesystem::path& file, kernel::XEXHeaderKey key, void* out,
                      size_t size) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(file, ec)) {
    return false;
  }
  const auto start = rex::platform::ReadHostFile(file, 0, sizeof(kernel::XEXHeader));
  if (!start || start->size() < sizeof(kernel::XEXHeader)) {
    return false;
  }
  const auto* fixed = reinterpret_cast<const kernel::XEXHeader*>(start->data());
  const u32 header_size = fixed->header_size;
  const u32 count = fixed->header_count;
  constexpr u64 kTable = offsetof(kernel::XEXHeader, headers);
  if (std::memcmp(start->data(), "XEX2", 4) != 0 || header_size > kMaxHeaderSize ||
      kTable + u64{count} * sizeof(kernel::XEXOptHeader) > header_size) {
    return false;
  }
  const auto header = rex::platform::ReadHostFile(file, 0, header_size);
  if (!header || header->size() < header_size) {
    return false;
  }
  const auto* entries = reinterpret_cast<const kernel::XEXOptHeader*>(header->data() + kTable);
  for (u32 i = 0; i < count; ++i) {
    if (entries[i].key != key) {
      continue;
    }
    const u32 offset = entries[i].offset;
    if (u64{offset} + size > header->size()) {
      return false;
    }
    std::memcpy(out, header->data() + offset, size);
    return true;
  }
  return false;
}

}  // namespace rex::app
