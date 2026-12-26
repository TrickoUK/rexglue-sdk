/**
 * @file        app/launch_menu_dialog.cpp
 * @brief       Draws the launch menu and its Game management page
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "app/launch_menu_dialog.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <optional>

#include <imgui_internal.h>

#include <rex/ui/menu_font.h>

#include "ui/menu_input.h"

namespace rex::app {

namespace {

namespace colors = ui::menu_colors;
using ui::Align;
using ui::LegendKey;
using ui::MenuPainter;

constexpr f32 kRowPitch = 40.0f;
constexpr f32 kRowHeight = 38.0f;
constexpr f32 kGroupHeight = 28.0f;
constexpr f32 kGroupGap = 12.0f;
constexpr f32 kPlayHeight = 58.0f;
constexpr f32 kSetHeight = 88.0f;
constexpr f32 kSetPitch = 96.0f;
constexpr f32 kActionHeight = 46.0f;
constexpr f32 kActionPitch = 54.0f;
constexpr i32 kOverlay = 1;

std::string UpperCase(std::string text) {
  for (char& c : text) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  }
  return text;
}

// How far a list is scrolled so that its focused part, at focus_top to focus_bottom of `total`, is
// in the middle of `room` where there is something to scroll. Needs no memory of the last frame.
f32 ScrollFor(f32 focus_top, f32 focus_bottom, f32 total, f32 room) {
  return std::clamp((focus_top + focus_bottom - room) * 0.5f, 0.0f, std::max(total - room, 0.0f));
}

// How many parts of a list are left out above and below what shows.
struct LeftOut {
  size_t above = 0;
  size_t below = 0;
};

void DrawLeftOut(MenuPainter& paint, f32 middle, f32 top, f32 bottom, const LeftOut& out) {
  const auto mark = [&](f32 y, i32 direction, size_t count) {
    if (count > 0) {
      paint.Chevron(middle - 34.0f, y, 5.0f, 0, direction, colors::kDim);
      paint.Text(middle - 20.0f, y, 13.0f, colors::kDim, std::format("{} more", count));
    }
  };
  mark(top - 12.0f, -1, out.above);
  mark(bottom + 11.0f, 1, out.below);
}

// A row whose choices are Off and On, in either order: both are shown.
bool IsSwitch(const launch::LaunchRow& row) {
  return row.labels.size() == 2 && ((row.labels[0] == "Off" && row.labels[1] == "On") ||
                                    (row.labels[0] == "On" && row.labels[1] == "Off"));
}

}  // namespace

std::string ShortTime(std::string_view text) {
  static constexpr std::string_view kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  if (text.size() < 16) {
    return std::string(text);
  }
  const i32 month = (text[5] - '0') * 10 + (text[6] - '0');
  if (month < 1 || month > 12) {
    return std::string(text);
  }
  const std::string_view day = text[8] == '0' ? text.substr(9, 1) : text.substr(8, 2);
  return std::format("{} {} {} {}", day, kMonths[month - 1], text.substr(0, 4), text.substr(11, 5));
}

LaunchMenuDialog::Layout LaunchMenuDialog::MakeLayout(ImVec2 display) {
  Layout at;
  // As the other screens, but a narrow window (4:3) gets smaller text rather than less of it.
  at.unit = std::max(std::min(ui::MenuUnit(display), display.x / 960.0f), 0.1f);
  const f32 width = display.x / at.unit;
  at.height = display.y / at.unit;
  at.panel = std::clamp(width * 0.3125f, 300.0f, 400.0f);
  at.margin = at.panel * 0.12f;
  at.left = at.panel + 40.0f;
  at.right = std::min(width - 40.0f, at.left + 900.0f);
  return at;
}

bool LaunchMenuDialog::Draw(ImGuiIO& io) {
  if (!state_.IsOpen()) {
    return false;
  }
  // The keyboard is read once a frame, by the page while it is open, else by the main menu: an
  // Esc or Enter that closes the page is not seen by the main menu too.
  const bool on_page = page_ && page_->IsOpen();
  const std::vector<launch::MenuKey> keys =
      on_page ? ReadPageKeyboard(io) : ui::ReadMenuKeyboard();
  RouteMenuKeys(on_page ? page_.get() : nullptr, state_, keys, ui::MenuNow());

  const ui::MenuFontScope menu_font;
  style_ = ui::GetMenuStyle();
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowSize(io.DisplaySize);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, colors::kPanel);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  constexpr ImGuiWindowFlags kFlags =
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
      ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoScrollWithMouse;
  if (ImGui::Begin("##rex_launch_menu", nullptr, kFlags)) {
    const Layout at = MakeLayout(io.DisplaySize);
    MenuPainter paint(ImGui::GetWindowDrawList(), at.unit);
    if (page_ && page_->IsOpen()) {
      DrawPage(paint, at);
    } else {
      DrawMenu(paint, at);
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(3);
  ImGui::PopStyleColor();
  return true;
}

// The page's keys from a keyboard. On the on-screen keyboard typed text goes in directly,
// Backspace erases, the arrows move the cursor, Enter is Done and Esc cancels.
std::vector<launch::MenuKey> LaunchMenuDialog::ReadPageKeyboard(ImGuiIO& io) {
  using launch::MenuKey;
  std::vector<MenuKey> keys;
  if (page_->GetView() != SaveSetsPage::View::kKeyboard) {
    return ui::ReadMenuKeyboard();
  }
  // Asks the window for characters, as ImGui's own text field does.
  ImGuiPlatformImeData& ime = ImGui::GetCurrentContext()->PlatformImeData;
  ime.WantVisible = true;
  ime.WantTextInput = true;
  ime.ViewportId = ImGui::GetMainViewport()->ID;
  std::string typed;
  for (const ImWchar character : io.InputQueueCharacters) {
    if (character >= 0x20 && character < 0x7F) {
      typed.push_back(static_cast<char>(character));
    }
  }
  io.InputQueueCharacters.resize(0);
  if (!typed.empty()) {
    page_->Type(typed);
    state_.Touch(ui::MenuNow());
  }
  static constexpr std::pair<ImGuiKey, MenuKey> kKeys[] = {
      {ImGuiKey_Backspace, MenuKey::kX},
      {ImGuiKey_LeftArrow, MenuKey::kLeftShoulder},
      {ImGuiKey_RightArrow, MenuKey::kRightShoulder},
      {ImGuiKey_Enter, MenuKey::kStart},
      {ImGuiKey_KeypadEnter, MenuKey::kStart},
      {ImGuiKey_Escape, MenuKey::kBack},
  };
  for (const auto& [key, menu_key] : kKeys) {
    const bool repeat = menu_key != MenuKey::kStart && menu_key != MenuKey::kBack;
    if (ImGui::IsKeyPressed(key, repeat)) {
      keys.push_back(menu_key);
    }
  }
  return keys;
}

// ---- the panel ----

f32 LaunchMenuDialog::DrawPanel(MenuPainter& paint, const Layout& at,
                                const LaunchMenuPlayer& player, bool page) {
  const f32 x = at.margin;
  const f32 width = at.panel - 2.0f * at.margin;
  ui::DrawMenuBackground(paint.GetList(), paint.At(0.0f, 0.0f), paint.At(at.panel, at.height),
                         style_.accent);
  paint.Box(at.panel, 0.0f, 1.4f, at.height, colors::kRule);
  paint.Box(x, 48.0f, 44.0f, 5.0f, style_.accent_text, 2.0f);

  // One line, as large as fits; a long name goes on two.
  f32 y = 88.0f;
  f32 font = 46.0f;
  while (font > 30.0f && paint.Width(content_.title, font) > width) {
    font -= 4.0f;
  }
  if (paint.Width(content_.title, font) <= width) {
    paint.Text(x, y, font, colors::kText, content_.title);
    y = 128.0f;
  } else {
    y = paint.Paragraph(x, 78.0f, 30.0f, colors::kText, content_.title, width, 35.0f, 2) + 6.0f;
  }

  if (page) {
    paint.Text(x, y, 17.0f, colors::kDim, "Save sets");
    y += 22.0f;
  } else {
    for (size_t i = 1; i < content_.info.size(); ++i) {
      const auto& [name, value] = content_.info[i];
      paint.Text(x, y, 15.0f, colors::kDim,
                 paint.Fit(std::format("{}: {}", name, value), 15.0f, width));
      y += 22.0f;
    }
  }

  y = std::max(y + 22.0f, 196.0f);
  paint.Text(x, y, 13.0f, style_.accent_text, "PLAYING AS");
  y += 16.0f;
  constexpr f32 kCard = 84.0f;
  paint.Box(x, y, width, kCard, ui::MixColor(colors::kCard, colors::kFocus, 0.7f), 6.0f);
  if (player.name.empty()) {
    paint.Text(x + 18.0f, y + kCard * 0.5f, 16.0f, colors::kDim, "Save sets unavailable");
  } else {
    const ImU32 tile = ui::MixColor(style_.accent, colors::kPanel, 0.3f);
    paint.Box(x, y, kCard, kCard, tile, 6.0f);
    const bool light = ui::Contrast(tile, colors::kText) >= 3.0f;
    paint.Text(x + kCard * 0.5f, y + kCard * 0.5f, 44.0f, light ? colors::kText : colors::kPanel,
               UpperCase(player.name.substr(0, 1)), Align::kCentre);
    const f32 text_x = x + kCard + 18.0f;
    const f32 text_width = width - kCard - 28.0f;
    paint.Text(text_x, y + 28.0f, 22.0f, colors::kText, paint.Fit(player.name, 22.0f, text_width));
    paint.Text(text_x, y + 56.0f, 16.0f, colors::kDim, paint.Fit(player.set, 16.0f, text_width));
  }
  return y + kCard + 40.0f;
}

f32 LaunchMenuDialog::DrawPanelFoot(MenuPainter& paint, const Layout& at) {
  const f32 x = at.margin;
  const f32 width = at.panel - 2.0f * at.margin;
  f32 y = at.height - 28.0f;
  if (!content_.info.empty()) {
    const auto& [name, value] = content_.info[0];
    const std::vector<std::string> lines =
        paint.WrapFit(std::format("{}: {}", name, value), 12.0f, width, 3);
    y -= 15.0f * static_cast<f32>(lines.size() - 1);
    f32 line_y = y;
    for (const std::string& line : lines) {
      paint.Text(x, line_y, 12.0f, colors::kFaint, line);
      line_y += 15.0f;
    }
  }
  // Work going on behind the menu (stage 6: the renderer's shader compile): one line each, with a
  // bar when it reports a fraction.
  const std::vector<launch::LaunchStatus> status = launch::GetLaunchMenu().GetStatusLines();
  constexpr f32 kPitch = 40.0f;
  constexpr size_t kShown = 4;
  const size_t count = std::min(status.size(), kShown);
  y -= 18.0f + kPitch * static_cast<f32>(count);
  for (size_t i = 0; i < count; ++i) {
    const f32 line = y + kPitch * static_cast<f32>(i) + 8.0f;
    std::string more;
    if (i + 1 == count && status.size() > count) {
      more = std::format("  +{} more", status.size() - count);
    }
    paint.Text(x, line, 14.0f, colors::kDim,
               paint.Fit(status[i].text, 14.0f, width - paint.Width(more, 14.0f)) + more);
    if (status[i].fraction >= 0.0f) {
      paint.Bar(x, line + 13.0f, width, 4.0f, status[i].fraction, style_.accent_text);
    }
  }
  return y;
}

// ---- the main menu ----

void LaunchMenuDialog::DrawMenu(MenuPainter& paint, const Layout& at) {
  const LaunchMenuPlayer player = content_.player ? content_.player({}) : LaunchMenuPlayer{};
  const f32 help_top = DrawPanel(paint, at, player, false);
  const f32 foot_top = DrawPanelFoot(paint, at);
  DrawHelp(paint, at, help_top, foot_top);

  const f32 legend = at.height - 34.0f;
  const f32 play = at.height - 154.0f;
  DrawRows(paint, at, 32.0f, play - 24.0f);
  DrawPlay(paint, at, play);

  std::vector<LegendKey> keys;
  if (state_.IsPlayFocused()) {
    keys.push_back({"A", "Play"});
  } else {
    const auto focus = static_cast<size_t>(state_.GetFocus());
    const launch::LaunchRow& row = state_.GetRows()[focus];
    if (!row.page.empty()) {
      keys.push_back({"A", "Open"});
    } else if (row.locked.empty() && state_.IsEnabled(focus)) {
      keys.push_back({"A", "Change"});
    }
    keys.push_back({"Start", "Play"});
  }
  keys.push_back({"D-pad", "Move, change"});
  keys.push_back({"B", "Undo changes"});
  keys.push_back({"Y", "Defaults"});
  paint.Legend(at.right, legend, keys, at.right - at.left, Align::kRight);
}

void LaunchMenuDialog::DrawHelp(MenuPainter& paint, const Layout& at, f32 top, f32 bottom) {
  constexpr f32 kFont = 16.0f;
  constexpr f32 kPitch = 22.0f;
  const f32 x = at.margin;
  const f32 width = at.panel - 2.0f * at.margin;
  std::string name = "Play";
  std::string help = "Start the game with these settings.";
  std::string locked;
  ImU32 color = colors::kDim;
  if (state_.IsConfirmingDefaults()) {
    name = "Defaults";
    help = "Press Y again to set every row to its default.";
    color = colors::kWarn;
  } else if (!state_.IsPlayFocused()) {
    const launch::LaunchRow& row = state_.GetRows()[static_cast<size_t>(state_.GetFocus())];
    name = row.label;
    help = row.help;
    locked = row.locked;
  }
  const auto room = [&](f32 y) {
    return static_cast<size_t>(std::max((bottom - y) / kPitch, 0.0f));
  };
  if (room(top) == 0) {
    return;
  }
  paint.Text(x, top, 18.0f, colors::kText, paint.Fit(name, 18.0f, width));
  f32 y = top + 27.0f;
  if (!locked.empty()) {
    // Why the row cannot change comes first: it may be all that fits.
    y = paint.Paragraph(x, y, kFont, colors::kWarn, std::format("Locked: {}", locked), width,
                        kPitch, room(y)) +
        4.0f;
  }
  paint.Paragraph(x, y, kFont, color, help, width, kPitch, room(y));
}

void LaunchMenuDialog::DrawRows(MenuPainter& paint, const Layout& at, f32 top, f32 bottom) {
  // Where everything is without scrolling, from 0.
  struct Item {
    size_t row;
    f32 y;
    bool heading;
  };
  const auto& rows = state_.GetRows();
  std::vector<Item> items;
  std::string group;
  f32 total = 0.0f;
  std::optional<std::pair<f32, f32>> focused;
  for (size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].beside_play) {
      continue;  // A tick box beside Play, drawn there.
    }
    f32 from = total;
    if (items.empty() || rows[i].group != group) {
      group = rows[i].group;
      total += items.empty() ? 0.0f : kGroupGap;
      from = total;
      items.push_back({i, total, true});
      total += kGroupHeight;
    }
    items.push_back({i, total, false});
    if (state_.GetFocus() == static_cast<i32>(i)) {
      focused.emplace(from, total + kRowHeight);
    }
    total += kRowPitch;
  }
  // On Play and the boxes beside it, below the list, the end of the list shows.
  const std::pair<f32, f32> shown = focused.value_or(std::pair<f32, f32>(total, total));
  f32 scroll = ScrollFor(shown.first, shown.second, total, bottom - top);
  // Whole rows only: the first one starts at the top, and one that would be cut off is left out.
  for (const Item& item : items) {
    if (item.y >= scroll - 0.01f) {
      scroll = item.y;
      break;
    }
  }
  LeftOut out;
  for (const Item& item : items) {
    const f32 y = top + item.y - scroll;
    const f32 height = item.heading ? kGroupHeight + kRowHeight : kRowHeight;
    if (y < top - 0.01f || y + height > bottom + 0.01f) {
      (y < top ? out.above : out.below) += item.heading ? 0 : 1;
      continue;
    }
    if (item.heading) {
      const f32 width = paint.Text(at.left + 8.0f, y + 12.0f, 13.0f, style_.accent_text,
                                   UpperCase(rows[item.row].group));
      const f32 line = at.left + 8.0f + width + 14.0f;
      paint.Box(line, y + 11.5f, std::max(at.right - 8.0f - line, 0.0f), 1.0f, colors::kRule);
    } else {
      DrawRow(paint, at, item.row, y);
    }
  }
  DrawLeftOut(paint, (at.left + at.right) * 0.5f, top, bottom, out);
}

void LaunchMenuDialog::DrawRow(MenuPainter& paint, const Layout& at, size_t index, f32 y) {
  const launch::LaunchRow& row = state_.GetRows()[index];
  const bool focused = state_.GetFocus() == static_cast<i32>(index);
  // Greyed out: locked, or of no use with what another row shows.
  const bool locked = !row.locked.empty() || !state_.IsEnabled(index);
  const i32 value = state_.GetValue(index);
  const auto count = static_cast<i32>(row.labels.size());
  const f32 middle = y + kRowHeight * 0.5f;
  if (focused) {
    paint.Box(at.left, y, at.right - at.left, kRowHeight, colors::kFocus, 4.0f);
    paint.Box(at.left, y, 4.0f, kRowHeight, style_.accent_text);
  }

  const f32 box_width = std::min(272.0f, (at.right - at.left) * 0.36f);
  const f32 box_right = at.right - 14.0f;
  const f32 box_left = box_right - box_width;
  const f32 box_y = y + 3.0f;
  constexpr f32 kBoxHeight = 32.0f;
  if (IsSwitch(row) && value >= 0) {
    const f32 half = std::min(70.0f, box_width * 0.5f);
    for (i32 i = 0; i < 2; ++i) {
      const f32 x = box_right - half * static_cast<f32>(2 - i);
      const bool on = i == value;
      const ImU32 fill = !on ? colors::kButton : locked ? colors::kRule : style_.accent;
      const ImU32 text = !on ? colors::kFaint : locked ? colors::kDim : style_.on_accent;
      paint.Box(x + 1.0f, box_y, half - 2.0f, kBoxHeight, fill, 3.0f);
      paint.Text(x + half * 0.5f, middle, 17.0f, text, row.labels[static_cast<size_t>(i)],
                 Align::kCentre);
    }
  } else {
    paint.Box(box_left, box_y, box_width, kBoxHeight, colors::kButton, 3.0f);
    const std::string& shown = value >= 0 ? row.labels[static_cast<size_t>(value)] : row.custom;
    // Marks for each choice, when there are few enough to tell apart.
    const bool marks = !locked && value >= 0 && count >= 2 && count <= 8;
    const f32 centre = (box_left + box_right) * 0.5f;
    paint.Text(centre, marks ? middle - 2.0f : middle, 20.0f, locked ? colors::kDim : colors::kText,
               paint.Fit(shown, 20.0f, box_width - 60.0f), Align::kCentre);
    if (!locked) {
      paint.Chevron(box_left + 15.0f, middle, 5.0f, -1, 0,
                    value == 0 ? colors::kRule : colors::kText);
      paint.Chevron(box_right - 15.0f, middle, 5.0f, 1, 0,
                    value == count - 1 ? colors::kRule : colors::kText);
    }
    if (marks) {
      const f32 width = std::min(150.0f, box_width - 60.0f);
      const f32 step = width / static_cast<f32>(count);
      for (i32 i = 0; i < count; ++i) {
        paint.Box(centre - width * 0.5f + step * static_cast<f32>(i) + 1.0f, box_y + 28.0f,
                  step - 2.0f, 2.4f, i == value ? style_.accent_text : colors::kRule, 1.0f);
      }
    }
  }

  // The label, and what there is to say about the value between the two.
  const f32 label_x = at.left + 20.0f;
  const f32 room = box_left - 18.0f - label_x;
  const std::string label = paint.Fit(row.label, 21.0f, room);
  const f32 label_width =
      paint.Text(label_x, middle, 21.0f, locked ? colors::kFaint : colors::kText, label);
  std::string about;
  ImU32 about_color = colors::kDim;
  const auto add = [&about](std::string_view part) {
    about += about.empty() ? "" : ", ";
    about += part;
  };
  // First, so that it shows also when the note is cut off.
  if (state_.IsChanged(index)) {
    add("changed");
    about_color = colors::kWarn;
  }
  if (!row.locked.empty()) {
    add("locked");
  } else if (!locked && value >= 0 && !row.notes[static_cast<size_t>(value)].empty()) {
    add(row.notes[static_cast<size_t>(value)]);
  }
  if (row.restart) {
    add("restarts");
  }
  paint.Text(box_left - 18.0f, middle, 14.0f, about_color,
             paint.Fit(about, 14.0f, room - label_width - 16.0f), Align::kRight);
}

void LaunchMenuDialog::DrawPlay(MenuPainter& paint, const Layout& at, f32 y) {
  const f32 middle = y + kPlayHeight * 0.5f;
  const f32 width = (at.right - at.left) * 0.425f;
  if (state_.IsPlayFocused()) {
    paint.Box(at.left, y, width, kPlayHeight, style_.accent, 6.0f);
  } else {
    paint.Box(at.left, y, width, kPlayHeight, ui::MixColor(colors::kPanel, style_.accent, 0.13f),
              6.0f);
    paint.Outline(at.left, y, width, kPlayHeight, style_.accent_text, 6.0f, 2.0f);
  }
  paint.Text(at.left + width * 0.5f, middle, 28.0f,
             state_.IsPlayFocused() ? style_.on_accent : style_.accent_text, "Play",
             Align::kCentre);

  // The tick boxes beside Play (LaunchRow::beside_play), left to right.
  f32 x = at.left + width + 32.0f;
  const auto& rows = state_.GetRows();
  for (size_t i = 0; i < rows.size(); ++i) {
    if (!rows[i].beside_play) {
      continue;
    }
    const bool locked = !rows[i].locked.empty() || !state_.IsEnabled(i);
    const std::string label =
        paint.Fit(state_.IsChanged(i) ? std::format("{} *", rows[i].label) : rows[i].label, 17.0f,
                  at.right - x - 40.0f);
    const f32 box = 20.0f + 9.0f + paint.Width(label, 17.0f);
    if (state_.GetFocus() == static_cast<i32>(i)) {
      paint.Box(x - 12.0f, y + 8.0f, box + 24.0f, kPlayHeight - 16.0f, colors::kFocus, 4.0f);
      paint.Box(x - 12.0f, y + 8.0f, 4.0f, kPlayHeight - 16.0f, style_.accent_text);
    }
    paint.TickBox(x, middle, state_.GetValue(i) == 0, locked ? colors::kFaint : colors::kDim,
                  locked ? colors::kFaint : style_.accent_text);
    paint.Text(x + 29.0f, middle, 17.0f,
               locked                  ? colors::kFaint
               : state_.IsChanged(i) ? colors::kWarn
                                     : colors::kText,
               label);
    x += box + 32.0f;
  }

  if (const auto left = state_.GetSecondsLeft(ui::MenuNow())) {
    paint.Text(at.left + 2.0f, y + kPlayHeight + 17.0f, 17.0f, colors::kWarn,
               std::format("Starting in {} s", static_cast<i32>(std::ceil(*left))));
  }
}

// ---- Game management ----

void LaunchMenuDialog::DrawPage(MenuPainter& paint, const Layout& at) {
  const LaunchMenuPlayer player =
      content_.player ? content_.player(page_->GetPicked()) : LaunchMenuPlayer{};
  f32 y = DrawPanel(paint, at, player, true);
  const f32 x = at.margin;
  const f32 width = at.panel - 2.0f * at.margin;
  const f32 legend = at.height - 34.0f;
  const SaveSetsPage::View view = page_->GetView();

  // The last message, at the foot of the panel; what is known of the focused set above it.
  f32 bottom = at.height - 28.0f;
  if (const std::string& status = page_->GetStatus(); !status.empty()) {
    const bool error = page_->IsStatusError();
    const std::vector<std::string> lines = paint.WrapFit(status, 16.0f, width - 28.0f, 9);
    const ImU32 color = error ? colors::kError : colors::kText;
    bottom -= 21.0f * static_cast<f32>(lines.size() - 1);
    paint.GetList()->AddCircleFilled(paint.At(x + 9.0f, bottom), 9.0f * at.unit,
                                     error ? colors::kError : style_.accent, 24);
    if (error) {
      paint.Text(x + 9.0f, bottom, 15.0f, colors::kPanel, "!", Align::kCentre);
    } else {
      const ImVec2 tick[3] = {paint.At(x + 5.0f, bottom), paint.At(x + 8.0f, bottom + 3.5f),
                              paint.At(x + 13.5f, bottom - 3.5f)};
      paint.GetList()->AddPolyline(tick, 3, style_.on_accent, 0, 2.0f * at.unit);
    }
    f32 line_y = bottom;
    for (const std::string& line : lines) {
      paint.Text(x + 28.0f, line_y, 16.0f, color, line);
      line_y += 21.0f;
    }
    bottom -= 32.0f;
  }
  if (view != SaveSetsPage::View::kKeyboard) {
    if (const std::string details = page_->GetDetails(); !details.empty() && y + 24.0f < bottom) {
      paint.Text(x, y, 13.0f, style_.accent_text, "THIS SAVE SET");
      y += 26.0f;
      paint.Paragraph(x, y, 16.0f, colors::kDim, details, width, 22.0f,
                      static_cast<size_t>(std::max((bottom - y) / 22.0f, 0.0f)));
    }
  }

  const f32 pane = at.right - at.left;
  if (view == SaveSetsPage::View::kKeyboard) {
    DrawKeyboard(paint, at);
    paint.Legend(at.right, legend,
                 {{"A", "Type"},
                  {"X", "Backspace"},
                  {"Y", "Space"},
                  {"LT", "Shift"},
                  {"RT", "Symbols"},
                  {"LB", ""},
                  {"RB", "Cursor"},
                  {"Start", "Done"},
                  {"B", page_->IsSecondStep() ? "Back" : "Cancel"}},
                 pane, Align::kRight);
    return;
  }
  DrawSets(paint, at, 32.0f, at.height - 74.0f);
  if (view == SaveSetsPage::View::kList) {
    const bool set = !page_->IsNewFocused() && !page_->IsImportFocused();
    paint.Legend(at.right, legend, {{"A", set ? "Options" : "Open"}, {"B", "Back to the menu"}},
                 pane, Align::kRight);
    return;
  }
  // The box's own keys in place of the page's, drawn over the dimmed page.
  DrawChoices(paint, at);
  paint.Legend(at.right, legend, {{"A", "Choose"}, {"B", "Cancel"}}, pane, Align::kRight);
}

void LaunchMenuDialog::DrawSets(MenuPainter& paint, const Layout& at, f32 top, f32 bottom) {
  const auto& sets = page_->GetSets();
  const f32 list = kSetPitch * static_cast<f32>(sets.size());
  const f32 total = list + 8.0f + kActionPitch + kActionHeight;
  const i32 focus = page_->GetFocus();
  f32 focus_top = list + 8.0f;
  f32 focus_bottom = total;
  if (!page_->IsNewFocused() && !page_->IsImportFocused()) {
    focus_top = kSetPitch * static_cast<f32>(focus);
    focus_bottom = focus_top + kSetHeight;
  }
  LeftOut out;
  // Whole cards only, as the main menu's rows.
  const f32 scroll =
      std::ceil(ScrollFor(focus_top, focus_bottom, total, bottom - top) / kSetPitch - 0.001f) *
      kSetPitch;
  const auto fits = [&](f32 y, f32 height) {
    return y >= top - 0.01f && y + height <= bottom + 0.01f;
  };
  for (size_t i = 0; i < sets.size(); ++i) {
    const f32 y = top - scroll + kSetPitch * static_cast<f32>(i);
    if (fits(y, kSetHeight)) {
      DrawSet(paint, at, sets[i], focus == static_cast<i32>(i), y);
    } else {
      ++(y < top ? out.above : out.below);
    }
  }
  f32 y = top - scroll + list + 8.0f;
  const auto action = [&](const char* label, bool focused, const std::string& note) {
    if (!fits(y, kActionHeight)) {
      ++(y < top ? out.above : out.below);
      y += kActionPitch;
      return;
    }
    const f32 middle = y + kActionHeight * 0.5f;
    paint.Box(at.left, y, at.right - at.left, kActionHeight,
              focused ? colors::kFocus : colors::kCard, 4.0f);
    if (focused) {
      paint.Box(at.left, y, 4.0f, kActionHeight, style_.accent_text);
    }
    paint.Text(at.left + 26.0f, middle, 20.0f, colors::kText, label);
    if (note.empty()) {
      paint.Chevron(at.right - 28.0f, middle, 5.0f, 1, 0, colors::kDim);
    } else {
      paint.Text(at.right - 24.0f, middle, 16.0f, colors::kWarn, note, Align::kRight);
    }
    y += kActionPitch;
  };
  action("New empty save set", page_->IsNewFocused(), {});
  const size_t waiting = content_.waiting ? content_.waiting() : 0;
  action("Import from Xbox 360", page_->IsImportFocused(),
         waiting == 0 ? std::string()
                      : std::format("{} save{} waiting", waiting, waiting == 1 ? "" : "s"));
  DrawLeftOut(paint, (at.left + at.right) * 0.5f, top, bottom, out);
}

void LaunchMenuDialog::DrawSet(MenuPainter& paint, const Layout& at, const saves::SetInfo& set,
                               bool focused, f32 y) {
  paint.Box(at.left, y, at.right - at.left, kSetHeight, focused ? colors::kFocus : colors::kCard,
            4.0f);
  if (focused) {
    paint.Box(at.left, y, 4.0f, kSetHeight, style_.accent_text);
  }
  const f32 x = at.left + 26.0f;
  const f32 text_right = at.right - 24.0f;

  const std::string player =
      paint.Fit(saves::PlayerNameOf(set), 20.0f, (at.right - at.left) * 0.34f);
  const f32 player_width = std::max(paint.Width(player, 20.0f), paint.Width("PLAYER", 12.0f));
  paint.Text(text_right, y + 25.0f, 12.0f, colors::kDim, "PLAYER", Align::kRight);
  paint.Text(text_right, y + 54.0f, 20.0f, style_.accent_text, player, Align::kRight);
  const f32 room = text_right - player_width - 24.0f - x;

  const char* tag = set.active ? "ACTIVE" : set.id == page_->GetPicked() ? "FOR THIS START" : "";
  const f32 tag_width = *tag ? paint.Width(tag, 12.0f) + 20.0f : 0.0f;
  const std::string name =
      paint.Fit(set.name, 22.0f, room - (*tag ? tag_width + 14.0f : 0.0f));
  const f32 name_width = paint.Text(x, y + 28.0f, 22.0f, colors::kText, name);
  if (*tag) {
    const f32 tag_x = x + name_width + 14.0f;
    if (set.active) {
      paint.Box(tag_x, y + 18.0f, tag_width, 20.0f, style_.accent, 3.0f);
    } else {
      paint.Outline(tag_x, y + 18.0f, tag_width, 20.0f, style_.accent_text, 3.0f, 1.4f);
    }
    paint.Text(tag_x + tag_width * 0.5f, y + 28.0f, 12.0f,
               set.active ? style_.on_accent : style_.accent_text, tag, Align::kCentre);
  }
  std::string about = set.last_played.empty()
                          ? std::string("Never played")
                          : std::format("Played {}", ShortTime(set.last_played));
  if (!set.source_note.empty()) {
    about += std::format("   {}", set.source_note);
  }
  paint.Text(x, y + 60.0f, 15.0f, colors::kDim, paint.Fit(about, 15.0f, room));
}

// The action list, confirmation and import choices, in a box over the list.
void LaunchMenuDialog::DrawChoices(MenuPainter& paint, const Layout& at) {
  constexpr f32 kFont = 17.0f;
  constexpr f32 kPitch = 24.0f;
  constexpr f32 kPadding = 26.0f;
  constexpr f32 kChoicePitch = 42.0f;
  const f32 pane = at.right - at.left;
  const ImVec2 screen = ImGui::GetIO().DisplaySize;
  paint.GetList()->AddRectFilled(paint.At(at.panel + 1.4f, 0.0f), screen, IM_COL32(8, 9, 11, 190));
  paint.SetLayer(kOverlay);

  const f32 width = std::min(pane, 640.0f);
  const f32 text_width = width - 2.0f * kPadding;
  const auto& choices = page_->GetChoices();
  const std::vector<std::string> prompt = paint.Wrap(page_->GetPrompt(), 22.0f, text_width);
  std::vector<std::pair<std::string, ImU32>> lines;
  const auto add = [&](std::string_view text, ImU32 color) {
    for (std::string& line : paint.Wrap(text, kFont, text_width)) {
      lines.emplace_back(std::move(line), color);
    }
  };
  if (!page_->GetChoiceNote().empty()) {
    add(page_->GetChoiceNote(), colors::kDim);
  }
  std::vector<std::pair<std::string, ImU32>> after;
  if (page_->GetView() == SaveSetsPage::View::kImport) {
    const SaveSetsImport& waiting = page_->GetImport();
    if (waiting.ignored > 0) {
      add(std::format("{} package{} for other games, profiles or add-ons are left where they are.",
                      waiting.ignored, waiting.ignored == 1 ? "" : "s"),
          colors::kDim);
    }
    if (waiting.partial) {
      add("This game also keeps progress in its profile, which is not imported: only its saved "
          "games are.",
          colors::kWarn);
    }
    // The packages come before those notes, as many as there is room for.
    after = std::move(lines);
    lines.clear();
    for (const std::string& line : waiting.lines) {
      add(line, colors::kDim);
    }
  }
  // Between the top of the screen and the legend.
  constexpr f32 kEdge = 16.0f;
  const f32 room = at.height - 54.0f - 2.0f * kEdge;
  const f32 fixed = 2.0f * kPadding + 30.0f * static_cast<f32>(prompt.size()) +
                    kChoicePitch * static_cast<f32>(choices.size()) + 12.0f +
                    kPitch * static_cast<f32>(after.size());
  const auto most = static_cast<size_t>(
      std::max((room - fixed) / kPitch, 1.0f));
  if (lines.size() > most) {
    const size_t left_out = lines.size() - most + 1;
    lines.resize(most - 1);
    lines.emplace_back(std::format("and {} more", left_out), colors::kDim);
  }
  lines.insert(lines.end(), after.begin(), after.end());

  const f32 height =
      fixed + kPitch * static_cast<f32>(lines.size()) - kPitch * static_cast<f32>(after.size());
  const f32 left = at.left + (pane - width) * 0.5f;
  const f32 top = kEdge + std::max((room - height) * 0.5f, 0.0f);
  paint.Box(left, top, width, height, ui::MixColor(colors::kPanel, colors::kButton, 0.6f), 8.0f);
  paint.Outline(left, top, width, height, colors::kRule, 8.0f, 1.5f);
  f32 y = top + kPadding + 11.0f;
  for (const std::string& line : prompt) {
    paint.Text(left + kPadding, y, 22.0f, colors::kText, line);
    y += 30.0f;
  }
  for (const auto& [line, color] : lines) {
    paint.Text(left + kPadding, y, kFont, color, line);
    y += kPitch;
  }
  y += 4.0f;
  for (size_t i = 0; i < choices.size(); ++i) {
    const bool focused = static_cast<i32>(i) == page_->GetChoiceFocus();
    const bool locked = page_->IsChoiceLocked(static_cast<i32>(i));
    if (focused) {
      paint.Box(left + 14.0f, y - 11.0f, width - 28.0f, kChoicePitch - 4.0f,
                locked ? colors::kFocus : style_.accent, 4.0f);
    }
    paint.Text(left + kPadding + 8.0f, y + 8.0f, 20.0f,
               locked    ? colors::kFaint
               : focused ? style_.on_accent
                         : colors::kText,
               paint.Fit(choices[i], 20.0f, text_width - 16.0f));
    y += kChoicePitch;
  }
}

void LaunchMenuDialog::DrawKeyboard(MenuPainter& paint, const Layout& at) {
  const NameKeyboard& keyboard = *page_->GetKeyboard();
  const f32 width = at.right - at.left;
  paint.Text(at.left, 56.0f, 26.0f, colors::kText,
             paint.Fit(keyboard.GetTitle(), 26.0f, width));
  paint.Text(at.left, 90.0f, 16.0f, colors::kDim, paint.Fit(keyboard.GetHint(), 16.0f, width));

  // The name, its end or the cursor in view, and how much of it is used.
  constexpr f32 kFieldTop = 112.0f;
  constexpr f32 kFieldHeight = 52.0f;
  constexpr f32 kNameFont = 26.0f;
  const f32 middle = kFieldTop + kFieldHeight * 0.5f;
  paint.Box(at.left, kFieldTop, width, kFieldHeight, colors::kButton, 4.0f);
  paint.Outline(at.left, kFieldTop, width, kFieldHeight, style_.accent_text, 4.0f, 1.5f);
  const std::string count = std::format("{} / {}", keyboard.GetLength(), keyboard.GetMaxLength());
  const f32 count_width = paint.Text(at.right - 16.0f, middle, 15.0f, colors::kDim, count,
                                     Align::kRight);
  const std::string& text = keyboard.GetText();
  size_t cursor = 0;
  for (size_t chars = 0; cursor < text.size() && chars < keyboard.GetCursor(); ++chars) {
    do {
      ++cursor;
    } while (cursor < text.size() && (static_cast<u8>(text[cursor]) & 0xC0) == 0x80);
  }
  const f32 room = width - count_width - 48.0f;
  const f32 before = paint.Width(std::string_view(text).substr(0, cursor), kNameFont);
  const f32 shift = std::max(before - room, 0.0f);
  {
    paint.PushClip(at.left + 14.0f, kFieldTop, at.left + 18.0f + room, kFieldTop + kFieldHeight);
    paint.Text(at.left + 16.0f - shift, middle, kNameFont, colors::kText, text);
    paint.Box(at.left + 16.0f - shift + before, middle - 15.0f, 2.0f, 30.0f, style_.accent_text);
    paint.PopClip();
  }

  std::string mode = keyboard.IsShift() ? "Shift on" : "";
  if (keyboard.IsSymbols()) {
    mode += mode.empty() ? "Symbols" : ", symbols";
  }
  const f32 mode_width =
      paint.Text(at.right, 186.0f, 16.0f, colors::kDim, mode, Align::kRight);
  paint.Text(at.left, 186.0f, 16.0f, colors::kError,
             paint.Fit(keyboard.GetError(), 16.0f, width - mode_width - 16.0f));

  constexpr f32 kKeyPitch = 56.0f;
  constexpr f32 kGap = 6.0f;
  f32 y = 208.0f;
  for (u32 row = 0; row < NameKeyboard::kRows; ++row) {
    const u32 keys = NameKeyboard::GetKeyCount(row);
    const f32 pitch = (width + kGap) / static_cast<f32>(keys);
    for (u32 key = 0; key < keys; ++key) {
      const bool focused = keyboard.GetFocusRow() == row && keyboard.GetFocusKey() == key;
      const f32 x = at.left + pitch * static_cast<f32>(key);
      paint.Box(x, y, pitch - kGap, kKeyPitch - kGap, focused ? style_.accent : colors::kButton,
                4.0f);
      const std::string label = keyboard.GetLabel(row, key);
      paint.Text(x + (pitch - kGap) * 0.5f, y + (kKeyPitch - kGap) * 0.5f,
                 label.size() > 1 ? 19.0f : 24.0f, focused ? style_.on_accent : colors::kText,
                 label, Align::kCentre);
    }
    y += kKeyPitch;
  }
}

}  // namespace rex::app
