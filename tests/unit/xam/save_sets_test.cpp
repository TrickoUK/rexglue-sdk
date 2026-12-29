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
#include "scoped_env.h"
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

// ---- player names (PLAYER-NAME-PLAN.md) ----

namespace {

// A set's details as they are on disk, or with a player name edited in by hand.
fs::path SetToml(const fs::path& root, std::string_view id) {
  return root / "saves" / std::string(id) / "set.toml";
}

bool Played(const SaveSetStore& store, std::string_view id) {
  const rex::saves::SetInfo* set = store.Find(id);
  REQUIRE(set);
  return set->played;
}

std::string PlayerOf(const SaveSetStore& store, std::string_view id) {
  const rex::saves::SetInfo* set = store.Find(id);
  REQUIRE(set);
  return rex::saves::PlayerNameOf(*set);
}

}  // namespace

REX_TEST_CASE("A player name is 1 to 15 letters, digits and spaces", "[xam][savesets]") {
  using rex::saves::CheckPlayerName;
  CHECK(CheckPlayerName("a").empty());
  CHECK(CheckPlayerName("Ab 9 Zz").empty());
  CHECK(CheckPlayerName(std::string(15, 'x')).empty());
  CHECK(CheckPlayerName("  " + std::string(15, 'x') + "  ").empty());  // trimmed first
  CHECK_FALSE(CheckPlayerName(std::string(16, 'x')).empty());
  CHECK_FALSE(CheckPlayerName("").empty());
  CHECK_FALSE(CheckPlayerName("   ").empty());
  CHECK_FALSE(CheckPlayerName("a_b").empty());
  CHECK_FALSE(CheckPlayerName("a-b").empty());
  CHECK_FALSE(CheckPlayerName("a\tb").empty());
  CHECK_FALSE(CheckPlayerName("Zo\xC3\xAB").empty());
}

REX_TEST_CASE("A new set takes a player name, which two sets may share", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenStore(user.path);
  auto one = store->Create("One", "  Max Power ");
  auto two = store->Create("Two", "Max Power");
  auto plain = store->Create("Plain");
  REQUIRE(one);
  REQUIRE(two);
  REQUIRE(plain);
  CHECK(PlayerOf(*store, *one) == "Max Power");
  CHECK(PlayerOf(*store, *two) == "Max Power");
  CHECK(PlayerOf(*store, *plain) == "User");
  CHECK_FALSE(store->Create("Three", "no_symbols"));
  CHECK(store->Find("Three") == nullptr);
  CHECK(Get(SetToml(user.path, *one)).contains("player_name"));
  REQUIRE(store->SetPlayerName(*one, "Other 2"));
  CHECK(PlayerOf(*store, *one) == "Other 2");
  CHECK_FALSE(store->SetPlayerName(*one, std::string(16, 'x')));
  CHECK(PlayerOf(*store, *one) == "Other 2");
}

REX_TEST_CASE("A set without a player name, or with a bad one, is User", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenStore(user.path);
  for (const std::string_view line :
       {"", "player_name = \"no_symbols\"\n", "player_name = 7\n",
        "player_name = \"sixteen letters x\"\n", "player_name = \"\"\n"}) {
    CAPTURE(line);
    Put(SetToml(user.path, "main"), std::format("format = 1\nname = \"Main save\"\n{}", line));
    store->Reload();
    CHECK(store->Find("main")->player_name.empty());
    CHECK(PlayerOf(*store, "main") == "User");
    CHECK_FALSE(store->Find("main")->metadata_damaged);
    CHECK(rex::saves::ReadActivePlayerName(user.path) == "User");
  }
}

REX_TEST_CASE("The player name locks once a set has been played", "[xam][savesets]") {
  Factory factory;
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  const fs::path drop = user.path / "import";
  WriteSavePackage(drop / "SLOT1", kTitle, 0xE000000011112222);
  auto store = OpenStore(user.path);

  // The saves that were there before save sets.
  CHECK(Played(*store, "main"));
  auto refused = store->SetPlayerName("main", "Max");
  REQUIRE_FALSE(refused);
  CHECK(refused.error().message == rex::saves::kPlayerNameLocked);
  CHECK_FALSE(Get(SetToml(user.path, "main")).contains("player_name"));

  // A blank and an imported set can be renamed until they are played.
  auto blank = store->Create("Blank");
  auto imported = store->ImportIntoNewSets(*factory.files, drop, kTitle, "Imported", "Old Tag");
  REQUIRE(blank);
  REQUIRE(imported);
  const std::string console = imported->set_ids.at(0);
  CHECK(PlayerOf(*store, console) == "Old Tag");
  for (const std::string& id : {*blank, console}) {
    CAPTURE(id);
    CHECK_FALSE(Played(*store, id));
    REQUIRE(store->SetPlayerName(id, "Max"));
  }

  // Copies of them too, until they are played.
  auto blank_copy = store->Duplicate(*blank, "Blank copy");
  auto console_copy = store->Duplicate(console, "Imported copy");
  REQUIRE(blank_copy);
  REQUIRE(console_copy);
  for (const std::string& id : {*blank_copy, *console_copy}) {
    CAPTURE(id);
    CHECK_FALSE(Played(*store, id));
    CHECK(PlayerOf(*store, id) == "Max");
    CHECK_FALSE(Get(SetToml(user.path, id)).contains("used"));
    REQUIRE(store->SetPlayerName(id, "Max 2"));
  }

  for (const std::string& id : {*blank, console}) {
    CAPTURE(id);
    store->MarkPlayed(id);
    CHECK(Played(*store, id));
    CHECK_FALSE(store->SetPlayerName(id, "New"));
    CHECK(PlayerOf(*store, id) == "Max");
    // A title tested with a changed name lifts the lock.
    CHECK(rex::saves::PlayerNameRefusal(*store->Find(id), true).empty());
    REQUIRE(store->SetPlayerName(id, "Tested", true));
    CHECK(PlayerOf(*store, id) == "Tested");
    CHECK(Played(*store, id));
  }
  // The copy of a played set carries the name and the lock, on disk.
  auto played_copy = store->Duplicate(*blank, "Played copy");
  REQUIRE(played_copy);
  CHECK(Played(*store, *played_copy));
  CHECK(PlayerOf(*store, *played_copy) == "Tested");
  CHECK(Get(SetToml(user.path, *played_copy)).contains("used = true"));
  CHECK_FALSE(store->SetPlayerName(*played_copy, "New"));
}

