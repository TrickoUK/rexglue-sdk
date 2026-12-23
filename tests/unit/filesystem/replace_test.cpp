/**
 * @file        tests/unit/filesystem/replace_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include <rex/filesystem/directory.h>
#include <rex/filesystem/file_system_error.h>

#include "filesystem/fixture.h"
#include "filesystem/provider.h"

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
  REQUIRE(Files().Replace(Entry(second_), {}, {}));
  CHECK(Read() == "second");
  CHECK(ReadText(*held->file) == "first");
  CHECK(Files().GetMounts().size() == 1);
  REQUIRE(Files().Replace(Entry(first_), {}, {}));
  CHECK(Read() == "first");
}

REX_TEST_CASE_METHOD(TwoSources, "Replace refuses an unknown mount and a missing source",
                     "[filesystem][replace]") {
  MountEntry unknown = Entry(second_);
  unknown.path = "\\Device\\Nothing";
  CHECK(CodeOf(Files().Replace(unknown, {}, {}).error()) == FileSystemError::kNoMount);
  MountEntry missing = Entry(second_);
  missing.source /= "nothing";
  CHECK(CodeOf(Files().Replace(missing, {}, {}).error()) == FileSystemError::kNotFound);
  CHECK(Read() == "first");
}

REX_TEST_CASE_METHOD(TwoSources, "The VFS overlays stay on a mount across Replace",
                     "[filesystem][replace]") {
  REQUIRE(Files().AddVFSOverlay("\\Device\\Disc", {overlay_.path, {}}));
  REQUIRE(Files().Replace(Entry(second_), {}, {}));
  CHECK(Files().Stat("\\Device\\Disc\\mod.txt"));
  CHECK(Read() == "second");
  // A source that comes back gets the overlays the mount has now, not the ones it left with.
  REQUIRE(Files().RemoveVFSOverlay("\\Device\\Disc", {overlay_.path, {}}));
  REQUIRE(Files().Replace(Entry(first_), {}, {}));
  CHECK_FALSE(Files().Stat("\\Device\\Disc\\mod.txt"));
  REQUIRE(Files().AddVFSOverlay("\\Device\\Disc", {overlay_.path, {}}));
  REQUIRE(Files().Replace(Entry(second_), {}, {}));
  CHECK(Files().Stat("\\Device\\Disc\\mod.txt"));
  // The overlays of the entry are not read.
  MountEntry plain = Entry(first_);
  plain.vfs_overlays = {{first_.path / "nothing", {}}};
  REQUIRE(Files().Replace(plain, {}, {}));
  CHECK(Files().Stat("\\Device\\Disc\\mod.txt"));
}

REX_TEST_CASE_METHOD(TwoSources, "A Replace that fails leaves the mount and its overlays",
                     "[filesystem][replace]") {
  TempFolder other;
  WriteHost(other.path / "other.txt", "other");
  REQUIRE(Files().Replace(Entry(second_), {}, {}));
  REQUIRE(Files().Replace(Entry(first_), {}, {}));
  REQUIRE(Files().AddVFSOverlay("\\Device\\Disc", {overlay_.path, {}}));
  REQUIRE(Files().AddVFSOverlay("\\Device\\Disc", {other.path, {}}));
  std::filesystem::remove_all(overlay_.path);
  // Both a kept source and a new one need the layers of the missing overlay.
  TempFolder third;
  const bool kept = GENERATE(false, true);
  const auto replaced = Files().Replace(Entry(kept ? second_ : third), {}, {});
  REQUIRE_FALSE(replaced);
  CHECK(CodeOf(replaced.error()) == FileSystemError::kNotFound);
  CHECK(Read() == "first");
  CHECK(Files().Stat("\\Device\\Disc\\other.txt"));
  CHECK(Files().GetMounts().front().vfs_overlays.size() == 2);
}

REX_TEST_CASE_METHOD(TwoSources, "Replace changes nothing when commit refuses",
                     "[filesystem][replace]") {
  int calls = 0;
  const auto refuse = [&] {
    ++calls;
    return false;
  };
  CHECK(CodeOf(Files().Replace(Entry(second_), {}, refuse).error()) ==
        FileSystemError::kAccessDenied);
  CHECK(Read() == "first");
  CHECK_FALSE(Files().Replace(Entry(first_), {}, refuse));
  CHECK(calls == 2);
  // A missing source fails before commit is asked.
  MountEntry missing = Entry(second_);
  missing.source /= "nothing";
  CHECK_FALSE(Files().Replace(missing, {}, refuse));
  CHECK(calls == 2);
}

REX_TEST_CASE_METHOD(TwoSources, "An overlay change and a Replace wait for the Replace that runs",
                     "[filesystem][replace]") {
  std::atomic<int> finished = 0;
  std::atomic<int> failures = 0;
  std::thread overlay;
  std::thread other;
  int finished_in_commit = 0;
  const auto replaced = Files().Replace(Entry(second_), {}, [&] {
    // The threads are joined after Replace returns: they need the table it holds.
    overlay = std::thread([&] {
      failures += Files().AddVFSOverlay("\\Device\\Disc", {overlay_.path, {}}) ? 0 : 1;
      ++finished;
    });
    other = std::thread([&] {
      failures += Files().Replace(Entry(second_), {}, {}) ? 0 : 1;
      ++finished;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    finished_in_commit = finished;
    return true;
  });
  overlay.join();
  other.join();
  REQUIRE(replaced);
  CHECK(finished_in_commit == 0);
  CHECK(failures == 0);
  CHECK(Read() == "second");
  CHECK(Files().Stat("\\Device\\Disc\\mod.txt"));
  CHECK(Files().GetMounts().size() == 1);
}

REX_TEST_CASE("A waiter of a released lock does not enter a lock taken since",
              "[filesystem][replace]") {
  TempFolder folder;
  auto made = rex::filesystem::Provider::Create(
      {"\\Device\\Disc", ProviderType::kHostDirectory, folder.path, {}, {}, {}, {}, {}}, {});
  REQUIRE(made);
  const std::shared_ptr<rex::filesystem::Provider> provider = std::move(*made);
  int entered_while_locked = 0;
  // Repeated, because the waiter has to wake after the lock is taken again.
  for (int i = 0; i < 100; ++i) {
    REQUIRE(provider->LockExclusive());
    std::atomic<bool> locked = false;
    bool inside = false;
    std::thread waiter([&] {
      provider->lock_shared();
      inside = locked;
      provider->unlock_shared();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    provider->ReleaseLocks();
    provider->RestoreLocks();
    REQUIRE(provider->LockExclusive());
    locked = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    locked = false;
    REQUIRE(provider->UnlockExclusive());
    waiter.join();
    entered_while_locked += inside ? 1 : 0;
  }
  CHECK(entered_while_locked == 0);
}

REX_TEST_CASE_METHOD(TwoSources, "Walks and relative opens keep the source they started on",
                     "[filesystem][replace]") {
  WriteHost(first_.path / "dir" / "a.txt", "a of first");
  WriteHost(first_.path / "dir" / "b.txt", "b of first");
  WriteHost(second_.path / "dir" / "c.txt", "c of second");
  REQUIRE(Files().Replace(Entry(second_), {}, {}));
  MountEntry first = Entry(first_);
  first.flags = rex::filesystem::MountFlags::kWritable;
  // A folder added after the first mount is on a source that is mounted again, not on a kept one.
  REQUIRE(Files().Unmount("\\Device\\Disc"));
  REQUIRE(Files().Mount(first));
  auto walk = Files().List("\\Device\\Disc\\dir", "");
  REQUIRE(walk);
  const auto one = (*walk)->Next();
  REQUIRE(one);
  auto root = Files().Open("\\Device\\Disc\\dir", {});
  REQUIRE(root);
  auto held = Files().Open("\\Device\\Disc\\dir\\a.txt",
                           {.access = rex::filesystem::Access::kReadAccess |
                                      rex::filesystem::Access::kWriteAccess});
  REQUIRE(held);
  REQUIRE(Files().Replace(Entry(second_), {}, {}));

  const auto two = (*walk)->Next();
  REQUIRE(two);
  CHECK(two->name != one->name);
  CHECK_FALSE((*walk)->Next());

  auto relative = Files().OpenRelative(*root->file, "b.txt", {});
  REQUIRE(relative);
  CHECK(ReadText(*relative->file) == "b of first");
  CHECK_FALSE(Files().OpenRelative(*root->file, "c.txt", {}));

  const std::string text = "A OF FIRST";
  REQUIRE(held->file->Write(
      std::span(reinterpret_cast<const rex::u8*>(text.data()), text.size()), 0));
  CHECK(ReadText(*held->file) == "A OF FIRST");
  REQUIRE(Files().Rename(*held->file, "renamed.txt", false));
  CHECK(std::filesystem::exists(first_.path / "dir" / "renamed.txt"));
  CHECK_FALSE(std::filesystem::exists(second_.path / "dir" / "renamed.txt"));
  CHECK(Files().Stat("\\Device\\Disc\\dir\\c.txt"));
}

REX_TEST_CASE_METHOD(TwoSources, "Reads, walks, writes and renames run beside Replace",
                     "[filesystem][replace]") {
  MountEntry first = Entry(first_);
  MountEntry second = Entry(second_);
  first.flags = second.flags = rex::filesystem::MountFlags::kWritable;
  REQUIRE(Files().Unmount("\\Device\\Disc"));
  REQUIRE(Files().Mount(first));
  std::atomic<bool> stop = false;
  std::atomic<int> failures = 0;
  std::atomic<int> rounds = 0;
  std::thread worker([&] {
    const rex::filesystem::OpenOptions create{
        .disposition = rex::filesystem::Disposition::kOverwriteIf,
        .access = rex::filesystem::Access::kReadAccess | rex::filesystem::Access::kWriteAccess};
    while (!stop) {
      auto written = Files().Open("\\Device\\Disc\\w.txt", create);
      const rex::u8 byte = 'w';
      failures += written && written->file->Write(std::span(&byte, 1), 0) ? 0 : 1;
      auto read = Files().Open("\\Device\\Disc\\data.txt", {});
      if (read) {
        const std::string text = ReadText(*read->file);
        failures += text == "first" || text == "second" ? 0 : 1;
      } else {
        ++failures;
      }
      auto walk = Files().List("\\Device\\Disc", "");
      if (walk) {
        while ((*walk)->Next()) {
        }
      } else {
        ++failures;
      }
      // The rename names a file of the mount at the time, so it can lose to a Replace.
      (void)Files().Rename("\\Device\\Disc\\w.txt", "\\Device\\Disc\\x.txt", true);
      ++rounds;
    }
  });
  for (int i = 0; i < 500 || rounds < 200; ++i) {
    const auto replaced = Files().Replace(i % 2 ? first : second, {}, {});
    failures += replaced ? 0 : 1;
  }
  stop = true;
  worker.join();
  CHECK(failures == 0);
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
  const auto replaced = Files().Replace(Entry(second_), {}, {});
  waiter.join();
  REQUIRE(replaced);
  CHECK(found == "second");
  // A source that comes back locks again.
  REQUIRE(Files().Replace(Entry(first_), {}, {}));
  REQUIRE(Files().LockMount("\\Device\\Disc"));
  REQUIRE(Files().UnlockMount("\\Device\\Disc"));
}

REX_TEST_CASE("A lock that waited across a release fails when the source comes back",
              "[filesystem][replace]") {
  TempFolder folder;
  auto made = rex::filesystem::Provider::Create(
      {"\\Device\\Disc", ProviderType::kHostDirectory, folder.path, {}, {}, {}, {}, {}}, {});
  REQUIRE(made);
  const std::shared_ptr<rex::filesystem::Provider> provider = std::move(*made);
  // An operation in flight makes the lock wait.
  provider->lock_shared();
  std::atomic<bool> done = false;
  bool locked = true;
  std::thread waiter([&] {
    locked = provider->LockExclusive();
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK_FALSE(done);
  provider->ReleaseLocks();
  provider->RestoreLocks();
  provider->unlock_shared();
  waiter.join();
  CHECK_FALSE(locked);
  CHECK(provider->LockExclusive());
  CHECK(provider->UnlockExclusive());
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
    const auto replaced = Files().Replace(Entry(i % 2 ? first_ : second_), {}, {});
    failures += replaced ? 0 : 1;
  }
  stop = true;
  reader.join();
  CHECK(failures == 0);
}
