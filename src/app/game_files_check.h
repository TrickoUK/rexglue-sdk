/**
 * @file        app/game_files_check.h
 * @brief       What the app tells the player when the game files do not match the recompiled code,
 *              such as a game without the title update the code was built against
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <rex/kernel/title_runtime.h>
#include <rex/types.h>

namespace rex::app {

/** Why a module of the game does not match its recompiled code. */
enum class GameFilesProblem : u8 {
  kUpdateMissing, /**< No patch beside the module, and the title names a required update. */
  kOtherUpdate,   /**< A patch is beside the module, and the result is not what the code needs. */
  kOtherRelease,  /**< No patch, and the title names no required update. */
  kUnreadable,    /**< The module, or the patch beside it, cannot be read or applied. */
};

/** The screen and the log line for a module that does not match. */
struct GameFilesReport {
  GameFilesProblem problem = GameFilesProblem::kOtherRelease;
  std::string heading;
  std::vector<std::string> lines; /**< The message, a paragraph each. */
  std::string detail;             /**< The module and both digests, for a bug report. */
  std::string log;                /**< One line for the log, with both digests. */
};

/**
 * Tells apart why a module does not match and words it for the player.
 *
 * @param mismatch The module, as TitleRuntime::GetImageMismatch gives it.
 * @param required_update The title update the code needs (title.required_update), empty when the
 *                        title names none: the message is then generic.
 */
GameFilesReport DescribeGameFilesMismatch(const kernel::ImageMismatch& mismatch,
                                          std::string_view required_update);

}  // namespace rex::app
