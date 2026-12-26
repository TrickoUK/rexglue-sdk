/**
 * @file        tests/unit/app/save_sets_page_test.cpp
 * @brief       The Game management page, its on-screen keyboard, and the launch menu's Save set
 *              row (SAVE-MANAGEMENT-PLAN.md section 8, menu state machines), driven by scripted
 *              keys over a fake store
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <format>
#include <string>
#include <vector>

#include <rex/hid/pad.h>
#include <rex/launch_menu.h>
#include <rex/string/text.h>

#include "app/save_sets_page.h"
#include "ui/menu_input.h"

namespace {

using rex::app::NameKeyboard;
using rex::app::SaveSetsPage;
using rex::launch::MenuKey;
using View = SaveSetsPage::View;

/** A store in memory: what the page asked for is recorded. */
class FakeModel final : public rex::app::ISaveSetsModel {
 public:
  FakeModel() {
    Add("main", "Main save", true);
    Add("b", "Test level save", false);
  }

  int details_asked = 0;
  std::string default_player;

  void Add(std::string id, std::string name, bool active) {
    rex::saves::SetInfo set;
    set.id = std::move(id);
    set.name = std::move(name);
    set.active = active;
    sets.push_back(set);
  }

  std::vector<rex::saves::SetInfo> List() override { return sets; }
  std::string CheckName(std::string_view name, std::string_view except_id) override {
    const std::string trimmed = rex::saves::TrimName(name);
    if (trimmed.empty()) {
      return "Enter a name.";
    }
    for (const auto& set : sets) {
      if (set.id != except_id && rex::string::utf8_equal_case(set.name, trimmed)) {
        return "taken";
      }
    }
    return {};
  }
  std::string UniqueName(std::string_view base) override {
    std::string name(base);
    for (int n = 2; !CheckName(name, {}).empty(); ++n) {
      name = std::format("{} ({})", base, n);
    }
    return name;
  }
  std::string CheckCanAdd() override { return sets.size() >= limit ? "limit" : ""; }
  std::string CheckPlayerNameChange(std::string_view id) override {
    for (const auto& set : sets) {
      if (set.id == id) {
        return rex::saves::PlayerNameRefusal(set, editable);
      }
    }
    return "gone";
  }
  std::string DefaultPlayerName() override { return default_player; }
  std::string Details(std::string_view id) override {
    ++details_asked;
    return std::format("details {}", id);
  }
  rex::Result<std::string> Create(std::string_view name, std::string_view player) override {
    calls.push_back(std::format("create {}", name));
    players.emplace_back(player);
    Add(std::format("n{}", sets.size()), std::string(name), false);
    return sets.back().id;
  }
  rex::Result<std::string> Duplicate(std::string_view id, std::string_view name) override {
    calls.push_back(std::format("duplicate {} {}", id, name));
    Add(std::format("d{}", sets.size()), std::string(name), false);
    return sets.back().id;
  }
  rex::Result<void> Rename(std::string_view id, std::string_view name) override {
    calls.push_back(std::format("rename {} {}", id, name));
    for (auto& set : sets) {
      if (set.id == id) {
        set.name = std::string(name);
      }
    }
    return rex::Ok();
  }
  rex::Result<void> SetPlayerName(std::string_view id, std::string_view player) override {
    calls.push_back(std::format("player {} {}", id, player));
    for (auto& set : sets) {
      if (set.id == id) {
        set.player_name = std::string(player);
      }
    }
    return rex::Ok();
  }
  rex::Result<void> Delete(std::string_view id, std::string_view picked) override {
    calls.push_back(std::format("delete {} picked {}", id, picked));
    std::erase_if(sets, [&](const auto& set) { return set.id == id; });
    return rex::Ok();
  }
  rex::app::SaveSetsImport Waiting() override { return waiting; }
  std::string DefaultImportName() override { return "Xbox save 18 Dec 2026"; }
  rex::Result<rex::saves::ImportIntoSetsResult> ImportNew(std::string_view name,
                                                          std::string_view player) override {
    calls.push_back(std::format("import new {}", name));
    players.emplace_back(player);
    Add("imp", std::string(name), false);
    rex::saves::ImportIntoSetsResult result;
    result.set_ids = {"imp"};
    result.imported = 1;
    result.message = "1 save imported.";
    return result;
  }
  rex::Result<rex::saves::ImportIntoSetsResult> ImportActive() override {
    calls.push_back("import active");
    rex::saves::ImportIntoSetsResult result;
    result.imported = 1;
    result.message = "1 save imported into 'Main save'.";
    return result;
  }

