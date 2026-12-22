/**
 * @file        tests/unit/ui/prompt_dialog_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <memory>
#include <string>

#include <catch2/catch_approx.hpp>
#include <imgui.h>
#include <rex/launch_menu.h>
#include <rex/ui/dialog.h>
#include <rex/ui/menu_font.h>

#include "ui/prompt.h"

using rex::ui::PromptDialog;
using rex::ui::PromptDone;
using rex::ui::PromptResult;

namespace {

struct Answers {
  int calls = 0;
  PromptResult last;

  PromptDone Done() {
    return PromptDone([this](PromptResult result) {
      ++calls;
      last = std::move(result);
    });
  }
};

/** The size of what a dialog draws at a window size, or nothing when a part is off the screen. */
ImVec2 DrawnSize(rex::ui::PromptConfig config, ImVec2 display, bool keys) {
  ImGuiContext* context = ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
  io.DisplaySize = display;
  io.DeltaTime = 1.0f / 60.0f;
  Answers answers;
  ImVec2 low = display;
  ImVec2 high(0.0f, 0.0f);
  {
    PromptDialog dialog(std::move(config), answers.Done());
    for (int frame = 0; frame < 4; ++frame) {
      // The first choice of a text prompt's Edit button opens the on-screen keys.
      if (keys && frame == 1) {
        dialog.Choose(rex::ui::PromptState::kEditButton);
      }
      ImGui::NewFrame();
      CHECK(dialog.Draw(io));
      ImGui::Render();
    }
    const ImDrawData* data = ImGui::GetDrawData();
    for (const ImDrawList* list : data->CmdLists) {
      for (const ImDrawVert& vertex : list->VtxBuffer) {
        // The dim behind the panel covers the screen and a little more.
        if ((vertex.col >> IM_COL32_A_SHIFT) < 0x60) {
          continue;
        }
        low = ImVec2(std::min(low.x, vertex.pos.x), std::min(low.y, vertex.pos.y));
        high = ImVec2(std::max(high.x, vertex.pos.x), std::max(high.y, vertex.pos.y));
      }
    }
  }
  ImGui::DestroyContext(context);
  if (low.x < 0.0f || low.y < 0.0f || high.x > display.x || high.y > display.y) {
    return {};
  }
  return {high.x - low.x, high.y - low.y};
}

}  // namespace

REX_TEST_CASE("a prompt draws in the menu font", "[ui][prompt]") {
  ImGuiContext* context = ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
  io.DisplaySize = ImVec2(1280.0f, 720.0f);
  io.DeltaTime = 1.0f / 60.0f;
  io.Fonts->AddFontDefault();
  ImFontConfig config;
  rex::ui::kMenuFontName.copy(config.Name, sizeof(config.Name) - 1);
  const ImFont* menu_font = io.Fonts->AddFontDefault(&config);
  Answers answers;
  {
    PromptDialog dialog({.title = "Pick", .body = "Body", .buttons = {"No", "Yes"}},
                        answers.Done());
    ImGui::NewFrame();
    CHECK(ImGui::GetFont() != menu_font);
    CHECK(menu_font->LastBaked == nullptr);
    CHECK(dialog.Draw(io));
    CHECK(menu_font->LastBaked != nullptr);  // Set once text is drawn or measured in it.
    CHECK(ImGui::GetFont() != menu_font);
    ImGui::Render();
  }
  ImGui::DestroyContext(context);
}

REX_TEST_CASE("a prompt completes once with the pressed button", "[ui][prompt]") {
  Answers answers;
  {
    PromptDialog dialog({.title = "Pick", .buttons = {"No", "Yes"}}, answers.Done());
    dialog.Choose(1);
    CHECK(answers.calls == 1);
    CHECK_FALSE(answers.last.canceled);
    CHECK(answers.last.button == 1);
  }
  CHECK(answers.calls == 1);
}

REX_TEST_CASE("a text prompt returns the accepted text", "[ui][prompt]") {
  Answers answers;
  PromptDialog dialog({.title = "Name", .text_input = true, .default_text = "abc"}, answers.Done());
  CHECK(dialog.GetText() == "abc");
  dialog.Choose(0);
  CHECK(answers.calls == 1);
  CHECK(answers.last.text == "abc");
}

REX_TEST_CASE("a text prompt holds max_length characters", "[ui][prompt]") {
  Answers answers;
  PromptDialog dialog(
      {.title = "Name", .text_input = true, .default_text = "abcdef", .max_length = 3},
      answers.Done());
  CHECK(dialog.GetText() == "abc");
}

REX_TEST_CASE("a prompt destroyed without a button completes cancelled", "[ui][prompt]") {
  Answers answers;
  {
    PromptDialog dialog({.title = "Pick"}, answers.Done());
    CHECK(answers.calls == 0);
  }
  CHECK(answers.calls == 1);
  CHECK(answers.last.canceled);
}

REX_TEST_CASE("a prompt fits the screen and takes the same part of it at 720p, 1080p and 4K",
              "[ui][prompt]") {
  std::string body;
  for (int i = 0; i < 12; ++i) {
    body += "A made up sentence that is long enough to take a line of its own. ";
  }
  const rex::ui::PromptConfig box{.title = "Pick",
                                  .body = body,
                                  .buttons = {"A long button label that takes a row",
                                              "Another long button label", "No"}};
  const rex::ui::PromptConfig text{
      .title = "Name", .body = "Your name", .text_input = true, .max_length = 15};
  for (const int kind : {0, 1, 2}) {
    CAPTURE(kind);
    const rex::ui::PromptConfig& config = kind == 0 ? box : text;
    const ImVec2 small = DrawnSize(config, ImVec2(1280, 720), kind == 2);
    const ImVec2 medium = DrawnSize(config, ImVec2(1920, 1080), kind == 2);
    const ImVec2 large = DrawnSize(config, ImVec2(3840, 2160), kind == 2);
    CHECK(small.x > 600.0f);
    CHECK(small.y > 150.0f);
    // The height less exactly: the text rounds to pixels, so a long body can wrap a line more.
    CHECK(medium.x / small.x == Catch::Approx(1.5).epsilon(0.02));
    CHECK(medium.y / small.y == Catch::Approx(1.5).epsilon(0.12));
    CHECK(large.x / small.x == Catch::Approx(3.0).epsilon(0.02));
    CHECK(large.y / small.y == Catch::Approx(3.0).epsilon(0.12));
  }
}
