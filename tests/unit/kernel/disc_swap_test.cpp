/**
 * @file        tests/unit/kernel/disc_swap_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/generators/catch_generators.hpp>

#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>
#include <rex/path_settings.h>
#include <rex/types.h>

#include "gdfx_image.h"
#include "kernel/disc_image.h"
#include "kernel/title_fixture.h"
#include "kernel/title_state.h"
#include "temp_folder.h"
#include "test_memory.h"

namespace fs = rex::filesystem;

namespace {

/** Sets app.cache_root, which is init only, from before the app starts until after it ends. */
struct CacheRoot {
  explicit CacheRoot(const std::filesystem::path& root) {
    REQUIRE(REX_PATHS().cache_root.Set(root));
  }
  ~CacheRoot() { CHECK(REX_PATHS().cache_root.Reset()); }
};

/** A title whose game_root is disc 1 of 2, with disc 2 in a folder beside it. */
struct MultiDisc {
  rex::test::TempFolder folder{"rex_disc_swap_"};
  CacheRoot cache{folder.path / "cache"};
  rex::test::KernelHost host{folder.path};
  std::filesystem::path disc1 = folder.path / "disc1";
  std::filesystem::path disc2 = folder.path / "disc2";
  rex::kernel::RecompiledModule code{"test_code", rex::test::MakeTitleImage()};
  std::unique_ptr<rex::kernel::TitleRuntime> title;

  MultiDisc() {
    rex::test::ReleaseTestMemory();
    rex::test::ResetTitleSettings();
    rex::test::WriteDisc(disc1, 1, 2, "disc one");
    rex::test::WriteDisc(disc2, 2, 2, "disc two");
    REQUIRE(Paths().game_root.Set(disc1));
    REQUIRE(Paths().disc2_root.Set(disc2));
  }

  ~MultiDisc() {
    try {
      title.reset();
      rex::test::ResetTitleSettings();
    } catch (const std::exception& error) {
      std::fprintf(stderr, "title settings reset failed, %s\n", error.what());
    }
  }

  static rex::kernel::TitlePaths& Paths() { return rex::kernel::GetTitlePaths(); }

  void Load() {
    title = std::make_unique<rex::kernel::TitleRuntime>();
    rex::test::UseImage(*title, code);
    REQUIRE(title->Load());
  }

  rex::kernel::TitleState& State() { return StateOf(*title); }
  fs::IFileSystem& Files() { return *State().GetFileSystem(); }

  std::unique_ptr<fs::IFile> Open(const std::string& path, fs::OpenOptions options = {}) {
    auto opened = Files().Open(path, options);
    REQUIRE(opened);
    return std::move(opened->file);
  }

  static std::string Read(fs::IFile& file) {
    std::vector<rex::u8> bytes(64);
    auto read = file.Read(bytes, 0);
    REQUIRE(read);
    return {bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(*read)};
  }

  std::string Data() { return Read(*Open("game:\\data.txt")); }

  void Insert(rex::u32 disc) {
    const auto inserted = State().InsertDisc(disc);
    INFO((inserted ? std::string() : inserted.error().message));
    REQUIRE(inserted);
  }

  /** The error of a swap that must fail and leave disc 1 in. */
  std::string Refused(rex::u32 disc) {
    const auto inserted = State().InsertDisc(disc);
    REQUIRE_FALSE(inserted);
    CHECK(State().GetInsertedDisc() == 1);
    CHECK(Data() == "disc one");
    return inserted.error().message;
  }
};

/** A disc image with a made-up executable and data.txt. */
void WriteImage(const std::filesystem::path& path, rex::u8 disc, const std::string& data) {
  const std::vector<rex::u8> image = rex::test::BuildGDFXImage(
      {{"data.txt", {data.begin(), data.end()}},
       {"default.xex", rex::test::BuildDiscXEX(disc, 2)}});
  rex::test::WriteFile(
      path, std::string_view(reinterpret_cast<const char*>(image.data()), image.size()));
}

}  // namespace

REX_TEST_CASE_METHOD(MultiDisc, "a disc swap and the swap back read the other folder",
                     "[kernel][disc]") {
  Load();
  CHECK(State().GetInsertedDisc() == 1);
  CHECK(Data() == "disc one");
  Insert(2);
  CHECK(State().GetInsertedDisc() == 2);
  CHECK(Data() == "disc two");
  CHECK(Read(*Open("d:\\data.txt")) == "disc two");
  Insert(1);
  CHECK(State().GetInsertedDisc() == 1);
  CHECK(Data() == "disc one");
}

