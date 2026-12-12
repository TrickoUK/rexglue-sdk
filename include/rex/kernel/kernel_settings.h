/**
 * @file        kernel/kernel_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/types.h>

namespace rex::kernel {

class REX_KERNEL_API KernelSettings final : public SettingOwner {
 public:
  REX_SETTING(bool, headless, false, "System dialogs return immediately without showing");
  REX_SETTING(u32, user_language, 1, "XLanguage ID. When 0, the title reads the host language",
              kLockedInGame);
  REX_SETTING(u32, user_country, 103, "Console country code", kLockedInGame);
  REX_SETTING(u32, license_mask, 0,
              "License bits XamContentGetLicenseMask returns to the title itself (not to add-ons)",
              kLockedInGame);
  REX_SETTING(u32, content_license_mask, 0xFFFFFFFF,
              "License bits granted to every add-on: ORed into the mask an add-on open returns (not "
              "into the title's own mask, kernel.license_mask). Default all bits, so every add-on "
              "is licensed; 0 = only the packages' license tables",
              kLockedInGame);
  REX_SETTING(std::string, command_line, "", "Arguments the title sees after default.xex",
              kLockedInGame);
  REX_SETTING(std::string, debug_text_encoding, "utf8",
              "Encoding of narrow debug text of the title", Allowed("utf8", "shift_jis"));
  REX_SETTING(bool, wait_stats, false,
              "Log every 5 s the guest waits with the most blocked time, by thread and caller "
              "(diagnostic)");

  KernelSettings();
};

}  // namespace rex::kernel
