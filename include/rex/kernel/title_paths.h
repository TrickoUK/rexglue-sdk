/**
 * @file        kernel/title_paths.h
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

#include <rex/platform.h>
#include <rex/setting.h>

namespace rex::kernel {

class REX_KERNEL_API TitlePaths final : public SettingOwner {
 public:
  REX_SETTING(std::filesystem::path, game_root, "",
              "Game folder, package or disc image, mounted as game:. A folder is read only unless "
              "game_writable is set",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, game_vfs_overlay, "",
              "Host folder, package or disc image laid over game: as a VFS overlay. Its files win "
              "over the game source, empty for none",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, game_vfs_write_overlay, "",
              "Host folder that keeps the writes to a package or disc image game:. When empty, the "
              "writes go to a scratch folder that is emptied at exit",
              kLockedInGame);
  REX_SETTING(bool, game_writable, false,
              "Let a folder game: take writes in place instead of being read only", kLockedInGame);
  REX_SETTING(std::filesystem::path, update_root, "",
              "Folder, package or disc image mounted as update:, empty for none", kLockedInGame);
  REX_SETTING(std::filesystem::path, content_install_dir, "",
              "Folder of add-on packages (marketplace content) installed in place for the title at "
              "launch, its subfolders included. A package deleted in game comes back at the next "
              "launch. Title updates go through update_root. Empty installs nothing",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, save_import_dir, "{app.user_root}/import",
              "Folder for console save packages waiting to be imported. Nothing is imported "
              "until the player asks (the launch menu's Import saves, or title.import_saves)",
              kLockedInGame);
  REX_SETTING(bool, import_saves, false,
              "Import this title's saves waiting in title.save_import_dir at this start, and move "
              "their packages to done/ inside it",
              kNoSave);
  REX_SETTING(std::filesystem::path, import_save, "",
              "A console save package, or a folder of them, imported at this launch and left "
              "where it is. For the command line: in a config file it would replace the save at "
              "every launch",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, metadata_root, "",
              "Achievement icons and other title metadata. When empty, the runtime searches near "
              "title.game_root",
              kLockedInGame);
  REX_SETTING(u32, disc, 0,
              "Disc of a multi disc title that is in the drive at launch, from 1. 0 is the disc of "
              "the executable",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, disc1_root, "",
              "Folder, package or disc image of disc 1 of a multi disc title, mounted as game: "
              "when the title asks for that disc. Not read for the disc of the executable, which "
              "is always title.game_root",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, disc2_root, "", "As title.disc1_root, for disc 2",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, disc3_root, "", "As title.disc1_root, for disc 3",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, disc4_root, "", "As title.disc1_root, for disc 4",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, disc5_root, "", "As title.disc1_root, for disc 5",
              kLockedInGame);
  REX_SETTING(std::filesystem::path, disc6_root, "", "As title.disc1_root, for disc 6",
              kLockedInGame);
  REX_SETTING(
      std::string, entry, "default.xex",
      "Executable under game: that TitleRuntime::Load loads. When empty, Load loads no executable",
      kLockedInGame);
  REX_SETTING(std::string, imports, "",
              "Files under game: the executable may import from, separated by |", kLockedInGame);
  REX_SETTING(std::string, required_update, "",
              "The title update the recompiled code was built against, as the player should see it "
              "named, such as \"Title Update 2 (XEX 1.0.2.0)\". Set by a title in OnConfigure. "
              "When the game files do not match the code, the app names it on the screen that "
              "stops the launch. Empty: the code expects no title update",
              kLockedInGame);

  TitlePaths();

  /** The discs that have a title.disc<n>_root setting. */
  static constexpr u32 kDiscRoots = 6;

  /** Returns title.disc<n>_root, empty for a disc number with no setting. */
  [[nodiscard]] std::filesystem::path DiscRoot(u32 disc_number) const {
    switch (disc_number) {
      case 1:
        return disc1_root.Get();
      case 2:
        return disc2_root.Get();
      case 3:
        return disc3_root.Get();
      case 4:
        return disc4_root.Get();
      case 5:
        return disc5_root.Get();
      case 6:
        return disc6_root.Get();
      default:
        return {};
    }
  }
};

}  // namespace rex::kernel
