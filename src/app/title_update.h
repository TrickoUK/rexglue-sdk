/**
 * @file        app/title_update.h
 * @brief       Which title update is installed, for the launch menu's "Title update" line
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <rex/types.h>

namespace rex::app {

/**
 * The number of the title update a delta patch file (.xexp) is, the N of "Title Update N": the
 * build field of the version its patched executable has (0.0.N.x). Only the file's header is read.
 *
 * @return Nothing for a file that is missing, short, damaged or no delta patch, and for a patch
 *         whose target version has no number there.
 */
std::optional<u32> ReadTitleUpdateNumber(const std::filesystem::path& patch);

/**
 * The text of the "Title update" line: "version N" from the patch beside the entry executable,
 * which is the one a launch applies: the overlay's when it has one, else the game source's. When
 * that cannot be told (no patch there, a damaged one, a package or disc image as overlay or as
 * game source) it names the update folder, and is empty without one.
 *
 * @param game_root The game source (title.game_root).
 * @param overlay Files laid over it (title.game_vfs_overlay), empty for none.
 * @param entry The entry executable inside them (title.entry).
 * @param update_root The title update's files (title.update_root), empty for none.
 */
std::string TitleUpdateText(const std::filesystem::path& game_root,
                            const std::filesystem::path& overlay, std::string_view entry,
                            const std::filesystem::path& update_root);

}  // namespace rex::app
