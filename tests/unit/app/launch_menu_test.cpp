/**
 * @file        tests/unit/app/launch_menu_test.cpp
 * @brief       The launch menu: user settings file, option model, state, pad keys, saving
 *              (LAUNCH-MENU-PLAN.md section 8)
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <format>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <rex/hid/pad.h>
#include <rex/launch_menu.h>
#include <rex/path_settings.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include "base/app_harness.h"
#include "temp_folder.h"

namespace {

using rex::SettingLayer;
using rex::launch::LaunchChoice;
using rex::launch::LaunchMenuState;
using rex::launch::LaunchOption;
using rex::launch::LaunchRow;
using rex::launch::MenuKey;
using rex::test::HarnessApp;
using rex::test::RunInInit;

class VideoOwner final : public rex::SettingOwner {
 public:
  VideoOwner() : SettingOwner("lmvideo") {}
  REX_SETTING(std::string, scale, "1", "Scale");
  REX_SETTING(rex::i32, height, 0, "Height");
  REX_SETTING(rex::i32, cap, 0, "Cap", rex::Range{0, 240});
  REX_SETTING(bool, fps60, false, "60 fps");
  REX_SETTING(bool, vsync, true, "Vsync", rex::kRequiresRestart);
  REX_SETTING(rex::i32, other, 7, "Not a menu setting");
};

std::string ReadText(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

void WriteText(const std::filesystem::path& file, std::string_view text) {
  std::filesystem::create_directories(file.parent_path());
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out << text;
}

bool Contains(const std::string& text, std::string_view part) {
  return text.find(part) != std::string::npos;
}

LaunchOption ScaleOption() {
  return {.id = "resolution_scale",
          .label = "Resolution",
          .group = "Display",
          .order = 100,
          .help = "Internal resolution",
          .choices = {{.label = "1x", .values = {{"lmvideo.scale", "1"}, {"lmvideo.height", "0"}}},
                      {.label = "1.5x",
                       .values = {{"lmvideo.scale", "1.5"}, {"lmvideo.height", "0"}},
                       .note = "not checked on this game"},
                      {.label = "2x", .values = {{"lmvideo.scale", "2"}, {"lmvideo.height", "0"}}}}};
}

LaunchOption CapOption(rex::i32 priority = 0) {
  return {.id = "frame_rate",
          .label = "Frame cap",
          .group = "Performance",
          .order = 200,
          .priority = priority,
          .choices = {{.label = "Off", .values = {{"lmvideo.cap", "0"}}},
                      {.label = "30", .values = {{"lmvideo.cap", "30"}}},
                      {.label = "60", .values = {{"lmvideo.cap", "60"}}}}};
}

LaunchOption FpsOption() {
  return {.id = "frame_rate",
          .label = "Frame rate",
          .group = "Performance",
          .order = 200,
          .priority = 10,
          .choices = {{.label = "30 fps", .values = {{"lmvideo.fps60", "false"}}},
                      {.label = "60 fps", .values = {{"lmvideo.fps60", "true"}}}}};
}

/** A fake lookup over a map, with per-setting lock reasons. */
struct FakeSettings {
  std::map<std::string, std::string> values;
  std::map<std::string, std::string> locks;

  rex::launch::SettingLookup Lookup() {
    return {.text = [this](std::string_view name) -> std::optional<std::string> {
              auto it = values.find(std::string(name));
              if (it == values.end()) {
                return std::nullopt;
              }
              return it->second;
            },
            .lock = [this](std::string_view name) -> std::string {
              auto it = locks.find(std::string(name));
              return it == locks.end() ? std::string() : it->second;
            },
            .restart = [](std::string_view name) { return name == "lmvideo.vsync"; }};
  }
};

std::vector<LaunchRow> ThreeRows() {
  FakeSettings fake;
  fake.values = {{"lmvideo.scale", "1"}, {"lmvideo.height", "0"}, {"lmvideo.cap", "30"}};
  std::vector<LaunchRow> rows;
  rows.push_back(rex::launch::EvaluateRow(ScaleOption(), fake.Lookup(), {}));
  rows.push_back(rex::launch::EvaluateRow(CapOption(), fake.Lookup(), {}));
  LaunchOption locked = CapOption();
  locked.id = "locked";
  fake.locks["lmvideo.cap"] = "set on the command line";
  rows.push_back(rex::launch::EvaluateRow(locked, fake.Lookup(), {}));
  return rows;
}

}  // namespace

// ---- option model ----

REX_TEST_CASE("launch menu: a row shows the choice whose values all match", "[app][launch_menu]") {
  FakeSettings fake;
  fake.values = {{"lmvideo.scale", "1.5"}, {"lmvideo.height", "0"}};
  const LaunchRow row = rex::launch::EvaluateRow(ScaleOption(), fake.Lookup(), {});
  CHECK(row.current == 1);
  CHECK(row.custom.empty());
  CHECK(row.locked.empty());
  CHECK(row.notes[1] == "not checked on this game");
  // One setting of a multi-setting choice differs: no choice matches.
  fake.values["lmvideo.height"] = "1080";
  const LaunchRow custom = rex::launch::EvaluateRow(ScaleOption(), fake.Lookup(), {});
  CHECK(custom.current == -1);
  CHECK(custom.custom == "Custom (1.5, 1080)");
}

REX_TEST_CASE("launch menu: the default choice comes from the values before the player's file",
              "[app][launch_menu]") {
  FakeSettings fake;
  fake.values = {{"lmvideo.cap", "60"}};
  const LaunchRow row =
      rex::launch::EvaluateRow(CapOption(), fake.Lookup(), {{"lmvideo.cap", "30"}});
  CHECK(row.current == 2);
  CHECK(row.base == 1);
  const LaunchRow no_base = rex::launch::EvaluateRow(CapOption(), fake.Lookup(), {});
  CHECK(no_base.base == 2);
}

