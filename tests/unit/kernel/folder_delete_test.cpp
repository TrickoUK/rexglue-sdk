/**
 * @file        tests/unit/kernel/folder_delete_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <filesystem>
#include <fstream>

#include <rex/filesystem/file_system.h>
#include <rex/filesystem/mount.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/ppc/hook.h>
#include <rex/types.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"

using rex::u32;
using rex::test::Caller;
using rex::test::KernelFixture;

extern "C" REX_FUNC(rexshim_RemoveDirectoryA);

namespace {

constexpr u32 kDispositionClass = 13;
constexpr u32 kDirectoryOption = 0x21;

/** Makes scratch:\full with a file in it and scratch:\empty, and mounts the folder they are in. */
struct ScratchFolders {
  ScratchFolders()
      : fixture([](const std::filesystem::path& root) {
          std::filesystem::create_directories(root / "scratch" / "full" / "deep");
          std::filesystem::create_directories(root / "scratch" / "empty");
          std::ofstream(root / "scratch" / "full" / "deep" / "a.bin") << "abc";
        }) {
    namespace fs = rex::filesystem;
    auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
    REQUIRE(file_system);
    REQUIRE(file_system->Mount({"\\Device\\Scratch",
                                fs::ProviderType::kHostDirectory,
                                fixture.GetRoot() / "scratch",
                                fs::MountFlags::kWritable,
                                {},
                                {},
                                {},
                                {}}));
    REQUIRE(file_system->Link("scratch:", "\\Device\\Scratch"));
  }

  bool Exists(const char* path) const {
    return std::filesystem::exists(fixture.GetRoot() / "scratch" / path);
  }

  KernelFixture fixture;
};

u32 MarkForDelete(Caller& c, const char* path) {
  const u32 handle_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("NtOpenFile", {handle_ptr, 0x00110000, c.AllocAttributes(path), c.Alloc(8), 7,
                                  kDirectoryOption}) == 0);
  const u32 handle = c.Load32(handle_ptr);
  const u32 info = c.Alloc(4);
  c.Store32(info, 0x01000000);
  const u32 status =
      c.Kernel("NtSetInformationFile", {handle, c.Alloc(8), info, 1, kDispositionClass});
  CHECK(c.Kernel("NtClose", {handle}) == 0);
  return status;
}

}  // namespace

REX_TEST_CASE("folder delete: a folder that holds entries is not marked for deletion",
              "[kernel][files]") {
  ScratchFolders folders;
  folders.fixture.RunOnGuestThread([](Caller& c) {
    CHECK(MarkForDelete(c, "scratch:\\full") == rex::kernel::X_STATUS_DIRECTORY_NOT_EMPTY);
    CHECK(MarkForDelete(c, "scratch:\\empty") == 0);
  });
  CHECK(folders.Exists("full/deep/a.bin"));
  CHECK_FALSE(folders.Exists("empty"));
}

REX_TEST_CASE("folder delete: RemoveDirectoryA refuses a folder that holds entries",
              "[kernel][files]") {
  ScratchFolders folders;
  folders.fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kErrorDirNotEmpty = 145;
    const auto remove = Caller::Resolve(rexshim_RemoveDirectoryA);
    CHECK(remove(c, {c.AllocString("scratch:\\full")}) == 0);
    CHECK(rex::kernel::KernelThread::GetCallingThread()->GetLastError() == kErrorDirNotEmpty);
    CHECK(remove(c, {c.AllocString("scratch:\\empty")}) == 1);
  });
  CHECK(folders.Exists("full/deep/a.bin"));
  CHECK_FALSE(folders.Exists("empty"));
}

REX_TEST_CASE("folder delete: files only the host knows keep their folder", "[kernel][files]") {
  ScratchFolders folders;
  // The mount has read the folder already, so the title does not see this file.
  std::ofstream(folders.fixture.GetRoot() / "scratch" / "empty" / "late.bin") << "abc";
  folders.fixture.RunOnGuestThread([](Caller& c) {
    CHECK(Caller::Resolve(rexshim_RemoveDirectoryA)(c, {c.AllocString("scratch:\\empty")}) == 0);
  });
  CHECK(folders.Exists("empty/late.bin"));
}
