/**
 * @file        tests/unit/install/install_test.cpp
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <excrypt.h>
#include <zlib.h>

#include "rex_test.h"

#include <rex/filesystem/file_system_factory.h>
#include <rex/install/install.h>

#include "base/module_group.h"
#include "fixture_dir.h"
#include "temp_folder.h"

namespace {

namespace stdfs = std::filesystem;
using namespace rex::install;
using Bytes = std::vector<rex::u8>;

constexpr rex::u32 kTitle = 0x54530001;
constexpr rex::u32 kMedia = 0x1234ABCD;
constexpr rex::u32 kGameType = 0x00007000;
constexpr rex::u32 kUpdateType = 0x000B0000;
constexpr rex::u32 kAddonType = 0x00000002;

Bytes ReadAll(const stdfs::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(stream), {}};
}

void WriteAll(const stdfs::path& path, const Bytes& bytes) {
  stdfs::create_directories(path.parent_path());
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
}

void PutBe32(Bytes& bytes, size_t at, rex::u32 value) {
  for (int i = 0; i < 4; ++i) {
    bytes[at + i] = static_cast<rex::u8>(value >> (24 - 8 * i));
  }
}

/** The made-up STFS fixture with the header fields a scan reads set to the given values. */
Bytes MakePackage(rex::u32 content_type, rex::u8 id = 1, rex::u32 title = kTitle,
              rex::u32 media = kMedia) {
  Bytes bytes = ReadAll(rex::test::GetFixtureFolder() / "stfs_con.bin");
  PutBe32(bytes, 0x344, content_type);
  PutBe32(bytes, 0x354, media);
  PutBe32(bytes, 0x360, title);
  std::memset(&bytes[0x32C], id, 0x14);
  return bytes;
}

std::string Sha(const Bytes& bytes) {
  std::array<rex::u8, 32> digest{};
  ExCryptSha256(bytes.data(), static_cast<rex::u32>(bytes.size()), nullptr, 0, nullptr, 0,
                digest.data(), 32);
  std::string text;
  for (rex::u8 byte : digest) {
    text += std::format("{:02x}", byte);
  }
  return text;
}

void PutLe(Bytes& out, rex::u64 value, int size) {
  for (int i = 0; i < size; ++i) {
    out.push_back(static_cast<rex::u8>(value >> (8 * i)));
  }
}

