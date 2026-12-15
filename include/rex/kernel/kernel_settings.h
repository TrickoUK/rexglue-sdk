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
  REX_SETTING(bool, title_device_volumes, false,
              "IoCreateDevice with a device name mounts a writable memory volume (512 MB) at that "
              "name, so a title whose own file system driver creates the device (a utility drive "
              "driver linked into the title) has the name served. Off by default: a title can "
              "then expect cache contents the volume does not hold; a title that needs it sets it "
              "as a title default");
  REX_SETTING(bool, io_device_full_size, true,
              "IoCreateDevice builds the device object as Xenia Canary does: type 3, size, driver "
              "object, MountedOrSelfDevice, flags, device type, stack size 1, and the extension "
              "size asked right after the 0x50 byte object (a title's own driver sends requests "
              "through the driver object and stack size); false = the old 0x24 byte object with "
              "only the extension pointer and a separate 0x1000 byte extension");
  REX_SETTING(bool, xex_load_image_headers, true,
              "XexLoadImageHeaders reads an image's XEX2 headers into the caller's buffer (as "
              "Xenia); false = X_STATUS_NOT_IMPLEMENTED, as before");
  REX_SETTING(u32, long_wait_report_ms, 0,
              "Log a guest wait once it has blocked this long (ms) with its timeout not reached: the "
              "thread, its guest call chain and the objects waited on; 0 = off (diagnostic)");

  KernelSettings();
};

}  // namespace rex::kernel
