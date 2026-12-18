/**
 * @file        ui/prompt_state.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "ui/prompt_state.h"

#include <algorithm>
#include <string_view>
#include <utility>

#include <rex/string/text.h>

namespace rex::ui {

using launch::MenuKey;

namespace {

bool IsHighSurrogate(char16_t unit) {
  return unit >= 0xD800 && unit < 0xDC00;
}

bool IsLowSurrogate(char16_t unit) {
  return unit >= 0xDC00 && unit < 0xE000;
}

constexpr std::string_view kLetters[] = {"1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm,.-"};
constexpr std::string_view kSymbols[] = {"1234567890", "!@#$%^&*()", "_+=/\\:;\"?~", "<>[]{}|`'-"};

}  // namespace

KeyGrid::Action KeyGrid::GetAction(Position at) const {
  static constexpr Action kWide[kWideKeys] = {Action::kShift, Action::kPage, Action::kSpace,
                                              Action::kDelete, Action::kDone};
  return at.row + 1 == kRows ? kWide[std::min(at.key, kWideKeys - 1)] : Action::kCharacter;
}

char16_t KeyGrid::GetCharacter(Position at) const {
  if (at.row + 1 >= kRows || at.key >= kColumns) {
    return u' ';
  }
  const char key = (symbols_ ? kSymbols : kLetters)[at.row][at.key];
  const bool upper = shift_ != Shift::kOff && key >= 'a' && key <= 'z';
  return static_cast<char16_t>(upper ? key - 'a' + 'A' : key);
}

std::string KeyGrid::GetLabel(Position at) const {
  switch (GetAction(at)) {
    case Action::kShift:
      return shift_ == Shift::kLocked ? "Shift lock" : "Shift";
    case Action::kPage:
      return symbols_ ? "Letters" : "Symbols";
    case Action::kSpace:
      return "Space";
    case Action::kDelete:
      return "Delete";
    case Action::kDone:
      return "Done";
    case Action::kCharacter:
      break;
  }
  return std::string(1, static_cast<char>(GetCharacter(at)));
}

KeyGrid::Position KeyGrid::GetFocus() const {
  return {.row = row_, .key = row_ + 1 == kRows ? column_ / 2 : column_};
}

void KeyGrid::Move(MenuKey direction) {
  switch (direction) {
    case MenuKey::kUp:
      row_ = (row_ + kRows - 1) % kRows;
      break;
    case MenuKey::kDown:
      row_ = (row_ + 1) % kRows;
      break;
    case MenuKey::kLeft:
    case MenuKey::kRight: {
      Position at = GetFocus();
      const u32 count = GetKeyCount(row_);
      at.key = (at.key + (direction == MenuKey::kRight ? 1 : count - 1)) % count;
      Focus(at);
      break;
    }
    default:
      break;
  }
}

void KeyGrid::Focus(Position at) {
  if (at.row < kRows && at.key < GetKeyCount(at.row)) {
    row_ = at.row;
    column_ = at.row + 1 == kRows ? at.key * 2 : at.key;
  }
}

void KeyGrid::PressShift() {
  shift_ = shift_ == Shift::kOff    ? Shift::kOnce
           : shift_ == Shift::kOnce ? Shift::kLocked
                                    : Shift::kOff;
}

void KeyGrid::OnTyped() {
  if (shift_ == Shift::kOnce) {
    shift_ = Shift::kOff;
  }
}

PromptState::PromptState(PromptConfig config) : config_(std::move(config)) {
  if (config_.title.empty()) {
    if (config_.text_input && !config_.body.empty()) {
      config_.title = std::move(config_.body);
      config_.body.clear();
    } else {
      config_.title = config_.text_input ? "Keyboard Input" : "Message Box";
    }
  }
  if (config_.text_input) {
    buttons_ = {"OK", "Edit", "Cancel"};
    if (config_.max_length != 0) {
      max_length_ = config_.max_length;
    }
    Append(string::ToUTF16(config_.default_text));
    return;
  }
  buttons_ = config_.buttons.empty() ? std::vector<std::string>{"OK"} : config_.buttons;
  focus_ = config_.default_button < buttons_.size() ? config_.default_button : 0;
}

void PromptState::Press(MenuKey key) {
  if (!IsOpen()) {
    return;
  }
  if (view_ == View::kKeys) {
    switch (key) {
      case MenuKey::kAccept:
        PressKey(keys_.GetFocus());
        break;
      case MenuKey::kStart:
        ChooseButton(kAcceptButton);
        break;
      case MenuKey::kBack:
        view_ = View::kButtons;
        focus_ = kAcceptButton;
        break;
      case MenuKey::kDefaults:
        Type(u" ");
        break;
      default:
        keys_.Move(key);
        break;
    }
    return;
  }
  switch (key) {
    case MenuKey::kUp:
    case MenuKey::kLeft:
      if (focus_ > 0) {
        --focus_;
      }
      break;
    case MenuKey::kDown:
    case MenuKey::kRight:
      if (focus_ + 1 < buttons_.size()) {
        ++focus_;
      }
      break;
    case MenuKey::kAccept:
      ChooseButton(focus_);
      break;
    case MenuKey::kBack:
      if (IsCancelable()) {
        outcome_ = Outcome::kCanceled;
      }
      break;
    case MenuKey::kDefaults:
      if (IsTextInput()) {
        OpenKeys();
      }
      break;
    case MenuKey::kStart:
    case MenuKey::kX:
    case MenuKey::kLeftShoulder:
    case MenuKey::kRightShoulder:
    case MenuKey::kLeftTrigger:
    case MenuKey::kRightTrigger:
      break;
  }
}

void PromptState::PressEnter() {
  if (view_ == View::kKeys) {
    ChooseButton(kAcceptButton);
  } else {
    Press(MenuKey::kAccept);
  }
}

void PromptState::OpenKeys() {
  view_ = View::kKeys;
  // A name starts with a capital.
  keys_.SetShift(text_.empty() ? KeyGrid::Shift::kOnce : KeyGrid::Shift::kOff);
}

void PromptState::FocusKey(KeyGrid::Position at) {
  if (IsOpen() && view_ == View::kKeys) {
    keys_.Focus(at);
  }
}

void PromptState::PressKey(KeyGrid::Position at) {
  if (!IsOpen() || view_ != View::kKeys || at.row >= KeyGrid::kRows ||
      at.key >= KeyGrid::GetKeyCount(at.row)) {
    return;
  }
  keys_.Focus(at);
  switch (keys_.GetAction(at)) {
    case KeyGrid::Action::kCharacter:
    case KeyGrid::Action::kSpace: {
      const char16_t character = keys_.GetCharacter(at);
      Type(std::u16string_view(&character, 1));
      keys_.OnTyped();
      break;
    }
    case KeyGrid::Action::kShift:
      keys_.PressShift();
      break;
    case KeyGrid::Action::kPage:
      keys_.TogglePage();
      break;
    case KeyGrid::Action::kDelete:
      Erase();
      break;
    case KeyGrid::Action::kDone:
      ChooseButton(kAcceptButton);
      break;
  }
}

void PromptState::FocusButton(u32 button) {
  if (IsOpen() && button < buttons_.size()) {
    focus_ = button;
  }
}

void PromptState::ChooseButton(u32 button) {
  if (!IsOpen() || button >= buttons_.size()) {
    return;
  }
  focus_ = button;
  if (IsTextInput() && button == kEditButton) {
    OpenKeys();
    return;
  }
  outcome_ =
      IsTextInput() && button == kCancelButton ? Outcome::kCanceled : Outcome::kChosen;
}

std::string PromptState::GetText() const {
  return string::ToUTF8(text_);
}

void PromptState::Append(std::u16string_view text) {
  for (size_t i = 0; i < text.size(); ++i) {
    const char16_t unit = text[i];
    if (unit < 0x20 || unit == 0x7F) {
      continue;
    }
    // A character outside the basic plane takes two units: both or none, and never one alone.
    const size_t units =
        IsHighSurrogate(unit) && i + 1 < text.size() && IsLowSurrogate(text[i + 1]) ? 2 : 1;
    if (units == 1 && (IsHighSurrogate(unit) || IsLowSurrogate(unit))) {
      continue;
    }
    if (text_.size() + units > max_length_) {
      return;
    }
    text_.append(text.substr(i, units));
    i += units - 1;
  }
}

void PromptState::Type(std::u16string_view text) {
  if (!IsOpen() || !IsTextInput() || text.empty()) {
    return;
  }
  Append(text);
  focus_ = kAcceptButton;
}

void PromptState::Erase() {
  if (!IsOpen() || text_.empty()) {
    return;
  }
  const bool pair = IsLowSurrogate(text_.back()) && text_.size() > 1;
  text_.resize(text_.size() - (pair ? 2 : 1));
}

}  // namespace rex::ui
