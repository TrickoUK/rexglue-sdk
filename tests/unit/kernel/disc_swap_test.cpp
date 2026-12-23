/**
 * @file        tests/unit/kernel/disc_swap_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>
#include <rex/path_settings.h>
#include <rex/types.h>

#include "filesystem/memory_provider.h"
#include "fixture_dir.h"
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
    const auto inserted = State().InsertDisc(disc, {});
    INFO((inserted ? std::string() : inserted.error().message));
    REQUIRE(inserted);
  }

  /** The error of a swap that must fail and leave disc 1 in. */
  std::string Refused(rex::u32 disc) {
    const auto inserted = State().InsertDisc(disc, {});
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

REX_TEST_CASE_METHOD(MultiDisc, "a commit that refuses leaves the disc", "[kernel][disc]") {
  Load();
  int asked = 0;
  const auto refuse = [&] {
    ++asked;
    return false;
  };
  CHECK_FALSE(State().InsertDisc(2, refuse));
  CHECK(State().GetInsertedDisc() == 1);
  CHECK(Data() == "disc one");
  CHECK_FALSE(State().InsertDisc(1, refuse));
  CHECK(asked == 2);
  Insert(2);
  CHECK(Data() == "disc two");
}

REX_TEST_CASE_METHOD(MultiDisc, "the disc of the executable is always the launch source",
                     "[kernel][disc]") {
  // A root set for it is not read, so its writes and files stay those of title.game_root.
  const std::filesystem::path copy = folder.path / "copy";
  rex::test::WriteDisc(copy, 1, 2, "a copy of disc one");
  REQUIRE(Paths().disc1_root.Set(copy));
  Load();
  Insert(2);
  CHECK(Data() == "disc two");
  Insert(1);
  CHECK(Data() == "disc one");
}

REX_TEST_CASE_METHOD(MultiDisc, "title.disc1_root is disc 1 of a title loaded from disc 2",
                     "[kernel][disc]") {
  REQUIRE(Paths().game_root.Set(disc2));
  REQUIRE(Paths().disc2_root.Reset());
  Load();
  CHECK(State().GetInsertedDisc() == 2);
  const auto missing = State().InsertDisc(1, {});
  REQUIRE_FALSE(missing);
  CHECK(missing.error().message.find("title.disc1_root is not set") != std::string::npos);
  REQUIRE(Paths().disc1_root.Set(disc1));
  Insert(1);
  CHECK(Data() == "disc one");
  Insert(2);
  CHECK(Data() == "disc two");
}

REX_TEST_CASE_METHOD(MultiDisc, "a disc past the settings says which discs have one",
                     "[kernel][disc]") {
  rex::test::WriteDisc(disc1, 1, 7, "disc one");
  Load();
  CHECK(Refused(7).find("cover discs 1 to 6") != std::string::npos);
}

REX_TEST_CASE_METHOD(MultiDisc, "the write overlay of another disc stays outside the first one",
                     "[kernel][disc]") {
  WriteImage(folder.path / "disc1.iso", 1, "disc one");
  WriteImage(folder.path / "disc2.iso", 2, "disc two");
  REQUIRE(Paths().game_root.Set(folder.path / "disc1.iso"));
  REQUIRE(Paths().disc2_root.Set(folder.path / "disc2.iso"));
  const std::string ending = GENERATE("", "/", "/.");
  // A path with a trailing separator is mounted only when its folder exists.
  std::filesystem::create_directory(folder.path / "writes");
  REQUIRE(Paths().game_vfs_write_overlay.Set((folder.path / "writes").string() + ending));
  Load();
  Insert(2);
  Open("game:\\two.txt", {.disposition = fs::Disposition::kCreate,
                          .access = fs::Access::kReadAccess | fs::Access::kWriteAccess});
  CHECK(std::filesystem::exists(folder.path / "writes_disc2" / "two.txt"));
  CHECK_FALSE(std::filesystem::exists(folder.path / "writes" / "_disc2"));
  Insert(1);
  CHECK_FALSE(Files().Stat("game:\\_disc2"));
}

REX_TEST_CASE_METHOD(MultiDisc, "a folder disc after an image launch has the flags of the settings",
                     "[kernel][disc]") {
  WriteImage(folder.path / "disc1.iso", 1, "disc one");
  REQUIRE(Paths().game_root.Set(folder.path / "disc1.iso"));
  REQUIRE(Paths().game_writable.Set(true));
  Load();
  Insert(2);
  CHECK(Files().GetMounts().front().flags == fs::MountFlags::kWritable);
  Open("game:\\new.txt", {.disposition = fs::Disposition::kCreate,
                          .access = fs::Access::kReadAccess | fs::Access::kWriteAccess});
  CHECK(std::filesystem::exists(disc2 / "new.txt"));
  Insert(1);
  CHECK(Data() == "disc one");
  CHECK_FALSE(Files().Stat("game:\\new.txt"));
}

REX_TEST_CASE_METHOD(MultiDisc, "a swap from a package launch comes back to the package",
                     "[kernel][disc]") {
  // The package holds no executable, so disc 1's is loaded from a mount beside it.
  REQUIRE(Paths().game_root.Set(rex::test::GetFixtureFolder() / "stfs_con.bin"));
  REQUIRE(Paths().entry.Set(""));
  Load();
  REQUIRE(Files().Mount({"\\Device\\Scratch",
                         fs::ProviderType::kHostDirectory,
                         disc1,
                         fs::MountFlags::kNone,
                         {},
                         {},
                         {},
                         {}}));
  REQUIRE(Files().Link("scratch:", "\\Device\\Scratch"));
  REQUIRE(State().LoadXEXImage("scratch:\\default.xex"));
  CHECK(Read(*Open("game:\\a.txt")) == "alpha\n");
  Insert(2);
  CHECK(Data() == "disc two");
  CHECK(Files().GetMounts().front().flags == fs::MountFlags::kNone);
  Insert(1);
  CHECK(Read(*Open("game:\\a.txt")) == "alpha\n");
  CHECK(Files().GetMounts().front().type == fs::ProviderType::kSTFS);
}

REX_TEST_CASE_METHOD(MultiDisc, "a swap from a provider launch comes back to the provider",
                     "[kernel][disc]") {
  auto source = std::make_shared<fs::test::MemoryProvider>();
  const std::vector<rex::u8> xex = rex::test::BuildDiscXEX(1, 2);
  source->AddFile("default.xex", {xex.begin(), xex.end()});
  source->AddFile("data.txt", "from the provider");
  title = std::make_unique<rex::kernel::TitleRuntime>();
  rex::test::UseImage(*title, code);
  REQUIRE(title->SetGameSource(source));
  REQUIRE(title->Load());
  CHECK(Data() == "from the provider");
  Insert(2);
  CHECK(Data() == "disc two");
  Insert(1);
  CHECK(Data() == "from the provider");
}

REX_TEST_CASE_METHOD(MultiDisc, "an unload waits for a swap and refuses it", "[kernel][disc]") {
  Load();
  // Disc 2 pauses with the mount table held. Disc 1, which is in already, pauses with only the
  // drive held, so nothing but the drive keeps the unload back.
  const rex::u32 disc = GENERATE(1u, 2u);
  std::atomic<bool> paused = false;
  std::atomic<bool> release = false;
  State().SetDiscCommitHook([&] {
    paused = true;
    while (!release) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  rex::kernel::TitleState& state = State();
  bool inserted = true;
  std::thread swap([&] { inserted = state.InsertDisc(disc, {}).has_value(); });
  while (!paused) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::atomic<bool> released_first = false;
  std::thread releaser([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    released_first = true;
    release = true;
  });
  title->Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(released_first);
  swap.join();
  releaser.join();
  CHECK_FALSE(inserted);
  CHECK_FALSE(title->IsLoaded());
  state.SetDiscCommitHook({});
  REQUIRE(title->Load());
  CHECK(Data() == "disc one");
}

REX_TEST_CASE_METHOD(MultiDisc, "a swap after the title removed the game: link",
                     "[kernel][disc]") {
  Load();
  Insert(2);
  REQUIRE(Files().Unlink("game:"));
  Insert(1);
  CHECK(Read(*Open("d:\\data.txt")) == "disc one");
  Insert(2);
  CHECK(Read(*Open("d:\\data.txt")) == "disc two");
}

REX_TEST_CASE_METHOD(MultiDisc, "a write overlay named by a relative step stays apart",
                     "[kernel][disc]") {
  WriteImage(folder.path / "disc1.iso", 1, "disc one");
  WriteImage(folder.path / "disc2.iso", 2, "disc two");
  REQUIRE(Paths().game_root.Set(folder.path / "disc1.iso"));
  REQUIRE(Paths().disc2_root.Set(folder.path / "disc2.iso"));
  std::filesystem::create_directories(folder.path / "writes" / "x");
  /** Puts the working folder back. */
  struct WorkingFolder {
    std::filesystem::path before = std::filesystem::current_path();
    ~WorkingFolder() { std::filesystem::current_path(before); }
  } const working;
  std::filesystem::current_path(folder.path / "writes");
  const std::string overlay = GENERATE(".", "x/..");
  REQUIRE(Paths().game_vfs_write_overlay.Set(overlay));
  Load();
  Insert(2);
  Open("game:\\two.txt", {.disposition = fs::Disposition::kCreate,
                          .access = fs::Access::kReadAccess | fs::Access::kWriteAccess});
  CHECK(std::filesystem::exists(folder.path / "writes_disc2" / "two.txt"));
  Insert(1);
  CHECK_FALSE(Files().Stat("game:\\two.txt"));
}
