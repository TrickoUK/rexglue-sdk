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
#include <utility>
#include <vector>

#include <rex/hid/input_system.h>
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

namespace {

using rex::filesystem::ImageReadFailure;
using rex::filesystem::PatchBase;

rex::kernel::ImageMismatch Unreadable(bool patch_present, ImageReadFailure failure,
                                      PatchBase base, std::string error) {
  auto mismatch = Mismatch(patch_present);
  mismatch.read_error = std::move(error);
  mismatch.read_failure = failure;
  mismatch.patch_base = base;
  mismatch.file_digest = {};
  return mismatch;
}

/** The whole screen text, to check what it never says. */
std::string AllText(const GameFilesReport& report) {
  std::string text = report.heading;
  for (const std::string& line : report.lines) {
    text += "\n" + line;
  }
  return text;
}

}  // namespace

REX_TEST_CASE("game files check: an unreadable module says why", "[app][game_files]") {
  const GameFilesReport report = DescribeGameFilesMismatch(
      Unreadable(false, ImageReadFailure::kExecutable, PatchBase::kNoPatch,
                 "the XEX header size is out of range"),
      kRequired);
  CHECK(report.problem == GameFilesProblem::kUnreadable);
  CHECK(report.heading == "Game files cannot be read");
  CHECK(report.lines == std::vector<std::string>{
                            "default.xex cannot be read: the XEX header size is out of range.",
                            "Copy default.xex from the game again, then start the game again."});
  CHECK(report.log.find("unreadable") != std::string::npos);
}

REX_TEST_CASE("game files check: a read that failed with no message is still a read failure",
              "[app][game_files]") {
  // The failure, not the message, says the digest was not read.
  const GameFilesReport module = DescribeGameFilesMismatch(
      Unreadable(false, ImageReadFailure::kExecutable, PatchBase::kNoPatch, ""), kRequired);
  CHECK(module.problem == GameFilesProblem::kUnreadable);
  CHECK(module.lines.front() == "default.xex cannot be read.");
  CHECK(module.log.find("unreadable") != std::string::npos);
  CHECK(module.detail.find("unreadable") != std::string::npos);

  const GameFilesReport patch = DescribeGameFilesMismatch(
      Unreadable(true, ImageReadFailure::kPatch, PatchBase::kNoPatch, ""), kRequired);
  CHECK(patch.problem == GameFilesProblem::kUpdateUnreadable);
  CHECK(Says(patch, "The title update default.xexp beside default.xex cannot be read."));

  const GameFilesReport apply = DescribeGameFilesMismatch(
      Unreadable(true, ImageReadFailure::kApply, PatchBase::kThisBase, ""), kRequired);
  CHECK(apply.problem == GameFilesProblem::kUpdateUnreadable);
  CHECK(Says(apply, "The title update default.xexp cannot be applied to default.xex."));
}

REX_TEST_CASE("game files check: a damaged executable with a title update beside it blames the "
              "executable",
              "[app][game_files]") {
  const GameFilesReport report = DescribeGameFilesMismatch(
      Unreadable(true, ImageReadFailure::kExecutable, PatchBase::kNoPatch,
                 "the XEX header size is out of range"),
      kRequired);
  CHECK(report.problem == GameFilesProblem::kUnreadable);
  CHECK(report.heading == "Game files cannot be read");
  CHECK(Says(report, "default.xex cannot be read: the XEX header size is out of range."));
  CHECK(Says(report, "Copy default.xex from the game again"));
  // Nothing on the screen blames the update.
  CHECK(AllText(report).find("default.xexp") == std::string::npos);
  CHECK(AllText(report).find("title update") == std::string::npos);
  CHECK(AllText(report).find("Title update") == std::string::npos);
}

REX_TEST_CASE("game files check: a title update that cannot be read blames the update",
              "[app][game_files]") {
  const GameFilesReport report = DescribeGameFilesMismatch(
      Unreadable(true, ImageReadFailure::kPatch, PatchBase::kNoPatch,
                 "the executable is shorter than an XEX header"),
      kRequired);
  CHECK(report.problem == GameFilesProblem::kUpdateUnreadable);
  CHECK(report.heading == "Title update cannot be used");
  CHECK(report.lines ==
        std::vector<std::string>{
            std::format("This game needs {}.", kRequired),
            "The title update default.xexp beside default.xex cannot be read: the executable is "
            "shorter than an XEX header.",
            std::format("Replace default.xexp with the one from {}, then start the game again.",
                        kRequired)});

  const GameFilesReport generic = DescribeGameFilesMismatch(
      Unreadable(true, ImageReadFailure::kPatch, PatchBase::kNoPatch, "made-up error"), "");
  CHECK(generic.lines == std::vector<std::string>{
                             "The title update default.xexp beside default.xex cannot be read: "
                             "made-up error.",
                             "Replace default.xexp with the title update this build was made for, "
                             "then start the game again."});
}

