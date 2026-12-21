/**
 * @file        ui/menu_title.h
 * @brief       The game's name at the top of every full-screen screen: the launch menu, its game
 *              management page, the install and game-files screens, and the renderer's compile
 *              screen all put it at the same place and size.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <string_view>

#include <imgui.h>

/** This header has DrawMenuTitle (a renderer built against an older SDK draws its own). */
#define REX_UI_MENU_TITLE 1

namespace rex::ui {

/** The top of the title, as a fraction of the window height. */
inline constexpr float kMenuTitleTop = 0.04f;
/** The title's font size in layout units (a 720th of the window height, as MenuUnit). */
inline constexpr float kMenuTitleFont = 36.0f;

/**
 * Draws `title` centred across a window that covers the display, at the common place and size,
 * in `colour`. The cursor ends on the line under it.
 */
inline void DrawMenuTitle(std::string_view title, ImU32 colour) {
  const ImVec2 size = ImGui::GetIO().DisplaySize;
  const float unit = std::max(size.y / 720.0f, 0.5f);
  ImGui::SetCursorPosY(size.y * kMenuTitleTop);
  ImGui::PushFont(nullptr, kMenuTitleFont * unit);
  const char* begin = title.data();
  const char* end = begin + title.size();
  const float w = ImGui::CalcTextSize(begin, end).x;
  ImGui::SetCursorPosX(std::max((size.x - w) * 0.5f, 0.0f));
  ImGui::PushStyleColor(ImGuiCol_Text, colour);
  ImGui::TextUnformatted(begin, end);
  ImGui::PopStyleColor();
  ImGui::PopFont();
}

}  // namespace rex::ui