  std::vector<rex::saves::SetInfo> sets;
  std::vector<std::string> calls;
  std::vector<std::string> players; /**< The player name of each set made. */
  bool editable = false;            /**< The title's saves.player_name_editable. */
  size_t limit = 20;
  rex::app::SaveSetsImport waiting;
};

void PressAll(SaveSetsPage& page, std::initializer_list<MenuKey> keys) {
  for (const MenuKey key : keys) {
    page.Press(key);
  }
}

// Moves the keyboard's focus to a character key by the d-pad, as a player would, and types it.
void TypeByPad(NameKeyboard& keyboard, rex::u32 row, rex::u32 key) {
  while (keyboard.GetFocusRow() != row) {
    keyboard.Press(MenuKey::kUp);
  }
  while (keyboard.GetFocusKey() != key) {
    keyboard.Press(MenuKey::kRight);
  }
  keyboard.Press(MenuKey::kAccept);
}

}  // namespace

// ---- keyboard ----

REX_TEST_CASE("save sets keyboard: opens on Done, so a default name is one press",
              "[app][savesets]") {
  NameKeyboard keyboard("Name", "New save");
  CHECK(keyboard.GetFocusRow() == NameKeyboard::kRows - 1);
  CHECK(keyboard.GetAction(keyboard.GetFocusRow(), keyboard.GetFocusKey()) ==
        NameKeyboard::Action::kDone);
  keyboard.Press(MenuKey::kAccept);
  CHECK(keyboard.GetOutcome() == NameKeyboard::Outcome::kDone);
  CHECK(keyboard.GetText() == "New save");
}

REX_TEST_CASE("save sets keyboard: typing, capitals at word starts, shift, symbols, space",
              "[app][savesets]") {
  NameKeyboard keyboard("Name", "");
  TypeByPad(keyboard, 1, 9);           // T: a capital at the start
  TypeByPad(keyboard, 0, 4);           // e
  keyboard.Press(MenuKey::kDefaults);  // Y: space
  TypeByPad(keyboard, 1, 1);           // L: a capital after a space
  TypeByPad(keyboard, 2, 6);           // 0
  CHECK(keyboard.GetText() == "Te L0");
  keyboard.Press(MenuKey::kLeftTrigger);  // LT: shift stays on
  TypeByPad(keyboard, 0, 0);
  TypeByPad(keyboard, 0, 1);
  CHECK(keyboard.GetText() == "Te L0AB");
  keyboard.Press(MenuKey::kLeftTrigger);
  TypeByPad(keyboard, 0, 2);
  CHECK(keyboard.GetText() == "Te L0ABc");
  keyboard.Press(MenuKey::kRightTrigger);  // RT: symbols
  CHECK(keyboard.IsSymbols());
  CHECK(keyboard.GetLabel(0, 0) == "(");
  TypeByPad(keyboard, 0, 0);
  CHECK(keyboard.GetText() == "Te L0ABc(");
  keyboard.Press(MenuKey::kRightTrigger);
  CHECK(keyboard.GetLabel(0, 0) == "a");
}

REX_TEST_CASE("save sets keyboard: cursor, backspace at the start, the length limit",
              "[app][savesets]") {
  NameKeyboard keyboard("Name", "abc", 5);
  keyboard.Press(MenuKey::kLeftShoulder);
  keyboard.Press(MenuKey::kLeftShoulder);
  CHECK(keyboard.GetCursor() == 1);
  keyboard.Press(MenuKey::kX);
  CHECK(keyboard.GetText() == "bc");
  CHECK(keyboard.GetCursor() == 0);
  keyboard.Press(MenuKey::kX);  // nothing before the cursor
  CHECK(keyboard.GetText() == "bc");
  keyboard.Type("XYZ!");  // at the cursor, up to the limit of 5
  CHECK(keyboard.GetText() == "XYZbc");
  CHECK_FALSE(keyboard.GetError().empty());
  keyboard.Press(MenuKey::kRightShoulder);
  keyboard.Press(MenuKey::kRightShoulder);
  keyboard.Press(MenuKey::kRightShoulder);
  CHECK(keyboard.GetCursor() == 5);
  // Typed text keeps printable ASCII only.
  NameKeyboard typed("Name", "");
  typed.Type("a\tb\x01");
  CHECK(typed.GetText() == "ab");
  // Backspace removes a whole character of a name read from set.toml.
  NameKeyboard utf8("Name", "S\xC3\xA9");
  utf8.Backspace();
  CHECK(utf8.GetText() == "S");
}