REX_TEST_CASE("game files check: a title update for this base that cannot be applied blames the "
              "update",
              "[app][game_files]") {
  for (const PatchBase base : {PatchBase::kThisBase}) {
    const GameFilesReport report = DescribeGameFilesMismatch(
        Unreadable(true, ImageReadFailure::kApply, base, "made-up delta error"), kRequired);
    CHECK(report.problem == GameFilesProblem::kUpdateUnreadable);
    CHECK(Says(report, "The title update default.xexp cannot be applied to default.xex: made-up "
                       "delta error."));
    CHECK(Says(report, std::format("Replace default.xexp with the one from {}", kRequired)));
  }
}

REX_TEST_CASE("game files check: a file named as the update that is no patch says so",
              "[app][game_files]") {
  const GameFilesReport report = DescribeGameFilesMismatch(
      Unreadable(true, ImageReadFailure::kApply, PatchBase::kNotAPatch,
                 "XEX patch has no delta descriptor"),
      kRequired);
  CHECK(report.problem == GameFilesProblem::kNotAPatch);
  CHECK(report.heading == "Title update cannot be used");
  CHECK(report.lines ==
        std::vector<std::string>{
            std::format("This game needs {}.", kRequired),
            "default.xexp beside default.xex is not a title update for it: XEX patch has no delta "
            "descriptor.",
            std::format("Replace default.xexp with the one from {}, then start the game again.",
                        kRequired)});
}

REX_TEST_CASE("game files check: a title update for another base beside the right executable "
              "blames the update",
              "[app][game_files]") {
  // The digest read, but does not match; the patch names another base, and the executable's own
  // digest is the one the code was built from: the executable is right.
  auto mismatch = Mismatch(true);
  mismatch.patch_base = PatchBase::kOtherBase;
  mismatch.base_digest = mismatch.code_digest;
  const GameFilesReport named = DescribeGameFilesMismatch(mismatch, kRequired);
  CHECK(named.problem == GameFilesProblem::kUpdateOtherRelease);
  CHECK(named.heading == "Title update of another release");
  CHECK(named.lines ==
        std::vector<std::string>{
            std::format("This game needs {}.", kRequired),
            "The title update beside default.xex (default.xexp) was made for another release of "
            "default.xex. default.xex itself is the one this build was made for.",
            std::format("Replace default.xexp with {}, then start the game again.", kRequired)});
  CHECK(named.log.find("default.xex without it is the one the code was built from") !=
        std::string::npos);

  const GameFilesReport generic = DescribeGameFilesMismatch(mismatch, "");
  CHECK(generic.problem == GameFilesProblem::kUpdateOtherRelease);
  CHECK(generic.lines.back() == "Remove default.xexp, then start the game again.");
  CHECK_FALSE(Says(generic, "needs"));

  // Also when the delta of such a patch cannot be applied.
  auto applied = Unreadable(true, ImageReadFailure::kApply, PatchBase::kOtherBase,
                            "made-up delta error");
  applied.base_digest = applied.code_digest;
  CHECK(DescribeGameFilesMismatch(applied, kRequired).problem ==
        GameFilesProblem::kUpdateOtherRelease);
}

REX_TEST_CASE("game files check: a title update for another base that cannot be placed blames "
              "neither file",
              "[app][game_files]") {
  // The executable's own digest is not the code's, or was not kept: the executable may be of
  // another release, or the update may be, and nothing recorded tells which.
  auto other = Mismatch(true);
  other.patch_base = PatchBase::kOtherBase;
  other.base_digest = MadeUp(0x31);
  auto unknown = other;
  unknown.base_digest.reset();
  for (const auto& mismatch : {other, unknown}) {
    const GameFilesReport named = DescribeGameFilesMismatch(mismatch, kRequired);
    CHECK(named.problem == GameFilesProblem::kReleaseOrUpdate);
    CHECK(named.heading == "Game files and title update do not match");
    CHECK(named.lines ==
          std::vector<std::string>{
              std::format("This game needs {}.", kRequired),
              "The title update beside default.xex (default.xexp) was made for another release "
              "of default.xex.",
              "Either the game files or the title update are not the ones this build was made "
              "for.",
              std::format("Use the game files of the release this build was made for, with {}, "
                          "then start the game again.",
                          kRequired)});
    CHECK(named.log.find("is not known") != std::string::npos);

    const GameFilesReport generic = DescribeGameFilesMismatch(mismatch, "");
    CHECK(generic.problem == GameFilesProblem::kReleaseOrUpdate);
    CHECK_FALSE(Says(generic, "needs"));
    CHECK(generic.lines.back() ==
          "Use the game files and the title update this build was made for, then start the game "
          "again.");
    // Neither file is named as the wrong one.
    CHECK_FALSE(Says(generic, "itself is"));
    CHECK_FALSE(Says(generic, "Replace"));
    CHECK_FALSE(Says(generic, "Remove"));
  }
  // Also when the delta of such a patch cannot be applied.
  const GameFilesReport applied = DescribeGameFilesMismatch(
      Unreadable(true, ImageReadFailure::kApply, PatchBase::kOtherBase, "made-up delta error"),
      kRequired);
  CHECK(applied.problem == GameFilesProblem::kReleaseOrUpdate);
}

