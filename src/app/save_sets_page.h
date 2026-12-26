/**
 * @file        app/save_sets_page.h
 * @brief       The launch menu's Game management page and its on-screen keyboard
 *              (SAVE-MANAGEMENT-PLAN.md section 4): state only, ImGui draws it, tests drive it
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/launch_menu.h>
#include <rex/result.h>
#include <rex/types.h>

#include "xam/save_sets.h"

namespace rex::app {

/**
 * A name typed with a pad, laid out as the console dashboard's keyboard: four rows of ten
 * characters and a row of five wide keys (Shift, Symbols, Space, Backspace, Done). Typed text from
 * a real keyboard goes in at the cursor too.
 */
class NameKeyboard {
 public:
  static constexpr u32 kRows = 5;
  static constexpr u32 kColumns = 10; /**< Of a character row. */
  static constexpr u32 kWideKeys = 5; /**< Of the last row, each two columns wide. */

  enum class Action : u8 { kCharacter, kShift, kSymbols, kSpace, kBackspace, kDone };
  enum class Outcome : u8 { kOpen, kDone, kCanceled };

  /** Opens with `text`, the cursor at its end and the focus on Done. */
  NameKeyboard(std::string title, std::string text, size_t max_length = saves::kMaxNameLength);

  /**
   * A: types the focused key. B: cancels. X: backspace. Y: space. LT: shift. RT: symbols. LB, RB:
   * cursor. Start: done. The directions move over the keys, from one end round to the other.
   */
  void Press(launch::MenuKey key);

  /** Typed text from a keyboard, at the cursor; only printable ASCII is kept. */
  void Type(std::string_view text);
  void Backspace();
  void MoveCursor(i32 delta);
  void Done();
  void Cancel();
  /** A line shown under the title. */
  void SetHint(std::string hint) { hint_ = std::move(hint); }
  const std::string& GetHint() const { return hint_; }
  /** Done was refused (an empty or taken name): open again, saying why. */
  void Refuse(std::string why);

  Outcome GetOutcome() const { return outcome_; }
  const std::string& GetTitle() const { return title_; }
  const std::string& GetText() const { return text_; }
  /** The cursor, in characters from the start. */
  size_t GetCursor() const;
  size_t GetLength() const;
  size_t GetMaxLength() const { return max_length_; }
  const std::string& GetError() const { return error_; }
  bool IsShift() const { return shift_; }
  bool IsSymbols() const { return symbols_; }

  u32 GetFocusRow() const { return row_; }
  /** The focused key in its row (0-9, or 0-4 on the last row). */
  u32 GetFocusKey() const { return row_ + 1 == kRows ? column_ / 2 : column_; }
  static u32 GetKeyCount(u32 row) { return row + 1 == kRows ? kWideKeys : kColumns; }
  Action GetAction(u32 row, u32 key) const;
  /** What a key shows: the character it types now (a letter in the case it would type). */
  std::string GetLabel(u32 row, u32 key) const;

 private:
  char CharacterAt(u32 row, u32 key) const;
  void Insert(char c);
  void PressFocused();
  void Move(launch::MenuKey direction);

  std::string title_;
  std::string hint_;
  std::string text_;
  size_t cursor_ = 0; /**< In bytes, on a character boundary. */
  size_t max_length_;
  std::string error_;
  u32 row_ = kRows - 1;
  u32 column_ = 8; /**< 0 to 9 on the last row too, so moving over it keeps the column. */
  bool shift_ = false;
  bool symbols_ = false;
  Outcome outcome_ = Outcome::kOpen;
};

/** What the import list shows. */
struct SaveSetsImport {
  std::vector<std::string> lines; /**< One per package: display name, file name, size. */
  size_t ignored = 0;             /**< Packages for other games, profiles, add-ons. */
  std::string unavailable;        /**< Why there is no import (no title ID), empty when there is. */
  bool partial = false;           /**< The title keeps progress in its profile: say so. */
};

/** What the page needs from the save sets: the real store, or a fake in tests. */
class ISaveSetsModel {
 public:
  virtual ~ISaveSetsModel() = default;
  /** The sets, last played first. */
  virtual std::vector<saves::SetInfo> List() = 0;
  virtual std::string CheckName(std::string_view name, std::string_view except_id) = 0;
  virtual std::string UniqueName(std::string_view base) = 0;
  virtual std::string CheckCanAdd() = 0;
  /** Why the set's player name cannot be changed, empty when it can. */
  virtual std::string CheckPlayerNameChange(std::string_view id) = 0;
  /** The default player name for new saves; empty when there is none. */
  virtual std::string DefaultPlayerName() = 0;
  /** "Size 1.2 MB. Created 18 Dec 2026 15:30." */
  virtual std::string Details(std::string_view id) = 0;
  virtual Result<std::string> Create(std::string_view name, std::string_view player_name) = 0;
  virtual Result<std::string> Duplicate(std::string_view id, std::string_view name) = 0;
  virtual Result<void> Rename(std::string_view id, std::string_view name) = 0;
  virtual Result<void> SetPlayerName(std::string_view id, std::string_view name) = 0;
  virtual Result<void> Delete(std::string_view id, std::string_view picked) = 0;
  virtual SaveSetsImport Waiting() = 0;
  /** "Xbox save 18 Dec 2026", the import's date. */
  virtual std::string DefaultImportName() = 0;
  virtual Result<saves::ImportIntoSetsResult> ImportNew(std::string_view name,
                                                        std::string_view player_name) = 0;
  virtual Result<saves::ImportIntoSetsResult> ImportActive() = 0;
};

