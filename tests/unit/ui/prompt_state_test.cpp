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
using rex::ui::KeyGrid;
using rex::ui::MenuPadReader;
using rex::ui::MenuPads;
using rex::ui::PromptState;
using Outcome = rex::ui::PromptState::Outcome;
using View = rex::ui::PromptState::View;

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

PromptState TextPrompt(std::string text, rex::u32 max_length = 0) {
  return PromptState({.title = "Name",
                      .text_input = true,
                      .default_text = std::move(text),
                      .max_length = max_length});
}

/** The place of a character on the page shown. */
KeyGrid::Position Find(const PromptState& state, char16_t character) {
  for (rex::u32 row = 0; row + 1 < KeyGrid::kRows; ++row) {
    for (rex::u32 key = 0; key < KeyGrid::kColumns; ++key) {
      if (state.GetKeys().GetCharacter({.row = row, .key = key}) == character) {
        return {.row = row, .key = key};
      }
    }
  }
  return {.row = KeyGrid::kRows, .key = 0};
}

constexpr KeyGrid::Position kShift{.row = 4, .key = 0};
constexpr KeyGrid::Position kPage{.row = 4, .key = 1};
constexpr KeyGrid::Position kSpace{.row = 4, .key = 2};
constexpr KeyGrid::Position kDelete{.row = 4, .key = 3};
constexpr KeyGrid::Position kDone{.row = 4, .key = 4};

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

REX_TEST_CASE("menu pads: X is seen once, and not when held at the start", "[ui][prompt]") {
  MenuPadReader reader;
  (void)reader.Read(Held(rex::hid::kPadX, rex::hid::kPadX), 0.0);
  CHECK(reader.GetPressed() == 0);
  (void)reader.Read(Held(rex::hid::kPadX), 0.1);
  CHECK(reader.GetPressed() == 0);
  (void)reader.Read(Held(0), 0.2);
  (void)reader.Read(Held(rex::hid::kPadX, rex::hid::kPadX), 0.3);
  CHECK(reader.GetPressed() == rex::hid::kPadX);
  (void)reader.Read(Held(0, rex::hid::kPadX), 0.4);
  CHECK(reader.GetPressed() == rex::hid::kPadX);
  (void)reader.Read(Held(0), 0.5);
  CHECK(reader.GetPressed() == 0);
}

REX_TEST_CASE("a text prompt opens its on-screen keys from Edit and from Y", "[ui][prompt][keys]") {
  PromptState edit = TextPrompt("ab");
  edit.Press(MenuKey::kRight);
  CHECK(edit.GetFocus() == PromptState::kEditButton);
  edit.Press(MenuKey::kAccept);
  CHECK(edit.GetView() == View::kKeys);
  CHECK(edit.IsOpen());

  PromptState y = TextPrompt("ab");
  y.Press(MenuKey::kDefaults);
  CHECK(y.GetView() == View::kKeys);
  // B goes back to the buttons and keeps the text, a second B cancels.
  y.Press(MenuKey::kAccept);
  CHECK(y.GetText() == "abq");
  y.Press(MenuKey::kBack);
  CHECK(y.GetView() == View::kButtons);
  CHECK(y.GetFocus() == PromptState::kAcceptButton);
  CHECK(y.IsOpen());
  CHECK(y.GetText() == "abq");
  y.Press(MenuKey::kBack);
  CHECK(y.GetOutcome() == Outcome::kCanceled);
}

REX_TEST_CASE("the on-screen keys type, delete, space and finish", "[ui][prompt][keys]") {
  PromptState state = TextPrompt("a");
  state.Press(MenuKey::kDefaults);
  state.PressKey(Find(state, u'b'));
  state.PressKey(kSpace);
  state.PressKey(Find(state, u'7'));
  CHECK(state.GetText() == "ab 7");
  state.PressKey(kDelete);
  state.Press(MenuKey::kDefaults);  // Y is a space here.
  CHECK(state.GetText() == "ab  ");
  state.PressKey(kDone);
  CHECK(state.GetOutcome() == Outcome::kChosen);
  CHECK(state.GetChosenButton() == PromptState::kAcceptButton);

  PromptState start = TextPrompt("a");
  start.Press(MenuKey::kDefaults);
  start.Press(MenuKey::kStart);
  CHECK(start.GetOutcome() == Outcome::kChosen);
  CHECK(start.GetChosenButton() == PromptState::kAcceptButton);
}