REX_TEST_CASE("A copy of a set locked by a rule is locked", "[xam][savesets]") {
  rex::test::TempFolder user;
  MakeUserFolder(user.path, "a");
  auto store = OpenStore(user.path);

  // Main save, which has no key saying so.
  auto of_main = store->Duplicate("main", "Of main");
  // A blank set that already holds files.
  auto blank = store->Create("Blank");
  REQUIRE(blank);
  CHECK_FALSE(Played(*store, *blank));
  Put(user.path / "saves" / *blank / "data" / kXuid / "x.bin", "written");
  // The store looks at the files again before it changes a name.
  CHECK_FALSE(store->SetPlayerName(*blank, "Max"));
  CHECK(Played(*store, *blank));
  auto of_blank = store->Duplicate(*blank, "Of blank");
  // A recovered set.
  Put(user.path / "saves" / "20240101-101010" / "data" / kXuid / "x.bin", "orphan");
  store->Reload();
  CHECK(Played(*store, "20240101-101010"));
  auto of_recovered = store->Duplicate("20240101-101010", "Of recovered");
  for (const auto* copy : {&of_main, &of_blank, &of_recovered}) {
    REQUIRE(*copy);
    CHECK(Played(*store, **copy));
    CHECK(Get(SetToml(user.path, **copy)).contains("used = true"));
  }
}

REX_TEST_CASE("In doubt a set counts as played", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenStore(user.path);
  const auto with = [&](std::string_view keys, bool files) {
    CAPTURE(keys, files);
    const fs::path dir = user.path / "saves" / "20250101-000000";
    fs::remove_all(dir);
    fs::create_directories(dir / "data" / "empty folder");
    Put(dir / "set.toml", std::format("format = 1\nname = \"A\"\n{}", keys));
    if (files) {
      Put(dir / "data" / kXuid / "x.bin", "x");
    }
    store->Reload();
    return Played(*store, "20250101-000000");
  };
  CHECK_FALSE(with("source = \"new\"\n", false));  // empty folders are no files
  CHECK(with("source = \"new\"\n", true));
  CHECK_FALSE(with("source = \"console-import\"\n", true));
  CHECK(with("source = \"new\"\nused = false\n", false));
  CHECK(with("source = \"new\"\nlast_played = 5\n", false));
  CHECK(with("source = \"new\"\nlast_played = \"\"\n", false));
  CHECK(with("source = \"console-import\"\nlast_played = \"2026-01-01 00:00:00\"\n", true));
  CHECK(with("", false));  // no source
  CHECK_FALSE(with("source = \"existing\"\n", false));  // a first start: nothing saved yet
  CHECK(with("source = \"existing\"\n", true));
  CHECK(with("source = \"recovered\"\n", false));
  CHECK(with("source = \"something\"\n", false));
  // A copy made before copies carried the name may hold a played set's saves.
  CHECK(with("source = \"copy\"\n", true));
  CHECK_FALSE(with("source = \"copy\"\n", false));
  CHECK_FALSE(with("source = \"copy\"\nplayer_name = \"User\"\n", true));
}

REX_TEST_CASE("The player name stays through every write of a set", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenStore(user.path);
  auto made = store->Create("Kept", "Max");
  REQUIRE(made);
  const std::string id = *made;
  REQUIRE(store->Rename(id, "Renamed"));
  CHECK(PlayerOf(*store, id) == "Max");
  store->MarkPlayed(id);
  CHECK(PlayerOf(*store, id) == "Max");
  auto copy = store->Duplicate(id, "Copy");
  REQUIRE(copy);
  CHECK(PlayerOf(*store, *copy) == "Max");
  REQUIRE(store->Switch(id));
  REQUIRE(store->Switch("main"));
  store.reset();
  // Repair, as a lost store makes it.
  fs::remove(user.path / "saves" / "store.toml");
  store = OpenStore(user.path);
  CHECK(PlayerOf(*store, id) == "Max");

  // Damaged details (no name): the action is refused, whatever the title setting, and the
  // rename that mends them keeps the keys.
  Put(SetToml(user.path, id), "format = 1\nplayer_name = \"Max\"\nused = true\n");
  store->Reload();
  REQUIRE(store->Find(id)->metadata_damaged);
  for (const bool editable : {false, true}) {
    auto refused = store->SetPlayerName(id, "New", editable);
    REQUIRE_FALSE(refused);
    CHECK(refused.error().message == rex::saves::kPlayerNameDamaged);
  }
  CHECK(Get(SetToml(user.path, id)) == "format = 1\nplayer_name = \"Max\"\nused = true\n");
  REQUIRE(store->Rename(id, "Mended"));
  CHECK(PlayerOf(*store, id) == "Max");
  CHECK(Played(*store, id));
  CHECK(Get(SetToml(user.path, id)).contains("used = true"));
}

// ---- the default player name (saves.default_player_name_file) ----

namespace {

std::unique_ptr<SaveSetStore> OpenWithDefault(const fs::path& root, std::string_view name) {
  auto store = SaveSetStore::Open(root, 0.0, name);
  REQUIRE(store);
  return std::move(*store);
}

}  // namespace

