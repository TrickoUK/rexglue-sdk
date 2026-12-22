/**
 * @file        ui/menu_font.h
 * @brief       The font of the screens a player sees (launch menu, install and game-files screens,
 *              prompts). The debug overlays keep the default fixed-width font.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string_view>

#include <imgui.h>

/** This header has MenuFontScope (a renderer built against an older SDK keeps the default font). */
#define REX_UI_MENU_FONT 1

namespace rex::ui {

/** The name the UI gives the menu font in the font atlas. ImGui holds 39 characters of it. */
inline constexpr std::string_view kMenuFontName = "rex menu font (Roboto Medium)";

/** The menu font of the current ImGui context, or null when the context has none. */
inline ImFont* FindMenuFont() {
  for (ImFont* font : ImGui::GetIO().Fonts->Fonts) {
    if (!font->Sources.empty() && kMenuFontName == font->Sources[0]->Name) {
      return font;
    }
  }
  return nullptr;
}

/**
 * Draws text in the menu font while it lives, at `size`, or at the size already set when 0.
 * PushFont(nullptr, size) inside it changes the size only. Without a menu font the current
 * font stays.
 */
class MenuFontScope {
 public:
  explicit MenuFontScope(float size = 0.0f) { ImGui::PushFont(FindMenuFont(), size); }
  ~MenuFontScope() { ImGui::PopFont(); }
  MenuFontScope(const MenuFontScope&) = delete;
  MenuFontScope& operator=(const MenuFontScope&) = delete;
};

}  // namespace rex::ui