REX_TEST_CASE("the on-screen keys stop at the longest length", "[ui][prompt][keys]") {
  PromptState state = TextPrompt("abc", 4);
  state.Press(MenuKey::kDefaults);
  for (int i = 0; i < 3; ++i) {
    state.PressKey(Find(state, u'z'));
  }
  CHECK(state.GetText() == "abcz");
  state.PressKey(kSpace);
  CHECK(state.GetText() == "abcz");
}

REX_TEST_CASE("shift is for one letter, then locked, then off", "[ui][prompt][keys]") {
  PromptState state = TextPrompt("x");
  state.Press(MenuKey::kDefaults);
  const KeyGrid::Position a = Find(state, u'a');
  state.PressKey(kShift);
  state.PressKey(a);
  state.PressKey(a);
  CHECK(state.GetText() == "xAa");
  state.PressKey(kShift);
  state.PressKey(kShift);
  CHECK(state.GetKeys().GetShift() == KeyGrid::Shift::kLocked);
  state.PressKey(a);
  state.PressKey(a);
  state.PressKey(kShift);
  state.PressKey(a);
  CHECK(state.GetText() == "xAaAAa");
}

REX_TEST_CASE("an empty text starts with a capital", "[ui][prompt][keys]") {
  PromptState state = TextPrompt("");
  state.Press(MenuKey::kDefaults);
  state.Press(MenuKey::kAccept);
  state.Press(MenuKey::kAccept);
  CHECK(state.GetText() == "Qq");
}

REX_TEST_CASE("the symbols page has its own characters, with the same digits",
              "[ui][prompt][keys]") {
  PromptState state = TextPrompt("a");
  state.Press(MenuKey::kDefaults);
  CHECK(Find(state, u'@').row == KeyGrid::kRows);
  state.PressKey(kPage);
  CHECK(state.GetKeys().IsSymbols());
  CHECK(state.GetKeys().GetLabel(kPage) == "Letters");
  state.PressKey(Find(state, u'@'));
  state.PressKey(Find(state, u'5'));
  state.PressKey(kPage);
  CHECK(Find(state, u'q').row == 1);
  CHECK(state.GetText() == "a@5");
}

REX_TEST_CASE("the focus goes round the on-screen keys and keeps its column",
              "[ui][prompt][keys]") {
  KeyGrid keys;
  CHECK(keys.GetFocus() == KeyGrid::Position{.row = 1, .key = 0});
  keys.Move(MenuKey::kLeft);
  CHECK(keys.GetFocus() == KeyGrid::Position{.row = 1, .key = 9});
  keys.Move(MenuKey::kRight);
  CHECK(keys.GetFocus() == KeyGrid::Position{.row = 1, .key = 0});
  keys.Focus({.row = 3, .key = 7});
  keys.Move(MenuKey::kDown);
  CHECK(keys.GetFocus() == kDelete);
  keys.Move(MenuKey::kDown);
  CHECK(keys.GetFocus() == KeyGrid::Position{.row = 0, .key = 7});
  keys.Move(MenuKey::kUp);
  keys.Move(MenuKey::kRight);
  CHECK(keys.GetFocus() == kDone);
  keys.Move(MenuKey::kRight);
  CHECK(keys.GetFocus() == kShift);
  keys.Focus({.row = 4, .key = 5});
  CHECK(keys.GetFocus() == kShift);
}

REX_TEST_CASE("Enter accepts the text from the on-screen keys and typing still works there",
              "[ui][prompt][keys]") {
  PromptState state = TextPrompt("a");
  state.Press(MenuKey::kDefaults);
  state.Type(u"bc");
  CHECK(state.GetView() == View::kKeys);
  state.PressEnter();
  CHECK(state.GetOutcome() == Outcome::kChosen);
  CHECK(state.GetText() == "abc");
}

REX_TEST_CASE("a message box has no on-screen keys", "[ui][prompt][keys]") {
  PromptState state(ThreeButtons(0, true));
  state.Press(MenuKey::kDefaults);
  state.PressKey(kDone);
  CHECK(state.GetView() == View::kButtons);
  CHECK(state.IsOpen());
}
