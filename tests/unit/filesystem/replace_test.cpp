/**
 * @file        tests/unit/filesystem/replace_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include <rex/filesystem/file_system_error.h>

#include "filesystem/fixture.h"

using rex::filesystem::CodeOf;
using rex::filesystem::FileSystemError;
using rex::filesystem::MountEntry;
using rex::filesystem::ProviderType;
using rex::filesystem::test::Fixture;
using rex::filesystem::test::ReadText;
using rex::filesystem::test::TempFolder;
using rex::filesystem::test::WriteHost;

namespace {

class TwoSources : public Fixture {
 public:
  TwoSources() {
    WriteHost(first_.path / "data.txt", "first");
    WriteHost(second_.path / "data.txt", "second");
    WriteHost(overlay_.path / "mod.txt", "mod");
    REQUIRE(Files().Mount(Entry(first_)));
  }

  static MountEntry Entry(const TempFolder& folder) {
    return {"\\Device\\Disc", ProviderType::kHostDirectory, folder.path, {}, {}, {}, {}, {}};
  }

  rex::filesystem::IFileSystem& Files() { return GetFileSystem(); }

  std::string Read() {
    auto opened = Files().Open("\\Device\\Disc\\data.txt", {});
    REQUIRE(opened);
    return ReadText(*opened->file);
  }

  TempFolder first_;
  TempFolder second_;
  TempFolder overlay_;
};

}  // namespace

REX_TEST_CASE_METHOD(TwoSources, "Replace changes the source and keeps open files",
                     "[filesystem][replace]") {
  auto held = Files().Open("\\Device\\Disc\\data.txt", {});
  REQUIRE(held);
  REQUIRE(Files().Replace(Entry(second_), {}));
  CHECK(Read() == "second");
  CHECK(ReadText(*held->file) == "first");
  CHECK(Files().GetMounts().size() == 1);
  REQUIRE(Files().Replace(Entry(first_), {}));
  CHECK(Read() == "first");
}

REX_TEST_CASE_METHOD(TwoSources, "Replace refuses an unknown mount and a missing source",
                     "[filesystem][replace]") {
  MountEntry unknown = Entry(second_);
  unknown.path = "\\Device\\Nothing";
  CHECK(CodeOf(Files().Replace(unknown, {}).error()) == FileSystemError::kNoMount);
  MountEntry missing = Entry(second_);
  missing.source /= "nothing";
  CHECK(CodeOf(Files().Replace(missing, {}).error()) == FileSystemError::kNotFound);
  CHECK(Read() == "first");
}

REX_TEST_CASE_METHOD(TwoSources, "Replace takes the VFS overlays of the new entry",
                     "[filesystem][replace]") {
  MountEntry with_overlay = Entry(second_);
  with_overlay.vfs_overlays = {{overlay_.path, {}}};
  REQUIRE(Files().Replace(with_overlay, {}));
  CHECK(Files().Stat("\\Device\\Disc\\mod.txt"));
  // The first source comes back with the overlay it did not have, and then without it.
  MountEntry first = Entry(first_);
  first.vfs_overlays = with_overlay.vfs_overlays;
  REQUIRE(Files().Replace(first, {}));
  CHECK(Files().Stat("\\Device\\Disc\\mod.txt"));
  CHECK(Read() == "first");
  REQUIRE(Files().Replace(Entry(second_), {}));
  CHECK_FALSE(Files().Stat("\\Device\\Disc\\mod.txt"));
}

REX_TEST_CASE_METHOD(TwoSources, "Replace with the mounted source changes only its VFS overlays",
                     "[filesystem][replace]") {
  MountEntry with_overlay = Entry(first_);
  with_overlay.vfs_overlays = {{overlay_.path, {}}};
  REQUIRE(Files().Replace(with_overlay, {}));
  CHECK(Files().Stat("\\Device\\Disc\\mod.txt"));
  CHECK(Read() == "first");
  REQUIRE(Files().Replace(Entry(first_), {}));
  CHECK_FALSE(Files().Stat("\\Device\\Disc\\mod.txt"));
}

REX_TEST_CASE_METHOD(TwoSources, "An operation that waits for a mount goes to the new source",
                     "[filesystem][replace]") {
  REQUIRE(Files().LockMount("\\Device\\Disc"));
  std::atomic<bool> done = false;
  std::string found;
  std::thread waiter([&] {
    auto opened = Files().Open("\\Device\\Disc\\data.txt", {});
    if (opened) {
      found = ReadText(*opened->file);
    }
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK_FALSE(done);
  const auto replaced = Files().Replace(Entry(second_), {});
  waiter.join();
  REQUIRE(replaced);
  CHECK(found == "second");
  // A source that comes back locks again.
  REQUIRE(Files().Replace(Entry(first_), {}));
  REQUIRE(Files().LockMount("\\Device\\Disc"));
  REQUIRE(Files().UnlockMount("\\Device\\Disc"));
}

REX_TEST_CASE_METHOD(TwoSources, "Opens that run beside Replace all succeed",
                     "[filesystem][replace]") {
  std::atomic<bool> stop = false;
  std::atomic<int> failures = 0;
  std::atomic<int> opens = 0;
  std::thread reader([&] {
    while (!stop) {
      auto opened = Files().Open("\\Device\\Disc\\data.txt", {});
      failures += opened ? 0 : 1;
      ++opens;
    }
  });
  for (int i = 0; i < 2000 || opens < 2000; ++i) {
    const auto replaced = Files().Replace(Entry(i % 2 ? first_ : second_), {});
    failures += replaced ? 0 : 1;
  }
  stop = true;
  reader.join();
  CHECK(failures == 0);
}
