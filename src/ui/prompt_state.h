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
#include <string_view>
#include <vector>

#include <rex/launch_menu.h>
#include <rex/types.h>
#include <rex/ui/dialog.h>

namespace rex::ui {

/**
 * The keys of the on-screen keyboard: four rows of ten characters and a row of five wide keys, on a
 * page of letters and a page of symbols. Only plain ASCII, which every game's font has.
 */
class KeyGrid {
 public:
  static constexpr u32 kRows = 5;
  static constexpr u32 kColumns = 10; /**< Of a character row. */
  static constexpr u32 kWideKeys = 5; /**< Of the last row, each two columns wide. */

  enum class Action : u8 { kCharacter, kShift, kPage, kSpace, kDelete, kDone };
  enum class Shift : u8 {
    kOff,
    kOnce,   /**< For the next letter. */
    kLocked, /**< Until shift is pressed again. */
  };

  /** A key: its row, and its place in the row. */
  struct Position {
    u32 row = 1;
    u32 key = 0;
    bool operator==(const Position&) const = default;
  };

  static u32 GetKeyCount(u32 row) { return row + 1 == kRows ? kWideKeys : kColumns; }

  Action GetAction(Position at) const;
  /** The character a key types now. Valid with kCharacter and kSpace. */
  char16_t GetCharacter(Position at) const;
  std::string GetLabel(Position at) const;

  Position GetFocus() const;
  Shift GetShift() const { return shift_; }
  bool IsSymbols() const { return symbols_; }

  /** Moves the focus one key, from one end round to the other. */
  void Move(launch::MenuKey direction);
  void Focus(Position at);

  void PressShift();
  void SetShift(Shift shift) { shift_ = shift; }
  void TogglePage() { symbols_ = !symbols_; }
  /** After a typed character: a shift for one letter is used up. */
  void OnTyped();

 private:
  u32 row_ = 1;
  u32 column_ = 0; /**< 0 to 9 on the last row too, so that moving over it keeps the column. */
  Shift shift_ = Shift::kOff;
  bool symbols_ = false;
};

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

  enum class View : u8 {
    kButtons,
    kKeys, /**< A text prompt's on-screen keyboard. */
  };

  /** A text prompt's buttons. It completes with kAcceptButton or canceled. */
  static constexpr u32 kAcceptButton = 0;
  static constexpr u32 kEditButton = 1;
  static constexpr u32 kCancelButton = 2;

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

  View GetView() const { return view_; }
  const KeyGrid& GetKeys() const { return keys_; }

  Outcome GetOutcome() const { return outcome_; }
  bool IsOpen() const { return outcome_ == Outcome::kOpen; }
  /** The pressed button. Valid with kChosen. */
  u32 GetChosenButton() const { return focus_; }

  /**
   * Acts on a menu key: the directions move the focus and stop at the ends, kAccept (A, Enter)
   * presses the focused button, kBack (B, Esc) cancels a cancelable prompt. Start does nothing: a
   * player skipping a logo or pausing with it must not answer a question of the game.
   *
   * A text prompt's Edit button, or kDefaults (Y), opens the on-screen keyboard. There the
   * directions move over the keys, kAccept types the focused one, kDefaults types a space, kStart
   * accepts the text, and kBack goes back to the buttons with the text as it is.
   */
  void Press(launch::MenuKey key);

  /** The keyboard's Enter: accepts the text from the on-screen keyboard, else as kAccept. */
  void PressEnter();

  /** Focuses a key of the on-screen keyboard, as the mouse over it does. */
  void FocusKey(KeyGrid::Position at);

  /** Presses a key of the on-screen keyboard, as a click on it does. */
  void PressKey(KeyGrid::Position at);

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
   * the focus of the buttons to OK, so that Enter after typing accepts.
   */
  void Type(std::u16string_view text);

  /** Removes the last character. */
  void Erase();

 private:
  void Append(std::u16string_view text);
  void OpenKeys();

  PromptConfig config_;
  std::vector<std::string> buttons_;
  u32 focus_ = 0;
  Outcome outcome_ = Outcome::kOpen;
  View view_ = View::kButtons;
  KeyGrid keys_;
  std::u16string text_;
  u32 max_length_ = kDefaultTextLength;
};

}  // namespace rex::ui
