/**
 * @file        app/boot_screens.h
 * @brief       Draws the install and game files screens, from plain data
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/types.h>

#include "app/game_files_check.h"

namespace rex::app {

/** What the install screen shows. */
struct InstallView {
  // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers omit this field
  std::string what = {};
  // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers omit this field
  std::string error = {}; /**< Shown in place of the progress. */
  u64 done = 0;
  u64 total = 0;
  bool preparing = false; /**< done and total count items, not bytes. */
};

/** Draws the install screen over the display, inside an ImGui frame. */
void DrawInstallScreen(const InstallView& view, const std::string& title,
                       const std::string& source);

/** Draws the screen of game files that do not match, over the display, inside an ImGui frame. */
void DrawGameFilesScreen(const GameFilesReport& report, const std::string& title);

}  // namespace rex::app