REX_TEST_CASE("launch menu: a row is locked by its settings' lock or its own reason",
              "[app][launch_menu]") {
  FakeSettings fake;
  fake.values = {{"lmvideo.scale", "1"}, {"lmvideo.height", "0"}};
  fake.locks["lmvideo.height"] = "set on the command line";
  CHECK(rex::launch::EvaluateRow(ScaleOption(), fake.Lookup(), {}).locked ==
        "set on the command line");
  fake.locks.clear();
  LaunchOption option = ScaleOption();
  option.locked_reason = [] { return std::string("set by REXRENDER_RESOLUTION_SCALE"); };
  CHECK(rex::launch::EvaluateRow(option, fake.Lookup(), {}).locked ==
        "set by REXRENDER_RESOLUTION_SCALE");
  option.locked_reason = [] { return std::string(); };
  CHECK(rex::launch::EvaluateRow(option, fake.Lookup(), {}).locked.empty());
}

REX_TEST_CASE("launch menu: a row with a restart setting is tagged", "[app][launch_menu]") {
  FakeSettings fake;
  fake.values = {{"lmvideo.vsync", "true"}};
  const LaunchOption option{.id = "vsync",
                            .label = "Vsync",
                            .group = "Display",
                            .choices = {{.label = "On", .values = {{"lmvideo.vsync", "true"}}},
                                        {.label = "Off", .values = {{"lmvideo.vsync", "false"}}}}};
  CHECK(rex::launch::EvaluateRow(option, fake.Lookup(), {}).restart);
  CHECK_FALSE(rex::launch::EvaluateRow(CapOption(), fake.Lookup(), {}).restart);
}

REX_TEST_CASE("launch menu: the registry lookup names the layer that locks a row",
              "[app][launch_menu]") {
  RunInInit([] {
    VideoOwner video;
    REQUIRE(REX_SETTINGS().Register(video));
    const auto lookup = rex::launch::RegistryLookup(REX_SETTINGS());
    CHECK(lookup.lock("lmvideo.cap").empty());
    REQUIRE(video.cap.SetText(SettingLayer::kFile, "30"));
    CHECK(lookup.lock("lmvideo.cap").empty());
    REQUIRE(video.cap.SetText(SettingLayer::kEnvironment, "30"));
    CHECK(lookup.lock("lmvideo.cap") == "set by REX_LMVIDEO_CAP");
    REQUIRE(video.cap.SetText(SettingLayer::kCommandLine, "60"));
    CHECK(lookup.lock("lmvideo.cap") == "set on the command line");
    REQUIRE(video.cap.Lock(60));
    CHECK(lookup.lock("lmvideo.cap") == "locked by the game");
    CHECK(lookup.lock("lmvideo.missing") == "not registered");
    CHECK(lookup.restart("lmvideo.vsync"));
    CHECK_FALSE(lookup.restart("lmvideo.cap"));
    CHECK(lookup.text("lmvideo.scale") == std::optional<std::string>("1"));
  });
}

REX_TEST_CASE("launch menu: a bad option is dropped, a higher priority replaces",
              "[app][launch_menu]") {
  RunInInit([] {
    VideoOwner video;
    REQUIRE(REX_SETTINGS().Register(video));
    rex::launch::LaunchMenu menu;
    LaunchOption missing = CapOption();
    missing.id = "missing";
    missing.choices[0].values = {{"lmvideo.nothing", "1"}};
    CHECK_FALSE(menu.AddOption(missing));
    LaunchOption bad_text = CapOption();
    bad_text.id = "bad_text";
    bad_text.choices[0].values = {{"lmvideo.cap", "999"}};  // past its range
    CHECK_FALSE(menu.AddOption(bad_text));
    LaunchOption no_choices = CapOption();
    no_choices.id = "empty";
    no_choices.choices.clear();
    CHECK_FALSE(menu.AddOption(no_choices));
    CHECK(menu.GetOptions().empty());

    REQUIRE(menu.AddOption(CapOption()));
    REQUIRE(menu.AddOption(FpsOption()));  // priority 10 replaces 0
    CHECK_FALSE(menu.AddOption(CapOption(5)));  // lower than 10: left out
    REQUIRE(menu.GetOptions().size() == 1);
    CHECK(menu.GetOptions()[0].label == "Frame rate");
    CHECK(menu.RemoveOption("frame_rate"));
    CHECK_FALSE(menu.RemoveOption("frame_rate"));
  });
}

REX_TEST_CASE("launch menu: options sort by group then order; unavailable ones are hidden",
              "[app][launch_menu]") {
  RunInInit([] {
    VideoOwner video;
    REQUIRE(REX_SETTINGS().Register(video));
    rex::launch::LaunchMenu menu;
    REQUIRE(menu.AddOption(CapOption()));
    REQUIRE(menu.AddOption(ScaleOption()));
    LaunchOption extra = CapOption();
    extra.id = "enhance";
    extra.group = "Enhancements";
    extra.order = 300;
    REQUIRE(menu.AddOption(extra));
    LaunchOption hidden = ScaleOption();
    hidden.id = "hidden";
    hidden.available = [] { return false; };
    REQUIRE(menu.AddOption(hidden));
    const auto options = menu.GetOptions();
    REQUIRE(options.size() == 3);
    CHECK(options[0].id == "resolution_scale");
    CHECK(options[1].id == "frame_rate");
    CHECK(options[2].id == "enhance");
  });
}

REX_TEST_CASE("launch menu: info lines sort, replace by label and hide when empty",
              "[app][launch_menu]") {
  rex::launch::LaunchMenu menu;
  menu.SetInfoLine("Add-on packs", [] { return std::string("2 installed"); }, 20);
  menu.SetInfoLine("Version", [] { return std::string("v1"); }, 0);
  menu.SetInfoLine("Title update", [] { return std::string(); }, 10);
  menu.SetInfoLine("Version", [] { return std::string("v2"); }, 0);
  const auto lines = menu.GetInfoLines();
  REQUIRE(lines.size() == 2);
  CHECK(lines[0] == std::pair<std::string, std::string>{"Version", "v2"});
  CHECK(lines[1].first == "Add-on packs");
  menu.AddSkipCheck([] { return std::string(); });
  CHECK(menu.GetSkipReason().empty());
  menu.AddSkipCheck([] { return std::string("the emulated backend"); });
  CHECK(menu.GetSkipReason() == "the emulated backend");
}

