/**
 * @file        tests/unit/filesystem/sync_files_test.cpp
 * @brief       The files a sync tool leaves in a content package folder
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include <rex/filesystem/file_system_error.h>

#include "fixture.h"

namespace {

using namespace rex::filesystem;
using rex::filesystem::test::Fixture;
using rex::filesystem::test::WriteHost;

constexpr const char* kRoot = "\\Device\\Package";

void MountFolder(IFileSystem& files, const std::filesystem::path& folder, MountFlags flags) {
  MountEntry entry;
  entry.path = kRoot;
  entry.type = ProviderType::kHostDirectory;
  entry.source = folder;
  entry.flags = flags;
  REQUIRE(files.Mount(entry));
}

std::vector<std::string> NamesIn(IFileSystem& files, const std::string& path) {
  auto list = files.List(path, "");
  REQUIRE(list);
  std::vector<std::string> names;
  while (auto entry = (*list)->Next()) {
    if (entry->name != "." && entry->name != "..") {
      names.push_back(entry->name);
    }
  }
  std::ranges::sort(names);
  return names;
}

const std::vector<std::string> kSyncNames = {
    "save.sync-conflict-20260102-030405-ABCDEF7.dat",
    "save.sync-conflict-20260102-030405.dat",
    "noext.sync-conflict-20260102-030405-ABCDEF7",
    ".syncthing.save.dat.tmp",
    "~syncthing~save.dat.tmp",
};
// Names a game may use itself.
const std::vector<std::string> kGameNames = {
    "a.tmp", "save.dat", "save.sync-conflict-1.dat", "syncthing.tmp",
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "A content package folder does not show a sync tool's files",
                     "[filesystem][sync_files]") {
  const auto folder = GetTemp() / "package";
  for (const std::string& name : kSyncNames) {
    WriteHost(folder / name, "other");
    WriteHost(folder / "sub" / name, "other");
  }
  for (const std::string& name : kGameNames) {
    WriteHost(folder / name, "mine");
  }
  MountFolder(GetFileSystem(), folder, MountFlags::kSTFS | MountFlags::kWritable);
  std::vector<std::string> expected = kGameNames;
  expected.emplace_back("sub");
  std::ranges::sort(expected);
  CHECK(NamesIn(GetFileSystem(), kRoot) == expected);
  CHECK(NamesIn(GetFileSystem(), std::string(kRoot) + "\\sub").empty());
  for (const std::string& name : kSyncNames) {
    CAPTURE(name);
    CHECK_FALSE(GetFileSystem().Stat(std::string(kRoot) + "\\" + name));
    CHECK(std::filesystem::exists(folder / name));  // hidden, not removed
  }
}

REX_TEST_CASE_METHOD(Fixture, "A folder with only a sync tool's files can be deleted",
                     "[filesystem][sync_files]") {
  const auto folder = GetTemp() / "package";
  WriteHost(folder / "sub" / kSyncNames[0], "other");
  WriteHost(folder / "sub" / "save.dat", "mine");
  MountFolder(GetFileSystem(), folder, MountFlags::kSTFS | MountFlags::kWritable);
  const std::string sub = std::string(kRoot) + "\\sub";
  CHECK_FALSE(GetFileSystem().Remove(sub));  // not empty
  CHECK(std::filesystem::exists(folder / "sub" / kSyncNames[0]));
  REQUIRE(GetFileSystem().Remove(sub + "\\save.dat"));
  REQUIRE(GetFileSystem().Remove(sub));
  CHECK_FALSE(std::filesystem::exists(folder / "sub"));
}

REX_TEST_CASE_METHOD(Fixture, "A folder that is no content package shows every file",
                     "[filesystem][sync_files]") {
  const auto folder = GetTemp() / "game";
  WriteHost(folder / kSyncNames[0], "data");
  MountFolder(GetFileSystem(), folder, MountFlags::kWritable);
  CHECK(NamesIn(GetFileSystem(), kRoot) == std::vector<std::string>{kSyncNames[0]});
}