#if !REX_PLATFORM_WIN32  // HOME is not the home folder on Windows
REX_TEST_CASE("The default player name is the first line of its file", "[xam][savesets]") {
  using rex::saves::ReadDefaultPlayerName;
  rex::test::TempFolder home;
  const rex::test::ScopedEnv env("HOME", home.path.string().c_str());
  const fs::path file = home.path / ".name";
  CHECK(ReadDefaultPlayerName("").empty());
  CHECK(ReadDefaultPlayerName("~/.name").empty());  // no such file
  for (const std::string_view text : {"Night Rider", "  Night Rider \n", "Night Rider\r\nmore_\n",
                                      "\xEF\xBB\xBFNight Rider\n"}) {
    CAPTURE(text);
    Put(file, text);
    CHECK(ReadDefaultPlayerName("~/.name") == "Night Rider");
    CHECK(ReadDefaultPlayerName(file) == "Night Rider");
  }
  Put(file, "Max\n" + std::string(1000, 'x'));
  CHECK(ReadDefaultPlayerName("~/.name") == "Max");
  for (const std::string& text :
       {std::string(), std::string("\nMax\n"), std::string("no_symbols"), std::string("Zo\xC3\xAB"),
        std::string(16, 'x'), std::string(1000, 'x')}) {
    CAPTURE(text);
    Put(file, text);
    CHECK(ReadDefaultPlayerName("~/.name").empty());
  }
  fs::remove(file);
  fs::create_directories(file);
  CHECK(ReadDefaultPlayerName("~/.name").empty());  // a folder
}
#endif

REX_TEST_CASE("A first start gives Main save the default player name for good",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  {
    auto store = OpenWithDefault(user.path, "Night Rider");
    CHECK(PlayerOf(*store, "main") == "Night Rider");
    CHECK_FALSE(Played(*store, "main"));
    // Shown only: opening the menu writes no name.
    CHECK_FALSE(Get(SetToml(user.path, "main")).contains("player_name"));
  }
  {
    // Not started yet, so it follows the file.
    auto store = OpenWithDefault(user.path, "Max");
    CHECK(PlayerOf(*store, "main") == "Max");
    REQUIRE(rex::saves::ApplyChoice(*store, ""));
    CHECK(Played(*store, "main"));
  }
  CHECK(rex::saves::ReadActivePlayerName(user.path) == "Max");
  for (const std::string_view later : {"Other", ""}) {
    CAPTURE(later);
    auto store = OpenWithDefault(user.path, later);
    REQUIRE(rex::saves::ApplyChoice(*store, ""));
    CHECK(PlayerOf(*store, "main") == "Max");
    CHECK(rex::saves::ReadActivePlayerName(user.path) == "Max");
  }
}

REX_TEST_CASE("Saves played without a name stay User with a default player name",
              "[xam][savesets]") {
  const auto stays_user = [](const fs::path& root) {
    auto store = OpenWithDefault(root, "Night Rider");
    CHECK(PlayerOf(*store, "main") == "User");
    REQUIRE(rex::saves::ApplyChoice(*store, ""));
    CHECK(PlayerOf(*store, "main") == "User");
    CHECK(rex::saves::ReadActivePlayerName(root) == "User");
    CHECK_FALSE(Get(SetToml(root, "main")).contains("player_name"));
  };
  SECTION("saves from before save sets") {
    rex::test::TempFolder user;
    MakeUserFolder(user.path, "a");
    stays_user(user.path);
  }
  SECTION("played, no files") {
    rex::test::TempFolder user;
    OpenStore(user.path)->MarkPlayed("main");
    stays_user(user.path);
  }
  SECTION("files that appear while the store is open") {
    rex::test::TempFolder user;
    auto store = OpenWithDefault(user.path, "Night Rider");
    REQUIRE(PlayerOf(*store, "main") == "Night Rider");
    MakeUserFolder(user.path, "a");
    store->MarkPlayed("main");
    CHECK(PlayerOf(*store, "main") == "User");
  }
  SECTION("parked files beside the active set") {
    rex::test::TempFolder user;
    OpenStore(user.path);
    Put(user.path / "saves" / "main" / "data" / kXuid / "x.bin", "stranded");
    stays_user(user.path);
  }
}

REX_TEST_CASE("A set not played keeps waiting for the default name when parked or copied",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  std::string other;
  std::string copy;
  {
    auto store = OpenWithDefault(user.path, "Night Rider");
    auto made = store->Create("Other", "Max");
    auto copied = store->Duplicate("main", "Copy");
    REQUIRE(made);
    REQUIRE(copied);
    other = *made;
    copy = *copied;
    CHECK(PlayerOf(*store, other) == "Max");  // a name of its own
    REQUIRE(rex::saves::ApplyChoice(*store, other));
    CHECK(PlayerOf(*store, other) == "Max");
  }
  auto store = OpenWithDefault(user.path, "New");
  for (const std::string& id : {std::string("main"), copy}) {
    CAPTURE(id);
    CHECK_FALSE(Played(*store, id));
    CHECK(PlayerOf(*store, id) == "New");
    CHECK_FALSE(Get(SetToml(user.path, id)).contains("used"));
  }
  REQUIRE(rex::saves::ApplyChoice(*store, "main"));
  CHECK(rex::saves::ReadActivePlayerName(user.path) == "New");
}

REX_TEST_CASE("An old import without a player name is User, shown and played",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenWithDefault(user.path, "Night Rider");
  const std::string id = "20250101-000000";
  Put(SetToml(user.path, id), "format = 1\nname = \"Old\"\nsource = \"console-import\"\n");
  Put(user.path / "saves" / id / "data" / kXuid / "x.bin", "x");
  store->Reload();
  CHECK_FALSE(Played(*store, id));
  CHECK(PlayerOf(*store, id) == "User");
  auto copy = store->Duplicate(id, "Copy");
  REQUIRE(copy);
  CHECK(PlayerOf(*store, *copy) == "User");
  CHECK_FALSE(Played(*store, *copy));  // its name can still be changed
  REQUIRE(rex::saves::ApplyChoice(*store, id));
  CHECK(PlayerOf(*store, id) == "User");
  CHECK(rex::saves::ReadActivePlayerName(user.path) == "User");
}

