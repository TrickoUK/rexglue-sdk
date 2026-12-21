/**
 * @file        tests/unit/app/wrap_text_test.cpp
 * @brief       Word wrap for the launch menu's boxes (rex/ui/wrap_text.h): lines fit the width,
 *              words are never split, nothing is lost
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>
#include <string_view>
#include <vector>

#include <rex/ui/wrap_text.h>

namespace {
// One unit per character, as a fixed-width font.
float Chars(std::string_view s) {
  return static_cast<float>(s.size());
}
}  // namespace

REX_TEST_CASE("wrap text: a short line stays one line", "[app][ui]") {
  CHECK(rex::ui::WrapText("Import into a new set", 40.0f, Chars) ==
        std::vector<std::string>{"Import into a new set"});
}

REX_TEST_CASE("wrap text: a long line breaks at spaces and every line fits", "[app][ui]") {
  const std::string text =
      "This game also keeps progress in its profile, which is not imported: only its saved "
      "games are.";
  const auto lines = rex::ui::WrapText(text, 40.0f, Chars);
  REQUIRE(lines.size() == 3);
  std::string joined;
  for (const std::string& line : lines) {
    CHECK(Chars(line) <= 40.0f);
    CHECK(!line.empty());
    CHECK(line.front() != ' ');
    CHECK(line.back() != ' ');
    joined += (joined.empty() ? "" : " ") + line;
  }
  CHECK(joined == text);
}

REX_TEST_CASE("wrap text: a word wider than the box gets its own line, unsplit", "[app][ui]") {
  CHECK(rex::ui::WrapText("a verylongword b", 6.0f, Chars) ==
        std::vector<std::string>{"a", "verylongword", "b"});
}

REX_TEST_CASE("wrap text: empty text and extra spaces", "[app][ui]") {
  CHECK(rex::ui::WrapText("", 10.0f, Chars) == std::vector<std::string>{""});
  CHECK(rex::ui::WrapText("  one two  ", 7.0f, Chars) == std::vector<std::string>{"one two"});
  CHECK(rex::ui::WrapText("   ", 7.0f, Chars) == std::vector<std::string>{""});
}

REX_TEST_CASE("wrap text: spacing inside a line is kept, trimmed only at a break", "[app][ui]") {
  // The import list's package lines use three-space gaps between name, file and size.
  CHECK(rex::ui::WrapText("Name   FILE0001   1.2 MB", 40.0f, Chars) ==
        std::vector<std::string>{"Name   FILE0001   1.2 MB"});
  CHECK(rex::ui::WrapText("aaa   bbb   ccc", 9.0f, Chars) ==
        std::vector<std::string>{"aaa   bbb", "ccc"});
}

REX_TEST_CASE("wrap text: a newline always starts a new line", "[app][ui]") {
  CHECK(rex::ui::WrapText("1 save imported into 'Xbox save'.\nUse it for this start?", 80.0f,
                          Chars) == std::vector<std::string>{"1 save imported into 'Xbox save'.",
                                                             "Use it for this start?"});
  CHECK(rex::ui::WrapText("one two\nthree four", 7.0f, Chars) ==
        std::vector<std::string>{"one two", "three", "four"});
  CHECK(rex::ui::WrapText("a\n\nb", 10.0f, Chars) == std::vector<std::string>{"a", "", "b"});
}
