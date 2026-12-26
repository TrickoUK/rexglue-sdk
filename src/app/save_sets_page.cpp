/**
 * @file        app/save_sets_page.cpp
 * @brief       The launch menu's Game management page and its on-screen keyboard
 *              (SAVE-MANAGEMENT-PLAN.md section 4)
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "app/save_sets_page.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <utility>

namespace rex::app {

using launch::MenuKey;

namespace {

// The character rows: letters and digits, or symbols and digits. Plain ASCII, which every font
// draws.
constexpr std::string_view kLetters[4] = {"ABCDEFGHIJ", "KLMNOPQRST", "UVWXYZ0123", "456789-_.'"};
constexpr std::string_view kSymbols[4] = {"()&!?,+#@:", "/;=[]$%*<>", "{}~^|\"0123", "456789-_.'"};

bool IsContinuation(char c) {
  return (static_cast<u8>(c) & 0xC0) == 0x80;
}

}  // namespace

// ---- keyboard ----

NameKeyboard::NameKeyboard(std::string title, std::string text, size_t max_length)
    : title_(std::move(title)), text_(std::move(text)), max_length_(max_length) {
  cursor_ = text_.size();
}

size_t NameKeyboard::GetLength() const {
  return saves::CountCharacters(text_);
}

size_t NameKeyboard::GetCursor() const {
  return saves::CountCharacters(std::string_view(text_).substr(0, cursor_));
}

NameKeyboard::Action NameKeyboard::GetAction(u32 row, u32 key) const {
  if (row + 1 < kRows) {
    return Action::kCharacter;
  }
  constexpr Action kWide[kWideKeys] = {Action::kShift, Action::kSymbols, Action::kSpace,
                                       Action::kBackspace, Action::kDone};
  return kWide[std::min(key, kWideKeys - 1)];
}

char NameKeyboard::CharacterAt(u32 row, u32 key) const {
  const std::string_view line = (symbols_ ? kSymbols : kLetters)[std::min(row, 3u)];
  const char c = line[std::min<size_t>(key, line.size() - 1)];
  if (!std::isalpha(static_cast<unsigned char>(c))) {
    return c;
  }
  // Shift types capitals; without it a letter is a capital at the start of the name and after a
  // space, so "Test level save" needs no shift.
  const bool word_start = cursor_ == 0 || text_[cursor_ - 1] == ' ';
  return shift_ || word_start ? c : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

std::string NameKeyboard::GetLabel(u32 row, u32 key) const {
  switch (GetAction(row, key)) {
    case Action::kShift:
      return "Shift";
    case Action::kSymbols:
      return symbols_ ? "ABC" : "Symbols";
    case Action::kSpace:
      return "Space";
    case Action::kBackspace:
      return "Backspace";
    case Action::kDone:
      return "Done";
    case Action::kCharacter:
      break;
  }
  return std::string(1, CharacterAt(row, key));
}

void NameKeyboard::Insert(char c) {
  if (outcome_ != Outcome::kOpen || c < 0x20 || c >= 0x7F) {
    return;
  }
  if (GetLength() >= max_length_) {
    error_ = std::format("A name has at most {} characters.", max_length_);
    return;
  }
  text_.insert(cursor_, 1, c);
  ++cursor_;
  error_.clear();
}

void NameKeyboard::Type(std::string_view text) {
  for (const char c : text) {
    Insert(c);
  }
}

void NameKeyboard::Backspace() {
  if (outcome_ != Outcome::kOpen || cursor_ == 0) {
    return;
  }
  size_t start = cursor_ - 1;
  while (start > 0 && IsContinuation(text_[start])) {
    --start;
  }
  text_.erase(start, cursor_ - start);
  cursor_ = start;
  error_.clear();
}

void NameKeyboard::MoveCursor(i32 delta) {
  for (; delta < 0 && cursor_ > 0; ++delta) {
    do {
      --cursor_;
    } while (cursor_ > 0 && IsContinuation(text_[cursor_]));
  }
  for (; delta > 0 && cursor_ < text_.size(); --delta) {
    do {
      ++cursor_;
    } while (cursor_ < text_.size() && IsContinuation(text_[cursor_]));
  }
}

void NameKeyboard::Done() {
  if (outcome_ == Outcome::kOpen) {
    outcome_ = Outcome::kDone;
  }
}

void NameKeyboard::Cancel() {
  if (outcome_ == Outcome::kOpen) {
    outcome_ = Outcome::kCanceled;
  }
}

void NameKeyboard::Refuse(std::string why) {
  outcome_ = Outcome::kOpen;
  error_ = std::move(why);
}

void NameKeyboard::Move(MenuKey direction) {
  switch (direction) {
    case MenuKey::kUp:
      row_ = (row_ + kRows - 1) % kRows;
      break;
    case MenuKey::kDown:
      row_ = (row_ + 1) % kRows;
      break;
    case MenuKey::kLeft:
    case MenuKey::kRight: {
      const u32 count = GetKeyCount(row_);
      const u32 key = (GetFocusKey() + (direction == MenuKey::kRight ? 1 : count - 1)) % count;
      column_ = row_ + 1 == kRows ? key * 2 : key;
      break;
    }
    default:
      break;
  }
}

void NameKeyboard::PressFocused() {
  const u32 key = GetFocusKey();
  switch (GetAction(row_, key)) {
    case Action::kCharacter:
      Insert(CharacterAt(row_, key));
      break;
    case Action::kShift:
      shift_ = !shift_;
      break;
    case Action::kSymbols:
      symbols_ = !symbols_;
      break;
    case Action::kSpace:
      Insert(' ');
      break;
    case Action::kBackspace:
      Backspace();
      break;
    case Action::kDone:
      Done();
      break;
  }
}

void NameKeyboard::Press(MenuKey key) {
  if (outcome_ != Outcome::kOpen) {
    return;
  }
  switch (key) {
    case MenuKey::kAccept:
      PressFocused();
      break;
    case MenuKey::kBack:
      Cancel();
      break;
    case MenuKey::kX:
      Backspace();
      break;
    case MenuKey::kDefaults:
      Insert(' ');
      break;
    case MenuKey::kLeftTrigger:
      shift_ = !shift_;
      break;
    case MenuKey::kRightTrigger:
      symbols_ = !symbols_;
      break;
    case MenuKey::kLeftShoulder:
      MoveCursor(-1);
      break;
    case MenuKey::kRightShoulder:
      MoveCursor(1);
      break;
    case MenuKey::kStart:
      Done();
      break;
    case MenuKey::kUp:
    case MenuKey::kDown:
    case MenuKey::kLeft:
    case MenuKey::kRight:
      Move(key);
      break;
  }
}

// ---- page ----

SaveSetsPage::SaveSetsPage(ISaveSetsModel& model, std::string picked)
    : model_(model), picked_(std::move(picked)) {
  Refresh(picked_);
}

void SaveSetsPage::Refresh(std::string_view focus_id) {
  sets_ = model_.List();
  details_.reset();
  if (!focus_id.empty()) {
    for (size_t i = 0; i < sets_.size(); ++i) {
      if (sets_[i].id == focus_id) {
        focus_ = static_cast<i32>(i);
        return;
      }
    }
  }
  focus_ = std::clamp(focus_, 0, GetItemCount() - 1);
}

void SaveSetsPage::Say(std::string text, bool error) {
  status_ = std::move(text);
  status_error_ = error;
}

const saves::SetInfo* SaveSetsPage::Target() const {
  for (const saves::SetInfo& set : sets_) {
    if (set.id == target_) {
      return &set;
    }
  }
  return nullptr;
}

std::string SaveSetsPage::GetDetails() {
  if (focus_ < 0 || focus_ >= static_cast<i32>(sets_.size())) {
    return {};
  }
  // Asked every frame; the size behind it walks the set's files, so it is worked out once per
  // focused set until the list changes.
  const std::string& id = sets_[static_cast<size_t>(focus_)].id;
  if (!details_ || details_->first != id) {
    details_.emplace(id, model_.Details(id));
  }
  return details_->second;
}

void SaveSetsPage::OpenChoices(View view, std::string prompt, std::vector<std::string> choices,
                               i32 focus) {
  view_ = view;
  prompt_ = std::move(prompt);
  choices_ = std::move(choices);
  choice_ = focus;
  locked_choice_ = -1;
  choice_note_.clear();
}

void SaveSetsPage::OpenKeyboard(Pending pending, std::string title, std::string text,
                                size_t max_length) {
  pending_ = pending;
  keyboard_.emplace(std::move(title), std::move(text), max_length);
  view_ = View::kKeyboard;
}

void SaveSetsPage::OpenPlayerKeyboard(Pending pending, std::string text) {
  OpenKeyboard(pending, "Player name shown in the game", std::move(text),
               saves::kMaxPlayerNameLength);
  if (pending == Pending::kImportPlayer) {
    keyboard_->SetHint("If you can, use the gamertag this save was made with.");
  }
}

void SaveSetsPage::Press(MenuKey key) {
  if (!open_) {
    return;
  }
  switch (view_) {
    case View::kList:
      PressList(key);
      break;
    case View::kKeyboard:
      PressKeyboard(key);
      break;
    case View::kActions:
    case View::kConfirmDelete:
    case View::kImport:
    case View::kUseImported:
      PressChoices(key);
      break;
  }
}

void SaveSetsPage::Type(std::string_view text) {
  if (open_ && view_ == View::kKeyboard && keyboard_) {
    keyboard_->Type(text);
  }
}

void SaveSetsPage::PressList(MenuKey key) {
  switch (key) {
    case MenuKey::kUp:
      focus_ = std::max(focus_ - 1, 0);
      break;
    case MenuKey::kDown:
      focus_ = std::min(focus_ + 1, GetItemCount() - 1);
      break;
    case MenuKey::kBack:
      open_ = false;
      break;
    case MenuKey::kAccept:
      if (IsNewFocused()) {
        if (std::string why = model_.CheckCanAdd(); !why.empty()) {
          Say(std::move(why), true);
          break;
        }
        offered_name_ = model_.UniqueName("New save");
        OpenKeyboard(Pending::kNew, "Name the new save set", offered_name_);
      } else if (IsImportFocused()) {
        import_ = model_.Waiting();
        if (!import_.unavailable.empty()) {
          Say(import_.unavailable, true);
        } else if (import_.lines.empty()) {
          Say("No Xbox 360 saves of this game wait in the import folder.", true);
        } else {
          const saves::SetInfo* active = nullptr;
          for (const saves::SetInfo& set : sets_) {
            active = set.active ? &set : active;
          }
          OpenChoices(
              View::kImport, "Import from Xbox 360",
              {"Into a new save set",
               std::format("Into the active set '{}'", active ? active->name : ""), "Cancel"},
              0);
        }
      } else if (focus_ >= 0 && focus_ < static_cast<i32>(sets_.size())) {
        target_ = sets_[static_cast<size_t>(focus_)].id;
        const saves::SetInfo& set = sets_[static_cast<size_t>(focus_)];
        OpenChoices(View::kActions, set.name,
                    {"Use for this start", "Rename", "Player name", "Duplicate", "Delete", "Cancel"},
                    0);
        // Damaged details are not greyed: choosing the row says what to do about it.
        if (!set.metadata_damaged) {
          choice_note_ = model_.CheckPlayerNameChange(set.id);
          locked_choice_ = choice_note_.empty() ? -1 : 2;
        }
      }
      break;
    default:
      break;
  }
}

void SaveSetsPage::PressChoices(MenuKey key) {
  const i32 count = static_cast<i32>(choices_.size());
  switch (key) {
    case MenuKey::kUp:
    case MenuKey::kLeft:
      choice_ = std::max(choice_ - 1, 0);
      break;
    case MenuKey::kDown:
    case MenuKey::kRight:
      choice_ = std::min(choice_ + 1, count - 1);
      break;
    case MenuKey::kAccept:
      if (!IsChoiceLocked(choice_)) {
        Choose();
      }
      break;
    case MenuKey::kBack:
      view_ = View::kList;
      break;
    default:
      break;
  }
}

void SaveSetsPage::Choose() {
  const View view = view_;
  const i32 choice = choice_;
  view_ = View::kList;
  const saves::SetInfo* target = Target();
  switch (view) {
    case View::kActions:
      if (!target) {
        Say("That save set is gone.", true);
        Refresh();
        return;
      }
      switch (choice) {
        case 0:  // Use for this start
          picked_ = target->id;
          open_ = false;
          return;
        case 1:  // Rename
          OpenKeyboard(Pending::kRename, "Rename the save set", target->name);
          return;
        case 2:  // Player name
          if (std::string why = model_.CheckPlayerNameChange(target->id); !why.empty()) {
            Say(std::move(why), true);
            return;
          }
          OpenPlayerKeyboard(Pending::kPlayerName, saves::PlayerNameOf(*target));
          return;
        case 3:  // Duplicate
          if (std::string why = model_.CheckCanAdd(); !why.empty()) {
            Say(std::move(why), true);
            return;
          }
          OpenKeyboard(Pending::kDuplicate, "Name the copy",
                       model_.UniqueName(std::format("{} copy", target->name)));
          return;
        case 4:  // Delete
          if (target->active || target->id == picked_) {
            Say("This save set is in use. Choose another set for this start first.", true);
            return;
          }
          OpenChoices(View::kConfirmDelete,
                      std::format("Delete '{}'? Its saves are removed.", target->name),
                      {"Keep", "Delete"}, 0);
          return;
        default:
          return;
      }
    case View::kConfirmDelete:
      if (choice == 1 && target) {
        const std::string name = target->name;
        if (auto deleted = model_.Delete(target_, picked_); !deleted) {
          Say(deleted.error().message, true);
        } else {
          Say(std::format("Deleted '{}'.", name), false);
        }
        Refresh();
      }
      return;
    case View::kImport:
      if (choice == 0) {
        if (std::string why = model_.CheckCanAdd(); !why.empty()) {
          Say(std::move(why), true);
          return;
        }
        OpenKeyboard(Pending::kImportNew, "Name the imported save set",
                     model_.UniqueName(model_.DefaultImportName()));
      } else if (choice == 1) {
        if (auto imported = model_.ImportActive(); !imported) {
          Say(imported.error().message, true);
        } else {
          Say(imported->message, imported->imported == 0);
        }
        Refresh();
      }
      return;
    case View::kUseImported:
      if (choice == 0 && !imported_.empty()) {
        picked_ = imported_;
        open_ = false;
      }
      return;
    case View::kList:
    case View::kKeyboard:
      return;
  }
}

void SaveSetsPage::PressKeyboard(MenuKey key) {
  if (!keyboard_) {
    view_ = View::kList;
    return;
  }
  keyboard_->Press(key);
  FinishKeyboard();
}

void SaveSetsPage::FinishKeyboard() {
  if (!keyboard_ || keyboard_->GetOutcome() == NameKeyboard::Outcome::kOpen) {
    return;
  }
  if (keyboard_->GetOutcome() == NameKeyboard::Outcome::kCanceled) {
    // B on the second step goes back to the first, with the text typed there.
    if (pending_ == Pending::kNewPlayer) {
      OpenKeyboard(Pending::kNew, "Name the new save set", set_name_);
    } else if (pending_ == Pending::kImportPlayer) {
      OpenKeyboard(Pending::kImportNew, "Name the imported save set", set_name_);
    } else {
      keyboard_.reset();
      view_ = pending_ == Pending::kImportNew ? View::kImport : View::kList;
      pending_ = Pending::kNone;
    }
    return;
  }
  if (IsSecondStep() || pending_ == Pending::kPlayerName) {
    FinishPlayerName();
    return;
  }
  const std::string name = saves::TrimName(keyboard_->GetText());
  const std::string except = pending_ == Pending::kRename ? target_ : std::string();
  if (std::string why = model_.CheckName(name, except); !why.empty()) {
    keyboard_->Refuse(std::move(why));
    return;
  }
  if (pending_ == Pending::kNew || pending_ == Pending::kImportNew) {
    // Nothing is made until the player name is in too. The default name is offered when there is
    // one. Else a new set is offered its own name when the player typed one that fits, or the
    // active set's player name; an import is offered the name the console's saves ran under so far.
    set_name_ = keyboard_->GetText();
    std::string player = model_.DefaultPlayerName();
    const bool has_default = !player.empty();
    if (!has_default) {
      player = saves::kDefaultPlayerName;
    }
    if (pending_ == Pending::kImportNew) {
      OpenPlayerKeyboard(Pending::kImportPlayer, std::move(player));
      return;
    }
    if (has_default) {
      // Offered as it is.
    } else if (name != offered_name_ && saves::CheckPlayerName(name).empty()) {
      player = name;
    } else {
      for (const saves::SetInfo& set : sets_) {
        player = set.active ? saves::PlayerNameOf(set) : player;
      }
    }
    OpenPlayerKeyboard(Pending::kNewPlayer, std::move(player));
    return;
  }
  const Pending pending = std::exchange(pending_, Pending::kNone);
  keyboard_.reset();
  view_ = View::kList;
  if (pending == Pending::kRename) {
    if (auto renamed = model_.Rename(target_, name); !renamed) {
      Say(renamed.error().message, true);
    } else {
      Say(std::format("Renamed to '{}'.", name), false);
    }
    Refresh(target_);
  } else if (pending == Pending::kDuplicate) {
    if (auto copy = model_.Duplicate(target_, name); !copy) {
      Say(copy.error().message, true);
      Refresh();
    } else {
      Say(std::format("Copied to '{}'.", name), false);
      Refresh(*copy);
    }
  }
}

void SaveSetsPage::FinishPlayerName() {
  const std::string player = saves::TrimName(keyboard_->GetText());
  if (std::string why = saves::CheckPlayerName(player); !why.empty()) {
    keyboard_->Refuse(std::move(why));
    return;
  }
  const Pending pending = std::exchange(pending_, Pending::kNone);
  keyboard_.reset();
  view_ = View::kList;
  const std::string name = saves::TrimName(set_name_);
  if (pending == Pending::kPlayerName) {
    if (auto set = model_.SetPlayerName(target_, player); !set) {
      Say(set.error().message, true);
    } else {
      Say(std::format("Player name set to '{}'.", player), false);
    }
    Refresh(target_);
  } else if (pending == Pending::kNewPlayer) {
    if (auto made = model_.Create(name, player); !made) {
      Say(made.error().message, true);
      Refresh();
    } else {
      Say(std::format("Created '{}'.", name), false);
      Refresh(*made);
    }
  } else if (pending == Pending::kImportPlayer) {
    if (auto imported = model_.ImportNew(name, player); !imported) {
      Say(imported.error().message, true);
      Refresh();
    } else if (imported->set_ids.empty()) {
      Say(imported->message, true);
      Refresh();
    } else {
      imported_ = imported->set_ids.front();
      Refresh(imported_);
      OpenChoices(View::kUseImported, std::format("{}\nUse it for this start?", imported->message),
                  {"Yes", "No"}, 0);
    }
  }
}

void RouteMenuKeys(SaveSetsPage* page, launch::LaunchMenuState& state,
                   std::span<const MenuKey> keys, f64 now) {
  for (const MenuKey key : keys) {
    if (page) {
      page->Press(key);
      state.Touch(now);
    } else {
      state.Press(key, now);
    }
  }
}

std::vector<std::string> WithoutSaveSetArguments(const std::vector<std::string>& original) {
  std::vector<std::string> args;
  for (size_t i = 0; i < original.size(); ++i) {
    const std::string& arg = original[i];
    if (arg.starts_with("--saves.active=")) {
      continue;
    }
    if (arg == "--saves.active") {
      if (i + 1 < original.size() && !original[i + 1].starts_with("--")) {
        ++i;
      }
      continue;
    }
    args.push_back(arg);
  }
  return args;
}

}  // namespace rex::app