REX_TEST_CASE("Console saves imported into an empty active set get the default player name",
              "[xam][savesets]") {
  Factory factory;
  for (const bool named : {true, false}) {
    CAPTURE(named);
    rex::test::TempFolder user;
    const fs::path drop = user.path / "import";
    WriteSavePackage(drop / "SLOT1", kTitle, 0xE000000011112222);
    {
      auto store = OpenWithDefault(user.path, named ? "Night Rider" : "");
      auto imported = store->ImportIntoActive(*factory.files, drop, kTitle);
      REQUIRE(imported);
      REQUIRE(imported->imported == 1);
      CHECK(Played(*store, "main"));  // it holds files
    }
    auto store = OpenWithDefault(user.path, "Later");
    REQUIRE(rex::saves::ApplyChoice(*store, ""));
    CHECK(rex::saves::ReadActivePlayerName(user.path) == (named ? "Night Rider" : "User"));
  }
}

REX_TEST_CASE("The active set's player name is read with or without the store",
              "[xam][savesets]") {
  using rex::saves::ReadActivePlayerName;
  rex::test::TempFolder user;
  CHECK(ReadActivePlayerName({}) == "User");
  CHECK(ReadActivePlayerName(user.path / "nowhere") == "User");
  CHECK(ReadActivePlayerName(user.path) == "User");  // no saves folder
  CHECK_FALSE(fs::exists(user.path / "saves"));      // reading writes nothing

  std::string id;
  {
    auto store = OpenStore(user.path);
    auto made = store->Create("Other", "Max");
    REQUIRE(made);
    id = *made;
    CHECK(ReadActivePlayerName(user.path) == "User");  // Main save is active
    REQUIRE(store->Switch(id));
    CHECK(ReadActivePlayerName(user.path) == "Max");  // while the store is held
  }
  CHECK(ReadActivePlayerName(user.path) == "Max");

  const fs::path saves = user.path / "saves";
  Put(saves / "switch.toml", "step = 3");
  CHECK(ReadActivePlayerName(user.path) == "User");
  fs::remove(saves / "switch.toml");
  const std::string details = Get(saves / id / "set.toml");
  // No name: damaged for the menu, which still shows this player name.
  Put(saves / id / "set.toml", "player_name = \"Max\"\n");
  CHECK(ReadActivePlayerName(user.path) == "Max");
  Put(saves / id / "set.toml", "name = [unterminated");
  CHECK(ReadActivePlayerName(user.path) == "User");
  fs::remove(saves / id / "set.toml");
  CHECK(ReadActivePlayerName(user.path) == "User");
  Put(saves / id / "set.toml", details);
  CHECK(ReadActivePlayerName(user.path) == "Max");
  for (const std::string_view text : {"active = \"../x\"\n", "active = 3\n", "not toml [", ""}) {
    Put(saves / "store.toml", text);
    CHECK(ReadActivePlayerName(user.path) == "User");
  }
}

REX_TEST_CASE("An older copy changed by a tested title stays locked", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenStore(user.path);
  const std::string id = "20250101-000000";
  // As an older build left a copy: no player name, no mark. Keys this code does not know stay.
  Put(SetToml(user.path, id),
      "format = 1\nname = \"Old copy\"\nsource = \"copy\"\nsource_set = \"main\"\n"
      "packages = [\"SLOT1\"]\n");
  Put(user.path / "saves" / id / "data" / kXuid / "x.bin", "x");
  store->Reload();
  REQUIRE(Played(*store, id));
  CHECK_FALSE(store->SetPlayerName(id, "Max"));
  REQUIRE(store->SetPlayerName(id, "Max", true));
  CHECK(Played(*store, id));
  CHECK_FALSE(store->SetPlayerName(id, "Other"));
  const std::string details = Get(SetToml(user.path, id));
  CHECK(details.contains("used = true"));
  CHECK(details.contains("source_set"));
  CHECK(details.contains("packages"));
  auto copy = store->Duplicate(id, "Copy of old");
  REQUIRE(copy);
  CHECK(Get(SetToml(user.path, *copy)).contains("used = true"));
}

REX_TEST_CASE("Sets an older build wrote and played are locked", "[xam][savesets]") {
  rex::test::TempFolder user;
  auto store = OpenStore(user.path);
  // An import and a copy it had played, and its copy of a set that this build made and never
  // played, which carries neither the name nor anything saying where the files came from.
  const std::pair<const char*, const char*> sets[] = {
      {"20250101-000001",
       "source = \"console-import\"\nlast_played = \"2026-01-01 00:00:00\"\n"},
      {"20250101-000002", "source = \"copy\"\nlast_played = \"2026-01-01 00:00:00\"\n"},
      {"20250101-000003", "source = \"copy\"\nsource_set = \"20250101-000009\"\n"},
  };
  for (const auto& [id, keys] : sets) {
    Put(SetToml(user.path, id), std::format("format = 1\nname = \"{}\"\n{}", id, keys));
    Put(user.path / "saves" / id / "data" / kXuid / "x.bin", "x");
  }
  store->Reload();
  for (const auto& [id, keys] : sets) {
    CAPTURE(id);
    CHECK(Played(*store, id));
    CHECK_FALSE(store->SetPlayerName(id, "Max"));
  }
}