REX_TEST_CASE("save sets keyboard: B cancels, Start is done, Refuse opens it again",
              "[app][savesets]") {
  NameKeyboard keyboard("Name", "x");
  keyboard.Press(MenuKey::kStart);
  CHECK(keyboard.GetOutcome() == NameKeyboard::Outcome::kDone);
  keyboard.Refuse("taken");
  CHECK(keyboard.GetOutcome() == NameKeyboard::Outcome::kOpen);
  CHECK(keyboard.GetError() == "taken");
  keyboard.Press(MenuKey::kBack);
  CHECK(keyboard.GetOutcome() == NameKeyboard::Outcome::kCanceled);
}

REX_TEST_CASE("save sets keyboard: the wide row moves by its keys and wraps", "[app][savesets]") {
  NameKeyboard keyboard("Name", "");
  keyboard.Press(MenuKey::kRight);
  CHECK(keyboard.GetFocusKey() == 0);  // from Done round to Shift
  keyboard.Press(MenuKey::kUp);
  CHECK(keyboard.GetFocusRow() == 3);
  CHECK(keyboard.GetFocusKey() == 0);
  keyboard.Press(MenuKey::kDown);
  keyboard.Press(MenuKey::kLeft);
  CHECK(keyboard.GetAction(keyboard.GetFocusRow(), keyboard.GetFocusKey()) ==
        NameKeyboard::Action::kDone);
}

// ---- page ----

REX_TEST_CASE("save sets page: New makes a set from a typed name; a taken name is refused",
              "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "main");
  CHECK(page.GetFocus() == 0);
  PressAll(page, {MenuKey::kDown, MenuKey::kDown});
  REQUIRE(page.IsNewFocused());
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK(page.GetKeyboard()->GetText() == "New save");
  // Done on a taken name stays open and says why.
  while (page.GetKeyboard()->GetLength() > 0) {
    page.Press(MenuKey::kX);
  }
  page.Type("main save");
  page.Press(MenuKey::kStart);
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK(page.GetKeyboard()->GetError() == "taken");
  page.Press(MenuKey::kX);
  page.Press(MenuKey::kStart);
  REQUIRE(page.GetView() == View::kKeyboard);  // then the player name
  page.Press(MenuKey::kStart);
  CHECK(page.GetView() == View::kList);
  CHECK(model.calls == std::vector<std::string>{"create main sav"});
  CHECK(model.players == std::vector<std::string>{"main sav"});
  CHECK(page.GetSets()[static_cast<size_t>(page.GetFocus())].name == "main sav");
  CHECK(page.IsOpen());
}

REX_TEST_CASE("save sets page: an empty name is refused; cancel does nothing", "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "main");
  PressAll(page, {MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept});
  while (page.GetKeyboard()->GetLength() > 0) {
    page.Press(MenuKey::kX);
  }
  page.Press(MenuKey::kStart);
  CHECK(page.GetKeyboard()->GetError() == "Enter a name.");
  page.Press(MenuKey::kBack);
  CHECK(page.GetView() == View::kList);
  CHECK(model.calls.empty());
}

REX_TEST_CASE("save sets page: the action list renames, duplicates and picks a set",
              "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "main");
  page.Press(MenuKey::kDown);  // Test level save
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetView() == View::kActions);
  CHECK(page.GetChoices().size() == 6);
  PressAll(page, {MenuKey::kDown, MenuKey::kAccept});  // Rename
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK(page.GetKeyboard()->GetText() == "Test level save");
  page.Type(" 2");
  page.Press(MenuKey::kStart);
  CHECK(model.calls.back() == "rename b Test level save 2");

  PressAll(page, {MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown, MenuKey::kDown,
                  MenuKey::kAccept});
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK(page.GetKeyboard()->GetText() == "Test level save 2 copy");
  page.Press(MenuKey::kAccept);  // Done is focused
  CHECK(model.calls.back() == "duplicate b Test level save 2 copy");

  // Use for this start closes the page with that set picked; nothing is switched.
  page.Press(MenuKey::kAccept);
  page.Press(MenuKey::kAccept);
  CHECK_FALSE(page.IsOpen());
  CHECK(page.GetPicked() != "main");
  CHECK(model.calls.size() == 2);
}

