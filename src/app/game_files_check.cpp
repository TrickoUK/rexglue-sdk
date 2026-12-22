/**
 * @file        app/game_files_check.cpp
 * @brief       The screen that stops a launch when the game files do not match the recompiled
 *              code, such as a game without the title update the code was built against
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "app/game_files_check.h"

#include <algorithm>
#include <atomic>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <imgui.h>

#include <rex/app/title_app.h>
#include <rex/exit_code.h>
#include <rex/hid/input_system.h>
#include <rex/kernel/title_paths.h>
#include <rex/launch_menu.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/image.h>
#include <rex/ui/dialog.h>
#include <rex/ui/menu_font.h>
#include <rex/ui/menu_title.h>
#include <rex/ui/ui_system.h>

namespace rex::app {

namespace {

/** The file name of a guest path, such as default.xex for game:\default.xex. */
std::string FileName(std::string_view path) {
  const size_t slash = path.find_last_of("\\/:");
  return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

}  // namespace

GameFilesReport DescribeGameFilesMismatch(const kernel::ImageMismatch& mismatch,
                                          std::string_view required_update) {
  using filesystem::ImageReadFailure;
  using filesystem::PatchBase;
  GameFilesReport report;
  const std::string file = FileName(mismatch.path);
  const std::string patch = FileName(mismatch.patch_path);
  const bool named = !required_update.empty();
  // The failure says whether the digest was read: an error may come without a message.
  const bool read = mismatch.read_failure == ImageReadFailure::kNone;
  // ": why" for a sentence, nothing when the error has no message.
  const std::string why =
      mismatch.read_error.empty() ? std::string() : std::format(": {}", mismatch.read_error);
  // A patch whose descriptor names another base: either the module or the update is of another
  // release. The code records only the digest of the module with its update applied, so only a
  // module whose own digest is the code's proves the module right and the update wrong; any other
  // case cannot tell which of the two is wrong, and the message says so.
  const bool other_base = mismatch.patch_present && mismatch.patch_base == PatchBase::kOtherBase;
  const bool base_is_code = mismatch.base_digest && *mismatch.base_digest == mismatch.code_digest;
  // An error first: a file that cannot be read or applied is not a wrong update, and telling the
  // player to replace an update that may be the right one is wrong.
  if (!read && mismatch.read_failure == ImageReadFailure::kExecutable) {
    report.problem = GameFilesProblem::kUnreadable;
  } else if (!read && mismatch.patch_present && mismatch.patch_base == PatchBase::kNotAPatch) {
    report.problem = GameFilesProblem::kNotAPatch;
  } else if (other_base && base_is_code) {
    report.problem = GameFilesProblem::kUpdateOtherRelease;
  } else if (other_base) {
    report.problem = GameFilesProblem::kReleaseOrUpdate;
  } else if (!read && mismatch.patch_present) {
    report.problem = GameFilesProblem::kUpdateUnreadable;
  } else if (!read) {
    report.problem = GameFilesProblem::kUnreadable;
  } else if (mismatch.patch_present) {
    report.problem = GameFilesProblem::kOtherUpdate;
  } else if (named) {
    report.problem = GameFilesProblem::kUpdateMissing;
  } else {
    report.problem = GameFilesProblem::kOtherRelease;
  }

  const std::string needs = named ? std::format("This game needs {}.", required_update)
                                  : std::string();
  const std::string replace_update =
      named ? std::format("Replace {} with the one from {}, then start the game again.", patch,
                          required_update)
            : std::format("Replace {} with the title update this build was made for, then start "
                          "the game again.",
                          patch);
  switch (report.problem) {
    case GameFilesProblem::kUpdateMissing:
      report.heading = "Title update needed";
      report.lines = {needs,
                      std::format("It is not installed: {} was not found beside {}.", patch, file),
                      "Add the title update to the game files, then start the game again."};
      break;
    case GameFilesProblem::kOtherUpdate:
      report.heading = "Wrong title update";
      if (named) {
        report.lines = {needs,
                        std::format("The title update beside {} ({}) is a different one.", file,
                                    patch),
                        std::format("Replace it with {}, then start the game again.",
                                    required_update)};
      } else {
        report.lines = {
            std::format("The title update beside {} ({}) is not the one this build was made for.",
                        file, patch),
            "Use the game files and title update this build was made for, then start the game "
            "again."};
      }
      break;
    case GameFilesProblem::kOtherRelease:
      report.heading = "Game files do not match";
      report.lines = {
          std::format("The game files ({}) are of another release than the one this build was "
                      "made for.",
                      file),
          "Use the release this build was made for, then start the game again."};
      break;
    case GameFilesProblem::kUpdateOtherRelease:
      report.heading = "Title update of another release";
      report.lines = {std::format("The title update beside {} ({}) was made for another release "
                                  "of {}. {} itself is the one this build was made for.",
                                  file, patch, file, file),
                      named ? std::format("Replace {} with {}, then start the game again.", patch,
                                          required_update)
                            : std::format("Remove {}, then start the game again.", patch)};
      if (named) {
        report.lines.insert(report.lines.begin(), needs);
      }
      break;
    case GameFilesProblem::kReleaseOrUpdate:
      report.heading = "Game files and title update do not match";
      report.lines = {
          std::format("The title update beside {} ({}) was made for another release of {}.", file,
                      patch, file),
          "Either the game files or the title update are not the ones this build was made for.",
          named ? std::format("Use the game files of the release this build was made for, with "
                              "{}, then start the game again.",
                              required_update)
                : std::string("Use the game files and the title update this build was made for, "
                              "then start the game again.")};
      if (named) {
        report.lines.insert(report.lines.begin(), needs);
      }
      break;
    case GameFilesProblem::kUnreadable:
      report.heading = "Game files cannot be read";
      report.lines = {std::format("{} cannot be read{}.", file, why),
                      std::format("Copy {} from the game again, then start the game again.", file)};
      break;
    case GameFilesProblem::kUpdateUnreadable:
      report.heading = "Title update cannot be used";
      report.lines = {
          mismatch.read_failure == ImageReadFailure::kApply
              ? std::format("The title update {} cannot be applied to {}{}.", patch, file, why)
              : std::format("The title update {} beside {} cannot be read{}.", patch, file, why),
          replace_update};
      if (named) {
        report.lines.insert(report.lines.begin(), needs);
      }
      break;
    case GameFilesProblem::kNotAPatch:
      report.heading = "Title update cannot be used";
      report.lines = {std::format("{} beside {} is not a title update for it{}.", patch, file, why),
                      replace_update};
      if (named) {
        report.lines.insert(report.lines.begin(), needs);
      }
      break;
  }

  const std::string found =
      read ? ppc::FormatSectionDigest(mismatch.file_digest) : "unreadable";
  const std::string with = mismatch.patch_present ? std::format(" with {}", patch)
                                                  : std::format(", no {}", patch);
  report.detail = std::format("{}{}: {}, built for {}", file, with, found,
                              ppc::FormatSectionDigest(mismatch.code_digest));
  report.log = std::format(
      "game files check: {} - {}{} ({}); needs {}; game files digest {}, recompiled code digest "
      "{}{}",
      report.heading, mismatch.path,
      mismatch.patch_present ? std::format(" with title update {}", mismatch.patch_path)
                             : std::format(", no title update {}", mismatch.patch_path),
      mismatch.executable ? "the executable" : "a DLL module",
      named ? std::string(required_update) : "the release the code was built from", found,
      ppc::FormatSectionDigest(mismatch.code_digest),
      mismatch.read_error.empty() ? std::string() : std::format("; {}", mismatch.read_error));
  if (other_base) {
    report.log += std::format("; the title update was made for another release of {}", file);
    report.log += base_is_code ? std::format("; {} without it is the one the code was built from",
                                             file)
                               : std::string("; whether the game files or the title update are "
                                             "of another release is not known");
  }
  return report;
}