REX_TEST_CASE("The active import or copy counts as played, and stays so when parked",
              "[xam][savesets]") {
  Factory factory;
  rex::test::TempFolder user;
  const fs::path drop = user.path / "import";
  WriteSavePackage(drop / "SLOT1", kTitle, 0xE000000011112222);
  auto store = OpenStore(user.path);
  auto imported = store->ImportIntoNewSets(*factory.files, drop, kTitle, "Imported");
  REQUIRE(imported);
  const std::string console = imported->set_ids.at(0);
  auto copy = store->Duplicate(console, "Copy");
  REQUIRE(copy);
  CHECK_FALSE(Played(*store, console));
  CHECK_FALSE(Played(*store, *copy));
  // Made live with no mark written, as when that write failed.
  for (const std::string& id : {console, *copy}) {
    CAPTURE(id);
    REQUIRE(store->Switch(id));
    CHECK(Played(*store, id));
    CHECK_FALSE(store->SetPlayerName(id, "Max"));
    CHECK_FALSE(Get(SetToml(user.path, id)).contains("used"));
    REQUIRE(store->Switch("main"));
    CHECK(Get(SetToml(user.path, id)).contains("used = true"));
    CHECK(Played(*store, id));
    CHECK_FALSE(store->SetPlayerName(id, "Max"));
  }
}

REX_TEST_CASE("A played mark that cannot be written does not stop a switch", "[xam][savesets]") {
  Factory factory;
  rex::test::TempFolder user;
  const fs::path drop = user.path / "import";
  WriteSavePackage(drop / "SLOT1", kTitle, 0xE000000011112222);
  auto store = OpenStore(user.path);
  auto imported = store->ImportIntoNewSets(*factory.files, drop, kTitle, "Imported");
  REQUIRE(imported);
  const std::string id = imported->set_ids.at(0);
  REQUIRE(store->Switch(id));
  const std::string before = Get(SetToml(user.path, id));
  // The set's folder takes no new file, so set.toml cannot be replaced; data/, where the live
  // files are parked, still can be written.
  const fs::path dir = user.path / "saves" / id;
  fs::create_directories(dir / "data");
  fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
  if (std::ofstream(dir / "probe").is_open()) {
    fs::permissions(dir, fs::perms::owner_all);
    SKIP("permissions are not enforced for this user");
  }
  const bool switched = store->Switch("main").has_value();
  fs::permissions(dir, fs::perms::owner_all);
  CHECK(switched);
  CHECK(store->GetActiveId() == "main");
  CHECK_FALSE(fs::exists(user.path / "saves" / "switch.toml"));
  CHECK(fs::is_directory(dir / "data" / kXuid / kTid / "00000001" / "SLOT1"));
  CHECK(Get(SetToml(user.path, id)) == before);
}

REX_TEST_CASE("Every set an import makes gets the player name", "[xam][savesets]") {
  Factory factory;
  rex::test::TempFolder user;
  const fs::path drop = user.path / "import";
  WriteSavePackage(drop / "one" / "SLOT1", kTitle, 0xE000000011112222);
  WriteSavePackage(drop / "two" / "SLOT1", kTitle, 0xE000000033334444);
  auto store = OpenStore(user.path);
  auto imported = store->ImportIntoNewSets(*factory.files, drop, kTitle, "Imported", "Old Tag");
  REQUIRE(imported);
  REQUIRE(imported->set_ids.size() == 2);
  for (const std::string& id : imported->set_ids) {
    CHECK(PlayerOf(*store, id) == "Old Tag");
  }
}

// ---- the central folder (saves.root) ----

namespace {

std::unique_ptr<SaveSetStore> OpenCentral(const fs::path& root, const fs::path& game,
                                          std::string_view default_name = {}) {
  auto store = SaveSetStore::Open(root, 0.0, default_name, game);
  INFO((store ? std::string() : store.error().message));
  REQUIRE(store);
  return std::move(*store);
}

std::vector<std::string> Folders(const fs::path& root) {
  std::vector<std::string> names;
  for (const auto& entry : fs::directory_iterator(root)) {
    names.push_back(entry.path().filename().string());
  }
  std::ranges::sort(names);
  return names;
}

// The folder of a central set, by the name shown.
fs::path SetFolder(const SaveSetStore& store, const fs::path& game, std::string_view name) {
  const auto* set = store.Find(name);
  REQUIRE(set);
  CHECK(set->name == name);
  return game / set->id;
}

fs::path SaveFile(const fs::path& set) {
  return set / kXuid / kTid / "00000001" / "SLOT1" / "data.bin";
}

}  // namespace

#if !REX_PLATFORM_WIN32  // HOME is not the home folder on Windows
REX_TEST_CASE("The central folder comes from the setting, then from the file", "[xam][savesets]") {
  using rex::saves::ResolveCentralFolder;
  rex::test::TempFolder home;
  const rex::test::ScopedEnv env("HOME", home.path.string().c_str());
  const fs::path drive = home.path / "saves";
  fs::create_directories(drive);
  CHECK(ResolveCentralFolder("", "", "game")->empty());
  CHECK(ResolveCentralFolder("", "~/.root", "game")->empty());  // no such file
  Put(home.path / ".root", "\n");
  CHECK(ResolveCentralFolder("", "~/.root", "game")->empty());
  Put(home.path / ".root", drive.string() + "/xbox360recomp/\r\nmore\n");
  CHECK(*ResolveCentralFolder("", "~/.root", "game") == drive / "xbox360recomp" / "game");
  CHECK_FALSE(fs::exists(drive / "xbox360recomp"));  // only named
  CHECK(*ResolveCentralFolder(drive / "other", "~/.root", "A: Game?") ==
        drive / "other" / "A Game");
  CHECK(*ResolveCentralFolder("~/saves", "", "game") == drive / "game");
  CHECK_FALSE(ResolveCentralFolder("saves", "", "game"));  // no full path
  const auto unmounted = ResolveCentralFolder(home.path / "nas" / "xbox360recomp", "", "game");
  REQUIRE_FALSE(unmounted);
  CHECK(unmounted.error().message.contains("connected"));
  fs::remove(home.path / ".root");
  fs::create_directories(home.path / ".root");
  CHECK_FALSE(ResolveCentralFolder("", "~/.root", "game"));  // set, and not readable
}
#endif