REX_TEST_CASE("save sets page: delete asks first with Keep focused, and refuses sets in use",
              "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "b");
  // The set picked for this start, which the page opens on.
  REQUIRE(page.GetFocus() == 1);
  page.Press(MenuKey::kAccept);
  PressAll(page, {MenuKey::kDown, MenuKey::kDown, MenuKey::kDown, MenuKey::kDown,
                  MenuKey::kAccept});
  CHECK(page.GetView() == View::kList);
  CHECK(page.IsStatusError());
  // The active set.
  PressAll(page, {MenuKey::kUp, MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown, MenuKey::kDown,
                  MenuKey::kDown, MenuKey::kAccept});
  CHECK(page.GetView() == View::kList);
  CHECK(model.calls.empty());

  model.Add("c", "Spare", false);
  SaveSetsPage other(model, "main");
  PressAll(other, {MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept});
  PressAll(other, {MenuKey::kDown, MenuKey::kDown, MenuKey::kDown, MenuKey::kDown,
                   MenuKey::kAccept});
  REQUIRE(other.GetView() == View::kConfirmDelete);
  CHECK(other.GetChoiceFocus() == 0);
  CHECK(other.GetChoices()[0] == "Keep");
  other.Press(MenuKey::kAccept);  // Keep
  CHECK(other.GetView() == View::kList);
  CHECK(model.calls.empty());
  PressAll(other, {MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown, MenuKey::kDown,
                   MenuKey::kDown, MenuKey::kAccept});
  REQUIRE(other.GetView() == View::kConfirmDelete);
  PressAll(other, {MenuKey::kRight, MenuKey::kAccept});
  CHECK(model.calls == std::vector<std::string>{"delete c picked main"});
  CHECK(other.GetSets().size() == 2);
}

REX_TEST_CASE("save sets page: New and Duplicate say so at the limit", "[app][savesets]") {
  FakeModel model;
  model.limit = 2;
  SaveSetsPage page(model, "main");
  PressAll(page, {MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept});
  CHECK(page.GetView() == View::kList);
  CHECK(page.GetStatus() == "limit");
  PressAll(page, {MenuKey::kUp, MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown, MenuKey::kDown,
                  MenuKey::kAccept});
  CHECK(page.GetView() == View::kList);
  CHECK(page.GetStatus() == "limit");
  CHECK(model.calls.empty());
}

REX_TEST_CASE("save sets page: import into a new named set, then use it for this start",
              "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "main");
  PressAll(page, {MenuKey::kDown, MenuKey::kDown, MenuKey::kDown});
  REQUIRE(page.IsImportFocused());
  page.Press(MenuKey::kAccept);
  CHECK(page.GetView() == View::kList);  // nothing waits
  CHECK(page.IsStatusError());

  model.waiting.lines = {"Made-up save   SLOT1   10 KB"};
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetView() == View::kImport);
  CHECK(page.GetChoiceFocus() == 0);  // a new set by default
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK(page.GetKeyboard()->GetText() == "Xbox save 18 Dec 2026");
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK(page.GetKeyboard()->GetText() == "User");
  CHECK(model.calls.empty());  // nothing is imported until both are in
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetView() == View::kUseImported);
  CHECK(model.calls == std::vector<std::string>{"import new Xbox save 18 Dec 2026"});
  page.Press(MenuKey::kAccept);  // Yes
  CHECK_FALSE(page.IsOpen());
  CHECK(page.GetPicked() == "imp");
}

REX_TEST_CASE("save sets page: import into the active set, and B leaves the page",
              "[app][savesets]") {
  FakeModel model;
  model.waiting.lines = {"one"};
  SaveSetsPage page(model, "main");
  PressAll(page, {MenuKey::kDown, MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept});
  PressAll(page, {MenuKey::kDown, MenuKey::kAccept});
  CHECK(model.calls == std::vector<std::string>{"import active"});
  CHECK(page.GetView() == View::kList);
  CHECK(page.IsOpen());
  page.Press(MenuKey::kBack);
  CHECK_FALSE(page.IsOpen());
  CHECK(page.GetPicked() == "main");
}