namespace {

class GameFilesDialog final : public ui::DialogBase {
 public:
  GameFilesDialog(const GameFilesReport& report, std::string title)
      : report_(report), title_(std::move(title)) {}

  /** A key pressed since the last call. Read while drawing: ImGui answers only inside a frame. */
  bool TakeKey() { return std::exchange(key_, false); }

  bool Draw(ImGuiIO& io) override {
    const ui::MenuFontScope menu_font;
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END; ++key) {
      key_ = key_ || ImGui::IsKeyPressed(static_cast<ImGuiKey>(key), false);
    }
    const ImVec2 size = io.DisplaySize;
    const f32 unit = std::max(size.y / 720.0f, 0.5f);
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(12, 14, 18, 255));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    constexpr ImGuiWindowFlags kFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##rex_game_files", nullptr, kFlags)) {
      const auto centred = [&](const std::string& text, ImU32 colour) {
        const f32 width = size.x * 0.72f;
        const f32 w = std::min(ImGui::CalcTextSize(text.c_str()).x, width);
        ImGui::SetCursorPosX((size.x - w) * 0.5f);
        ImGui::PushTextWrapPos((size.x + w) * 0.5f + 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
      };
      constexpr ImU32 kText = IM_COL32(230, 232, 236, 255);
      constexpr ImU32 kDim = IM_COL32(140, 146, 156, 255);
      constexpr ImU32 kWarn = IM_COL32(230, 190, 90, 255);
      // The game's name where every screen has it; the rest where it was under the old title.
      ui::DrawMenuTitle(title_, kText);
      ImGui::SetCursorPosY(size.y * 0.16f + 84.0f * unit);
      ImGui::PushFont(nullptr, 30.0f * unit);
      centred(report_.heading, kWarn);
      ImGui::PopFont();
      ImGui::Dummy(ImVec2(0.0f, 24.0f * unit));
      ImGui::PushFont(nullptr, 24.0f * unit);
      for (const std::string& line : report_.lines) {
        centred(line, kText);
        ImGui::Dummy(ImVec2(0.0f, 12.0f * unit));
      }
      ImGui::PopFont();
      ImGui::Dummy(ImVec2(0.0f, 24.0f * unit));
      // Smaller, so that the digests stay on one line.
      ImGui::PushFont(nullptr, 15.0f * unit);
      centred(report_.detail, kDim);
      ImGui::PopFont();
      ImGui::PushFont(nullptr, 24.0f * unit);
      ImGui::SetCursorPosY(size.y - 60.0f * unit);
      centred("Press any button to quit", kDim);
      ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    return true;
  }