REX_TEST_CASE("launch menu: status lines sort, replace by id, hide when empty and keep a bar",
              "[app][launch_menu]") {
  rex::launch::LaunchMenu menu;
  int calls = 0;
  menu.SetStatusLine("shaders", [&calls] {
    ++calls;
    return rex::launch::LaunchStatus{.text = "Compiling shaders  10 of 40", .fraction = 0.25f};
  }, 10);
  menu.SetStatusLine("idle", [] { return rex::launch::LaunchStatus{}; }, 0);
  menu.SetStatusLine("other", [] { return rex::launch::LaunchStatus{.text = "Saving"}; }, 5);
  auto lines = menu.GetStatusLines();
  REQUIRE(lines.size() == 2);
  CHECK(lines[0].text == "Saving");
  CHECK(lines[0].fraction < 0.0f);
  CHECK(lines[1].text == "Compiling shaders  10 of 40");
  CHECK(lines[1].fraction == 0.25f);
  // Asked again every frame: the text follows the work.
  CHECK(menu.GetStatusLines().size() == 2);
  CHECK(calls == 2);
  menu.SetStatusLine("shaders", [] { return rex::launch::LaunchStatus{}; }, 10);
  lines = menu.GetStatusLines();
  REQUIRE(lines.size() == 1);
  CHECK(lines[0].text == "Saving");
  menu.Clear();
  CHECK(menu.GetStatusLines().empty());
}

REX_TEST_CASE("launch menu: open hooks run in order with the title ID; Clear forgets them",
              "[app][launch_menu]") {
  rex::launch::LaunchMenu menu;
  std::vector<std::string> seen;
  menu.AddOpenHook([&seen](const rex::launch::LaunchMenuOpening& o) {
    seen.push_back(o.title_id ? std::format("a {:08X}", *o.title_id) : "a none");
  });
  menu.AddOpenHook([&seen](const rex::launch::LaunchMenuOpening&) { seen.push_back("b"); });
  menu.RunOpenHooks({.title_id = 0x4D5307E6u});
  menu.RunOpenHooks({});
  CHECK(seen == std::vector<std::string>{"a 4D5307E6", "b", "a none", "b"});
  menu.Clear();
  seen.clear();
  menu.RunOpenHooks({.title_id = 1u});
  CHECK(seen.empty());
}

// ---- state ----

REX_TEST_CASE("launch menu state: focus starts on Play and moves without wrapping",
              "[app][launch_menu]") {
  LaunchMenuState state(ThreeRows(), 0, 0.0);
  CHECK(state.IsPlayFocused());
  state.Press(MenuKey::kDown, 0.0);
  CHECK(state.IsPlayFocused());
  state.Press(MenuKey::kUp, 0.0);
  CHECK(state.GetFocus() == 2);
  for (int i = 0; i < 5; ++i) {
    state.Press(MenuKey::kUp, 0.0);
  }
  CHECK(state.GetFocus() == 0);
}

namespace {
/** A yes/no tick box beside Play (LaunchRow::beside_play), ticked (Yes) when `ticked`. */
LaunchRow TickBox(std::string id, bool ticked) {
  LaunchRow row;
  row.id = std::move(id);
  row.label = row.id;
  row.group = "Launch";
  row.labels = {"Yes", "No"};
  row.notes = {"", ""};
  row.current = ticked ? 0 : 1;
  row.base = 0;
  row.beside_play = true;
  return row;
}
}  // namespace

REX_TEST_CASE("launch menu state: tick boxes beside Play are reached with Right from Play only",
              "[app][launch_menu]") {
  // Rows: scale (0), tick box a (1), frame cap (2), locked cap (3), tick box b (4); Play is 5.
  std::vector<LaunchRow> rows = ThreeRows();
  rows.insert(rows.begin() + 1, TickBox("a", true));
  rows.push_back(TickBox("b", false));
  LaunchMenuState state(rows, 0, 0.0);
  CHECK(state.IsPlayFocused());
  CHECK_FALSE(state.IsBesidePlayFocused());
  // Up and Down skip them: Play, locked cap, frame cap, scale.
  state.Press(MenuKey::kUp, 0.0);
  CHECK(state.GetFocus() == 3);
  state.Press(MenuKey::kUp, 0.0);
  CHECK(state.GetFocus() == 2);
  state.Press(MenuKey::kUp, 0.0);
  CHECK(state.GetFocus() == 0);
  state.Press(MenuKey::kUp, 0.0);
  CHECK(state.GetFocus() == 0);
  state.Press(MenuKey::kDown, 0.0);
  CHECK(state.GetFocus() == 2);
  // Right on a list row still changes its value, not the focus.
  state.Press(MenuKey::kRight, 0.0);
  CHECK(state.GetFocus() == 2);
  CHECK(state.GetValue(2) == 2);
  state.Press(MenuKey::kLeft, 0.0);
  state.Press(MenuKey::kDown, 0.0);
  state.Press(MenuKey::kDown, 0.0);
  CHECK(state.IsPlayFocused());
  // Left on Play does nothing; Right goes to the first tick box, then the next, and stops there.
  state.Press(MenuKey::kLeft, 0.0);
  CHECK(state.IsPlayFocused());
  state.Press(MenuKey::kRight, 0.0);
  CHECK(state.GetFocus() == 1);
  CHECK(state.IsBesidePlayFocused());
  CHECK(state.GetValue(1) == 0);  // Moving there changed nothing.
  state.Press(MenuKey::kRight, 0.0);
  CHECK(state.GetFocus() == 4);
  state.Press(MenuKey::kRight, 0.0);
  CHECK(state.GetFocus() == 4);
  CHECK(state.GetValue(4) == 1);
  // A toggles the focused box, and back.
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.GetValue(4) == 0);
  CHECK(state.IsChanged(4));
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.GetValue(4) == 1);
  CHECK_FALSE(state.IsChanged(4));
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.IsOpen());  // A on a tick box does not start the game.
  CHECK(state.GetValue(4) == 0);
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.GetValue(4) == 1);
  // Down stays; Left goes back through the boxes to Play.
  state.Press(MenuKey::kDown, 0.0);
  CHECK(state.GetFocus() == 4);
  state.Press(MenuKey::kLeft, 0.0);
  CHECK(state.GetFocus() == 1);
  state.Press(MenuKey::kLeft, 0.0);
  CHECK(state.IsPlayFocused());
  // Up from a tick box goes on as from Play.
  state.Press(MenuKey::kRight, 0.0);
  state.Press(MenuKey::kUp, 0.0);
  CHECK(state.GetFocus() == 3);
  // B undoes the box too; Start plays from one.
  state.Press(MenuKey::kDown, 0.0);
  CHECK(state.IsPlayFocused());
  state.Press(MenuKey::kRight, 0.0);
  state.Press(MenuKey::kRight, 0.0);
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.GetValue(4) == 0);
  state.Press(MenuKey::kBack, 0.0);
  CHECK(state.GetValue(4) == 1);
  state.Press(MenuKey::kStart, 0.0);
  CHECK(state.GetOutcome() == LaunchMenuState::Outcome::kPlay);
}

