/**
 * @file        hid/sdl3/pad_path.h
 * @brief       Matching a gamepad's device path against hid.sdl.only_device
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace rex::hid::sdl3 {

/**
 * Whether a gamepad at `path` (SDL_GetGamepadPathForID, e.g. /dev/input/event16) may be opened when
 * hid.sdl.only_device is `only_device`. An empty setting lets every pad through. Otherwise both are
 * resolved like realpath (symlinks such as /dev/input/by-id/... and relative parts), so a link and
 * the node it names match; a path that cannot be resolved (gone, or not a file) is compared as
 * written. A pad with no path never matches a set filter.
 */
inline bool PadPathMatches(std::string_view only_device, std::string_view path) {
  if (only_device.empty()) {
    return true;
  }
  if (path.empty()) {
    return false;
  }
  const auto resolve = [](std::string_view text) {
    const std::filesystem::path given{std::string(text)};
    std::error_code ec;
    std::filesystem::path real = std::filesystem::canonical(given, ec);
    return ec ? given.lexically_normal() : real;
  };
  return resolve(only_device) == resolve(path);
}

}  // namespace rex::hid::sdl3
