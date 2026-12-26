/**
 * @file        app/launch_menu_dialog.h
 * @brief       Draws the launch menu and its Game management page: a side panel with the game, the
 *              player and the help, and the settings or save sets beside it
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <rex/launch_menu.h>
#include <rex/types.h>
#include <rex/ui/ui_system.h>

#include "app/save_sets_page.h"
#include "ui/menu_painter.h"

namespace rex::app {

/** "2026-12-18 15:30:12" as "18 Dec 2026 15:30". */
std::string ShortTime(std::string_view text);

/** Who plays at this start: the save set picked in the menu. */
struct LaunchMenuPlayer {
  std::string name; /**< Empty when there are no save sets to say. */
  std::string set;
};

/** What the menu shows besides its rows. */
struct LaunchMenuContent {
  std::string title;
  /** Name and value; the first one is the version. */
  std::vector<std::pair<std::string, std::string>> info;
  /** Asked every frame: the player of a set by its id, of the set the rows pick when empty. */
  std::function<LaunchMenuPlayer(std::string_view set_id)> player;
  /** Asked every frame: the console saves waiting to be imported. */
  std::function<size_t()> waiting;
};

/** Draws the menu state; keyboard keys read here go to the state too (both on the UI thread). */
class LaunchMenuDialog final : public ui::DialogBase {
 public:
  /** @param page The open Game management page, null or closed when the main menu shows. */
  LaunchMenuDialog(launch::LaunchMenuState& state, LaunchMenuContent content,
                   std::unique_ptr<SaveSetsPage>& page)
      : state_(state), content_(std::move(content)), page_(page) {}

  bool Draw(ImGuiIO& io) override;

 private:
  /** The screen in units: the panel is 0 to `panel`, the rest from `left` to `right`. */
  struct Layout {
    f32 unit = 1.0f;
    f32 height = 720.0f;
    f32 panel = 400.0f;
    f32 margin = 48.0f; /**< Inside the panel, on both sides. */
    f32 left = 440.0f;
    f32 right = 1240.0f;
  };

  static Layout MakeLayout(ImVec2 display);
  std::vector<launch::MenuKey> ReadPageKeyboard(ImGuiIO& io);

  /** The panel's background, title and player. @return The middle of the first free line. */
  f32 DrawPanel(ui::MenuPainter& paint, const Layout& at, const LaunchMenuPlayer& player,
                bool page);

  void DrawMenu(ui::MenuPainter& paint, const Layout& at);
  void DrawRows(ui::MenuPainter& paint, const Layout& at, f32 top, f32 bottom);
  void DrawRow(ui::MenuPainter& paint, const Layout& at, size_t index, f32 y);
  void DrawHelp(ui::MenuPainter& paint, const Layout& at, f32 top, f32 bottom);
  void DrawPlay(ui::MenuPainter& paint, const Layout& at, f32 y);
  /** The version, the work behind the menu and the countdown. @return The top of it all. */
  f32 DrawPanelFoot(ui::MenuPainter& paint, const Layout& at);

  void DrawPage(ui::MenuPainter& paint, const Layout& at);
  void DrawSets(ui::MenuPainter& paint, const Layout& at, f32 top, f32 bottom);
  void DrawSet(ui::MenuPainter& paint, const Layout& at, const saves::SetInfo& set, bool focused,
               f32 y);
  void DrawChoices(ui::MenuPainter& paint, const Layout& at);
  void DrawKeyboard(ui::MenuPainter& paint, const Layout& at);

  launch::LaunchMenuState& state_;
  LaunchMenuContent content_;
  std::unique_ptr<SaveSetsPage>& page_;
  ui::MenuStyle style_;
};

}  // namespace rex::app