REX_TEST_CASE("launch menu state: random keys keep the tick box rules (model test)",
              "[app][launch_menu]") {
  // A model of the focus: the list (rows not beside Play), Play, and the boxes right of Play.
  // Random keys from a fixed seed; after each, the state's focus and values match the model's.
  std::vector<LaunchRow> rows = ThreeRows();
  rows.insert(rows.begin(), TickBox("first", false));
  rows.insert(rows.begin() + 2, TickBox("middle", true));
  rows.push_back(TickBox("last", true));
  rows.back().locked = "locked";
  const rex::i32 play = static_cast<rex::i32>(rows.size());
  std::vector<rex::i32> list, boxes;
  for (size_t i = 0; i < rows.size(); ++i) {
    (rows[i].beside_play ? boxes : list).push_back(static_cast<rex::i32>(i));
  }
  for (rex::u32 seed = 1; seed <= 20; ++seed) {
    LaunchMenuState state(rows, 0, 0.0);
    std::vector<rex::i32> values;
    for (const LaunchRow& row : rows) {
      values.push_back(row.current);
    }
    rex::i32 focus = play;
    rex::u32 rng = seed * 2654435761u;
    for (int step = 0; step < 400; ++step) {
      rng = rng * 1664525u + 1013904223u;
      static constexpr MenuKey kKeys[] = {MenuKey::kUp, MenuKey::kDown, MenuKey::kLeft,
                                          MenuKey::kRight, MenuKey::kAccept};
      const MenuKey key = kKeys[(rng >> 16) % 5];
      const auto box_at = std::find(boxes.begin(), boxes.end(), focus);
      const bool on_box = box_at != boxes.end();
      const auto list_at = std::find(list.begin(), list.end(), focus);
      const size_t f = static_cast<size_t>(std::min(focus, play - 1));  // A row (unused on Play).
      switch (key) {
        case MenuKey::kUp:
          if (on_box || focus == play) {
            focus = list.empty() ? focus : list.back();
          } else if (list_at != list.begin()) {
            focus = *(list_at - 1);
          }
          break;
        case MenuKey::kDown:
          if (!on_box && focus != play) {
            focus = list_at + 1 == list.end() ? play : *(list_at + 1);
          }
          break;
        case MenuKey::kLeft:
        case MenuKey::kRight: {
          const rex::i32 d = key == MenuKey::kRight ? 1 : -1;
          if (focus == play) {
            focus = d > 0 && !boxes.empty() ? boxes.front() : focus;
          } else if (on_box) {
            const auto at = box_at - boxes.begin() + d;
            focus = at < 0 ? play
                   : at < static_cast<rex::i64>(boxes.size()) ? boxes[static_cast<size_t>(at)]
                                                                : focus;
          } else if (rows[f].locked.empty() && values[f] >= 0) {
            const rex::i32 count = static_cast<rex::i32>(rows[f].labels.size());
            values[f] = std::clamp(values[f] + d, 0, count - 1);
          }
          break;
        }
        case MenuKey::kAccept:
          if (focus != play && rows[f].locked.empty() && values[f] >= 0) {
            const rex::i32 count = static_cast<rex::i32>(rows[f].labels.size());
            values[f] = (values[f] + 1) % count;
          }
          break;
        default:
          break;
      }
      state.Press(key, 0.0);
      if (key == MenuKey::kAccept && focus == play) {
        CHECK(state.GetOutcome() == LaunchMenuState::Outcome::kPlay);
        break;
      }
      INFO("seed " << seed << " step " << step);
      REQUIRE(state.GetFocus() == focus);
      for (size_t i = 0; i < rows.size(); ++i) {
        REQUIRE(state.GetValue(i) == values[i]);
      }
    }
  }
}

REX_TEST_CASE("launch menu state: a locked tick box is reached but does not toggle",
              "[app][launch_menu]") {
  std::vector<LaunchRow> rows = ThreeRows();
  LaunchRow box = TickBox("a", true);
  box.locked = "set on the command line";
  rows.push_back(box);
  LaunchMenuState state(rows, 0, 0.0);
  state.Press(MenuKey::kRight, 0.0);
  CHECK(state.GetFocus() == 3);
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.GetValue(3) == 0);
  // Without tick boxes, Right on Play stays on Play.
  LaunchMenuState plain(ThreeRows(), 0, 0.0);
  plain.Press(MenuKey::kRight, 0.0);
  CHECK(plain.IsPlayFocused());
}