REX_TEST_CASE("save sets page: no import when the title ID cannot be read", "[app][savesets]") {
  FakeModel model;
  model.waiting.unavailable = "no title ID";
  SaveSetsPage page(model, "main");
  PressAll(page, {MenuKey::kDown, MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept});
  CHECK(page.GetView() == View::kList);
  CHECK(page.GetStatus() == "no title ID");
}

// ---- player names (PLAYER-NAME-PLAN.md) ----

namespace {

// Opens the keyboard for a new set and types a name over the one offered.
void TypeNewSetName(SaveSetsPage& page, std::string_view name) {
  while (!page.IsNewFocused()) {
    page.Press(MenuKey::kDown);
  }
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetView() == View::kKeyboard);
  while (page.GetKeyboard()->GetLength() > 0) {
    page.Press(MenuKey::kX);
  }
  page.Type(name);
}

void ClearKeyboard(SaveSetsPage& page) {
  REQUIRE(page.GetView() == View::kKeyboard);
  while (page.GetKeyboard()->GetLength() > 0) {
    page.Press(MenuKey::kX);
  }
}

}  // namespace

REX_TEST_CASE("save sets page: a new set's player name is offered from its name, or the active set",
              "[app][savesets]") {
  FakeModel model;
  model.sets[0].player_name = "Active Tag";
  SaveSetsPage page(model, "main");
  TypeNewSetName(page, "Max 2");
  page.Press(MenuKey::kStart);
  REQUIRE(page.IsSecondStep());
  CHECK(page.GetKeyboard()->GetTitle() == "Player name shown in the game");
  CHECK(page.GetKeyboard()->GetHint().empty());
  CHECK(page.GetKeyboard()->GetMaxLength() == 15);
  CHECK(page.GetKeyboard()->GetText() == "Max 2");

  // A set name that does not fit: too long, then with a symbol.
  for (const std::string_view name : {"A name much too long", "Max_3"}) {
    CAPTURE(name);
    page.Press(MenuKey::kBack);
    ClearKeyboard(page);
    page.Type(name);
    page.Press(MenuKey::kStart);
    CHECK(page.GetKeyboard()->GetText() == "Active Tag");
  }
  CHECK(model.calls.empty());
}

REX_TEST_CASE("save sets page: an offered set name is not offered as the player name",
              "[app][savesets]") {
  FakeModel model;
  model.sets[0].player_name = "Active Tag";
  SaveSetsPage page(model, "main");
  while (!page.IsNewFocused()) {
    page.Press(MenuKey::kDown);
  }
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetKeyboard()->GetText() == "New save");  // itself a valid player name
  page.Press(MenuKey::kStart);
  CHECK(page.GetKeyboard()->GetText() == "Active Tag");
  // Still so after going back; a name typed over it is offered.
  PressAll(page, {MenuKey::kBack, MenuKey::kStart});
  CHECK(page.GetKeyboard()->GetText() == "Active Tag");
  page.Press(MenuKey::kBack);
  ClearKeyboard(page);
  page.Type("New save 7");
  page.Press(MenuKey::kStart);
  CHECK(page.GetKeyboard()->GetText() == "New save 7");
}

REX_TEST_CASE("save sets page: B on the player name goes back to the set's name, text kept",
              "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "main");
  TypeNewSetName(page, "Mine");
  page.Press(MenuKey::kStart);
  REQUIRE(page.IsSecondStep());
  page.Press(MenuKey::kBack);
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK_FALSE(page.IsSecondStep());
  CHECK(page.GetKeyboard()->GetTitle() == "Name the new save set");
  CHECK(page.GetKeyboard()->GetText() == "Mine");  // not a fresh default
  CHECK(page.GetKeyboard()->GetMaxLength() == rex::saves::kMaxNameLength);
  page.Press(MenuKey::kBack);
  CHECK(page.GetView() == View::kList);
  CHECK(model.calls.empty());
}

