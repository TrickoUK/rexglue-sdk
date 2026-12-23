/**
 * @file        tests/unit/filesystem/replace_model_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <rex/filesystem/directory.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_system_provider.h>

#include "filesystem/fixture.h"
#include "filesystem/memory_provider.h"

using namespace rex::filesystem;
using rex::filesystem::test::Fixture;
using rex::filesystem::test::MemoryProvider;
using rex::filesystem::test::ReadText;
using rex::filesystem::test::TempFolder;
using rex::filesystem::test::WriteHost;

namespace {

constexpr int kSources = 3;
constexpr int kOverlays = 2;
constexpr const char* kMount = "\\Device\\Model";

using Files = std::map<std::string, std::string>;

/**
 * Random Mount, Unmount, Replace, overlay, lock, open, read, write and list calls on one mount,
 * against a model of which files it must show.
 *
 * Source 0 writes into a VFS write overlay folder, which keeps them for good. Sources 1 and 2 take
 * a scratch folder from Replace, so their writes live as long as the file system keeps them.
 */
class Model {
 public:
  explicit Model(unsigned seed) : random_(seed) {
    for (int i = 0; i < kSources; ++i) {
      sources_[i] = std::make_shared<MemoryProvider>();
      base_[i] = {{"id.txt", "source " + std::to_string(i)},
                  {"shared.txt", "shared of source " + std::to_string(i)},
                  {"only" + std::to_string(i) + ".txt", "only " + std::to_string(i)}};
      for (const auto& [name, text] : base_[i]) {
        sources_[i]->AddFile(name, text);
      }
    }
    for (int i = 0; i < kOverlays; ++i) {
      overlay_files_[i] = {{"shared.txt", "shared of overlay " + std::to_string(i)},
                           {"mod" + std::to_string(i) + ".txt", "mod " + std::to_string(i)}};
      for (const auto& [name, text] : overlay_files_[i]) {
        WriteHost(overlay_folder_[i].path / name, text);
      }
    }
  }

  void Step() {
    switch (Pick(12)) {
      case 0:
        Mount();
        break;
      case 1:
        if (Pick(3) == 0) {
          Unmount();
        }
        break;
      case 2:
      case 3:
        Replace();
        break;
      case 4:
        ChangeOverlay();
        break;
      case 5:
        Lock();
        break;
      case 6:
        Hold();
        break;
      case 7:
      case 8:
        Write();
        break;
      default:
        break;
    }
    Check();
  }

 private:
  /** What the file system holds for one source: its writable layer. */
  struct Instance {
    bool writable = false;
    Files writes; /**< Only for a scratch source. Source 0 writes into persistent_. */
  };

  int Pick(int count) { return std::uniform_int_distribution<int>(0, count - 1)(random_); }

  MountEntry Entry(int source) {
    MountEntry entry;
    entry.path = kMount;
    entry.type = ProviderType::kProvider;
    entry.provider = sources_[source];
    if (source == 0) {
      entry.vfs_write_overlay = write_folder_.path / "writes";
    }
    return entry;
  }

  IFileSystem& System() { return fixture_.GetFileSystem(); }

  void Mount() {
    const int source = Pick(kSources);
    const auto mounted = System().Mount(Entry(source));
    if (current_) {
      REQUIRE_FALSE(mounted);
      CHECK(CodeOf(mounted.error()) == FileSystemError::kMountExists);
      return;
    }
    REQUIRE(mounted);
    current_ = source;
    instances_[source] = {.writable = source == 0, .writes = {}};
  }

  void Unmount() {
    const auto unmounted = System().Unmount(kMount);
    CHECK(unmounted.has_value() == current_.has_value());
    current_.reset();
    instances_.clear();
    overlays_.clear();
  }

  void Replace() {
    const int source = Pick(kSources);
    const bool commit = Pick(4) != 0;
    const std::filesystem::path scratch =
        source == 0 ? std::filesystem::path()
                    : write_folder_.path / ("scratch" + std::to_string(++scratches_));
    int asked = 0;
    const auto replaced = System().Replace(Entry(source), scratch, [&] {
      ++asked;
      return commit;
    });
    if (!current_) {
      REQUIRE_FALSE(replaced);
      CHECK(CodeOf(replaced.error()) == FileSystemError::kNoMount);
      CHECK(asked == 0);
      return;
    }
    CHECK(asked == 1);
    CHECK(replaced.has_value() == commit);
    if (!commit) {
      return;
    }
    current_ = source;
    if (!instances_.contains(source)) {
      instances_[source] = {.writable = true, .writes = {}};
    }
  }