REX_TEST_CASE("launch menu: an option beside Play makes a row beside Play", "[app][launch_menu]") {
  FakeSettings fake;
  fake.values = {{"lmvideo.cap", "30"}};
  LaunchOption option = CapOption();
  CHECK_FALSE(rex::launch::EvaluateRow(option, fake.Lookup(), {}).beside_play);
  option.beside_play = true;
  CHECK(rex::launch::EvaluateRow(option, fake.Lookup(), {}).beside_play);
}

REX_TEST_CASE("launch menu state: left and right change a value and stop at the ends",
              "[app][launch_menu]") {
  LaunchMenuState state(ThreeRows(), 0, 0.0);
  state.Press(MenuKey::kUp, 0.0);
  state.Press(MenuKey::kUp, 0.0);  // frame cap, at 30
  CHECK(state.GetFocus() == 1);
  CHECK(state.GetValue(1) == 1);
  state.Press(MenuKey::kRight, 0.0);
  state.Press(MenuKey::kRight, 0.0);
  CHECK(state.GetValue(1) == 2);
  CHECK(state.IsChanged(1));
  state.Press(MenuKey::kLeft, 0.0);
  state.Press(MenuKey::kLeft, 0.0);
  state.Press(MenuKey::kLeft, 0.0);
  CHECK(state.GetValue(1) == 0);
  // A wraps.
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.GetValue(1) == 1);
  CHECK_FALSE(state.IsChanged(1));
  state.Press(MenuKey::kAccept, 0.0);
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.GetValue(1) == 0);
  CHECK(state.IsOpen());
}

REX_TEST_CASE("launch menu state: a locked row does not change", "[app][launch_menu]") {
  LaunchMenuState state(ThreeRows(), 0, 0.0);
  state.Press(MenuKey::kUp, 0.0);
  REQUIRE(state.GetFocus() == 2);
  state.Press(MenuKey::kRight, 0.0);
  state.Press(MenuKey::kAccept, 0.0);
  CHECK(state.GetValue(2) == 1);
  CHECK_FALSE(state.HasChanges());
}

REX_TEST_CASE("launch menu state: a row that needs another's value follows the choice",
              "[app][launch_menu]") {
  LaunchRow mode;
  mode.id = "upscale";
  mode.labels = {"Plain", "FSR 1"};
  mode.current = 0;
  LaunchRow sharpness;
  sharpness.id = "upscale_sharpness";
  sharpness.labels = {"Sharpest", "Default"};
  sharpness.current = 1;
  sharpness.needs_option = "upscale";
  sharpness.needs_value = "FSR 1";
  LaunchMenuState state({mode, sharpness}, 0, 0.0);
  state.Press(MenuKey::kUp, 0.0);  // sharpness
  REQUIRE(state.GetFocus() == 1);
  CHECK_FALSE(state.IsEnabled(1));
  state.Press(MenuKey::kLeft, 0.0);
  CHECK(state.GetValue(1) == 1);
  state.Press(MenuKey::kUp, 0.0);
  state.Press(MenuKey::kRight, 0.0);  // FSR 1
  CHECK(state.IsEnabled(1));
  state.Press(MenuKey::kDown, 0.0);
  state.Press(MenuKey::kLeft, 0.0);
  CHECK(state.GetValue(1) == 0);
}

REX_TEST_CASE("launch menu state: a custom value gives way to a listed choice",
              "[app][launch_menu]") {
  FakeSettings fake;
  fake.values = {{"lmvideo.cap", "45"}};
  LaunchMenuState state({rex::launch::EvaluateRow(CapOption(), fake.Lookup(), {})}, 0, 0.0);
  CHECK(state.GetValue(0) == -1);
  state.Press(MenuKey::kUp, 0.0);
  state.Press(MenuKey::kLeft, 0.0);
  CHECK(state.GetValue(0) == 2);
  state.Press(MenuKey::kBack, 0.0);
  CHECK(state.GetValue(0) == -1);
  state.Press(MenuKey::kRight, 0.0);
  CHECK(state.GetValue(0) == 0);
}

REX_TEST_CASE("launch menu state: B undoes, Y twice sets defaults", "[app][launch_menu]") {
  FakeSettings fake;
  fake.values = {{"lmvideo.scale", "2"}, {"lmvideo.height", "0"}, {"lmvideo.cap", "60"}};
  const std::map<std::string, std::string, std::less<>> base = {{"lmvideo.scale", "1"},
                                                                 {"lmvideo.cap", "30"}};
  std::vector<LaunchRow> rows = {rex::launch::EvaluateRow(ScaleOption(), fake.Lookup(), base),
                                 rex::launch::EvaluateRow(CapOption(), fake.Lookup(), base)};
  LaunchMenuState state(rows, 0, 0.0);
  state.Press(MenuKey::kUp, 0.0);
  state.Press(MenuKey::kLeft, 0.0);
  CHECK(state.GetValue(1) == 1);
  state.Press(MenuKey::kBack, 0.0);
  CHECK(state.GetValue(1) == 2);
  CHECK_FALSE(state.HasChanges());
  state.Press(MenuKey::kDefaults, 0.0);
  CHECK(state.IsConfirmingDefaults());
  CHECK(state.GetValue(0) == 2);
  state.Press(MenuKey::kDown, 0.0);  // any other key cancels the confirm
  CHECK_FALSE(state.IsConfirmingDefaults());
  state.Press(MenuKey::kDefaults, 0.0);
  state.Press(MenuKey::kDefaults, 0.0);
  CHECK(state.GetValue(0) == 0);
  CHECK(state.GetValue(1) == 1);
  CHECK(state.HasChanges());
}