REX_TEST_CASE("save sets page: a player name is checked by its own rules, not the sets'",
              "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "main");
  TypeNewSetName(page, "Mine");
  page.Press(MenuKey::kStart);
  ClearKeyboard(page);
  page.Press(MenuKey::kStart);
  CHECK(page.GetKeyboard()->GetError() == "Enter a name.");
  page.Type("a_b");
  page.Press(MenuKey::kStart);
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK_FALSE(page.GetKeyboard()->GetError().empty());
  ClearKeyboard(page);
  page.Type("1234567890123456");  // the 16th is not taken
  CHECK(page.GetKeyboard()->GetText() == "123456789012345");
  ClearKeyboard(page);
  page.Type("Main save");  // a set's name, which a player name may repeat
  page.Press(MenuKey::kStart);
  CHECK(page.GetView() == View::kList);
  CHECK(model.calls == std::vector<std::string>{"create Mine"});
  CHECK(model.players == std::vector<std::string>{"Main save"});
}

REX_TEST_CASE("save sets page: the keys of one frame carry over from one step to the other",
              "[app][savesets]") {
  FakeModel model;
  model.sets[0].player_name = "Active Tag";
  rex::launch::LaunchMenuState state({}, 10, 0.0);
  SaveSetsPage page(model, "main");
  // Down to New, open it, take both offered names.
  const std::vector<MenuKey> keys{MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept,
                                  MenuKey::kStart, MenuKey::kStart};
  rex::app::RouteMenuKeys(&page, state, keys, 1.0);
  CHECK(page.GetView() == View::kList);
  CHECK(model.calls == std::vector<std::string>{"create New save"});
  CHECK(model.players == std::vector<std::string>{"Active Tag"});  // the set name was not changed
  // Forward, back and forward again in one frame.
  while (!page.IsNewFocused()) {
    page.Press(MenuKey::kDown);
  }
  const std::vector<MenuKey> again{MenuKey::kAccept, MenuKey::kStart, MenuKey::kBack, MenuKey::kX,
                                   MenuKey::kStart};
  rex::app::RouteMenuKeys(&page, state, again, 2.0);
  REQUIRE(page.IsSecondStep());
  CHECK(model.calls.size() == 1);
}

REX_TEST_CASE("save sets page: an import asks for the player name, User offered with a hint",
              "[app][savesets]") {
  FakeModel model;
  model.sets[0].player_name = "Active Tag";
  model.waiting.lines = {"one"};
  SaveSetsPage page(model, "main");
  PressAll(page, {MenuKey::kDown, MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept});
  PressAll(page, {MenuKey::kAccept, MenuKey::kStart});
  REQUIRE(page.IsSecondStep());
  CHECK(page.GetKeyboard()->GetText() == "User");
  CHECK(page.GetKeyboard()->GetHint() == "If you can, use the gamertag this save was made with.");
  page.Press(MenuKey::kBack);
  CHECK(page.GetKeyboard()->GetText() == "Xbox save 18 Dec 2026");
  CHECK(page.GetKeyboard()->GetHint().empty());
  page.Press(MenuKey::kBack);
  CHECK(page.GetView() == View::kImport);
  CHECK(model.calls.empty());
  PressAll(page, {MenuKey::kAccept, MenuKey::kStart});
  ClearKeyboard(page);
  page.Type("Old Tag");
  page.Press(MenuKey::kStart);
  CHECK(model.players == std::vector<std::string>{"Old Tag"});
  CHECK(page.GetView() == View::kUseImported);
}

REX_TEST_CASE("save sets page: the default player name is offered for new sets and imports",
              "[app][savesets]") {
  FakeModel model;
  model.sets[0].player_name = "Active Tag";
  model.default_player = "Night Rider";
  model.waiting.lines = {"one"};
  SaveSetsPage page(model, "main");
  TypeNewSetName(page, "New Game Plus");  // fits as a player name, but is not offered as one
  page.Press(MenuKey::kStart);
  REQUIRE(page.IsSecondStep());
  CHECK(page.GetKeyboard()->GetText() == "Night Rider");
  page.Press(MenuKey::kStart);
  CHECK(model.players == std::vector<std::string>{"Night Rider"});

  while (!page.IsImportFocused()) {
    page.Press(MenuKey::kDown);
  }
  PressAll(page, {MenuKey::kAccept, MenuKey::kAccept, MenuKey::kStart});
  REQUIRE(page.IsSecondStep());
  CHECK(page.GetKeyboard()->GetText() == "Night Rider");
  CHECK(page.GetKeyboard()->GetHint() == "If you can, use the gamertag this save was made with.");
}

