/**
 * @file        tests/unit/kernel/content_name_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string_view>

#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/content.h>
#include <rex/kernel/types/status.h>
#include <rex/types.h>
#include <rex/xam/user_profile.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"
#include "xam/xam_state.h"

using rex::u32;
using rex::u64;
using rex::kernel::XCONTENT_AGGREGATE_DATA;
using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kTitleId = 0x52455831;
constexpr u32 kInvalidName = rex::kernel::X_ERROR_INVALID_NAME;

u32 PutContentData(Caller& c, u64 xuid, std::string_view name) {
  const u32 data = c.Alloc(sizeof(XCONTENT_AGGREGATE_DATA));
  auto* host =
      StateOf(c.GetRuntime()).GetAddressSpace()->TranslateVirtual<XCONTENT_AGGREGATE_DATA*>(data);
  std::memset(static_cast<void*>(host), 0, sizeof(XCONTENT_AGGREGATE_DATA));
  host->device_id = 1;
  host->content_type = rex::kernel::XContentType::kSavedGame;
  std::memcpy(host->file_name_raw, name.data(), name.size());
  host->xuid = xuid;
  host->title_id = kTitleId;
  return data;
}

}  // namespace

REX_TEST_CASE("content: a name that is no single file name is refused and removes nothing",
              "[kernel][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&fixture](Caller& c) {
    const u64 xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    const auto title_dir =
        fixture.GetRoot() / std::format("{:016X}", xuid) / std::format("{:08X}", kTitleId);
    const auto saves = title_dir / std::format("{:08X}", 1u);
    const auto kept = saves / "kept" / "save.bin";
    std::filesystem::create_directories(kept.parent_path());
    std::ofstream(kept) << "made up";
    const auto other = title_dir / "other.bin";
    std::ofstream(other) << "made up";

    const u32 root = c.AllocString("save");
    for (const std::string_view name : {"", ".", "..", "../00000001", "kept/save.bin", "kept\\x",
                                        "/", "\\", "a:b"}) {
      CAPTURE(name);
      const u32 data = PutContentData(c, xuid, name);
      for (u32 flags = 1; flags <= 5; ++flags) {
        CAPTURE(flags);
        const u32 result = c.XAM("XamContentCreateInternal", {root, data, flags, 0, 0, 0, 0, 0});
        CHECK(result == kInvalidName);
        if (result == 0) {
          c.XAM("XamContentClose", {root, 0});
        }
      }
      CHECK(c.XAM("XamContentDeleteInternal", {data, 0}) == kInvalidName);
      CHECK(c.XAM("XamContentDelete", {0, data, 0}) == kInvalidName);
      CHECK(c.XAM("XamContentGetCreator", {0, data, c.Alloc(4), 0, 0}) == kInvalidName);
      CHECK(std::filesystem::exists(kept));
      CHECK(std::filesystem::exists(other));
      std::filesystem::create_directories(kept.parent_path());
      std::ofstream(kept) << "made up";
      std::ofstream(other) << "made up";
    }
  });
}

REX_TEST_CASE("content: a name with dots in it is a name like any other", "[kernel][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u64 xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    const u32 root = c.AllocString("save");
    for (const std::string_view name : {"slot.1", "..slot", "..."}) {
      CAPTURE(name);
      const u32 data = PutContentData(c, xuid, name);
      CHECK(c.XAM("XamContentCreateInternal", {root, data, 1, 0, 0, 0, 0, 0}) == 0);
      CHECK(c.XAM("XamContentClose", {root, 0}) == 0);
      CHECK(c.XAM("XamContentDeleteInternal", {data, 0}) == 0);
    }
  });
}
