/**
 * @file        app/xex_header.h
 * @brief       What the launch menu reads from the headers of a game's XEX files before anything
 *              loads them
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string_view>

#include <rex/kernel/types/xex.h>
#include <rex/types.h>

namespace rex::app {

/**
 * The host file of the entry executable, or of a file beside it, in a source folder.
 *
 * @param root A game source (title.game_root) or an overlay of it.
 * @param entry The entry executable inside it (title.entry).
 * @param suffix Added to the file name: "p" names its delta patch.
 * @return The path, in whatever case the file name has, whether or not it exists. Nothing when
 *         root is no folder: a package or disc image has no host files.
 */
std::optional<std::filesystem::path> HostEntryFile(const std::filesystem::path& root,
                                                   std::string_view entry,
                                                   std::string_view suffix = {});

/**
 * Copies size bytes of an optional header of an XEX2 file, reading only the file's headers.
 *
 * @param key A key whose entry holds an offset in the headers.
 * @return False for a file that is missing, short or damaged, or has no such header.
 */
bool ReadXexOptHeader(const std::filesystem::path& file, kernel::XEXHeaderKey key, void* out,
                      size_t size);

template <typename T>
std::optional<T> ReadXexOptHeader(const std::filesystem::path& file, kernel::XEXHeaderKey key) {
  T value;
  if (!ReadXexOptHeader(file, key, &value, sizeof(value))) {
    return std::nullopt;
  }
  return value;
}

}  // namespace rex::app