REX_TEST_CASE("save sets page: Player name changes a set not played, and is greyed once it is",
              "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "b");
  PressAll(page, {MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown});
  REQUIRE(page.GetChoices()[2] == "Player name");
  CHECK_FALSE(page.IsChoiceLocked(2));
  CHECK(page.GetChoiceNote().empty());
  page.Press(MenuKey::kAccept);
  REQUIRE(page.GetView() == View::kKeyboard);
  CHECK_FALSE(page.IsSecondStep());
  CHECK(page.GetKeyboard()->GetText() == "User");
  CHECK(page.GetKeyboard()->GetMaxLength() == 15);
  page.Type(" 2");
  page.Press(MenuKey::kStart);
  CHECK(model.calls == std::vector<std::string>{"player b User 2"});
  CHECK(page.GetDetails() == "details b");
  // B leaves without a change.
  PressAll(page, {MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept,
                  MenuKey::kBack});
  CHECK(page.GetView() == View::kList);
  CHECK(model.calls.size() == 1);

  model.sets[1].played = true;
  SaveSetsPage locked(model, "b");
  PressAll(locked, {MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown});
  CHECK(locked.IsChoiceLocked(2));
  CHECK_FALSE(locked.IsChoiceLocked(1));
  CHECK(locked.GetChoiceNote() == rex::saves::kPlayerNameLocked);
  locked.Press(MenuKey::kAccept);
  CHECK(locked.GetView() == View::kActions);  // nothing happens
  CHECK(model.calls.size() == 1);
  locked.Press(MenuKey::kBack);
  CHECK(locked.GetView() == View::kList);

  model.editable = true;  // the title was tested with a changed name
  SaveSetsPage tested(model, "b");
  PressAll(tested, {MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown});
  CHECK_FALSE(tested.IsChoiceLocked(2));
  tested.Press(MenuKey::kAccept);
  CHECK(tested.GetView() == View::kKeyboard);

  model.sets[1].metadata_damaged = true;
  SaveSetsPage damaged(model, "b");
  PressAll(damaged, {MenuKey::kAccept, MenuKey::kDown, MenuKey::kDown, MenuKey::kAccept});
  CHECK(damaged.GetView() == View::kList);
  CHECK(damaged.IsStatusError());
  CHECK(damaged.GetStatus() == rex::saves::kPlayerNameDamaged);
}

// ---- the main menu's row ----

REX_TEST_CASE("save sets row: left/right picks a set, B undoes it, A asks for the page",
              "[app][savesets]") {
  rex::launch::LaunchRow row;
  row.id = "save_set";
  row.label = "Save set";
  row.labels = {"Main save", "Test level save"};
  row.notes = {"active", ""};
  row.current = 0;
  row.base = 0;
  row.page = "game_management";
  rex::launch::LaunchMenuState state({row}, 10, 0.0);
  state.Press(MenuKey::kUp, 0.1);
  REQUIRE(state.GetFocus() == 0);
  state.Press(MenuKey::kRight, 0.2);
  CHECK(state.GetValue(0) == 1);
  CHECK(state.IsChanged(0));
  state.Press(MenuKey::kBack, 0.3);
  CHECK(state.GetValue(0) == 0);
  CHECK_FALSE(state.TakePageRequest());
  state.Press(MenuKey::kAccept, 0.4);
  CHECK(state.GetValue(0) == 0);  // A opens the page, it does not step the value
  CHECK(state.TakePageRequest() == std::optional<size_t>(0));
  CHECK_FALSE(state.TakePageRequest());
  CHECK(state.IsOpen());

  // The page made a set and picked it: the row is replaced, its pick shown as a change.
  row.labels = {"Main save", "Test level save", "New save"};
  row.notes = {"active", "", ""};
  state.ReplaceRow(0, row, 2);
  CHECK(state.GetValue(0) == 2);
  CHECK(state.IsChanged(0));
  state.Press(MenuKey::kBack, 0.5);
  CHECK(state.GetValue(0) == 0);
}