REX_TEST_CASE("Central sets: a first start with nothing makes one empty set", "[xam][savesets]") {
  rex::test::TempFolder user;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "xbox360recomp" / "Game";
  auto store = OpenCentral(user.path, game, "Max");
  REQUIRE(store->GetSets().size() == 1);
  CHECK(store->GetSets()[0].name == "Main save");
  CHECK(rex::saves::PlayerNameOf(store->GetSets()[0]) == "Max");
  CHECK(store->GetChoiceReason().empty());
  CHECK(store->GetLiveRoot() == SetFolder(*store, game, "Main save"));
  CHECK(store->GetActiveId().starts_with("Main save ["));  // found by a person who looks there
  CHECK(fs::exists(store->GetLiveRoot() / "profile.toml"));
  // The user folder gets no store of its own.
  CHECK(Folders(user.path / "saves") == std::vector<std::string>{".lock", "central.toml"});
}

REX_TEST_CASE("Central sets: those of the user folder are copied once and left",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "Game";
  MakeUserFolder(user.path, "a");
  {
    auto store = OpenStore(user.path);
    auto other = store->Create("Kid's: save", "Max");
    REQUIRE(other);
    REQUIRE(store->Switch(*other));
    Put(SaveFile(user.path), "progress b");
    store->MarkPlayed(*other);
  }
  const auto before = Snapshot(user.path, {"saves"});
  const auto parked = Snapshot(user.path / "saves" / "main" / "data");
  {
    auto store = OpenCentral(user.path, game);
    REQUIRE(store->GetSets().size() == 2);
    const fs::path main = SetFolder(*store, game, "Main save");
    const fs::path kid = SetFolder(*store, game, "Kid's: save");
    CHECK(kid.filename().string().starts_with("Kid's save ["));
    CHECK(Get(SaveFile(main)) == "progress a");
    CHECK(Get(SaveFile(kid)) == "progress b");
    CHECK(Get(main / kTid / "profile" / "User" / "63E83FFF") == "settings a");
    for (const fs::path& set : {main, kid}) {
      CHECK(Get(set / "achievements" / "52455831.toml") == "unlocked = 1");
      // What is not a save stays local.
      CHECK_FALSE(fs::exists(set / "0000000000000000"));
      CHECK_FALSE(fs::exists(set / "cache"));
    }
    CHECK(store->GetLiveRoot() == kid);  // the one active before
    CHECK(store->Find("Kid's: save")->player_name == "Max");
    CHECK(store->Find("Kid's: save")->played);
    Put(SaveFile(store->GetLiveRoot()), "progress b2");
  }
  CHECK(Snapshot(user.path, {"saves"}) == before);
  CHECK(Snapshot(user.path / "saves" / "main" / "data") == parked);
  // The next start copies nothing over the progress made since.
  auto store = OpenCentral(user.path, game);
  CHECK(store->GetSets().size() == 2);
  CHECK(Get(SaveFile(store->GetLiveRoot())) == "progress b2");
}

REX_TEST_CASE("Central sets: a copy cut off anywhere is finished without doubles",
              "[xam][savesets]") {
  FaultOff fault_off;
  for (rex::i32 n = 0;; ++n) {
    INFO("stopped before step " << n);
    REQUIRE(n < 50);
    rex::test::TempFolder user;
    rex::test::TempFolder drive;
    const fs::path game = drive.path / "Game";
    MakeUserFolder(user.path, "a");
    {
      auto store = OpenStore(user.path);
      REQUIRE(store->Duplicate("main", "Second"));
    }
    rex::saves::testing::SetFaultAfterSteps(n);
    const bool done = static_cast<bool>(SaveSetStore::Open(user.path, 0.0, {}, game));
    rex::saves::testing::SetFaultAfterSteps(-1);
    auto store = OpenCentral(user.path, game);
    CHECK(Folders(game).size() == 2);
    CHECK(store->GetSets().size() == 2);
    CHECK(store->GetLiveRoot() == SetFolder(*store, game, "Main save"));
    CHECK(Get(SaveFile(SetFolder(*store, game, "Main save"))) == "progress a");
    CHECK(Get(SaveFile(SetFolder(*store, game, "Second"))) == "progress a");
    if (done) {
      CHECK(n > 4);  // the sweep met the copies
      break;
    }
  }
}

REX_TEST_CASE("Central sets: progress made after a copy that was cut off is not lost",
              "[xam][savesets]") {
  FaultOff fault_off;
  rex::test::TempFolder user;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "Game";
  MakeUserFolder(user.path, "a");
  rex::saves::testing::SetFaultAfterSteps(0);
  int stop = 0;
  // Stopped as soon as the set is in the central folder, before that is noted.
  while (!fs::exists(game) || Folders(game).empty()) {
    REQUIRE(stop < 50);
    rex::saves::testing::SetFaultAfterSteps(stop++);
    CHECK_FALSE(SaveSetStore::Open(user.path, 0.0, {}, game));
  }
  rex::saves::testing::SetFaultAfterSteps(-1);
  Put(SaveFile(user.path), "progress later");
  fs::last_write_time(SaveFile(user.path),
                      fs::file_time_type::clock::now() + std::chrono::seconds(5));
  auto store = OpenCentral(user.path, game);
  CHECK(Get(SaveFile(store->GetLiveRoot())) == "progress later");
}