REX_TEST_CASE("launch menu state: A on Play and Start anywhere start the game",
              "[app][launch_menu]") {
  LaunchMenuState play(ThreeRows(), 10, 0.0);
  play.Press(MenuKey::kAccept, 1.0);
  CHECK(play.GetOutcome() == LaunchMenuState::Outcome::kPlay);
  LaunchMenuState start(ThreeRows(), 10, 0.0);
  start.Press(MenuKey::kUp, 1.0);
  start.Press(MenuKey::kStart, 1.0);
  CHECK(start.GetOutcome() == LaunchMenuState::Outcome::kPlay);
  // Closed: keys do nothing more.
  start.Press(MenuKey::kUp, 2.0);
  CHECK(start.GetFocus() == 2);
}

REX_TEST_CASE("launch menu state: the countdown starts the game unless a key stops it",
              "[app][launch_menu]") {
  LaunchMenuState idle(ThreeRows(), 10, 100.0);
  CHECK(*idle.GetSecondsLeft(103.0) == 7.0);
  idle.Tick(109.9);
  CHECK(idle.IsOpen());
  idle.Tick(110.0);
  CHECK(idle.GetOutcome() == LaunchMenuState::Outcome::kTimeout);

  LaunchMenuState stopped(ThreeRows(), 10, 100.0);
  stopped.Press(MenuKey::kUp, 101.0);
  CHECK_FALSE(stopped.GetSecondsLeft(101.0));
  stopped.Tick(500.0);
  CHECK(stopped.IsOpen());

  LaunchMenuState touched(ThreeRows(), 10, 100.0);
  touched.Touch(101.0);
  touched.Tick(500.0);
  CHECK(touched.IsOpen());

  LaunchMenuState none(ThreeRows(), 0, 100.0);
  CHECK_FALSE(none.GetSecondsLeft(100.0));
  none.Tick(1e9);
  CHECK(none.IsOpen());
}

REX_TEST_CASE("launch menu state: the first pad to connect restarts the countdown",
              "[app][launch_menu]") {
  LaunchMenuState state(ThreeRows(), 10, 100.0);
  state.PadConnected(108.0);
  CHECK(*state.GetSecondsLeft(108.0) == 10.0);
  state.PadConnected(115.0);  // a second pad: no restart
  CHECK(*state.GetSecondsLeft(115.0) == 3.0);
  state.Tick(118.0);
  CHECK(state.GetOutcome() == LaunchMenuState::Outcome::kTimeout);

  LaunchMenuState stopped(ThreeRows(), 10, 100.0);
  stopped.Press(MenuKey::kDown, 101.0);
  stopped.PadConnected(102.0);  // stopped for good
  CHECK_FALSE(stopped.GetSecondsLeft(102.0));
}

REX_TEST_CASE("launch menu state: a changed restart row asks for a restart",
              "[app][launch_menu]") {
  FakeSettings fake;
  fake.values = {{"lmvideo.vsync", "true"}};
  const LaunchOption option{.id = "vsync",
                            .label = "Vsync",
                            .group = "Display",
                            .choices = {{.label = "On", .values = {{"lmvideo.vsync", "true"}}},
                                        {.label = "Off", .values = {{"lmvideo.vsync", "false"}}}}};
  LaunchMenuState state({rex::launch::EvaluateRow(option, fake.Lookup(), {})}, 0, 0.0);
  CHECK_FALSE(state.NeedsRestart());
  state.Press(MenuKey::kUp, 0.0);
  state.Press(MenuKey::kRight, 0.0);
  CHECK(state.NeedsRestart());
  const auto args = rex::launch::RestartArguments({"--a=1", "--launch.skip=false", "--b"});
  CHECK(args == std::vector<std::string>{"--a=1", "--b", "--launch.skip=true"});
  // The value as its own token goes too, as the command-line parser reads it.
  CHECK(rex::launch::RestartArguments({"--launch.skip", "FALSE", "--c", "--no-launch.skip"}) ==
        std::vector<std::string>{"--c", "--launch.skip=true"});
  CHECK(rex::launch::RestartArguments({"--no-launch.skip", "x", "--d"}) ==
        std::vector<std::string>{"--d", "--launch.skip=true"});
}

REX_TEST_CASE("launch menu state: describes the values it closed with", "[app][launch_menu]") {
  LaunchMenuState state(ThreeRows(), 0, 0.0);
  state.Press(MenuKey::kUp, 0.0);
  state.Press(MenuKey::kUp, 0.0);
  state.Press(MenuKey::kRight, 0.0);
  CHECK(rex::launch::DescribeChoices(state) ==
        "Resolution 1x, Frame cap 60 (changed), Frame cap 30");
}

// ---- pad keys ----

REX_TEST_CASE("launch menu pad keys: edges, repeat while held, stick and other buttons",
              "[app][launch_menu]") {
  using namespace rex::hid;
  rex::launch::PadKeyReader reader;
  bool other = false;
  CHECK(reader.Sample(0, 0, 0, 0.0, &other).empty());
  CHECK(reader.Sample(kPadA, 0, 0, 0.1, &other) == std::vector<MenuKey>{MenuKey::kAccept});
  CHECK_FALSE(other);
  CHECK(reader.Sample(kPadA, 0, 0, 0.2, &other).empty());  // held: no repeat for A
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 1.0, &other) == std::vector<MenuKey>{MenuKey::kDown});
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 1.3, &other).empty());
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 1.4, &other) == std::vector<MenuKey>{MenuKey::kDown});
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 1.45, &other).empty());
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 1.52, &other) == std::vector<MenuKey>{MenuKey::kDown});
  CHECK(reader.Sample(0, 0, 0, 2.0, &other).empty());
  CHECK(reader.Sample(0, 30000, 0, 2.1, &other) == std::vector<MenuKey>{MenuKey::kRight});
  CHECK(reader.Sample(0, 30000, 0, 2.2, &other).empty());
  CHECK(reader.Sample(0, 0, -30000, 2.3, &other) == std::vector<MenuKey>{MenuKey::kDown});
  CHECK(reader.Sample(0, 1000, 0, 2.4, &other).empty());  // inside the threshold
  CHECK(reader.Sample(kPadStart | kPadB, 0, 0, 3.0, &other) ==
        std::vector<MenuKey>{MenuKey::kStart, MenuKey::kBack});
  CHECK(reader.Sample(kPadY, 0, 0, 3.1, &other) == std::vector<MenuKey>{MenuKey::kDefaults});
  CHECK(reader.Sample(kPadY | kPadX, 0, 0, 3.2, &other).empty());
  CHECK(other);
}

