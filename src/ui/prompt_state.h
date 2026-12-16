/**
 * @file        ui/prompt_state.h
 * @brief       What a prompt shows and how it answers keys, without ImGui: PromptDialog draws it
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <vector>

#include <rex/launch_menu.h>
#include <rex/types.h>
#include <rex/ui/dialog.h>

namespace rex::ui {

/**
 * The state of one prompt: its buttons and focus, its text, and its answer. The keys come from the
 * pads, the keyboard, the mouse or a test. After the answer every call changes nothing.
 */
class PromptState {
 public:
  enum class Outcome : u8 {
    kOpen,
    kChosen,   /**< A button closed it, see GetChosenButton. */
    kCanceled, /**< B or Esc, or a text prompt's Cancel button. */
  };

  /** The index a text prompt's buttons complete with. */
  static constexpr u32 kAcceptButton = 0;
  static constexpr u32 kCancelButton = 1;

  /** The longest text when the caller gives no limit. */
  static constexpr u32 kDefaultTextLength = 1024;

  /** Opens on config.default_button, or on OK when the prompt takes text. */
  explicit PromptState(PromptConfig config);

  const std::string& GetTitle() const { return config_.title; }
  const std::string& GetBody() const { return config_.body; }
  bool IsTextInput() const { return config_.text_input; }
  const std::vector<std::string>& GetButtons() const { return buttons_; }
  u32 GetFocus() const { return focus_; }
  bool IsCancelable() const { return config_.cancelable || config_.text_input; }

  Outcome GetOutcome() const { return outcome_; }
  bool IsOpen() const { return outcome_ == Outcome::kOpen; }
  /** The pressed button. Valid with kChosen. */
  u32 GetChosenButton() const { return focus_; }

  /**
   * Acts on a menu key: the directions move the focus and stop at the ends, kAccept (A, Enter)
   * presses the focused button, kBack (B, Esc) cancels a cancelable prompt. Start does nothing: a
   * player skipping a logo or pausing with it must not answer a question of the game.
   */
  void Press(launch::MenuKey key);

  /** Focuses a button, as the mouse over it does. */
  void FocusButton(u32 button);

  /** Presses a button, as a click on it does. */
  void ChooseButton(u32 button);

  std::string GetText() const;
  /** The length of the text and the most it may have, in UTF-16 code units. */
  u32 GetTextLength() const { return static_cast<u32>(text_.size()); }
  u32 GetMaxLength() const { return max_length_; }

  /**
   * Adds typed text at the end, up to the longest length. Control characters are left out. Moves
   * the focus to OK, so that Enter after typing accepts.
   */
  void Type(std::u16string_view text);

  /** Removes the last character. */
  void Erase();

 private:
  void Append(std::u16string_view text);

  PromptConfig config_;
  std::vector<std::string> buttons_;
  u32 focus_ = 0;
  Outcome outcome_ = Outcome::kOpen;
  std::u16string text_;
  u32 max_length_ = kDefaultTextLength;
};

}  // namespace rex::ui