REX_TEST_CASE("Central sets: a second machine adds its saves and merges none", "[xam][savesets]") {
  rex::test::TempFolder first;
  rex::test::TempFolder second;
  rex::test::TempFolder third;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "Game";
  MakeUserFolder(first.path, "a");
  MakeUserFolder(second.path, "b");
  std::string first_set;
  {
    auto store = OpenCentral(first.path, game);
    first_set = store->GetActiveId();
  }
  std::string second_set;
  {
    auto store = OpenCentral(second.path, game);
    second_set = store->GetActiveId();  // its own, not the other's
    CHECK(store->GetChoiceReason().empty());
    CHECK(store->GetSets().size() == 2);
    CHECK(store->Find(second_set)->name == "Main save (2)");
    CHECK(Get(SaveFile(game / first_set)) == "progress a");
    CHECK(Get(SaveFile(game / second_set)) == "progress b");
  }
  // Each machine keeps its choice. One with no saves has to choose, now and until it has.
  CHECK(OpenCentral(first.path, game)->GetActiveId() == first_set);
  for (int start = 0; start < 2; ++start) {
    auto store = OpenCentral(third.path, game);
    CHECK(store->GetSets().size() == 2);
    CHECK_FALSE(store->GetChoiceReason().empty());
  }
  {
    auto store = OpenCentral(third.path, game);
    REQUIRE(rex::saves::ApplyChoice(*store, first_set));
    CHECK(store->GetChoiceReason().empty());
  }
  auto store = OpenCentral(third.path, game);
  CHECK(store->GetChoiceReason().empty());
  CHECK(store->GetActiveId() == first_set);
}

REX_TEST_CASE("Central sets: two machines started before they are synchronised share no folder",
              "[xam][savesets]") {
  rex::test::TempFolder users[3];
  rex::test::TempFolder drives[3];
  MakeUserFolder(users[0].path, "a");
  MakeUserFolder(users[1].path, "b");  // the third has no saves
  std::vector<std::string> folders;
  for (int i = 0; i < 3; ++i) {
    auto store = OpenCentral(users[i].path, drives[i].path / "Game");
    REQUIRE(store->GetSets().size() == 1);
    folders.push_back(store->GetActiveId());
  }
  // Synchronised: the machine that had only its own keeps it, a new one is asked even about one.
  rex::test::TempFolder fourth;
  CHECK_FALSE(OpenCentral(fourth.path, drives[0].path / "Game")->GetChoiceReason().empty());
  fs::copy(drives[1].path / "Game" / folders[1], drives[0].path / "Game" / folders[1],
           fs::copy_options::recursive);
  auto store = OpenCentral(users[0].path, drives[0].path / "Game");
  CHECK(store->GetActiveId() == folders[0]);
  CHECK(store->GetChoiceReason().empty());
  // Both are named "Main save": told apart by their folders, never taken by the name.
  for (const auto& set : store->GetSets()) {
    CHECK(store->LabelOf(set) == set.id);
  }
  CHECK_FALSE(rex::saves::ApplyChoice(*store, "Main save"));
  CHECK(rex::saves::ApplyChoice(*store, folders[1]));
  std::ranges::sort(folders);
  CHECK(std::ranges::adjacent_find(folders) == folders.end());
}

REX_TEST_CASE("Central sets: a switch and a rename move no file", "[xam][savesets]") {
  rex::test::TempFolder user;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "Game";
  MakeUserFolder(user.path, "a");
  auto store = OpenCentral(user.path, game);
  const std::string main = store->GetActiveId();
  auto copy = store->Duplicate(main, "Copy");
  REQUIRE(copy);
  CHECK(Get(SaveFile(game / *copy)) == "progress a");
  CHECK(fs::exists(game / *copy / "achievements" / "52455831.toml"));
  const auto saves = Snapshot(game / main, {"profile.toml"});
  REQUIRE(rex::saves::ApplyChoice(*store, "Copy"));
  CHECK(store->GetLiveRoot() == game / *copy);
  CHECK(Snapshot(game / main, {"profile.toml"}) == saves);
  CHECK_FALSE(store->Create("copy"));  // taken, whatever the case

  const auto folders = Folders(game);
  REQUIRE(store->Rename(*copy, "What/If?"));
  CHECK(Folders(game) == folders);
  CHECK(store->GetLiveRoot() == game / *copy);
  CHECK(store->Find(*copy)->name == "What/If?");
  auto same_folder = store->Create("WhatIf");
  REQUIRE(same_folder);
  CHECK(same_folder->starts_with("WhatIf ["));
  store.reset();

  store = OpenCentral(user.path, game);
  CHECK(store->GetLiveRoot() == game / *copy);
  CHECK_FALSE(store->Delete(*copy));  // active
  REQUIRE(store->Delete(main));
  CHECK_FALSE(fs::exists(game / main));
  const fs::path deleted = user.path / "backups" / "deleted-sets";
  REQUIRE(Folders(deleted).size() == 1);
  CHECK(Get(SaveFile(deleted / Folders(deleted)[0])) == "progress a");
}

REX_TEST_CASE("Central sets: with the set played here gone, another is played only when chosen",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "Game";
  MakeUserFolder(user.path, "a");
  std::string mine;
  std::string other;
  {
    auto store = OpenCentral(user.path, game);
    mine = store->GetActiveId();
    auto made = store->Duplicate(mine, "Other");
    REQUIRE(made);
    other = *made;
  }
  fs::rename(game / mine, drive.path / "away");
  for (int start = 0; start < 2; ++start) {  // not settled by a start alone
    auto store = OpenCentral(user.path, game);
    CHECK(store->GetChoiceReason().contains("missing"));
  }
  fs::rename(drive.path / "away", game / mine);  // synchronised after all
  CHECK(OpenCentral(user.path, game)->GetActiveId() == mine);
  fs::rename(game / mine, drive.path / "away");
  auto store = OpenCentral(user.path, game);
  CHECK(store->GetActiveId() == other);  // offered
  REQUIRE(rex::saves::ApplyChoice(*store, ""));
  store.reset();
  store = OpenCentral(user.path, game);
  CHECK(store->GetChoiceReason().empty());
  CHECK(store->GetActiveId() == other);
  // It goes while the menu is open: no new save is started in its place.
  fs::rename(game / other, drive.path / "away2");
  CHECK_FALSE(rex::saves::ApplyChoice(*store, ""));
  CHECK_FALSE(fs::exists(game / other));
}