REX_TEST_CASE("game files check: a title update for this base is another update whatever the "
              "executable's own digest",
              "[app][game_files]") {
  auto mismatch = Mismatch(true);
  mismatch.patch_base = PatchBase::kThisBase;
  mismatch.base_digest = mismatch.code_digest;
  CHECK(DescribeGameFilesMismatch(mismatch, kRequired).problem == GameFilesProblem::kOtherUpdate);
}

REX_TEST_CASE("game files check: every case names the right file in its log line",
              "[app][game_files]") {
  // The kinds a patch for this base can give: the update is to blame, never the base alone.
  auto other_update = Mismatch(true);
  other_update.patch_base = PatchBase::kThisBase;
  const GameFilesReport update = DescribeGameFilesMismatch(other_update, kRequired);
  CHECK(update.problem == GameFilesProblem::kOtherUpdate);
  CHECK(update.log.find("made for another release") == std::string::npos);
  CHECK(update.log.find("with title update game:\\default.xexp") != std::string::npos);
}

// ---- the screen's pad reader ----

namespace {

using rex::app::PadPressReader;
using rex::app::PadSample;
using Pads = std::array<PadSample, PadPressReader::kPads>;

Pads Connected(rex::u16 pad0, rex::u16 pad1 = 0) {
  Pads pads{};
  pads[0] = {.connected = true, .held = pad0, .presses = 0};
  pads[1] = {.connected = true, .held = pad1, .presses = 0};
  return pads;
}

}  // namespace

REX_TEST_CASE("game files check: a button pressed on one pad counts while another pad holds it",
              "[app][game_files]") {
  PadPressReader reader;
  CHECK_FALSE(reader.Sample(Connected(rex::hid::kPadB, 0)));
  CHECK_FALSE(reader.Sample(Connected(rex::hid::kPadB, 0)));
  CHECK(reader.Sample(Connected(rex::hid::kPadB, rex::hid::kPadB)));
}

REX_TEST_CASE("game files check: a held button is no press, and only a new press counts",
              "[app][game_files]") {
  PadPressReader reader;
  CHECK_FALSE(reader.Sample(Connected(rex::hid::kPadA)));
  for (int i = 0; i < 100; ++i) {
    CHECK_FALSE(reader.Sample(Connected(rex::hid::kPadA)));
  }
  CHECK_FALSE(reader.Sample(Connected(0)));
  CHECK(reader.Sample(Connected(rex::hid::kPadA)));
}

REX_TEST_CASE("game files check: a pad that connects holding a button is no press",
              "[app][game_files]") {
  PadPressReader reader;
  Pads pads = Connected(0);
  pads[1].connected = false;
  CHECK_FALSE(reader.Sample(pads));
  // Connects holding B, its queue holding the press the input system saw on connecting.
  pads[1] = {.connected = true, .held = rex::hid::kPadB, .presses = rex::hid::kPadB};
  CHECK_FALSE(reader.Sample(pads));
  pads[1].presses = 0;
  CHECK_FALSE(reader.Sample(pads));
  // Disconnects and reconnects between two frames, holding another button.
  reader.Forget(1);
  pads[1] = {.connected = true, .held = rex::hid::kPadB | rex::hid::kPadX,
             .presses = rex::hid::kPadX};
  CHECK_FALSE(reader.Sample(pads));
  pads[1].presses = 0;
  CHECK_FALSE(reader.Sample(pads));
  pads[1].held = 0;
  CHECK_FALSE(reader.Sample(pads));
  pads[1].held = rex::hid::kPadX;
  CHECK(reader.Sample(pads));
}

REX_TEST_CASE("game files check: a tap between two frames counts", "[app][game_files]") {
  PadPressReader reader;
  CHECK_FALSE(reader.Sample(Connected(0)));
  Pads pads = Connected(0);
  pads[0].presses = rex::hid::kPadY;  // Down and up again before the frame read the pad.
  CHECK(reader.Sample(pads));
  CHECK(reader.Sample(Connected(rex::hid::kPadA)));
  // A button held from one frame to the next, released and pressed again in between, cannot be
  // told from a reconnect: no press. Released at either end, it counts.
  pads = Connected(rex::hid::kPadA);
  pads[0].presses = rex::hid::kPadA;
  CHECK_FALSE(reader.Sample(pads));
  pads = Connected(0);
  pads[0].presses = rex::hid::kPadA;
  CHECK(reader.Sample(pads));
}