REX_TEST_CASE_METHOD(MultiDisc, "a file open across a disc swap keeps the old disc",
                     "[kernel][disc]") {
  Load();
  const auto open = Open("game:\\data.txt");
  Insert(2);
  CHECK(Read(*open) == "disc one");
  CHECK(Data() == "disc two");
}

REX_TEST_CASE_METHOD(MultiDisc, "a disc with no root is not inserted", "[kernel][disc]") {
  REQUIRE(Paths().disc2_root.Reset());
  Load();
  CHECK(Refused(2).find("title.disc2_root is not set") != std::string::npos);
  CHECK(Refused(3).find("no disc 3") != std::string::npos);
}

REX_TEST_CASE_METHOD(MultiDisc, "a root that does not hold the disc asked for is refused",
                     "[kernel][disc]") {
  Load();
  SECTION("missing folder") {
    REQUIRE(Paths().disc2_root.Set(folder.path / "missing"));
  }
  SECTION("no executable") {
    std::filesystem::remove(disc2 / "default.xex");
  }
  SECTION("another disc number") {
    REQUIRE(Paths().disc2_root.Set(disc1));
  }
  SECTION("another title") {
    rex::test::WriteDisc(disc2, 2, 2, "other title", rex::test::kTitleId + 1);
  }
  SECTION("another disc count") {
    rex::test::WriteDisc(disc2, 2, 3, "three discs");
  }
  SECTION("not an executable") {
    rex::test::WriteFile(disc2 / "default.xex", "made-up bytes that are not an executable");
  }
  CHECK(Refused(2).find("title.disc2_root") != std::string::npos);
}

REX_TEST_CASE_METHOD(MultiDisc, "each disc image keeps its own writes", "[kernel][disc]") {
  WriteImage(folder.path / "disc1.iso", 1, "disc one");
  WriteImage(folder.path / "disc2.iso", 2, "disc two");
  REQUIRE(Paths().game_root.Set(folder.path / "disc1.iso"));
  REQUIRE(Paths().disc2_root.Set(folder.path / "disc2.iso"));
  const bool persistent = GENERATE(false, true);
  if (persistent) {
    REQUIRE(Paths().game_vfs_write_overlay.Set(folder.path / "writes"));
  }
  Load();
  const fs::OpenOptions create{.disposition = fs::Disposition::kCreate,
                               .access = fs::Access::kReadAccess | fs::Access::kWriteAccess};
  auto write = [&](const std::string& text) {
    const auto file = Open("game:\\save.txt", create);
    REQUIRE(file->Write(std::span(reinterpret_cast<const rex::u8*>(text.data()), text.size()), 0));
  };
  write("written on one");
  Insert(2);
  CHECK(Data() == "disc two");
  CHECK_FALSE(Files().Stat("game:\\save.txt"));
  write("written on two");
  Insert(1);
  CHECK(Read(*Open("game:\\save.txt")) == "written on one");
  Insert(2);
  CHECK(Read(*Open("game:\\save.txt")) == "written on two");
}

REX_TEST_CASE_METHOD(MultiDisc, "title.disc puts that disc in at launch", "[kernel][disc]") {
  REQUIRE(Paths().disc.Set(2));
  Load();
  CHECK(State().GetInsertedDisc() == 2);
  CHECK(Data() == "disc two");
  // The disc of the executable needs no root: it is the game_root of the launch.
  Insert(1);
  CHECK(Data() == "disc one");
}

REX_TEST_CASE_METHOD(MultiDisc, "title.disc that cannot be inserted fails the load",
                     "[kernel][disc]") {
  REQUIRE(Paths().disc.Set(2));
  REQUIRE(Paths().disc2_root.Reset());
  title = std::make_unique<rex::kernel::TitleRuntime>();
  rex::test::UseImage(*title, code);
  const auto loaded = title->Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("title.disc2_root") != std::string::npos);
  CHECK_FALSE(title->IsLoaded());
}

REX_TEST_CASE_METHOD(MultiDisc, "a load after an unload starts on the disc of the executable",
                     "[kernel][disc]") {
  Load();
  Insert(2);
  title->Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  REQUIRE(title->Load());
  CHECK(State().GetInsertedDisc() == 1);
  CHECK(Data() == "disc one");
  Insert(2);
  CHECK(Data() == "disc two");
}
