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
#include <chrono>
#include <format>
#include <string>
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
  GameFilesReport report;
  const std::string file = FileName(mismatch.path);
  const std::string patch = FileName(mismatch.patch_path);
  const bool named = !required_update.empty();
  // An error first: a patch that cannot be read or applied (damaged, or made for another release
  // of the module) is not a wrong update, and telling the player to replace it may be wrong.
  if (!mismatch.read_error.empty()) {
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
    case GameFilesProblem::kUnreadable:
      if (mismatch.patch_present) {
        report.heading = "Title update cannot be used";
        report.lines = {
            std::format("{} with its title update {} cannot be read: {}.", file, patch,
                        mismatch.read_error),
            "Check the game files and the title update, then start the game again."};
      } else {
        report.heading = "Game files cannot be read";
        report.lines = {std::format("{} cannot be read: {}.", file, mismatch.read_error),
                        "Check the game files, then start the game again."};
      }
      if (named) {
        report.lines.insert(report.lines.begin(), needs);
      }
      break;
  }

  const std::string found =
      mismatch.read_error.empty() ? ppc::FormatSectionDigest(mismatch.file_digest) : "unreadable";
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
      ImGui::SetCursorPosY(size.y * 0.16f);
      ImGui::PushFont(nullptr, 44.0f * unit);
      centred(title_, kText);
      ImGui::PopFont();
      ImGui::Dummy(ImVec2(0.0f, 32.0f * unit));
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

u16 HeldButtons(hid::IInputSystem* input) {
  u16 buttons = 0;
  if (input) {
    for (u32 user = 0; user < 4; ++user) {
      if (auto reading = input->GetState(user)) {
        buttons |= reading->state.buttons;
      }
    }
  }
  return buttons;
}

}  // namespace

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
    launch::PadKeyReader reader;
    // The first sample only primes the reader: a button already held when the screen appeared,
    // such as the one that left the launch menu, is not an answer.
    bool primed = false;
    bool pressed = false;
    while (!pressed) {
      const f64 now =
          std::chrono::duration<f64>(std::chrono::steady_clock::now().time_since_epoch()).count();
      bool other = false;
      const bool any = !reader.Sample(HeldButtons(input), 0, 0, now, &other).empty() || other;
      pressed = (primed && any) || dialog.TakeKey();
      primed = true;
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
