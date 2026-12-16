/**
 * @file        tests/unit/ui/prompt_state_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>

#include <rex/launch_menu.h>

#include "ui/menu_input.h"
#include "ui/prompt_state.h"

using rex::launch::MenuKey;
using rex::ui::MenuPadReader;
using rex::ui::MenuPads;
using rex::ui::PromptState;
using Outcome = rex::ui::PromptState::Outcome;

namespace {

rex::ui::PromptConfig ThreeButtons(rex::u32 default_button, bool cancelable) {
  return {.title = "Pick",
          .body = "One of these",
          .buttons = {"First", "Second", "Third"},
          .default_button = default_button,
          .cancelable = cancelable};
}

MenuPads Held(rex::u16 buttons, rex::u16 presses = 0) {
  return {.any_pad = true, .buttons = buttons, .presses = presses};
}

}  // namespace

REX_TEST_CASE("a prompt opens on the default button and A presses it", "[ui][prompt]") {
  PromptState state(ThreeButtons(1, true));
  CHECK(state.GetFocus() == 1);
  state.Press(MenuKey::kAccept);
  CHECK(state.GetOutcome() == Outcome::kChosen);
  CHECK(state.GetChosenButton() == 1);
}

REX_TEST_CASE("a default button past the last opens the prompt on the first", "[ui][prompt]") {
  CHECK(PromptState(ThreeButtons(7, true)).GetFocus() == 0);
}

REX_TEST_CASE("a prompt's focus moves with every direction and stops at the ends",
              "[ui][prompt]") {
  PromptState state(ThreeButtons(0, true));
  state.Press(MenuKey::kLeft);
  CHECK(state.GetFocus() == 0);
  state.Press(MenuKey::kRight);
  CHECK(state.GetFocus() == 1);
  state.Press(MenuKey::kDown);
  CHECK(state.GetFocus() == 2);
  state.Press(MenuKey::kRight);
  CHECK(state.GetFocus() == 2);
  state.Press(MenuKey::kUp);
  CHECK(state.GetFocus() == 1);
  CHECK(state.IsOpen());
}

REX_TEST_CASE("B cancels a cancelable prompt only", "[ui][prompt]") {
  PromptState fixed(ThreeButtons(0, false));
  fixed.Press(MenuKey::kBack);
  CHECK(fixed.IsOpen());
  PromptState cancelable(ThreeButtons(2, true));
  cancelable.Press(MenuKey::kBack);
  CHECK(cancelable.GetOutcome() == Outcome::kCanceled);
}

REX_TEST_CASE("Start and Y do not answer a message box", "[ui][prompt]") {
  PromptState state(ThreeButtons(0, true));
  state.Press(MenuKey::kStart);
  state.Press(MenuKey::kDefaults);
  CHECK(state.IsOpen());
}

REX_TEST_CASE("an answered prompt ignores later keys", "[ui][prompt]") {
  PromptState state(ThreeButtons(1, true));
  state.Press(MenuKey::kAccept);
  state.Press(MenuKey::kRight);
  state.Press(MenuKey::kBack);
  state.ChooseButton(0);
  CHECK(state.GetOutcome() == Outcome::kChosen);
  CHECK(state.GetChosenButton() == 1);
}

REX_TEST_CASE("the mouse focuses and presses a prompt's buttons", "[ui][prompt]") {
  PromptState state(ThreeButtons(0, true));
  state.FocusButton(2);
  CHECK(state.GetFocus() == 2);
  state.FocusButton(3);
  CHECK(state.GetFocus() == 2);
  state.ChooseButton(1);
  CHECK(state.GetChosenButton() == 1);
}

REX_TEST_CASE("a prompt with no buttons has OK, and an untitled one a title", "[ui][prompt]") {
  PromptState box({.title = ""});
  CHECK(box.GetTitle() == "Message Box");
  CHECK(box.GetButtons() == std::vector<std::string>{"OK"});
  PromptState text({.title = "", .body = "Your name", .text_input = true});
  CHECK(text.GetTitle() == "Your name");
  CHECK(text.GetBody().empty());
}

REX_TEST_CASE("a text prompt opens on OK with the default text", "[ui][prompt]") {
  PromptState state({.title = "Name", .text_input = true, .default_text = "Player"});
  CHECK(state.GetFocus() == PromptState::kAcceptButton);
  state.Press(MenuKey::kAccept);
  CHECK(state.GetOutcome() == Outcome::kChosen);
  CHECK(state.GetText() == "Player");
}

REX_TEST_CASE("a text prompt cancels from B and from its Cancel button", "[ui][prompt]") {
  PromptState back({.title = "Name", .text_input = true});
  back.Press(MenuKey::kBack);
  CHECK(back.GetOutcome() == Outcome::kCanceled);
  PromptState button({.title = "Name", .text_input = true});
  button.ChooseButton(PromptState::kCancelButton);
  CHECK(button.GetOutcome() == Outcome::kCanceled);
}

REX_TEST_CASE("typing stops at the longest length and moves the focus to OK", "[ui][prompt]") {
  PromptState state({.title = "Name", .text_input = true, .default_text = "ab", .max_length = 4});
  state.FocusButton(PromptState::kCancelButton);
  state.Type(u"cdef");
  CHECK(state.GetText() == "abcd");
  CHECK(state.GetFocus() == PromptState::kAcceptButton);
  state.Erase();
  CHECK(state.GetText() == "abc");
  state.Type(u"\n\x7F" u"d");
  CHECK(state.GetText() == "abcd");
}

REX_TEST_CASE("a prompt's length counts UTF-16 units and never splits a character",
              "[ui][prompt]") {
  // One character of two units, in a field of three.
  PromptState state({.title = "Name", .text_input = true, .max_length = 3});
  state.Type(u"\U0001F600\U0001F600");
  CHECK(state.GetTextLength() == 2);
  state.Type(u"\u00E9");
  CHECK(state.GetTextLength() == 3);
  state.Erase();
  state.Erase();
  CHECK(state.GetText().empty());
  state.Erase();
  CHECK(state.GetText().empty());
}

REX_TEST_CASE("typing into a message box does nothing", "[ui][prompt]") {
  PromptState state(ThreeButtons(2, true));
  state.Type(u"a");
  CHECK(state.GetFocus() == 2);
  CHECK(state.GetText().empty());
}

REX_TEST_CASE("menu pads: a button held as the menu opens, or pressed before, is no key",
              "[ui][prompt]") {
  MenuPadReader reader;
  CHECK(reader.Read(Held(rex::hid::kPadA, rex::hid::kPadA | rex::hid::kPadB), 0.0).empty());
  CHECK(reader.Read(Held(rex::hid::kPadA), 0.1).empty());
  CHECK(reader.Read(Held(0), 0.2).empty());
  CHECK(reader.Read(Held(rex::hid::kPadA, rex::hid::kPadA), 0.3) ==
        std::vector<MenuKey>{MenuKey::kAccept});
  CHECK(reader.Read(Held(rex::hid::kPadA), 0.4).empty());
}

REX_TEST_CASE("menu pads: a tap between two reads counts once, and so does the next",
              "[ui][prompt]") {
  MenuPadReader reader;
  CHECK(reader.Read(Held(0), 0.0).empty());
  CHECK(reader.Read(Held(0, rex::hid::kPadDPadRight), 0.1) ==
        std::vector<MenuKey>{MenuKey::kRight});
  CHECK(reader.Read(Held(rex::hid::kPadDPadRight, rex::hid::kPadDPadRight), 0.2) ==
        std::vector<MenuKey>{MenuKey::kRight});
  CHECK(reader.Read(Held(0), 0.3).empty());
}

REX_TEST_CASE("menu pads: a held direction repeats", "[ui][prompt]") {
  MenuPadReader reader;
  CHECK(reader.Read(Held(0), 0.0).empty());
  CHECK(reader.Read(Held(rex::hid::kPadDPadDown), 0.1).size() == 1);
  CHECK(reader.Read(Held(rex::hid::kPadDPadDown), 0.3).empty());
  CHECK(reader.Read(Held(rex::hid::kPadDPadDown), 0.6).size() == 1);
}

REX_TEST_CASE("menu unit: the same part of the screen at every size", "[ui][prompt]") {
  CHECK(rex::ui::MenuUnit(ImVec2(1280, 720)) == 1.0f);
  CHECK(rex::ui::MenuUnit(ImVec2(1920, 1080)) == 1.5f);
  CHECK(rex::ui::MenuUnit(ImVec2(3840, 2160)) == 3.0f);
  CHECK(rex::ui::MenuUnit(ImVec2(320, 180)) == 0.5f);
}