REX_TEST_CASE("save sets row: input on the page stops the countdown", "[app][savesets]") {
  rex::launch::LaunchMenuState state({}, 10, 0.0);
  REQUIRE(state.GetSecondsLeft(1.0));
  state.Touch(2.0);  // what the launch run does for every key on the page
  CHECK_FALSE(state.GetSecondsLeft(3.0));
  state.Tick(20.0);
  CHECK(state.IsOpen());
}

REX_TEST_CASE("save sets row: the keyboard's pad keys and the trigger edges", "[app][savesets]") {
  using namespace rex::hid;
  rex::ui::MenuExtraKeys keys;
  rex::ui::MenuPads pads;
  pads.left_trigger = 255;  // held as the reader starts: no press
  CHECK(keys.Read(pads, 0).empty());
  pads.left_trigger = 0;
  CHECK(keys.Read(pads, 0).empty());
  pads.left_trigger = 200;
  CHECK(keys.Read(pads, 0) == std::vector<MenuKey>{MenuKey::kLeftTrigger});
  pads.left_trigger = 100;  // not let go far enough
  CHECK(keys.Read(pads, 0).empty());
  pads.left_trigger = 200;
  CHECK(keys.Read(pads, 0).empty());
  pads.right_trigger = 255;
  CHECK(keys.Read(pads, kPadX | kPadLeftShoulder) ==
        std::vector<MenuKey>{MenuKey::kX, MenuKey::kLeftShoulder, MenuKey::kRightTrigger});
  // The launch menu's own reader still gives no key for X: it only stops the countdown.
  rex::launch::PadKeyReader reader;
  bool other = false;
  CHECK(reader.Sample(0, 0, 0, 0.0, &other).empty());
  CHECK(reader.Sample(kPadX, 0, 0, 0.1, &other).empty());
  CHECK(other);
}

REX_TEST_CASE("save sets page: a set's details are worked out once per focus", "[app][savesets]") {
  FakeModel model;
  SaveSetsPage page(model, "main");
  CHECK(page.GetDetails() == "details main");
  CHECK(page.GetDetails() == "details main");  // every frame asks
  CHECK(model.details_asked == 1);
  page.Press(MenuKey::kDown);
  CHECK(page.GetDetails() == "details b");
  CHECK(model.details_asked == 2);
  page.Press(MenuKey::kUp);
  CHECK(page.GetDetails() == "details main");
  CHECK(model.details_asked == 3);
  // A change of the list (a rename here) works them out again.
  PressAll(page, {MenuKey::kAccept, MenuKey::kDown, MenuKey::kAccept, MenuKey::kDefaults,
                  MenuKey::kStart});
  REQUIRE(page.GetView() == View::kList);
  (void)page.GetDetails();
  CHECK(model.details_asked == 4);
}

REX_TEST_CASE("save sets row: a key that closes the page is not the main menu's too",
              "[app][savesets]") {
  rex::launch::LaunchRow row;
  row.id = "frame_rate";
  row.label = "Frame rate";
  row.labels = {"30 fps", "60 fps"};
  row.current = 0;
  row.base = 0;
  rex::launch::LaunchMenuState state({row}, 10, 0.0);
  state.Press(MenuKey::kUp, 0.1);
  state.Press(MenuKey::kRight, 0.2);
  REQUIRE(state.IsChanged(0));
  FakeModel model;
  SaveSetsPage page(model, "main");
  const std::vector<MenuKey> esc{MenuKey::kBack};
  rex::app::RouteMenuKeys(&page, state, esc, 1.0);  // Esc on the page's list closes it
  CHECK_FALSE(page.IsOpen());
  CHECK(state.IsChanged(0));  // the main menu did not take it as "undo"
  CHECK(state.IsOpen());
  CHECK_FALSE(state.GetSecondsLeft(2.0));             // keys on the page stop the countdown
  rex::app::RouteMenuKeys(nullptr, state, esc, 3.0);  // the next Esc is the main menu's
  CHECK_FALSE(state.IsChanged(0));
}

REX_TEST_CASE("save sets row: a restart does not switch again", "[app][savesets]") {
  const std::vector<std::string> args{"game",       "--saves.active=b", "--x=1", "--saves.active",
                                      "Test level", "--saves.active",   "--y"};
  CHECK(rex::app::WithoutSaveSetArguments(args) ==
        std::vector<std::string>{"game", "--x=1", "--y"});
}