  void ChangeOverlay() {
    const int overlay = Pick(kOverlays);
    const MountSource source{overlay_folder_[overlay].path, {}};
    const auto held = std::ranges::find(overlays_, overlay);
    if (!current_) {
      CHECK_FALSE(System().AddVFSOverlay(kMount, source));
    } else if (held == overlays_.end()) {
      REQUIRE(System().AddVFSOverlay(kMount, source));
      overlays_.insert(overlays_.begin(), overlay);
    } else {
      REQUIRE(System().RemoveVFSOverlay(kMount, source));
      overlays_.erase(held);
    }
  }

  /** A lock of the mounting thread never blocks its own operations, and Replace releases it. */
  void Lock() {
    const bool lock = Pick(2) == 0;
    const auto done = lock ? System().LockMount(kMount) : System().UnlockMount(kMount);
    CHECK(done.has_value() == current_.has_value());
  }

  void Hold() {
    if (!current_ || held_.size() >= 8) {
      held_.clear();
      return;
    }
    auto opened = System().Open(Path("id.txt"), {});
    REQUIRE(opened);
    held_.emplace_back(std::move(opened->file), Expected().at("id.txt"));
  }

  void Write() {
    if (!current_) {
      return;
    }
    const std::array<std::string, 3> names = {"shared.txt", "new.txt",
                                              "only" + std::to_string(*current_) + ".txt"};
    const std::string name = names[Pick(3)];
    const std::string text = "written " + std::to_string(++writes_done_);
    auto opened = System().Open(
        Path(name),
        {.disposition = Disposition::kOverwriteIf,
         .access = Access::kReadAccess | Access::kWriteAccess});
    Instance& instance = instances_.at(*current_);
    if (!instance.writable) {
      // A read only mount opens what exists for reading and refuses the overwrite or the create.
      CHECK_FALSE(opened);
      return;
    }
    REQUIRE(opened);
    REQUIRE(opened->file->Write(
        std::span(reinterpret_cast<const rex::u8*>(text.data()), text.size()), 0));
    (*current_ == 0 ? persistent_ : instance.writes)[name] = text;
  }

  static std::string Path(const std::string& name) { return std::string(kMount) + "\\" + name; }

  /** The files the mount shows: its writes, then the overlays from the first, then the source. */
  Files Expected() {
    const Instance& instance = instances_.at(*current_);
    Files files = *current_ == 0 ? persistent_ : instance.writes;
    for (const int overlay : overlays_) {
      files.insert(overlay_files_[overlay].begin(), overlay_files_[overlay].end());
    }
    files.insert(base_[*current_].begin(), base_[*current_].end());
    return files;
  }

  void Check() {
    for (const auto& [file, text] : held_) {
      CHECK(ReadText(*file) == text);
    }
    if (!current_) {
      CHECK(System().GetMounts().empty());
      return;
    }
    const Files expected = Expected();
    auto walk = System().List(kMount, "");
    REQUIRE(walk);
    std::set<std::string> listed;
    while (const auto info = (*walk)->Next()) {
      listed.insert(info->name);
    }
    std::set<std::string> names;
    for (const auto& [name, text] : expected) {
      names.insert(name);
      auto opened = System().Open(Path(name), {});
      REQUIRE(opened);
      CHECK(ReadText(*opened->file) == text);
    }
    CHECK(listed == names);
    CHECK(System().GetMounts().front().vfs_overlays.size() == overlays_.size());
  }

  std::mt19937 random_;
  std::array<std::shared_ptr<MemoryProvider>, kSources> sources_;
  std::array<Files, kSources> base_;
  std::array<TempFolder, kOverlays> overlay_folder_;
  std::array<Files, kOverlays> overlay_files_;
  TempFolder write_folder_;
  Fixture fixture_; /**< After the folders, so its mounts go first. */

  std::optional<int> current_;
  std::map<int, Instance> instances_; /**< The mounted source and the kept ones. */
  std::vector<int> overlays_;         /**< First wins. */
  Files persistent_;
  std::vector<std::pair<std::unique_ptr<IFile>, std::string>> held_;
  int scratches_ = 0;
  int writes_done_ = 0;
};

}  // namespace

REX_TEST_CASE("Random mount operations with Replace match a model", "[filesystem][replace]") {
  const unsigned seed = GENERATE(range(1u, 41u));
  INFO("seed " << seed);
  Model model(seed);
  for (int step = 0; step < 150; ++step) {
    INFO("step " << step);
    model.Step();
  }
}