REX_TEST_CASE("launch menu pad keys: a button held as the pad appears is not a press",
              "[app][launch_menu]") {
  using namespace rex::hid;
  rex::launch::PadKeyReader reader;
  bool other = false;
  // No pad yet, then a pad that opens with A held through boot.
  CHECK(reader.Sample(0, 0, 0, 0.0, &other, false).empty());
  CHECK(reader.Sample(0, 0, 0, 0.1, &other, false).empty());
  CHECK(reader.Sample(kPadA, 0, 0, 0.2, &other, true).empty());
  CHECK(reader.Sample(kPadA, 0, 0, 0.3, &other, true).empty());
  // Released and pressed again: one press.
  CHECK(reader.Sample(0, 0, 0, 0.4, &other, true).empty());
  CHECK(reader.Sample(kPadA, 0, 0, 0.5, &other, true) == std::vector<MenuKey>{MenuKey::kAccept});
  CHECK(reader.Sample(kPadA, 0, 0, 0.6, &other, true).empty());
}

REX_TEST_CASE("launch menu pad keys: a direction held as the pad appears is no key; a reconnect "
              "primes again",
              "[app][launch_menu]") {
  using namespace rex::hid;
  rex::launch::PadKeyReader reader;
  bool other = false;
  CHECK(reader.Sample(0, 0, 0, 0.0, &other, false).empty());
  // The pad appears with the d-pad down held: no key, and no repeat while it stays held.
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 0.1, &other, true).empty());
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 0.2, &other, true).empty());
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 5.0, &other, true).empty());
  CHECK(reader.Sample(0, 0, 0, 5.1, &other, true).empty());
  CHECK(reader.Sample(kPadDPadDown, 0, 0, 5.2, &other, true) ==
        std::vector<MenuKey>{MenuKey::kDown});
  // The same for a stick held as the pad appears.
  rex::launch::PadKeyReader stick;
  CHECK(stick.Sample(0, 0, 30000, 0.1, &other, true).empty());
  CHECK(stick.Sample(0, 0, 30000, 3.0, &other, true).empty());
  // The pad goes away and comes back with A held: primed again, no press.
  CHECK(reader.Sample(0, 0, 0, 6.0, &other, false).empty());
  CHECK(reader.Sample(kPadA, 0, 0, 6.1, &other, true).empty());
  CHECK(reader.Sample(0, 0, 0, 6.2, &other, true).empty());
  CHECK(reader.Sample(kPadA, 0, 0, 6.3, &other, true) == std::vector<MenuKey>{MenuKey::kAccept});
}

// ---- applying and saving ----

REX_TEST_CASE("launch menu: a filtered save writes and removes only the named settings",
              "[app][launch_menu]") {
  rex::test::TempFolder temp("rex_launch_save_");
  const auto file = temp.path / "settings.toml";
  WriteText(file, "[lmvideo]\nother = 9\nscale = \"2\"\n\n[unknown]\nkey = 1\n");
  RunInInit([&] {
    VideoOwner video;
    REQUIRE(REX_SETTINGS().Register(video));
    REQUIRE(video.cap.SetText(SettingLayer::kFile, "60"));
    REQUIRE(video.other.SetText(SettingLayer::kFile, "3"));
    REQUIRE(video.height.SetText(SettingLayer::kCommandLine, "1080"));
    rex::SaveSelection selection;
    selection.write = {"lmvideo.cap", "lmvideo.height", "lmvideo.nothing"};
    selection.remove = {"lmvideo.scale"};
    REQUIRE(REX_SETTINGS().Save(file, selection));
  });
  const std::string text = ReadText(file);
  CHECK(Contains(text, "cap = 60"));
  CHECK(Contains(text, "other = 9"));  // not named: left as the file holds it
  CHECK_FALSE(Contains(text, "scale"));
  CHECK_FALSE(Contains(text, "height"));  // the command line holds it: not written
  CHECK(Contains(text, "key = 1"));
}

REX_TEST_CASE("launch menu: applying writes changed rows; a default value leaves the file",
              "[app][launch_menu]") {
  rex::test::TempFolder temp("rex_launch_apply_");
  const auto file = temp.path / "settings.toml";
  WriteText(file, "[lmvideo]\nfps60 = false\nscale = \"2\"\n");
  RunInInit([&] {
    VideoOwner video;
    REQUIRE(REX_SETTINGS().Register(video));
    // Shipped: 60 fps. The player's file: 30 fps and 2x.
    REQUIRE(video.fps60.SetText(SettingLayer::kFile, "true"));
    rex::launch::LaunchMenu menu;
    REQUIRE(menu.AddOption(ScaleOption()));
    REQUIRE(menu.AddOption(CapOption()));
    REQUIRE(menu.AddOption(FpsOption()));
    menu.CaptureBase(REX_SETTINGS());
    REQUIRE(REX_SETTINGS().Load(file, SettingLayer::kFile));
    const auto options = menu.GetOptions();
    std::vector<LaunchRow> rows;
    for (const auto& option : options) {
      rows.push_back(rex::launch::EvaluateRow(
          option, rex::launch::RegistryLookup(REX_SETTINGS()), menu.GetBase()));
    }
    REQUIRE(rows[0].current == 2);
    REQUIRE(rows[1].current == 0);
    REQUIRE(rows[1].base == 1);
    LaunchMenuState state(rows, 0, 0.0);
    state.Press(MenuKey::kUp, 0.0);
    state.Press(MenuKey::kRight, 0.0);  // 60 fps: the shipped value again
    state.Press(MenuKey::kUp, 0.0);
    state.Press(MenuKey::kLeft, 0.0);  // 1.5x
    std::vector<std::string> warnings;
    const rex::SaveSelection selection =
        rex::launch::ApplyChoices(state, options, REX_SETTINGS(), &warnings);
    CHECK(warnings.empty());
    CHECK(selection.write == std::vector<std::string>{"lmvideo.height", "lmvideo.scale"});
    CHECK(selection.remove == std::vector<std::string>{"lmvideo.fps60"});
    CHECK(video.fps60.Get());
    CHECK(video.scale.Get() == "1.5");
    CHECK(video.scale.GetLayer() == SettingLayer::kFile);
    REQUIRE(REX_SETTINGS().Save(file, selection));
  });
  const std::string text = ReadText(file);
  CHECK((Contains(text, "scale = \"1.5\"") || Contains(text, "scale = '1.5'")));
  CHECK(Contains(text, "height = 0"));
  CHECK_FALSE(Contains(text, "fps60"));
  CHECK_FALSE(Contains(text, "cap"));  // untouched row: not written
}