/**
 * The Game management page: the save sets, New empty save set and Import from Xbox 360; an
 * action list for a set; the delete confirmation; the keyboard; the import choices. Everything
 * that writes is done at once; only the set picked for this start waits for Play.
 */
class SaveSetsPage {
 public:
  enum class View : u8 {
    kList,
    kActions,       /**< Use for this start, Rename, Player name, Duplicate, Delete, Cancel. */
    kConfirmDelete, /**< Keep (focused), Delete. */
    kKeyboard,
    kImport,      /**< Into a new save set, Into the active set, Cancel. */
    kUseImported, /**< Use it for this start? Yes, No. */
  };

  /** @param picked The set the main menu's row shows for this start. */
  SaveSetsPage(ISaveSetsModel& model, std::string picked);

  void Press(launch::MenuKey key);
  /** Typed text, for the keyboard view. */
  void Type(std::string_view text);

  bool IsOpen() const { return open_; }
  /** The set for this start when the page closes. */
  const std::string& GetPicked() const { return picked_; }

  View GetView() const { return view_; }
  const std::vector<saves::SetInfo>& GetSets() const { return sets_; }
  /** Sets, then New, then Import. */
  i32 GetFocus() const { return focus_; }
  i32 GetItemCount() const { return static_cast<i32>(sets_.size()) + 2; }
  bool IsNewFocused() const { return focus_ == static_cast<i32>(sets_.size()); }
  bool IsImportFocused() const { return focus_ == static_cast<i32>(sets_.size()) + 1; }
  /** The focused set's details with its player name, empty on New and Import. */
  std::string GetDetails();
  const std::string& GetStatus() const { return status_; }
  bool IsStatusError() const { return status_error_; }

  /** The choices of the action list, confirmation, import and use views. */
  const std::vector<std::string>& GetChoices() const { return choices_; }
  i32 GetChoiceFocus() const { return choice_; }
  /** A choice shown greyed out: choosing it does nothing. */
  bool IsChoiceLocked(i32 choice) const { return choice == locked_choice_; }
  /** Why the greyed choice is, empty without one. */
  const std::string& GetChoiceNote() const { return choice_note_; }
  /** The keyboard asks for the player name after a set's name: B goes back to that. */
  bool IsSecondStep() const {
    return pending_ == Pending::kNewPlayer || pending_ == Pending::kImportPlayer;
  }
  /** The question or title above the choices. */
  const std::string& GetPrompt() const { return prompt_; }
  const SaveSetsImport& GetImport() const { return import_; }
  NameKeyboard* GetKeyboard() { return keyboard_ ? &*keyboard_ : nullptr; }

 private:
  /** What the keyboard is typing; k*Player is the second step of a new set. */
  enum class Pending : u8 {
    kNone,
    kNew,
    kNewPlayer,
    kRename,
    kPlayerName,
    kDuplicate,
    kImportNew,
    kImportPlayer,
  };

  void Refresh(std::string_view focus_id = {});
  void Say(std::string text, bool error);
  void OpenChoices(View view, std::string prompt, std::vector<std::string> choices, i32 focus);
  void OpenKeyboard(Pending pending, std::string title, std::string text,
                    size_t max_length = saves::kMaxNameLength);
  void OpenPlayerKeyboard(Pending pending, std::string text);
  void FinishPlayerName();
  void PressList(launch::MenuKey key);
  void PressChoices(launch::MenuKey key);
  void PressKeyboard(launch::MenuKey key);
  void FinishKeyboard();
  void Choose();
  const saves::SetInfo* Target() const;

  ISaveSetsModel& model_;
  std::string picked_;
  bool open_ = true;
  View view_ = View::kList;
  std::vector<saves::SetInfo> sets_;
  i32 focus_ = 0;
  std::string status_;
  bool status_error_ = false;
  std::vector<std::string> choices_;
  i32 choice_ = 0;
  std::string prompt_;
  std::string target_; /**< The set the action list or keyboard acts on. */
  i32 locked_choice_ = -1;
  std::string choice_note_;
  Pending pending_ = Pending::kNone;
  std::string set_name_; /**< The first step's text, while the player name is typed. */
  std::string offered_name_; /**< The name the keyboard offered for a new set. */
  std::optional<NameKeyboard> keyboard_;
  SaveSetsImport import_;
  std::string imported_; /**< The first set the last import made. */
  /** The focused set's details (id, text), until the list changes. */
  std::optional<std::pair<std::string, std::string>> details_;
};

/**
 * Sends one frame's menu keys to the page when it is open (each one also stops the main menu's
 * countdown), else to the main menu. One reading of the keys goes to one of them only: a key that
 * closes the page is not handled by the main menu as well.
 */
void RouteMenuKeys(SaveSetsPage* page, launch::LaunchMenuState& state,
                   std::span<const launch::MenuKey> keys, f64 now);

/** A restart's arguments without saves.active: the switch is done, the new process must not
 * switch again (both spellings, "--saves.active=x" and "--saves.active x"). */
std::vector<std::string> WithoutSaveSetArguments(const std::vector<std::string>& original);

}  // namespace rex::app
