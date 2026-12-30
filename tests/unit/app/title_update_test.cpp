/**
 * @file        tests/unit/app/title_update_test.cpp
 * @brief       The number of an installed title update, read from made-up patch headers
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <filesystem>
#include <optional>
#include <vector>

#include <rex/types.h>

#include "app/title_update.h"
#include "temp_folder.h"
#include "title_update_patch.h"

namespace {

using rex::app::ReadTitleUpdateNumber;
using rex::app::TitleUpdateText;
using rex::test::kPatchDescriptor;

}  // namespace

REX_TEST_CASE("title update: the number is the target version's build field", "[app]") {
  rex::test::TempFolder folder{"rex_title_update_"};
  const std::filesystem::path file = folder.path / "made_up.xexp";
  for (const rex::u32 number : {1u, 5u, 300u}) {
    rex::test::WritePatchFile(file, rex::test::MakeTitleUpdatePatch(number));
    CHECK(ReadTitleUpdateNumber(file) == number);
  }
}

REX_TEST_CASE("title update: a missing, short or damaged patch gives no number", "[app]") {
  rex::test::TempFolder folder{"rex_title_update_"};
  const std::filesystem::path file = folder.path / "made_up.xexp";
  CHECK_FALSE(ReadTitleUpdateNumber(file));
  CHECK_FALSE(ReadTitleUpdateNumber(folder.path));
  const auto refused = [&file](const std::vector<rex::u8>& bytes) {
    rex::test::WritePatchFile(file, bytes);
    return !ReadTitleUpdateNumber(file).has_value();
  };
  CHECK(refused({}));
  std::vector<rex::u8> bytes = rex::test::MakeTitleUpdatePatch(2);
  bytes.resize(12);
  CHECK(refused(bytes));
  bytes = rex::test::MakeTitleUpdatePatch(2);
  bytes.resize(0x80);  // shorter than the header size it names
  CHECK(refused(bytes));
  bytes = rex::test::MakeTitleUpdatePatch(2);
  rex::test::PutBE32(bytes, 0x00, 0x12345678);
  CHECK(refused(bytes));
  bytes = rex::test::MakeTitleUpdatePatch(2);
  rex::test::PutBE32(bytes, 0x08, 0xFFFFFFFF);
  CHECK(refused(bytes));
  bytes = rex::test::MakeTitleUpdatePatch(2);
  rex::test::PutBE32(bytes, 0x14, 0xFFFFFFFF);  // header count past the header
  CHECK(refused(bytes));
  bytes = rex::test::MakeTitleUpdatePatch(2);
  rex::test::PutBE32(bytes, 0x18, 0x00040006);  // no delta descriptor
  CHECK(refused(bytes));
  bytes = rex::test::MakeTitleUpdatePatch(2);
  rex::test::PutBE32(bytes, 0x1C, 0xF0);  // the descriptor runs past the header
  CHECK(refused(bytes));
  bytes = rex::test::MakeTitleUpdatePatch(2);
  rex::test::PutBE32(bytes, 0x1C, 0xFFFFFFFF);
  CHECK(refused(bytes));
  CHECK(refused(rex::test::MakeTitleUpdatePatch(0)));
}

REX_TEST_CASE("title update: the line's text, from the patch beside the executable", "[app]") {
  rex::test::TempFolder folder{"rex_title_update_"};
  const std::filesystem::path game = folder.path / "game";
  const std::filesystem::path update = folder.path / "update";
  std::filesystem::create_directories(game);
  std::filesystem::create_directories(update);
  CHECK(TitleUpdateText(game, {}, "default.xex", {}).empty());
  CHECK(TitleUpdateText(game, {}, "default.xex", update) == "from update");
  // A patch in the update folder is not the one a launch applies.
  rex::test::WritePatchFile(update / "default.xexp", rex::test::MakeTitleUpdatePatch(9));
  CHECK(TitleUpdateText(game, {}, "default.xex", update) == "from update");
  // Found whatever its case.
  rex::test::WritePatchFile(game / "DEFAULT.XEXp", rex::test::MakeTitleUpdatePatch(4));
  CHECK(TitleUpdateText(game, {}, "default.xex", update) == "version 4");
  CHECK(TitleUpdateText(game, {}, "default.xex", {}) == "version 4");
  rex::test::WritePatchFile(game / "bin" / "game.xexp", rex::test::MakeTitleUpdatePatch(2));
  CHECK(TitleUpdateText(game, {}, "bin\\game.xex", update) == "version 2");
  rex::test::WritePatchFile(game / "DEFAULT.XEXp", {'n', 'o'});
  CHECK(TitleUpdateText(game, {}, "default.xex", update) == "from update");
  CHECK(TitleUpdateText(folder.path / "no_such", {}, "default.xex", update) == "from update");
}

REX_TEST_CASE("title update: a patch in the game overlay wins over the game source's", "[app]") {
  rex::test::TempFolder folder{"rex_title_update_"};
  const std::filesystem::path game = folder.path / "game";
  const std::filesystem::path over = folder.path / "overlay";
  std::filesystem::create_directories(over);
  rex::test::WritePatchFile(game / "default.xexp", rex::test::MakeTitleUpdatePatch(2));
  CHECK(TitleUpdateText(game, over, "default.xex", {}) == "version 2");  // it has no patch
  rex::test::WritePatchFile(over / "DEFAULT.XEXp", rex::test::MakeTitleUpdatePatch(5));
  CHECK(TitleUpdateText(game, over, "default.xex", {}) == "version 5");
  // A game source without host files: the overlay's patch is still read.
  CHECK(TitleUpdateText(folder.path / "no_such", over, "default.xex", {}) == "version 5");
  // A damaged one still wins: the launch would not apply the game source's.
  rex::test::WritePatchFile(over / "DEFAULT.XEXp", {'n', 'o'});
  CHECK(TitleUpdateText(game, over, "default.xex", "update") == "from update");
  // A package as overlay may hold a patch that cannot be read from here.
  rex::test::WritePatchFile(folder.path / "overlay.pkg", {'n', 'o'});
  CHECK(TitleUpdateText(game, folder.path / "overlay.pkg", "default.xex", "update") ==
        "from update");
}