REX_TEST_CASE("launch menu: a title default set after the capture is the row's default",
              "[app][launch_menu]") {
  RunInInit([&] {
    VideoOwner video;
    REQUIRE(REX_SETTINGS().Register(video));
    rex::launch::LaunchMenu menu;
    REQUIRE(menu.AddOption(FpsOption()));
    menu.CaptureBase(REX_SETTINGS());
    REQUIRE(menu.GetBase().at("lmvideo.fps60") == "false");
    // As a title's OnInit: a title-layer default after the player's file was read.
    REQUIRE(video.fps60.SetText(SettingLayer::kTitle, "true"));
    menu.RefreshBase(REX_SETTINGS());
    CHECK(menu.GetBase().at("lmvideo.fps60") == "true");
    // A value from the player's file (a higher layer) does not move the default.
    REQUIRE(video.fps60.SetText(SettingLayer::kFile, "false"));
    // A title-layer write under the file layer is refused; the value stays the file's.
    CHECK_FALSE(video.fps60.SetText(SettingLayer::kTitle, "true").has_value());
    rex::launch::LaunchMenu menu2;
    REQUIRE(menu2.AddOption(FpsOption()));
    menu2.CaptureBase(REX_SETTINGS());
    menu2.RefreshBase(REX_SETTINGS());
    CHECK(menu2.GetBase().at("lmvideo.fps60") == "false");
  });
}

REX_TEST_CASE("launch menu: the user settings file cannot name a settings file",
              "[app][launch_menu]") {
  rex::test::TempFolder temp("rex_launch_userfile_key_");
  const auto file = temp.path / "settings.toml";
  WriteText(file, "[app]\nuser_config_file = \"/elsewhere.toml\"\n");
  RunInInit([&] {
    const auto before = REX_PATHS().user_config_file.GetText();
    REQUIRE(REX_SETTINGS().Load(file, SettingLayer::kFile));
    CHECK(REX_PATHS().user_config_file.GetText() == before);
  });
}

// ---- the user settings file at startup ----

namespace {

struct UserFileRun {
  std::string cap;
  SettingLayer cap_layer = SettingLayer::kDefault;
  std::string fps60;
};

UserFileRun StartWithFiles(const std::vector<std::string>& args, bool shipped, bool user) {
  rex::test::TempFolder temp("rex_launch_load_");
  if (shipped) {
    WriteText(temp.path / "harness.toml", "[lmvideo]\ncap = 30\nfps60 = true\n");
  }
  if (user) {
    WriteText(temp.path / "user" / "settings.toml", "[lmvideo]\ncap = 60\n");
  }
  UserFileRun run;
  VideoOwner video;
  HarnessApp app(temp.path);
  app.configure = [&](rex::SettingsRegistry& settings) -> rex::Result<void> {
    return settings.Register(video);
  };
  app.init = [&]() -> rex::Result<void> {
    run.cap = video.cap.GetText();
    run.cap_layer = video.cap.GetLayer();
    run.fps60 = video.fps60.GetText();
    return rex::Ok();
  };
  REQUIRE(app.Start(args));
  app.Finish();
  return run;
}

}  // namespace

REX_TEST_CASE("launch menu: the user file loads after the shipped file, only with launch.menu",
              "[app][launch_menu]") {
  const UserFileRun on = StartWithFiles({"--launch.menu=true"}, true, true);
  CHECK(on.cap == "60");
  CHECK(on.cap_layer == SettingLayer::kFile);
  CHECK(on.fps60 == "true");  // the shipped file's other values stay
  const UserFileRun off = StartWithFiles({}, true, true);
  CHECK(off.cap == "30");  // a run without the menu: as before
  const UserFileRun no_user = StartWithFiles({"--launch.menu=true"}, true, false);
  CHECK(no_user.cap == "30");
  const UserFileRun disabled =
      StartWithFiles({"--launch.menu=true", "--app.user_config_file="}, true, true);
  CHECK(disabled.cap == "30");
}

REX_TEST_CASE("launch menu: the command line and environment beat the user file",
              "[app][launch_menu]") {
  const UserFileRun cli = StartWithFiles({"--launch.menu=true", "--lmvideo.cap=45"}, true, true);
  CHECK(cli.cap == "45");
  CHECK(cli.cap_layer == SettingLayer::kCommandLine);
#if !defined(_WIN32)
  ::setenv("REX_LMVIDEO_CAP", "50", 1);
  const UserFileRun env = StartWithFiles({"--launch.menu=true"}, true, true);
  ::unsetenv("REX_LMVIDEO_CAP");
  CHECK(env.cap == "50");
  CHECK(env.cap_layer == SettingLayer::kEnvironment);
#endif
}
