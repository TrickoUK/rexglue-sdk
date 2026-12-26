/**
 * @file        app/boot_screens.cpp
 * @brief       Draws the install and game files screens
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "app/boot_screens.h"

#include <algorithm>
#include <format>
#include <vector>

#include <imgui.h>

#include <rex/ui/menu_style.h>
#include <rex/ui/menu_title.h>

#include "ui/menu_painter.h"

namespace rex::app {

void DrawInstallScreen(const InstallView& view, const std::string& title,
                       const std::string& source) {
  const ImVec2 size = ImGui::GetIO().DisplaySize;
  const f32 unit = std::max(size.y / 720.0f, 0.5f);
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowSize(size);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ui::menu_colors::kPanel);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  constexpr ImGuiWindowFlags kFlags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
      ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
  if (ImGui::Begin("##rex_install", nullptr, kFlags)) {
    const auto centred = [&](const std::string& text, ImU32 colour) {
      const f32 width = size.x * 0.72f;
      const f32 w = std::min(ImGui::CalcTextSize(text.c_str()).x, width);
      ImGui::SetCursorPosX((size.x - w) * 0.5f);
      ImGui::PushTextWrapPos((size.x + w) * 0.5f + 1.0f);
      ImGui::PushStyleColor(ImGuiCol_Text, colour);
      ImGui::TextUnformatted(text.c_str());
      ui::RecordMenuItem(text);
      ImGui::PopStyleColor();
      ImGui::PopTextWrapPos();
    };
    using ui::menu_colors::kDim;
    using ui::menu_colors::kText;
    const ui::MenuStyle style = ui::GetMenuStyle();
    ui::DrawMenuBackground(ImGui::GetWindowDrawList(), ImVec2(0.0f, 0.0f), size, style.accent);
    ui::MenuPainter paint(ImGui::GetWindowDrawList(), unit);
    const auto legend = [&](const std::vector<ui::LegendKey>& keys) {
      paint.Legend(size.x * 0.5f / unit, size.y / unit - 46.0f, keys, size.x / unit - 40.0f,
                   ui::Align::kCentre);
    };
    // The game's name where every screen has it; the rest where it was under the old title.
    ui::DrawMenuTitle(title, kText);
    ui::RecordMenuItem(title);
    ImGui::SetCursorPosY(size.y * 0.18f + 92.0f * unit);
    ImGui::PushFont(nullptr, 24.0f * unit);
    if (!view.error.empty()) {
      centred(view.error, ui::menu_colors::kError);
      ImGui::Dummy(ImVec2(0.0f, 24.0f * unit));
      centred("Game files are read from:", kDim);
      // Smaller, so that a long folder name stays on one line.
      ImGui::PushFont(nullptr, 17.0f * unit);
      centred(source, kDim);
      ImGui::PopFont();
      legend({{"A", "Try again"}, {"B", "Quit"}});
    } else if (view.total == 0 && !view.preparing) {
      centred("Looking for the game files...", kText);
    } else {
      centred(view.preparing ? view.what : std::format("Installing {}", view.what), kText);
      ImGui::Dummy(ImVec2(0.0f, 16.0f * unit));
      const f32 fraction =
          view.total == 0 ? 0.0f
                     : static_cast<f32>(static_cast<f64>(view.done) / static_cast<f64>(view.total));
      ImGui::SetCursorPosX(size.x * 0.2f);
      ImGui::PushStyleColor(ImGuiCol_FrameBg, ui::menu_colors::kRule);
      ImGui::PushStyleColor(ImGuiCol_PlotHistogram, style.accent_text);
      ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * unit);
      // The share under it says how far; a number on the bar could not be read on every accent.
      ImGui::ProgressBar(fraction, ImVec2(size.x * 0.6f, 10.0f * unit), "");
      ImGui::PopStyleVar();
      ImGui::PopStyleColor(2);
      ImGui::Dummy(ImVec2(0.0f, 8.0f * unit));
      if (!view.preparing) {
        centred(std::format("{:.0f}%   {:.1f} of {:.1f} GB", fraction * 100.0f,
                            static_cast<f64>(view.done) / (1 << 30),
                            static_cast<f64>(view.total) / (1 << 30)),
                kDim);
      } else if (view.total != 0) {
        centred(std::format("{} of {}", view.done, view.total), kDim);
      }
      ImGui::SetCursorPosY(size.y - 104.0f * unit);
      centred("This happens once.", kDim);
      legend({{"B", "Stop and quit"}});
    }
    ImGui::PopFont();
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor();
}

void DrawGameFilesScreen(const GameFilesReport& report, const std::string& title) {
  const ImVec2 size = ImGui::GetIO().DisplaySize;
  const f32 unit = std::max(size.y / 720.0f, 0.5f);
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowSize(size);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ui::menu_colors::kPanel);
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
      ui::RecordMenuItem(text);
      ImGui::PopStyleColor();
      ImGui::PopTextWrapPos();
    };
    using ui::menu_colors::kDim;
    using ui::menu_colors::kError;
    using ui::menu_colors::kText;
    ui::DrawMenuBackground(ImGui::GetWindowDrawList(), ImVec2(0.0f, 0.0f), size,
                           ui::GetMenuStyle().accent);
    // The game's name where every screen has it; the rest where it was under the old title.
    ui::DrawMenuTitle(title, kText);
    ui::RecordMenuItem(title);
    ImGui::SetCursorPosY(size.y * 0.16f + 84.0f * unit);
    ImGui::PushFont(nullptr, 30.0f * unit);
    centred(report.heading, kError);
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.0f, 24.0f * unit));
    ImGui::PushFont(nullptr, 24.0f * unit);
    for (const std::string& line : report.lines) {
      centred(line, kText);
      ImGui::Dummy(ImVec2(0.0f, 12.0f * unit));
    }
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.0f, 24.0f * unit));
    // Smaller, so that the digests stay on one line.
    ImGui::PushFont(nullptr, 15.0f * unit);
    centred(report.detail, kDim);
    ImGui::PopFont();
    ImGui::PushFont(nullptr, 24.0f * unit);
    ImGui::SetCursorPosY(size.y - 60.0f * unit);
    centred("Press any button to quit", kDim);
    ImGui::PopFont();
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  ImGui::PopStyleColor();
}

}  // namespace rex::app
