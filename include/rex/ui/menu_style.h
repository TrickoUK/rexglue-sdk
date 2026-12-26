/**
 * @file        ui/menu_style.h
 * @brief       The colours of the screens a player sees (launch menu, install, game files, prompts,
 *              the renderer's compile screen) and the accent colour a title may set
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>

#include <imgui.h>

#include <rex/launch_menu.h>

/** This header has GetMenuStyle and DrawMenuBackground (an older SDK has neither). */
#define REX_UI_MENU_STYLE 1

namespace rex::ui {

namespace menu_colors {
inline constexpr ImU32 kPanel = IM_COL32(17, 18, 22, 255);
inline constexpr ImU32 kText = IM_COL32(242, 242, 245, 255);
inline constexpr ImU32 kDim = IM_COL32(172, 171, 179, 255);
/** Off, locked: still readable on kPanel. */
inline constexpr ImU32 kFaint = IM_COL32(122, 122, 132, 255);
inline constexpr ImU32 kWarn = IM_COL32(240, 200, 110, 255);
inline constexpr ImU32 kError = IM_COL32(255, 118, 108, 255);
inline constexpr ImU32 kRule = IM_COL32(58, 59, 67, 255);
inline constexpr ImU32 kButton = IM_COL32(37, 38, 44, 255);
/** The bar behind a focused row. */
inline constexpr ImU32 kFocus = IM_COL32(46, 47, 54, 255);
/** A card or row that is not focused. */
inline constexpr ImU32 kCard = IM_COL32(25, 26, 31, 255);
}  // namespace menu_colors

/** `a` with `part` (0 to 1) of `b` in it, opaque. */
inline ImU32 MixColor(ImU32 a, ImU32 b, float part) {
  const auto channel = [&](int shift) {
    const auto from = static_cast<float>((a >> shift) & 0xFF);
    const auto to = static_cast<float>((b >> shift) & 0xFF);
    return static_cast<ImU32>(std::lround(from + (to - from) * part)) << shift;
  };
  return channel(IM_COL32_R_SHIFT) | channel(IM_COL32_G_SHIFT) | channel(IM_COL32_B_SHIFT) |
         (ImU32{0xFF} << IM_COL32_A_SHIFT);
}

/** The relative luminance of a colour, 0 to 1 (WCAG). */
inline float Luminance(ImU32 color) {
  const auto channel = [&](int shift) {
    const float c = static_cast<float>((color >> shift) & 0xFF) / 255.0f;
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
  };
  return 0.2126f * channel(IM_COL32_R_SHIFT) + 0.7152f * channel(IM_COL32_G_SHIFT) +
         0.0722f * channel(IM_COL32_B_SHIFT);
}

/** The contrast ratio of two colours, 1 to 21 (WCAG). */
inline float Contrast(ImU32 a, ImU32 b) {
  const float x = Luminance(a);
  const float y = Luminance(b);
  return (std::max(x, y) + 0.05f) / (std::min(x, y) + 0.05f);
}

/** Reads "#RRGGBB"; empty for anything else. */
inline std::optional<ImU32> ParseMenuColor(std::string_view text) {
  if (text.size() != 7 || text[0] != '#') {
    return std::nullopt;
  }
  ImU32 value = 0;
  for (const char c : text.substr(1)) {
    const int digit = c >= '0' && c <= '9'   ? c - '0'
                      : c >= 'a' && c <= 'f' ? c - 'a' + 10
                      : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                             : -1;
    if (digit < 0) {
      return std::nullopt;
    }
    value = value * 16 + static_cast<ImU32>(digit);
  }
  return IM_COL32((value >> 16) & 0xFF, (value >> 8) & 0xFF, value & 0xFF, 255);
}

/** What the accent colour gives. */
struct MenuStyle {
  ImU32 accent = 0;      /**< Behind the focused button and the chosen value. */
  ImU32 on_accent = 0;   /**< Text on `accent`: dark or light, whichever reads better. */
  ImU32 accent_text = 0; /**< The accent as text on the panel, lightened until it can be read. */
};

inline constexpr std::string_view kDefaultMenuAccent = "#FF7A30";

/** The style of an accent colour as launch.accent has it; the default one when it is no colour. */
inline MenuStyle MakeMenuStyle(std::string_view accent) {
  constexpr ImU32 kDark = IM_COL32(24, 14, 8, 255);
  constexpr ImU32 kLight = IM_COL32(255, 255, 255, 255);
  MenuStyle style;
  style.accent = ParseMenuColor(accent).value_or(*ParseMenuColor(kDefaultMenuAccent));
  style.on_accent =
      Contrast(style.accent, kDark) >= Contrast(style.accent, kLight) ? kDark : kLight;
  style.accent_text = style.accent;
  for (float white = 0.1f; Contrast(style.accent_text, menu_colors::kFocus) < 4.5f; white += 0.1f) {
    style.accent_text = MixColor(style.accent, kLight, std::min(white, 1.0f));
  }
  return style;
}

/** The style of this title (launch.accent). */
inline MenuStyle GetMenuStyle() {
  return MakeMenuStyle(launch::GetLaunchMenu().GetSettings().accent.Get());
}

/** Fills a part of the screen with the panel colour, tinted by the accent from the top left. */
inline void DrawMenuBackground(ImDrawList* draw, ImVec2 low, ImVec2 high, ImU32 accent) {
  const auto tint = [&](float part) { return MixColor(menu_colors::kPanel, accent, part); };
  draw->AddRectFilledMultiColor(low, high, tint(0.14f), tint(0.07f), tint(0.01f), tint(0.04f));
}

}  // namespace rex::ui