 private:
  const GameFilesReport& report_;
  std::string title_;
  bool key_ = false;
};

std::atomic<u64> g_screen_samples{0};

/** Each user's pad: what it holds, and the presses queued since the last read. */
std::array<PadSample, PadPressReader::kPads> ReadPads(hid::IInputSystem* input) {
  std::array<PadSample, PadPressReader::kPads> pads{};
  if (input) {
    for (u32 user = 0; user < PadPressReader::kPads; ++user) {
      if (auto reading = input->GetState(user)) {
        pads[user].connected = true;
        pads[user].held = reading->state.buttons;
        if (auto presses = input->TakePadPresses(user)) {
          pads[user].presses = *presses;
        }
      }
    }
  }
  return pads;
}

}  // namespace

u64 GameFilesScreenSamples() {
  return g_screen_samples.load(std::memory_order_acquire);
}

void TitleApp::StopForGameFiles(const kernel::ImageMismatch& mismatch) {
  const std::string required = GetTitleRuntime().GetTitlePaths().required_update.Get();
  const GameFilesReport report = DescribeGameFilesMismatch(mismatch, required);
  // One line that names the update and both digests: all a run without a screen shows.
  REXLOG_ERROR("{}", report.log);
  MarkFailed(ExitCode::kGameFilesMismatch);
  ui::IUISystem* ui = FindUI();
  // The screen is for a player: a run without the launch menu (development, automated runs) or
  // without a window ends at once, as it must never wait for input nobody will give.
  const bool screen = launch::GetLaunchMenu().GetSettings().menu.Get() && ui &&
                      ui->HasWindow() && !IsHeadlessRequested();
  if (screen && !IsShutdownRequested()) {
    std::string title = launch::GetLaunchMenu().GetSettings().title_name.Get();
    if (title.empty()) {
      title = ui->GetSettings().title.Get();
    }
    if (title.empty()) {
      title = GetName();
    }
    hid::IInputSystem* input = FindInput();
    GameFilesDialog dialog(report, title);
    ScopeGuard shown = ui->AddDialog(dialog);
    REXLOG_INFO("game files check: the screen is shown, any button or key quits");
    // Only a new press quits: a button or direction already held when the screen appeared, such
    // as the one that left the launch menu, is not an answer however long it is held.
    PadPressReader reader;
    ScopeGuard connections;
    if (input) {
      connections = input->OnConnectionChange(
          [&reader](u32 user, bool /*connected*/) { reader.Forget(user); });
    }
    bool pressed = false;
    while (!pressed) {
      pressed = reader.Sample(ReadPads(input));
      pressed = pressed || dialog.TakeKey();
      g_screen_samples.fetch_add(1, std::memory_order_acq_rel);
      if (!pressed && !RunFrame()) {
        break;
      }
    }
    if (input) {
      for (u32 user = 0; user < 4; ++user) {
        (void)input->TakePadPresses(user);
      }
    }
  }
  ::rex::app::RequestShutdown(static_cast<i32>(ExitCode::kGameFilesMismatch));
}

}  // namespace rex::app