/** A zip of the given entries, deflated when asked. */
Bytes Zip(const std::vector<std::pair<std::string, Bytes>>& entries, bool deflated) {
  Bytes out;
  Bytes directory;
  for (const auto& [name, data] : entries) {
    Bytes packed = data;
    if (deflated) {
      z_stream stream{};
      REQUIRE(deflateInit2(&stream, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
      packed.resize(deflateBound(&stream, static_cast<uLong>(data.size())));
      stream.next_in = const_cast<Bytef*>(data.data());
      stream.avail_in = static_cast<uInt>(data.size());
      stream.next_out = packed.data();
      stream.avail_out = static_cast<uInt>(packed.size());
      REQUIRE(deflate(&stream, Z_FINISH) == Z_STREAM_END);
      packed.resize(stream.total_out);
      deflateEnd(&stream);
    }
    const auto crc = crc32(0, data.data(), static_cast<uInt>(data.size()));
    const rex::u64 offset = out.size();
    auto fields = [&](Bytes& to) {
      PutLe(to, 0, 2);
      PutLe(to, deflated ? 8 : 0, 2);
      PutLe(to, 0, 4);
      PutLe(to, crc, 4);
      PutLe(to, packed.size(), 4);
      PutLe(to, data.size(), 4);
      PutLe(to, name.size(), 2);
      PutLe(to, 0, 2);
    };
    PutLe(out, 0x04034B50, 4);
    PutLe(out, 20, 2);
    fields(out);
    out.insert(out.end(), name.begin(), name.end());
    out.insert(out.end(), packed.begin(), packed.end());
    PutLe(directory, 0x02014B50, 4);
    PutLe(directory, 20, 2);
    PutLe(directory, 20, 2);
    fields(directory);
    PutLe(directory, 0, 2);
    PutLe(directory, 0, 2);
    PutLe(directory, 0, 2);
    PutLe(directory, 0, 4);
    PutLe(directory, offset, 4);
    directory.insert(directory.end(), name.begin(), name.end());
  }
  const rex::u64 start = out.size();
  out.insert(out.end(), directory.begin(), directory.end());
  PutLe(out, 0x06054B50, 4);
  PutLe(out, 0, 4);
  PutLe(out, entries.size(), 2);
  PutLe(out, entries.size(), 2);
  PutLe(out, directory.size(), 4);
  PutLe(out, start, 4);
  PutLe(out, 0, 2);
  return out;
}

/** The text the fixture holds in a.txt, read by unpacking it. */
Bytes FixtureFile(rex::filesystem::IFileSystemFactory& files, const char* path) {
  auto image = files.OpenContainer(rex::test::GetFixtureFolder() / "stfs_con.bin");
  REQUIRE(image);
  const auto* node = (*image)->Find(path);
  REQUIRE(node);
  Bytes bytes(node->info.size);
  REQUIRE((*image)->Read(*node, 0, bytes));
  return bytes;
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

Spec TestSpec(rex::filesystem::IFileSystemFactory& files) {
  Spec spec;
  spec.title_id = kTitle;
  spec.media_ids = {kMedia};
  spec.game_checks = {{"a.txt", Sha(FixtureFile(files, "a.txt"))}};
  return spec;
}

ScanResult ScanOne(const stdfs::path& root) {
  const std::array<stdfs::path, 1> roots{root};
  return Scan(roots);
}

}  // namespace

REX_TEST_CASE("Scan goes by package headers, not names, loose or zipped", "[install]") {
  rex::test::TempFolder temp;
  const auto root = temp.path / "original";
  WriteAll(root / "some dir" / "deeper" / "my disc", MakePackage(kGameType, 1));
  WriteAll(root / "a (World).zip", Zip({{"x/y/000B0000/abc", MakePackage(kUpdateType, 2)}}, true));
  WriteAll(root / "dlc.dat", Zip({{"Some Pack/file", MakePackage(kAddonType, 3)},
                                  {"readme.txt", Bytes(100, 'r')}},
                                 false));
  WriteAll(root / "notes.txt", Bytes(64, 'n'));
  WriteAll(root / "old.rar", {'R', 'a', 'r', '!', 0x1A, 0x07, 0x00});
  WriteAll(root / "game.data" / "Data0000", MakePackage(kGameType, 4));

  const ScanResult scan = ScanOne(root);
  REQUIRE(scan.packages.size() == 3);
  int games = 0, updates = 0, addons = 0;
  for (const auto& package : scan.packages) {
    CHECK(package.title_id == kTitle);
    CHECK(package.media_id == kMedia);
    games += package.kind == PackageKind::kGame;
    updates += package.kind == PackageKind::kTitleUpdate;
    addons += package.kind == PackageKind::kAddon;
  }
  CHECK(games == 1);
  CHECK(updates == 1);
  CHECK(addons == 1);
  REQUIRE(scan.notes.size() == 1);
  CHECK(scan.notes[0].find("old.rar") != std::string::npos);
}

REX_TEST_CASE("Select keeps the title's packages and one of each add-on", "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  WriteAll(temp.path / "1", MakePackage(kGameType, 1));
  WriteAll(temp.path / "2", MakePackage(kGameType, 2, kTitle, 0x99));
  WriteAll(temp.path / "3", MakePackage(kGameType, 3, 0x54530002));
  WriteAll(temp.path / "4", MakePackage(kAddonType, 4));
  WriteAll(temp.path / "5", MakePackage(kAddonType, 4));
  WriteAll(temp.path / "6", MakePackage(kUpdateType, 6));

  Spec spec = TestSpec(*factory.files);
  Selection selection = Select(spec, ScanOne(temp.path));
  CHECK(selection.games.size() == 1);
  CHECK(selection.addons.size() == 1);
  CHECK(selection.updates.empty());
  spec.update_checks = spec.game_checks;
  CHECK(Select(spec, ScanOne(temp.path)).updates.size() == 1);
}

REX_TEST_CASE("Install unpacks from zips, then only adds new add-ons", "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  const auto source = temp.path / "original";
  const auto dest = temp.path / "gamedata";
  WriteAll(source / "disc.zip", Zip({{"T/00007000/disc", MakePackage(kGameType, 1)}}, true));
  WriteAll(source / "pack one.zip",
           Zip({{"one", MakePackage(kAddonType, 0xA1)}, {"one.data/Data0000", Bytes(5000, 'd')}},
               true));
  Spec spec = TestSpec(*factory.files);
  CHECK_FALSE(IsInstalled(spec, dest));

  rex::u64 last = 0, total = 0;
  auto report = Install(spec, Select(spec, ScanOne(source)), *factory.files, dest,
                        [&](rex::u64 done, rex::u64 of, std::string_view) {
                          CHECK(done >= last);
                          last = done;
                          total = of;
                          return true;
                        });
  REQUIRE(report);
  CHECK(report->installed_game);
  CHECK(report->installed_addons.size() == 1);
  CHECK(report->notes.empty());
  CHECK(last == total);
  CHECK(IsInstalled(spec, dest));
  CHECK(ReadAll(dest / "game" / "a.txt") == FixtureFile(*factory.files, "a.txt"));
  CHECK(ReadAll(dest / "game" / "folder" / "c.txt") == FixtureFile(*factory.files, "folder/c.txt"));
  CHECK_FALSE(stdfs::exists(dest / ".installing"));
  const auto one = dest / "addons" / "A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1A1";
  CHECK(stdfs::file_size(one) == MakePackage(kAddonType, 0xA1).size());
  CHECK(ReadAll(one.string() + ".data/Data0000") == Bytes(5000, 'd'));

  // A renamed second copy of the first add-on is not installed again.
  WriteAll(source / "one again", MakePackage(kAddonType, 0xA1));
  const std::string console_name(42, 'C');
  WriteAll(source / console_name, MakePackage(kAddonType, 0xB2));
  report = Install(spec, Select(spec, ScanOne(source)), *factory.files, dest);
  REQUIRE(report);
  CHECK_FALSE(report->installed_game);
  CHECK(report->installed_addons.size() == 1);
  CHECK(stdfs::exists(dest / "addons" / console_name));
  // The sources are left alone.
  CHECK(stdfs::exists(source / console_name));
  CHECK(stdfs::exists(source / "disc.zip"));
}

REX_TEST_CASE("Install says why a copy is refused and leaves nothing behind", "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  const auto source = temp.path / "original";
  const auto dest = temp.path / "gamedata";
  stdfs::create_directories(source);
  Spec spec = TestSpec(*factory.files);

  auto none = Install(spec, Select(spec, ScanOne(source)), *factory.files, dest);
  REQUIRE_FALSE(none);
  CHECK(none.error().message.find("54530001") != std::string::npos);

  WriteAll(source / "disc", MakePackage(kGameType, 1));
  Spec other = spec;
  other.game_checks[0].sha256 = std::string(64, '0');
  auto wrong = Install(other, Select(other, ScanOne(source)), *factory.files, dest);
  REQUIRE_FALSE(wrong);
  CHECK(wrong.error().message.find("different version") != std::string::npos);
  CHECK_FALSE(stdfs::exists(dest / "game"));

  Spec needs_update = spec;
  needs_update.update_checks = spec.game_checks;
  auto missing =
      Install(needs_update, Select(needs_update, ScanOne(source)), *factory.files, dest);
  REQUIRE_FALSE(missing);
  CHECK(missing.error().message.find("title update") != std::string::npos);
}

REX_TEST_CASE("Install overlays an update on the game and skips the disc's system update",
              "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  const auto source = temp.path / "original";
  const auto dest = temp.path / "gamedata";
  // The game's "folder" renamed to the name of a disc's system update.
  Bytes game = MakePackage(kGameType, 1);
  const std::string_view old_name = "folder";
  const std::string_view new_name = "$SystemUpdate";
  auto at = std::search(game.begin(), game.end(), old_name.begin(), old_name.end());
  REQUIRE(at != game.end());
  const auto offset = static_cast<size_t>(at - game.begin());
  std::memcpy(&game[offset], new_name.data(), new_name.size());
  game[offset + 40] = static_cast<rex::u8>((game[offset + 40] & 0xC0) | new_name.size());
  WriteAll(source / "disc", game);
  WriteAll(source / "patch", MakePackage(kUpdateType, 2));
  Spec spec = TestSpec(*factory.files);
  spec.update_checks = spec.game_checks;
  spec.update_dir = "game";

  auto report = Install(spec, Select(spec, ScanOne(source)), *factory.files, dest);
  REQUIRE(report);
  CHECK_FALSE(stdfs::exists(dest / "game" / "$SystemUpdate"));
  // The update brought its own "folder".
  CHECK(stdfs::exists(dest / "game" / "folder" / "c.txt"));
  CHECK_FALSE(stdfs::exists(dest / "update"));
}

REX_TEST_CASE("Install does not replace a game folder it did not make", "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  WriteAll(temp.path / "original" / "disc", MakePackage(kGameType, 1));
  const auto dest = temp.path / "gamedata";
  WriteAll(dest / "game" / "mine.txt", Bytes(4, 'm'));
  const Spec spec = TestSpec(*factory.files);
  auto report =
      Install(spec, Select(spec, ScanOne(temp.path / "original")), *factory.files, dest);
  REQUIRE_FALSE(report);
  CHECK(stdfs::exists(dest / "game" / "mine.txt"));
}

REX_TEST_CASE("Install stops when asked and finishes the next time", "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  WriteAll(temp.path / "original" / "disc", MakePackage(kGameType, 1));
  const auto dest = temp.path / "gamedata";
  const Spec spec = TestSpec(*factory.files);
  const Selection selection = Select(spec, ScanOne(temp.path / "original"));

  auto stopped = Install(spec, selection, *factory.files, dest,
                         [](rex::u64, rex::u64, std::string_view) { return false; });
  REQUIRE_FALSE(stopped);
  CHECK_FALSE(IsInstalled(spec, dest));
  CHECK_FALSE(stdfs::exists(dest / "game"));
  REQUIRE(Install(spec, selection, *factory.files, dest));
  CHECK(IsInstalled(spec, dest));
}

REX_TEST_CASE("A bad add-on leaves the game playable and is given up after three tries",
              "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  const auto source = temp.path / "original";
  const auto dest = temp.path / "gamedata";
  WriteAll(source / "disc", MakePackage(kGameType, 1));
  const Spec spec = TestSpec(*factory.files);
  REQUIRE(Install(spec, Select(spec, ScanOne(source)), *factory.files, dest));

  // The header reads, the last byte fails the CRC.
  Bytes zip = Zip({{"pack", MakePackage(kAddonType, 0xA1)}}, false);
  zip[30 + 4 + MakePackage(kAddonType, 0xA1).size() - 1] ^= 0xFF;
  WriteAll(source / "bad.zip", zip);
  auto report = Install(spec, Select(spec, ScanOne(source)), *factory.files, dest);
  REQUIRE(report);
  CHECK(report->installed_addons.empty());
  CHECK(report->notes.size() == 1);
  CHECK(IsInstalled(spec, dest));
  CHECK_FALSE(stdfs::exists(dest / ".installing"));
  CHECK(ReadAll(source / "bad.zip") == zip);

  for (int i = 0; i < 2; ++i) {
    report = Install(spec, Select(spec, ScanOne(source)), *factory.files, dest);
    REQUIRE(report);
    CHECK(report->notes.size() == 1);
  }
  report = Install(spec, Select(spec, ScanOne(source)), *factory.files, dest);
  REQUIRE(report);
  CHECK(report->notes.empty());

  // A replaced file is tried again.
  WriteAll(source / "bad.zip", Zip({{"pack", MakePackage(kAddonType, 0xA1)}}, true));
  report = Install(spec, Select(spec, ScanOne(source)), *factory.files, dest);
  REQUIRE(report);
  CHECK(report->installed_addons.size() == 1);
}

REX_TEST_CASE("Install recovers from a stop between its moves and cleans up", "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  const auto source = temp.path / "original";
  const auto dest = temp.path / "gamedata";
  WriteAll(source / "disc", MakePackage(kGameType, 1));
  const Spec spec = TestSpec(*factory.files);
  WriteAll(dest / "game" / "half", Bytes(4, 'h'));
  const std::string_view unfinished = "rexinstall 1 unfinished\n";
  WriteAll(dest / "install.txt", Bytes(unfinished.begin(), unfinished.end()));
  WriteAll(dest / ".installing" / "left" / "over", Bytes(4, 'o'));
  REQUIRE(Install(spec, Select(spec, ScanOne(source)), *factory.files, dest));
  CHECK(IsInstalled(spec, dest));
  CHECK_FALSE(stdfs::exists(dest / "game" / "half"));
  CHECK_FALSE(stdfs::exists(dest / ".installing"));

  // A build made from another version of the game installs again.
  Spec newer = spec;
  newer.game_checks.push_back({"folder/c.txt", Sha(FixtureFile(*factory.files, "folder/c.txt"))});
  CHECK_FALSE(IsInstalled(newer, dest));
  auto report = Install(newer, Select(newer, ScanOne(source)), *factory.files, dest);
  REQUIRE(report);
  CHECK(report->installed_game);

  // A failed install leaves no work folder.
  Spec other = spec;
  other.game_checks[0].sha256 = std::string(64, '0');
  CHECK_FALSE(Install(other, Select(other, ScanOne(source)), *factory.files, dest));
  CHECK_FALSE(stdfs::exists(dest / ".installing"));
}

REX_TEST_CASE("Install passes over a candidate of another version", "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  const auto source = temp.path / "original";
  Bytes changed = MakePackage(kGameType, 1);
  const Bytes text = FixtureFile(*factory.files, "a.txt");
  auto at = std::search(changed.begin(), changed.end(), text.begin(), text.end());
  REQUIRE(at != changed.end());
  *at ^= 0x20;
  WriteAll(source / "1 wrong", changed);
  WriteAll(source / "2 right", MakePackage(kGameType, 2));
  const Spec spec = TestSpec(*factory.files);
  const auto dest = temp.path / "gamedata";
  REQUIRE(Install(spec, Select(spec, ScanOne(source)), *factory.files, dest));
  CHECK(ReadAll(dest / "game" / "a.txt") == text);
}

REX_TEST_CASE("Zipped data file names cannot leave the work folder", "[install]") {
  Factory factory;
  rex::test::TempFolder temp;
  const auto source = temp.path / "original";
  WriteAll(source / "disc.zip", Zip({{"../../disc", MakePackage(kGameType, 1)},
                                     {"../../disc.data/..", Bytes(8, 'x')},
                                     {"../../disc.data/a/../../../evil", Bytes(8, 'x')}},
                                    true));
  const Spec spec = TestSpec(*factory.files);
  const auto dest = temp.path / "a" / "b" / "gamedata";
  REQUIRE(Install(spec, Select(spec, ScanOne(source)), *factory.files, dest));
  for (const auto& entry : stdfs::recursive_directory_iterator(temp.path)) {
    CHECK(entry.path().filename() != "evil");
    CHECK(entry.path().filename() != "disc");
  }
}
