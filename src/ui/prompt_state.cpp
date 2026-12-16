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

}  // namespace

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
    buttons_ = {"OK", "Cancel"};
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
    case MenuKey::kStart:
    case MenuKey::kDefaults:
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