REX_TEST_CASE("Central sets: one whose profile.toml has not arrived is left alone and not played",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "Game";
  MakeUserFolder(user.path, "a");
  std::string id;
  {
    auto store = OpenCentral(user.path, game);
    id = store->GetActiveId();
  }
  const fs::path file = game / id / "profile.toml";
  fs::rename(file, drive.path / "profile.toml");
  {
    auto store = OpenCentral(user.path, game);
    CHECK(store->GetActiveId() == id);
    CHECK_FALSE(store->GetChoiceReason().empty());
    CHECK_FALSE(rex::saves::ApplyChoice(*store, ""));
    CHECK_FALSE(fs::exists(file));  // nothing written that would win over the real one
  }
  fs::rename(drive.path / "profile.toml", file);
  auto store = OpenCentral(user.path, game);
  CHECK(rex::saves::ApplyChoice(*store, ""));
}

REX_TEST_CASE("Central sets: a folder that lost its sets stops, and starts no new save",
              "[xam][savesets]") {
  rex::test::TempFolder user;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "Game";
  MakeUserFolder(user.path, "a");
  std::string id;
  {
    auto store = OpenCentral(user.path, game);
    id = store->GetActiveId();
  }
  fs::rename(game, drive.path / "Moved");
  const auto opened = SaveSetStore::Open(user.path, 0.0, {}, game);
  REQUIRE_FALSE(opened);
  CHECK(opened.error().message.contains(game.string()));
  CHECK_FALSE(fs::exists(game));
  // Moved with the setting changed: the same set goes on.
  auto held = OpenCentral(user.path, drive.path / "Moved");
  CHECK(held->GetLiveRoot() == drive.path / "Moved" / id);
  CHECK(held->GetChoiceReason().empty());
  // One lock for the user folder, as with local sets.
  const auto other = SaveSetStore::Open(user.path, 0.0, {}, drive.path / "Moved");
  REQUIRE_FALSE(other);
  CHECK(rex::saves::IsInUse(other.error()));
  held.reset();
  Put(user.path / "saves" / "central.toml", "active = ");
  CHECK_FALSE(SaveSetStore::Open(user.path, 0.0, {}, drive.path / "Moved"));
}

REX_TEST_CASE("Central sets: folders made by hand", "[xam][savesets]") {
  rex::test::TempFolder user;
  rex::test::TempFolder drive;
  const fs::path game = drive.path / "Game";
  MakeUserFolder(user.path, "a");
  std::string id;
  {
    auto store = OpenCentral(user.path, game);
    id = store->GetActiveId();
  }
  // Sorted before the set it is a copy of: it must not take its place.
  fs::copy(game / id, game / "Backup", fs::copy_options::recursive);
  Put(SaveFile(game / "Dropped in"), "by hand");
  Put(game / ".stfolder" / kXuid / "x", "a sync tool's");
  Put(game / "notes" / "read me.txt", "no set");
  Put(game / "Broken" / "profile.toml", "name = ");
  const auto backup = Snapshot(game / "Backup");
  auto store = OpenCentral(user.path, game);
  CHECK(store->GetSets().size() == 4);
  CHECK(store->GetLiveRoot() == game / id);
  CHECK(store->GetChoiceReason().empty());
  CHECK(Snapshot(game / "Backup") == backup);
  const auto* dropped = store->Find("Dropped in");
  REQUIRE(dropped);
  CHECK(dropped->played);  // its player name is not known to be free
  const auto* broken = store->Find("Broken");
  REQUIRE(broken);
  CHECK(broken->metadata_damaged);
  REQUIRE(store->Rename("Broken", "Mended"));
  REQUIRE(store->Find("Mended"));
  CHECK_FALSE(store->Find("Mended")->metadata_damaged);
  CHECK(store->Find("Mended")->id == "Broken");
}

REX_TEST_CASE("Central sets: imports land in the set's folder, old saves in the local backups",
              "[xam][savesets]") {
  Factory factory;
  rex::test::TempFolder user;
  // On another file system where the host has one: a rename between them fails.
  std::error_code ec;
  const bool shm = fs::is_directory("/dev/shm", ec);
  rex::test::TempFolder drive_here;
  const fs::path drive = shm ? fs::path("/dev/shm") / drive_here.path.filename() : drive_here.path;
  const rex::ScopeGuard clean([&] { fs::remove_all(drive, ec); });
  const fs::path game = drive / "Game";
  MakeUserFolder(user.path, "a");
  const fs::path drop = user.path / "import";
  WriteSavePackage(drop / "SLOT1", kTitle, 0xE000000011112222);
  auto store = OpenCentral(user.path, game);
  auto made = store->ImportIntoNewSets(*factory.files, drop, kTitle, "Xbox save");
  REQUIRE(made);
  CHECK(made->imported == 1);
  const fs::path imported = SetFolder(*store, game, "Xbox save");
  CHECK(fs::is_directory(imported / kXuid / kTid / "00000001" / "SLOT1"));
  CHECK(Folders(imported) == std::vector<std::string>{kXuid, "profile.toml"});

  WriteSavePackage(drop / "SLOT1", kTitle, 0xE000000011112222);
  auto active = store->ImportIntoActive(*factory.files, drop, kTitle);
  REQUIRE(active);
  CHECK(active->imported == 1);
  CHECK_FALSE(fs::exists(SaveFile(store->GetLiveRoot())));  // replaced
  CHECK_FALSE(fs::exists(store->GetLiveRoot() / ".tmp-staging"));
  const fs::path backups = user.path / "backups" / kTid;
  REQUIRE(Folders(backups).size() == 1);
  CHECK(Get(backups / Folders(backups)[0] / "00000001" / "SLOT1" / "data.bin") == "progress a");
  REQUIRE(store->Delete(made->set_ids[0]));
  CHECK(Folders(game) == std::vector<std::string>{store->GetActiveId()});
  CHECK(Folders(user.path / "backups" / "deleted-sets").size() == 1);
}
