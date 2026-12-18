/**
 * @file        tests/unit/xam/save_sets_test.cpp
 * @brief       Save sets: set paths, the store, the switch journal and its recovery, damage,
 *              limits and the import into new sets (SAVE-MANAGEMENT-PLAN.md section 8). Every
 *              file is made up here.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "rex_test.h"

#include <rex/filesystem/file_system_factory.h>
#include <rex/filesystem/stfs.h>
#include <rex/kernel/types/content.h>

#include "base/module_group.h"
#include "fixture_dir.h"
#include "temp_folder.h"
#include "xam/save_sets.h"

namespace {

namespace fs = std::filesystem;
using rex::saves::SaveSetStore;

constexpr rex::u32 kTitle = 0x52455831;
constexpr const char* kXuid = "B13EBABEBABEBABE";
constexpr const char* kTid = "52455831";

void Put(const fs::path& path, std::string_view text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

std::string Get(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// Every file under a folder, relative path to contents (empty folders too); `skip` top-level
// names are left out.
std::map<std::string, std::string> Snapshot(const fs::path& root,
                                            const std::vector<std::string>& skip = {}) {
  std::map<std::string, std::string> files;
  if (!fs::exists(root)) {
    return files;
  }
  for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator();
       ++it) {
    const fs::path relative = it->path().lexically_relative(root);
    if (it.depth() == 0 && std::ranges::find(skip, relative.generic_string()) != skip.end()) {
      it.disable_recursion_pending();
      continue;
    }
    if (it->is_regular_file()) {
      files[relative.generic_string()] = Get(it->path());
    } else if (it->is_directory() && fs::is_empty(it->path())) {
      files[relative.generic_string() + "/"] = "";
    }
  }
  return files;
}

// A user folder as a game leaves it: a save, title settings, and what every set shares.
void MakeUserFolder(const fs::path& root, std::string_view tag) {
  Put(root / kXuid / kTid / "00000001" / "SLOT1" / "data.bin", std::format("progress {}", tag));
  Put(root / kXuid / kTid / "Headers" / "00000001" / "SLOT1.header", std::format("hdr {}", tag));
  Put(root / kTid / "profile" / "User" / "63E83FFF", std::format("settings {}", tag));
  Put(root / "0000000000000000" / kTid / "00000002" / "PACK" / "a.bin", "add-on");
  Put(root / "achievements" / "52455831.toml", "unlocked = 1");
  Put(root / "settings.toml", "[launch]\nmenu_timeout = 5\n");
  Put(root / "content_state.toml", "");
  Put(root / "cache" / "shaders.bin", "cache");
  Put(root / "console_history.txt", "help");
}

std::unique_ptr<SaveSetStore> OpenStore(const fs::path& root) {
  auto store = SaveSetStore::Open(root);
  REQUIRE(store);
  return std::move(*store);
}

struct FaultOff {
  FaultOff() = default;
  FaultOff(const FaultOff&) = delete;
  FaultOff& operator=(const FaultOff&) = delete;
  ~FaultOff() { rex::saves::testing::SetFaultAfterSteps(-1); }
};

// Copies the test package to path as a save of a title, owned by a made-up profile.
void WriteSavePackage(const fs::path& path, rex::u32 title_id, rex::u64 profile,
                      rex::kernel::XContentType type = rex::kernel::XContentType::kSavedGame) {
  fs::create_directories(path.parent_path());
  fs::copy_file(rex::test::GetFixtureFolder() / "stfs_con.bin", path,
                fs::copy_options::overwrite_existing);
  std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
  REQUIRE(stream.is_open());
  rex::filesystem::XContentPackageHeader header;
  stream.read(reinterpret_cast<char*>(&header), sizeof(header));
  REQUIRE(stream);
  header.metadata.execution_info.title_id = title_id;
  header.metadata.content_type = type;
  header.metadata.profile_id = profile;
  stream.seekp(0);
  stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
  REQUIRE(stream);
}

struct Factory {
  rex::ModuleGroup group;
  rex::filesystem::IFileSystemFactory* files = nullptr;
  Factory() {
    REQUIRE(group.Load("rexfilesystem").has_value());
    REQUIRE(group.Connect().has_value());
    files = group.Get<rex::filesystem::IFileSystemFactory>();
    REQUIRE(files != nullptr);
  }
};

bool HasFileWith(const fs::path& root, std::string_view text) {
  if (!fs::exists(root)) {
    return false;
  }
  for (const auto& entry : fs::recursive_directory_iterator(root)) {
    if (entry.is_regular_file() && Get(entry.path()) == text) {
      return true;
    }
  }
  return false;
}

}  // namespace

REX_TEST_CASE("Save set paths are the profile and title folders, nothing shared",
              "[xam][savesets]") {
  using rex::saves::IsSetPathName;
  CHECK(IsSetPathName("B13EBABEBABEBABE"));
  CHECK(IsSetPathName("e000000011112222"));
  CHECK(IsSetPathName("52455831"));
  CHECK_FALSE(IsSetPathName("0000000000000000"));
  CHECK_FALSE(IsSetPathName("achievements"));
  CHECK_FALSE(IsSetPathName("5245583"));
  CHECK_FALSE(IsSetPathName("5245583G"));
  CHECK_FALSE(IsSetPathName("saves"));

  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  Put(user.path / "ABCDEF01", "a file named as a title folder");
  CHECK(rex::saves::ListSetPaths(user.path) == std::vector<std::string>{kTid, kXuid});
}

REX_TEST_CASE("Opening the store registers the existing folder as Main save, moving nothing",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  const auto before = Snapshot(user.path);

  // A start without the menu only looks for a journal: nothing is written.
  REQUIRE(SaveSetStore::FinishPendingSwitch(user.path).value() == false);
  CHECK_FALSE(fs::exists(user.path / "saves"));
  CHECK(Snapshot(user.path) == before);

  auto store = OpenStore(user.path);
  CHECK(Snapshot(user.path, {"saves"}) == before);
  REQUIRE(store->GetSets().size() == 1);
  CHECK(store->GetSets()[0].id == "main");
  CHECK(store->GetSets()[0].name == "Main save");
  CHECK(store->GetSets()[0].active);
  CHECK(store->GetActiveId() == "main");
  CHECK(fs::exists(user.path / "saves" / "store.toml"));
  CHECK(fs::exists(user.path / "saves" / "main" / "set.toml"));
  CHECK_FALSE(fs::exists(user.path / "saves" / "main" / "data"));

  store.reset();
  store = OpenStore(user.path);
  CHECK(store->GetSets().size() == 1);
  CHECK(store->GetActiveId() == "main");
}

REX_TEST_CASE("Save set names are trimmed, checked and made unique", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenStore(user.path);
  CHECK(store->CheckName("") == "Enter a name.");
  CHECK(store->CheckName("   ") == "Enter a name.");
  CHECK(store->CheckName(std::string(32, 'a')).empty());
  CHECK_FALSE(store->CheckName(std::string(33, 'a')).empty());
  CHECK_FALSE(store->CheckName("tab\there").empty());
  CHECK_FALSE(store->CheckName("main SAVE").empty());  // taken, ignoring case
  CHECK(store->CheckName("main SAVE", "main").empty());

  auto id = store->Create("  Test level save  ");
  REQUIRE(id);
  const rex::saves::SetInfo* made = store->Find(*id);
  REQUIRE(made);
  CHECK(made->name == "Test level save");
  CHECK_FALSE(made->active);
  CHECK(fs::is_directory(user.path / "saves" / *id / "data"));
  CHECK_FALSE(store->Create("test LEVEL save"));

  CHECK(store->UniqueName("New save") == "New save");
  REQUIRE(store->Create("New save"));
  CHECK(store->UniqueName("New save") == "New save (2)");
  // A default name too long for its number is cut to fit.
  const std::string long_name(32, 'x');
  REQUIRE(store->Create(long_name));
  const std::string unique = store->UniqueName(long_name + " copy");
  CHECK(unique.size() == 32);
  CHECK(unique.ends_with(" (2)"));
  CHECK(store->CheckName(unique).empty());

  REQUIRE(store->Rename(*id, "Renamed"));
  CHECK(store->Find(*id)->name == "Renamed");
  CHECK_FALSE(store->Rename(*id, "main save"));
  CHECK(store->Find(*id)->name == "Renamed");
  CHECK(fs::exists(user.path / "saves" / *id / "set.toml"));
}

REX_TEST_CASE("A game has at most twenty save sets", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenStore(user.path);
  for (size_t i = 1; i < rex::saves::kMaxSets; ++i) {
    REQUIRE(store->Create(std::format("Set {}", i)));
  }
  CHECK(store->GetSets().size() == rex::saves::kMaxSets);
  CHECK_FALSE(store->CheckCanAdd().empty());
  CHECK_FALSE(store->Create("One more"));
  CHECK_FALSE(store->Duplicate("main", "One more"));
  CHECK(store->GetSets().size() == rex::saves::kMaxSets);
}

REX_TEST_CASE("Duplicate copies the active set's live files and a parked set's data",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  const auto live = Snapshot(user.path, {"saves"});
  auto store = OpenStore(user.path);

  auto copy = store->Duplicate("main", "Copy");
  REQUIRE(copy);
  const auto copied = Snapshot(user.path / "saves" / *copy / "data");
  CHECK(copied.size() == 3);
  CHECK(copied.at(std::format("{}/{}/00000001/SLOT1/data.bin", kXuid, kTid)) == "progress a");
  CHECK(copied.at(std::format("{}/profile/User/63E83FFF", kTid)) == "settings a");
  CHECK(Snapshot(user.path, {"saves"}) == live);
  CHECK(store->Find(*copy)->source == "copy");

  auto second = store->Duplicate(*copy, "Copy of copy");
  REQUIRE(second);
  CHECK(Snapshot(user.path / "saves" / *second / "data") == copied);
  for (const auto& entry : fs::directory_iterator(user.path / "saves")) {
    CHECK_FALSE(entry.path().filename().string().starts_with(".tmp-"));
  }
}

REX_TEST_CASE("Switching moves exactly the set paths, both ways", "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  const auto start = Snapshot(user.path, {"saves"});
  auto store = OpenStore(user.path);
  auto empty = store->Create("Empty");
  REQUIRE(empty);

  REQUIRE(store->Switch(*empty));
  CHECK(store->GetActiveId() == *empty);
  CHECK(rex::saves::ListSetPaths(user.path).empty());
  // What every set shares stays.
  CHECK(Get(user.path / "achievements" / "52455831.toml") == "unlocked = 1");
  CHECK(fs::exists(user.path / "0000000000000000" / kTid / "00000002" / "PACK" / "a.bin"));
  CHECK(Get(user.path / "settings.toml") == start.at("settings.toml"));
  CHECK(fs::exists(user.path / "cache" / "shaders.bin"));
  CHECK(Get(user.path / "saves" / "main" / "data" / kXuid / kTid / "00000001" / "SLOT1" /
            "data.bin") == "progress a");
  CHECK_FALSE(fs::exists(user.path / "saves" / "switch.toml"));

  // The game plays the empty set and writes a save of its own.
  Put(user.path / kXuid / kTid / "00000001" / "SLOT9" / "data.bin", "new game");
  REQUIRE(store->Switch("main"));
  CHECK(Snapshot(user.path, {"saves"}) == start);
  CHECK(Get(user.path / "saves" / *empty / "data" / kXuid / kTid / "00000001" / "SLOT9" /
            "data.bin") == "new game");
  CHECK_FALSE(fs::exists(user.path / "saves" / "main" / "data"));

  store.reset();
  store = OpenStore(user.path);
  CHECK(store->GetActiveId() == "main");
}

REX_TEST_CASE("A switch cut off at any step is finished at the next start", "[xam][savesets]") {
  FaultOff fault_off;
  // Two sets with a save of the same name, so that a move done twice would show.
  const auto make = [](const fs::path& root) -> std::string {
    MakeUserFolder(root, "a");
    auto store = OpenStore(root);
    auto other = store->Create("Other");
    REQUIRE(other);
    const fs::path data = root / "saves" / *other / "data";
    Put(data / kXuid / kTid / "00000001" / "SLOT1" / "data.bin", "progress b");
    Put(data / kXuid / "FFFE07D1" / "00000001" / "X" / "x.bin", "other title b");
    Put(data / "ABCDEF01" / "profile" / "x", "settings b");
    return *other;
  };
  rex::test::TempFolder model;
  const std::string model_id = make(model.path);
  const auto before = Snapshot(model.path, {"saves"});
  const auto before_parked = Snapshot(model.path / "saves" / model_id / "data");
  REQUIRE(OpenStore(model.path)->Switch(model_id));
  const auto after = Snapshot(model.path, {"saves"});
  const auto after_parked = Snapshot(model.path / "saves" / "main" / "data");
  const rex::i32 steps = rex::saves::testing::GetStepsTaken();
  REQUIRE(steps >= 7);

  for (rex::i32 n = 0; n <= steps; ++n) {
    CAPTURE(n);
    rex::test::TempFolder user;
    const std::string other = make(user.path);
    {
      auto store = OpenStore(user.path);
      rex::saves::testing::SetFaultAfterSteps(n);
      const bool done = store->Switch(other).has_value();
      rex::saves::testing::SetFaultAfterSteps(-1);
      CHECK(done == (n == steps));
    }
    // Every other start finishes it without the menu, the others as the store opens.
    if (n % 2 == 0) {
      REQUIRE(SaveSetStore::FinishPendingSwitch(user.path));
    }
    auto store = OpenStore(user.path);
    CHECK_FALSE(fs::exists(user.path / "saves" / "switch.toml"));
    if (n == 0) {
      CHECK(store->GetActiveId() == "main");
      CHECK(Snapshot(user.path, {"saves"}) == before);
      CHECK(Snapshot(user.path / "saves" / other / "data") == before_parked);
    } else {
      CHECK(store->GetActiveId() == other);
      CHECK(Snapshot(user.path, {"saves"}) == after);
      CHECK(Snapshot(user.path / "saves" / "main" / "data") == after_parked);
      CHECK_FALSE(fs::exists(user.path / "saves" / other / "data"));
    }
    CHECK_FALSE(fs::exists(user.path / "backups" / "switch-conflict"));
  }
}

REX_TEST_CASE("A switch never overwrites a path found at both ends; the journal's copy wins",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  std::string other;
  {
    auto store = OpenStore(user.path);
    auto made = store->Create("Other");
    REQUIRE(made);
    other = *made;
  }
  // A journal cut off in its second step, and the live folder already has the path being brought
  // back (put there by hand): the set's own copy goes live, the one in its way is kept aside.
  Put(user.path / "saves" / other / "data" / kTid / "profile" / "x", "parked copy");
  Put(user.path / "saves" / "switch.toml",
      std::format("format = 1\nfrom = \"main\"\nto = \"{}\"\nstep = \"unpark\"\npark = []\n"
                  "unpark = [\"{}\"]\n",
                  other, kTid));
  REQUIRE(SaveSetStore::FinishPendingSwitch(user.path).value());
  CHECK(Get(user.path / kTid / "profile" / "x") == "parked copy");
  CHECK(HasFileWith(user.path / "backups" / "switch-conflict", "settings a"));
  CHECK(OpenStore(user.path)->GetActiveId() == other);
}

REX_TEST_CASE("Parking keeps the live files, never an older parked copy", "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "new");
  std::string other;
  {
    auto store = OpenStore(user.path);
    auto made = store->Create("Other");
    REQUIRE(made);
    other = *made;
  }
  // An old copy of the live profile left in the active set's parked folder.
  Put(user.path / "saves" / "main" / "data" / kXuid / kTid / "00000001" / "SLOT1" / "data.bin",
      "progress old");
  {
    auto store = OpenStore(user.path);
    auto switched = store->Switch(other);
    REQUIRE_FALSE(switched);
    CHECK(switched.error().message.contains("still has parked files"));
    CHECK(store->GetActiveId() == "main");
    CHECK_FALSE(fs::exists(user.path / "saves" / "switch.toml"));
  }
  CHECK(Get(user.path / kXuid / kTid / "00000001" / "SLOT1" / "data.bin") == "progress new");
  // A cut-off park that meets one (put there while it was cut off): the live copy is parked, the
  // old one kept aside.
  Put(user.path / "saves" / "switch.toml",
      std::format("format = 1\nfrom = \"main\"\nto = \"{}\"\nstep = \"park\"\npark = [\"{}\"]\n"
                  "unpark = []\n",
                  other, kXuid));
  REQUIRE(SaveSetStore::FinishPendingSwitch(user.path).value());
  CHECK(Get(user.path / "saves" / "main" / "data" / kXuid / kTid / "00000001" / "SLOT1" /
            "data.bin") == "progress new");
  CHECK(HasFileWith(user.path / "backups" / "switch-conflict", "progress old"));
}

REX_TEST_CASE("Delete keeps the active and picked sets and moves others to the backups",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  auto store = OpenStore(user.path);
  CHECK_FALSE(store->Delete("main"));
  auto picked = store->Create("Picked");
  REQUIRE(picked);
  CHECK_FALSE(store->Delete(*picked, *picked));
  Put(user.path / "saves" / *picked / "data" / kXuid / "x.bin", "keep me");
  REQUIRE(store->Delete(*picked));
  CHECK(store->Find(*picked) == nullptr);
  CHECK_FALSE(fs::exists(user.path / "saves" / *picked));
  CHECK(HasFileWith(user.path / "backups" / "deleted-sets", "keep me"));
  CHECK(Get(user.path / kXuid / kTid / "00000001" / "SLOT1" / "data.bin") == "progress a");

  for (int i = 0; i < 7; ++i) {
    auto made = store->Create(std::format("Gone {}", i));
    REQUIRE(made);
    REQUIRE(store->Delete(*made));
  }
  CHECK(std::distance(fs::directory_iterator(user.path / "backups" / "deleted-sets"),
                      fs::directory_iterator()) ==
        static_cast<std::ptrdiff_t>(rex::saves::kDeletedSetsKept));
}

REX_TEST_CASE("Damaged save set folders are listed, never removed", "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  std::string broken;
  {
    auto store = OpenStore(user.path);
    auto made = store->Create("Broken");
    REQUIRE(made);
    broken = *made;
  }
  const fs::path saves = user.path / "saves";
  Put(saves / broken / "set.toml", "name = [unterminated");
  Put(saves / "20240101-101010" / "data" / kXuid / "x.bin", "orphan");
  Put(saves / "20240202-202020" / "set.toml", "format = 1\nname = \"No data\"\n");
  Put(saves / "notes.txt", "a note");
  fs::create_directories(saves / "odd folder");

  auto store = OpenStore(user.path);
  CHECK(store->GetSets().size() == 4);
  const rex::saves::SetInfo* unnamed = store->Find(broken);
  REQUIRE(unnamed);
  CHECK(unnamed->metadata_damaged);
  CHECK(unnamed->name == std::format("Unnamed save ({})", broken));
  const rex::saves::SetInfo* orphan = store->Find("20240101-101010");
  REQUIRE(orphan);
  CHECK(orphan->name == "Recovered save 2024-01-01 10:10");
  const rex::saves::SetInfo* no_data = store->Find("20240202-202020");
  REQUIRE(no_data);
  CHECK(no_data->data_missing);
  CHECK(fs::exists(saves / "notes.txt"));
  CHECK(fs::exists(saves / "odd folder"));

  REQUIRE(store->Rename(broken, "Mended"));
  CHECK_FALSE(store->Find(broken)->metadata_damaged);
  CHECK(store->Find(broken)->name == "Mended");
  REQUIRE(store->Delete("20240101-101010"));
}

REX_TEST_CASE("A lost store makes the one unparked set active, or the live saves a set",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  const auto live = Snapshot(user.path, {"saves"});
  {
    auto store = OpenStore(user.path);
    REQUIRE(store->Create("Parked"));
  }
  fs::remove(user.path / "saves" / "store.toml");
  {
    auto store = OpenStore(user.path);
    CHECK(store->GetActiveId() == "main");
    CHECK(store->GetSets().size() == 2);
  }
  Put(user.path / "saves" / "store.toml", "this is not toml [");
  CHECK(OpenStore(user.path)->GetActiveId() == "main");

  // Two sets without parked data: neither can be told to hold the live saves.
  fs::remove_all(user.path / "saves" / "main");
  fs::remove(user.path / "saves" / "store.toml");
  Put(user.path / "saves" / "20250101-000000" / "set.toml", "format = 1\nname = \"A\"\n");
  Put(user.path / "saves" / "20250101-000001" / "set.toml", "format = 1\nname = \"B\"\n");
  auto store = OpenStore(user.path);
  const rex::saves::SetInfo* active = store->Find(store->GetActiveId());
  REQUIRE(active);
  CHECK(active->name == "Recovered active save");
  CHECK(Snapshot(user.path, {"saves"}) == live);
}

REX_TEST_CASE("A damaged switch journal is refused and kept, nothing moved", "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  OpenStore(user.path).reset();
  const auto live = Snapshot(user.path, {"saves"});
  Put(user.path / "saves" / "switch.toml", "step = 3");
  auto finished = SaveSetStore::FinishPendingSwitch(user.path);
  REQUIRE_FALSE(finished);
  CHECK(finished.error().message.contains("cannot be read"));
  CHECK_FALSE(SaveSetStore::Open(user.path));
  CHECK(Get(user.path / "saves" / "switch.toml") == "step = 3");
  CHECK_FALSE(fs::exists(user.path / "backups"));
  CHECK(Snapshot(user.path, {"saves"}) == live);
}

REX_TEST_CASE("The set for this start is made active, or the start is refused", "[xam][savesets]") {
  FaultOff fault_off;
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  std::string other;
  {
    auto store = OpenStore(user.path);
    auto made = store->Create("Other");
    REQUIRE(made);
    other = *made;
  }
  const auto live = Snapshot(user.path, {"saves"});
  auto store = OpenStore(user.path);
  // No such set: refused, nothing moved.
  auto missing = rex::saves::ApplyChoice(*store, "Nope");
  REQUIRE_FALSE(missing);
  CHECK(missing.error().message.contains("no save set 'Nope'"));
  // A switch that stops before its journal: refused, the old set still live.
  rex::saves::testing::SetFaultAfterSteps(0);
  REQUIRE_FALSE(rex::saves::ApplyChoice(*store, "Other"));
  rex::saves::testing::SetFaultAfterSteps(-1);
  CHECK(store->GetActiveId() == "main");
  CHECK(Snapshot(user.path, {"saves"}) == live);
  // One that stops part way is finished from its journal and goes on.
  rex::saves::testing::SetFaultAfterSteps(2);
  REQUIRE(rex::saves::ApplyChoice(*store, "Other"));
  rex::saves::testing::SetFaultAfterSteps(-1);
  CHECK(store->GetActiveId() == other);
  CHECK_FALSE(store->Find(other)->last_played.empty());
  // By name or id; the active one (empty) is kept.
  REQUIRE(rex::saves::ApplyChoice(*store, "main"));
  CHECK(store->GetActiveId() == "main");
  REQUIRE(rex::saves::ApplyChoice(*store, ""));
  CHECK(store->GetActiveId() == "main");
  CHECK(Snapshot(user.path, {"saves"}) == live);
}

REX_TEST_CASE("One process at a time changes the save sets", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto first = OpenStore(user.path);
  auto second = SaveSetStore::Open(user.path);
  REQUIRE_FALSE(second);
  CHECK(second.error().message.contains("in use"));
  CHECK(rex::saves::IsInUse(second.error()));
  first.reset();
  CHECK(SaveSetStore::Open(user.path));
}

REX_TEST_CASE("A lock file that cannot be opened is no other window's lock", "[xam][savesets]") {
  rex::test::TempFolder user;
  OpenStore(user.path).reset();
  const fs::path lock = user.path / "saves" / ".lock";
  REQUIRE(fs::exists(lock));
  fs::permissions(lock, fs::perms::owner_read);
  if (std::ofstream(lock, std::ios::app).is_open()) {
    fs::permissions(lock, fs::perms::owner_read | fs::perms::owner_write);
    SKIP("permissions are not enforced for this user");
  }
  auto opened = SaveSetStore::Open(user.path, 1.0);
  fs::permissions(lock, fs::perms::owner_read | fs::perms::owner_write);
  REQUIRE_FALSE(opened);
  CHECK_FALSE(rex::saves::IsInUse(opened.error()));
  CHECK(opened.error().message.contains(".lock"));
}

REX_TEST_CASE("An import makes one new set per console profile and consumes the packages",
              "[xam][savesets]") {
  Factory factory;
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  const auto live = Snapshot(user.path, {"saves", "import"});
  const fs::path drop = user.path / "import";
  WriteSavePackage(drop / "one" / "SLOT1", kTitle, 0xE000000011112222);
  WriteSavePackage(drop / "one" / "SLOT2", kTitle, 0xE000000011112222);
  WriteSavePackage(drop / "two" / "SLOT1", kTitle, 0xE000000033334444);
  WriteSavePackage(drop / "other" / "SLOT1", 0x52455832, 0xE000000011112222);
  WriteSavePackage(drop / "addon" / "PACK", kTitle, 0,
                   rex::kernel::XContentType::kMarketplaceContent);

  const rex::saves::WaitingImports waiting =
      rex::saves::ListWaitingImports(*factory.files, drop, kTitle);
  CHECK(waiting.packages.size() == 3);
  CHECK(waiting.ignored == 2);

  auto store = OpenStore(user.path);
  auto result = store->ImportIntoNewSets(*factory.files, drop, kTitle, "Xbox save 18 Dec 2026");
  REQUIRE(result);
  CHECK(result->imported == 3);
  REQUIRE(result->set_ids.size() == 2);
  CHECK(store->Find(result->set_ids[0])->name == "Xbox save 18 Dec 2026");
  CHECK(store->Find(result->set_ids[1])->name == "Xbox save 18 Dec 2026 (2)");
  CHECK(store->Find(result->set_ids[0])->source == "console-import");
  CHECK(store->GetActiveId() == "main");
  const fs::path first = user.path / "saves" / result->set_ids[0] / "data" / kXuid / kTid;
  CHECK(fs::is_directory(first / "00000001" / "SLOT1"));
  CHECK(fs::is_directory(first / "00000001" / "SLOT2"));
  CHECK(fs::exists(first / "Headers" / "00000001" / "SLOT1.header"));
  const fs::path second = user.path / "saves" / result->set_ids[1] / "data" / kXuid / kTid;
  CHECK(fs::is_directory(second / "00000001" / "SLOT1"));
  CHECK_FALSE(fs::exists(second / "00000001" / "SLOT2"));
  // The live saves are untouched; the packages of other titles and the add-on stay.
  CHECK(Snapshot(user.path, {"saves", "import", "backups"}) == live);
  CHECK_FALSE(fs::exists(drop / "one" / "SLOT1"));
  CHECK_FALSE(fs::exists(drop / "two" / "SLOT1"));
  CHECK(fs::exists(drop / "other" / "SLOT1"));
  CHECK(fs::exists(drop / "addon" / "PACK"));
  CHECK(rex::saves::ListWaitingImports(*factory.files, drop, kTitle).packages.empty());
  CHECK_FALSE(store->ImportIntoNewSets(*factory.files, drop, kTitle, "Again"));
}

REX_TEST_CASE("An import into a new set that cannot be put in place leaves the packages",
              "[xam][savesets]") {
  FaultOff fault_off;
  Factory factory;
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  const fs::path drop = user.path / "import";
  WriteSavePackage(drop / "SLOT1", kTitle, 0xE000000011112222);
  auto store = OpenStore(user.path);
  rex::saves::testing::SetFaultAfterSteps(0);  // stops before the set's details are written
  REQUIRE_FALSE(store->ImportIntoNewSets(*factory.files, drop, kTitle, "Xbox save"));
  rex::saves::testing::SetFaultAfterSteps(-1);
  CHECK(fs::exists(drop / "SLOT1"));
  CHECK_FALSE(fs::exists(drop / "done"));
  CHECK(store->GetSets().size() == 1);
  for (const auto& entry : fs::directory_iterator(user.path / "saves")) {
    CHECK_FALSE(entry.path().filename().string().starts_with(".tmp-"));
  }
  // The next try imports it.
  auto again = store->ImportIntoNewSets(*factory.files, drop, kTitle, "Xbox save");
  REQUIRE(again);
  CHECK(again->imported == 1);
  CHECK_FALSE(fs::exists(drop / "SLOT1"));
  const std::string details = Get(user.path / "saves" / again->set_ids[0] / "set.toml");
  CHECK(
      (details.contains("packages = [ 'SLOT1' ]") || details.contains("packages = [ \"SLOT1\" ]")));
}

REX_TEST_CASE("Duplicate copies the files a link points at, never the link", "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  Put(user.path / "elsewhere" / "save.bin", "outside");
  fs::create_symlink(user.path / "elsewhere" / "save.bin", user.path / kXuid / "linked.bin");
  auto store = OpenStore(user.path);
  auto copy = store->Duplicate("main", "Copy");
  REQUIRE(copy);
  const fs::path copied = user.path / "saves" / *copy / "data" / kXuid / "linked.bin";
  CHECK_FALSE(fs::is_symlink(copied));
  CHECK(Get(copied) == "outside");
  Put(copied, "changed in the copy");
  CHECK(Get(user.path / "elsewhere" / "save.bin") == "outside");
}

REX_TEST_CASE("An import into the active set backs up the save it replaces", "[xam][savesets]") {
  Factory factory;
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  const fs::path drop = user.path / "import";
  WriteSavePackage(drop / "SLOT1", kTitle, 0xE000000011112222);
  auto store = OpenStore(user.path);
  auto result = store->ImportIntoActive(*factory.files, drop, kTitle);
  REQUIRE(result);
  CHECK(result->imported == 1);
  CHECK_FALSE(fs::exists(user.path / kXuid / kTid / "00000001" / "SLOT1" / "data.bin"));
  CHECK(HasFileWith(user.path / "backups" / kTid, "progress a"));
  CHECK(store->GetSets().size() == 1);
}
