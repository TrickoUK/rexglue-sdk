/**
 * @file        path_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>

#include <rex/platform.h>
#include <rex/setting.h>

namespace rex {

/** The app.* paths that modules read, built on app.root and app.name. */
class REX_API PathSettings final : public SettingOwner {
 public:
  PathSettings();

  REX_SETTING(std::filesystem::path, config_file, "{app.root}/{app.name}.toml", "Config file",
              kInitOnly, kNoSave);
  REX_SETTING(std::filesystem::path, user_root, "{app.root}/user",
              "Saves, content packages and profile data", kInitOnly);
  /**
   * The player's own settings file (LAUNCH-MENU-PLAN.md section 5). Read at the file layer after
   * config_file, so the player's choices win over shipped defaults and both lose to the
   * environment and the command line. Only read, and only written by the launch menu, when the
   * launcher asks for the menu (launch.menu=true), so a run without it behaves as before. Empty
   * turns it off.
   */
  REX_SETTING(std::filesystem::path, user_config_file, "{app.user_root}/settings.toml",
              "The player's settings file, read after the config file when launch.menu is on",
              kInitOnly, kNoSave);
  REX_SETTING(
      std::filesystem::path, cache_root, "{app.user_root}/cache",
      "Shader and pipeline caches and the game_writes folder. When empty, the SDK keeps neither",
      kInitOnly);
};

/** Returns the path settings. The first call registers them. */
REX_API PathSettings& GetPathSettings();

#define REX_PATHS() ::rex::GetPathSettings()

}  // namespace rex
