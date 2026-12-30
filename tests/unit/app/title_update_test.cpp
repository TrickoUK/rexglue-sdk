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
#include <fstream>
#include <optional>
#include <vector>

#include <rex/types.h>

#include "app/title_update.h"
#include "temp_folder.h"

namespace {

using rex::app::ReadTitleUpdateNumber;
using rex::app::TitleUpdateText;

constexpr rex::u32 kDescriptor = 0x40;

void Put(std::vector<rex::u8>& bytes, size_t at, rex::u32 value) {
  for (size_t i = 0; i < 4; ++i) {
    bytes[at + i] = static_cast<rex::u8>(value >> (24 - 8 * i));
  }
}

// A patch header with only what the number is read from: one optional header, the delta
// descriptor, with a target version of 0.0.number.qfe.
std::vector<rex::u8> Patch(rex::u32 number, rex::u32 qfe = 7) {
  std::vector<rex::u8> bytes(0x100, 0);
  Put(bytes, 0x00, 0x58455832);  // 'XEX2'
  Put(bytes, 0x08, 0x100);       // header size
  Put(bytes, 0x14, 1);           // header count
  Put(bytes, 0x18, 0x000005FF);
  Put(bytes, 0x1C, kDescriptor);
  Put(bytes, kDescriptor, 0x5C);
  Put(bytes, kDescriptor + 4, (number << 8) | qfe);
  return bytes;
}

void Write(const std::filesystem::path& file, const std::vector<rex::u8>& bytes) {
  std::filesystem::create_directories(file.parent_path());
  std::ofstream(file, std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

REX_TEST_CASE("title update: the number is the target version's build field", "[app]") {
  rex::test::TempFolder folder{"rex_title_update_"};
  const std::filesystem::path file = folder.path / "made_up.xexp";
  for (const rex::u32 number : {1u, 5u, 300u}) {
    Write(file, Patch(number));
    CHECK(ReadTitleUpdateNumber(file) == number);
  }
}

REX_TEST_CASE("title update: a missing, short or damaged patch gives no number", "[app]") {
  rex::test::TempFolder folder{"rex_title_update_"};
  const std::filesystem::path file = folder.path / "made_up.xexp";
  CHECK_FALSE(ReadTitleUpdateNumber(file));
  CHECK_FALSE(ReadTitleUpdateNumber(folder.path));
  const auto refused = [&file](const std::vector<rex::u8>& bytes) {
    Write(file, bytes);
    return !ReadTitleUpdateNumber(file).has_value();
  };
  CHECK(refused({}));
  std::vector<rex::u8> bytes = Patch(2);
  bytes.resize(12);
  CHECK(refused(bytes));
  bytes = Patch(2);
  bytes.resize(0x80);  // shorter than the header size it names
  CHECK(refused(bytes));
  bytes = Patch(2);
  Put(bytes, 0x00, 0x12345678);
  CHECK(refused(bytes));
  bytes = Patch(2);
  Put(bytes, 0x08, 0xFFFFFFFF);
  CHECK(refused(bytes));
  bytes = Patch(2);
  Put(bytes, 0x14, 0xFFFFFFFF);  // header count past the header
  CHECK(refused(bytes));
  bytes = Patch(2);
  Put(bytes, 0x18, 0x00040006);  // no delta descriptor
  CHECK(refused(bytes));
  bytes = Patch(2);
  Put(bytes, 0x1C, 0xF0);  // the descriptor runs past the header
  CHECK(refused(bytes));
  bytes = Patch(2);
  Put(bytes, 0x1C, 0xFFFFFFFF);
  CHECK(refused(bytes));
  CHECK(refused(Patch(0)));
}

REX_TEST_CASE("title update: the line's text, from the patch beside the executable", "[app]") {
  rex::test::TempFolder folder{"rex_title_update_"};
  const std::filesystem::path game = folder.path / "game";
  const std::filesystem::path update = folder.path / "update";
  std::filesystem::create_directories(game);
  std::filesystem::create_directories(update);
  CHECK(TitleUpdateText(game, "default.xex", {}).empty());
  CHECK(TitleUpdateText(game, "default.xex", update) == "from update");
  // A patch in the update folder is not the one a launch applies.
  Write(update / "default.xexp", Patch(9));
  CHECK(TitleUpdateText(game, "default.xex", update) == "from update");
  Write(game / "DEFAULT.XEXp", Patch(4));  // found whatever its case
  CHECK(TitleUpdateText(game, "default.xex", update) == "version 4");
  CHECK(TitleUpdateText(game, "default.xex", {}) == "version 4");
  Write(game / "bin" / "game.xexp", Patch(2));
  CHECK(TitleUpdateText(game, "bin\\game.xex", update) == "version 2");
  Write(game / "DEFAULT.XEXp", {'n', 'o'});
  CHECK(TitleUpdateText(game, "default.xex", update) == "from update");
  CHECK(TitleUpdateText(folder.path / "no_such", "default.xex", update) == "from update");
}
