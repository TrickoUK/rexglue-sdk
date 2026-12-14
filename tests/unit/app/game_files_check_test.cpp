/**
 * @file        tests/unit/app/game_files_check_test.cpp
 * @brief       The words of the screen that stops a launch whose game files do not match the code
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <format>
#include <array>
#include <string>
#include <string_view>

#include <rex/ppc/image.h>

#include "app/game_files_check.h"

namespace {

using rex::app::DescribeGameFilesMismatch;
using rex::app::GameFilesProblem;
using rex::app::GameFilesReport;
using Digest = std::array<rex::u8, 0x14>;

constexpr std::string_view kRequired = "Made-up Update 3 (XEX 0.0.3.0)";

Digest MadeUp(rex::u8 first) {
  Digest digest{};
  for (size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<rex::u8>(first + i);
  }
  return digest;
}

rex::kernel::ImageMismatch Mismatch(bool patch_present, bool executable = true) {
  const std::string path = executable ? "game:\\default.xex" : "game:\\media\\extra.xex";
  return {.path = path,
          .patch_path = path + "p",
          .patch_present = patch_present,
          .executable = executable,
          .file_digest = MadeUp(0x01),
          .code_digest = MadeUp(0x61),
          .read_error = {}};
}

bool Says(const GameFilesReport& report, std::string_view part) {
  return std::ranges::any_of(report.lines, [&](const std::string& line) {
    return line.find(part) != std::string::npos;
  });
}

}  // namespace

REX_TEST_CASE("game files check: no patch with a required update is the missing update",
              "[app][game_files]") {
  const GameFilesReport report = DescribeGameFilesMismatch(Mismatch(false), kRequired);
  CHECK(report.problem == GameFilesProblem::kUpdateMissing);
  CHECK(report.heading == "Title update needed");
  CHECK(Says(report, std::format("This game needs {}.", kRequired)));
  CHECK(Says(report, "default.xexp was not found beside default.xex"));
  CHECK(report.log.find(kRequired) != std::string::npos);
  CHECK(report.log.find(rex::ppc::FormatSectionDigest(MadeUp(0x01))) != std::string::npos);
  CHECK(report.log.find(rex::ppc::FormatSectionDigest(MadeUp(0x61))) != std::string::npos);
  CHECK(report.detail.find(rex::ppc::FormatSectionDigest(MadeUp(0x61))) != std::string::npos);
}

REX_TEST_CASE("game files check: a patch that does not match is another update",
              "[app][game_files]") {
  const GameFilesReport report = DescribeGameFilesMismatch(Mismatch(true), kRequired);
  CHECK(report.problem == GameFilesProblem::kOtherUpdate);
  CHECK(report.heading == "Wrong title update");
  CHECK(Says(report, std::format("This game needs {}.", kRequired)));
  CHECK(Says(report, "(default.xexp) is a different one"));
  CHECK(Says(report, std::format("Replace it with {}", kRequired)));
  CHECK(report.log.find("with title update game:\\default.xexp") != std::string::npos);
}

REX_TEST_CASE("game files check: an empty required update gives a generic message",
              "[app][game_files]") {
  const GameFilesReport release = DescribeGameFilesMismatch(Mismatch(false), "");
  CHECK(release.problem == GameFilesProblem::kOtherRelease);
  CHECK(release.heading == "Game files do not match");
  CHECK(Says(release, "another release"));
  CHECK_FALSE(Says(release, "needs"));
  CHECK(release.log.find("the release the code was built from") != std::string::npos);

  const GameFilesReport update = DescribeGameFilesMismatch(Mismatch(true), "");
  CHECK(update.problem == GameFilesProblem::kOtherUpdate);
  CHECK(Says(update, "not the one this build was made for"));
  CHECK_FALSE(Says(update, "needs"));
}

REX_TEST_CASE("game files check: a DLL module is named by its file", "[app][game_files]") {
  const GameFilesReport report = DescribeGameFilesMismatch(Mismatch(false, false), kRequired);
  CHECK(report.problem == GameFilesProblem::kUpdateMissing);
  CHECK(Says(report, "extra.xexp was not found beside extra.xex"));
  CHECK(report.log.find("game:\\media\\extra.xex") != std::string::npos);
  CHECK(report.log.find("a DLL module") != std::string::npos);
}

REX_TEST_CASE("game files check: an unreadable module says why", "[app][game_files]") {
  auto mismatch = Mismatch(false);
  mismatch.read_error = "the XEX header size is out of range";
  mismatch.file_digest = {};
  const GameFilesReport report = DescribeGameFilesMismatch(mismatch, kRequired);
  CHECK(report.problem == GameFilesProblem::kUnreadable);
  CHECK(Says(report, "default.xex cannot be read: the XEX header size is out of range"));
  CHECK(report.log.find("unreadable") != std::string::npos);
}

REX_TEST_CASE("game files check: a title update that cannot be read or applied says so",
              "[app][game_files]") {
  auto mismatch = Mismatch(true);
  mismatch.read_error = "the title update default.xexp was made for another release of default.xex";
  mismatch.file_digest = {};
  const GameFilesReport report = DescribeGameFilesMismatch(mismatch, kRequired);
  CHECK(report.problem == GameFilesProblem::kUnreadable);
  CHECK(report.heading == "Title update cannot be used");
  CHECK(Says(report, std::format("This game needs {}.", kRequired)));
  CHECK(Says(report, "default.xex with its title update default.xexp cannot be read: the title "
                     "update default.xexp was made for another release of default.xex."));
  CHECK_FALSE(Says(report, "Replace it"));
  CHECK(report.log.find("made for another release") != std::string::npos);
}
