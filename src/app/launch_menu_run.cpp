/**
 * @file        app/launch_menu_run.cpp
 * @brief       The launch menu at the first launch: shown, driven by pad and keyboard, applied
 *              (LAUNCH-MENU-PLAN.md sections 4-7)
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/app/title_app.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <functional>
#include <filesystem>
#include <fstream>
#include <format>
#include <fstream>
#include <optional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include <rex/hid/input_system.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/xex.h>
#include <rex/platform/file.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/filesystem/stfs.h>
#include <rex/kernel/types/content.h>
#include <rex/module.h>
#include <rex/launch_menu.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/ui/ui_system.h>
#include <rex/version.h>

#include "app/launch_menu_dialog.h"
#include "app/save_sets_page.h"
#include "lifecycle.h"
#include "xam/save_sets.h"
#include "ui/menu_input.h"

namespace rex::app {

namespace {

using ui::MenuNow;

// ---- save sets (SAVE-MANAGEMENT-PLAN.md) ----

constexpr std::string_view kSaveSetRow = "save_set";
constexpr std::string_view kGameManagementPage = "game_management";

// The save sets of this run. The store, once opened (at the start when the user folder has save
// sets, else by the menu), keeps its lock for the rest of the process, so another game window
// cannot switch the saves of a title that is running.
struct SaveSetsRun {
  std::unique_ptr<saves::SaveSetStore> store;
  std::string stop;   // why the start must not go on, once known
  bool menu = false;  // the launch menu showed the Save set row
  std::string default_player_name;  // from saves.default_player_name_file, read once a start
};

SaveSetsRun& SaveSetsState() {
  static SaveSetsRun run;
  return run;
}

std::unique_ptr<saves::SaveSetStore>& HeldSaveSets() {
  return SaveSetsState().store;
}

std::string SizeText(u64 bytes) {
  if (bytes < 1024) {
    return std::format("{} bytes", bytes);
  }
  if (bytes < u64{1024} * 1024) {
    return std::format("{:.1f} KB", static_cast<f64>(bytes) / 1024.0);
  }
  return std::format("{:.1f} MB", static_cast<f64>(bytes) / (1024.0 * 1024.0));
}

/** The page's view of the store, with what an import needs. */
class StoreModel final : public ISaveSetsModel {
 public:
  StoreModel(saves::SaveSetStore& store, filesystem::IFileSystemFactory* files,
             std::filesystem::path folder, std::optional<u32> title_id)
      : store_(store), files_(files), folder_(std::move(folder)), title_id_(title_id) {}

  std::vector<saves::SetInfo> List() override { return store_.GetSets(); }
  std::string CheckName(std::string_view name, std::string_view except_id) override {
    return store_.CheckName(name, except_id);
  }
  std::string UniqueName(std::string_view base) override { return store_.UniqueName(base); }
  std::string CheckCanAdd() override { return store_.CheckCanAdd(); }
  std::string CheckPlayerNameChange(std::string_view id) override {
    const saves::SetInfo* set = store_.Find(id);
    return set ? saves::PlayerNameRefusal(*set, PlayerNameEditable())
               : std::string("that save set is gone");
  }
  std::string DefaultPlayerName() override { return store_.GetDefaultPlayerName(); }
  std::string Details(std::string_view id) override {
    const saves::SetInfo* set = store_.Find(id);
    if (!set) {
      return {};
    }
    std::string text = std::format("Size {}.", SizeText(store_.GetSize(id)));
    if (!set->created.empty()) {
      text += std::format(" Created {}.", ShortTime(set->created));
    }
    if (store_.LabelOf(*set) != set->name) {
      text += std::format(" Folder {}.", set->id);
    }
    if (set->data_missing) {
      text += " No saves.";
    }
    if (set->metadata_damaged) {
      text += " Its details could not be read; rename it to keep a name.";
    }
    return text;
  }
  Result<std::string> Create(std::string_view name, std::string_view player_name) override {
    return store_.Create(name, player_name);
  }
  Result<std::string> Duplicate(std::string_view id, std::string_view name) override {
    return store_.Duplicate(id, name);
  }
  Result<void> Rename(std::string_view id, std::string_view name) override {
    return store_.Rename(id, name);
  }
  Result<void> SetPlayerName(std::string_view id, std::string_view name) override {
    return store_.SetPlayerName(id, name, PlayerNameEditable());
  }
  Result<void> Delete(std::string_view id, std::string_view picked) override {
    return store_.Delete(id, picked);
  }
  SaveSetsImport Waiting() override {
    SaveSetsImport shown;
    if (!title_id_) {
      shown.unavailable =
          "This game's title ID cannot be read before it starts, so saves cannot "
          "be imported here.";
      return shown;
    }
    if (!files_ || folder_.empty()) {
      shown.unavailable = "There is no import folder.";
      return shown;
    }
    const saves::WaitingImports waiting = saves::ListWaitingImports(*files_, folder_, *title_id_);
    for (const saves::WaitingPackage& package : waiting.packages) {
      shown.lines.push_back(std::format("{}   {}   {}", package.display_name,
                                        rex::string::PathToUTF8(package.path.filename()),
                                        SizeText(package.size)));
    }
    shown.ignored = waiting.ignored;
    // A title that keeps progress in its profile settings gets only the saved games.
    std::error_code ec;
    shown.partial = std::filesystem::is_directory(
        store_.GetLiveRoot() / std::format("{:08X}", *title_id_) / "profile", ec);
    waiting_count_ = waiting.packages.size();
    return shown;
  }
  std::string DefaultImportName() override {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if REX_PLATFORM_WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char text[32];
    const size_t length = std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &tm);
    const std::string when = ShortTime(std::string_view(text, length));  // "18 Dec 2026 15:30"
    return std::format("Xbox save {}", when.substr(0, when.rfind(' ')));
  }
  Result<saves::ImportIntoSetsResult> ImportNew(std::string_view name,
                                                std::string_view player_name) override {
    if (!files_ || !title_id_) {
      return Err<saves::ImportIntoSetsResult>(ErrorCategory::kConfig, "No import is possible.");
    }
    auto result = store_.ImportIntoNewSets(*files_, folder_, *title_id_, name, player_name);
    waiting_count_.reset();
    return result;
  }
  Result<saves::ImportIntoSetsResult> ImportActive() override {
    if (!files_ || !title_id_) {
      return Err<saves::ImportIntoSetsResult>(ErrorCategory::kConfig, "No import is possible.");
    }
    if (!store_.GetChoiceReason().empty()) {
      return Err<saves::ImportIntoSetsResult>(
          ErrorCategory::kConfig,
          "No save set was chosen on this machine yet. Import into a new one, or start one first.");
    }
    auto result = store_.ImportIntoActive(*files_, folder_, *title_id_);
    waiting_count_.reset();
    return result;
  }

  /** The packages of this title waiting in the import folder, counted when asked first. */
  size_t WaitingCount() {
    if (!waiting_count_) {
      waiting_count_ = 0;
      if (files_ && title_id_ && !folder_.empty()) {
        waiting_count_ = saves::ListWaitingImports(*files_, folder_, *title_id_).packages.size();
      }
    }
    return *waiting_count_;
  }

 private:
  static bool PlayerNameEditable() {
    return launch::GetSaveSettings().player_name_editable.Get();
  }

  saves::SaveSetStore& store_;
  filesystem::IFileSystemFactory* files_;
  std::filesystem::path folder_;
  std::optional<u32> title_id_;
  std::optional<size_t> waiting_count_;
};

/** The Save set row and the set id each of its choices stands for. */
struct SaveSetRow {
  launch::LaunchOption option;
  std::vector<std::string> ids;
};

// The Save set row: left/right picks the set for this start (saves.active), A opens Game
// management. The active set's choice sets saves.active empty, so the row shows it unchanged.
SaveSetRow BuildSaveSetRow(saves::SaveSetStore* store, const std::string& store_error,
                           size_t waiting) {
  SaveSetRow row;
  row.option = {
      .id = std::string(kSaveSetRow),
      .label = "Save set",
      .group = "Saves",
      .order = 800,
      .help = "Left/right: the save set for this start.  A: manage, copy and import saves.",
  };
  const std::string note =
      waiting == 0 ? std::string() : std::format("{} to import", waiting);
  if (!store) {
    row.option.choices = {{.label = "Unavailable", .values = {{"saves.active", ""}}}};
    row.option.locked_reason = [store_error] { return store_error; };
    row.ids = {std::string()};
    return row;
  }
  row.option.page = std::string(kGameManagementPage);
  const std::string wanted = launch::GetSaveSettings().active.Get();
  const saves::SetInfo* named = wanted.empty() ? nullptr : store->Find(wanted);
  for (const saves::SetInfo& set : store->GetSets()) {
    std::string value = set.id;
    if (named && named->id == set.id) {
      value = wanted;  // as the command line gave it, so the row shows it
    } else if (set.active && wanted.empty()) {
      value.clear();
    }
    // Its player name is in the menu's "Playing as".
    std::string choice_note = set.active ? std::string("active") : std::string();
    if (!note.empty()) {
      choice_note += choice_note.empty() ? note : std::format(", {}", note);
    }
    row.option.choices.push_back(
        {.label = store->LabelOf(set), .values = {{"saves.active", value}}, .note = choice_note});
    row.ids.push_back(set.id);
  }
  return row;
}

std::string CountPacks(const std::filesystem::path& folder) {
  std::error_code ec;
  if (folder.empty()) {
    return "none installed";
  }
  if (!std::filesystem::is_directory(folder, ec)) {
    return std::format("folder missing ({})", rex::string::PathToUTF8(folder.filename()));
  }
  size_t count = 0;
  for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end;
       it.increment(ec)) {
    ++count;
  }
  return count == 0 ? std::string("none installed")
                    : std::format("{} installed", count);
}

constexpr u32 kXex2Magic = 0x58455832;  // 'XEX2'

// The title ID in the header of an XEX2 file, before anything loads it.
std::optional<u32> ReadXexTitleId(const std::filesystem::path& file) {
  std::ifstream stream(file, std::ios::binary);
  kernel::XEXHeader header;
  if (!stream.read(reinterpret_cast<char*>(&header), sizeof(header)) ||
      header.magic != kXex2Magic || header.header_count > 1024) {
    return std::nullopt;
  }
  stream.seekg(offsetof(kernel::XEXHeader, headers));
  for (u32 i = 0; i < header.header_count; ++i) {
    kernel::XEXOptHeader entry;
    if (!stream.read(reinterpret_cast<char*>(&entry), sizeof(entry))) {
      break;
    }
    if (entry.key == kernel::kXEXHeaderExecutionInfo) {
      kernel::XEXOptExecutionInfo info;
      stream.seekg(static_cast<std::streamoff>(u32(entry.offset)));
      if (!stream.read(reinterpret_cast<char*>(&info), sizeof(info))) {
        break;
      }
      return info.title_id;
    }
  }
  return std::nullopt;
}

// The title ID in the entry executable's header, before the title loads: empty for a package or
// disc image game source, or when the file is missing.
std::optional<u32> EntryTitleId(rex::kernel::TitleRuntime& title) {
  const auto& paths = title.GetTitlePaths();
  const std::filesystem::path game_root = paths.game_root.Get();
  std::error_code ec;
  if (game_root.empty() || !std::filesystem::is_directory(game_root, ec)) {
    return std::nullopt;
  }
  std::string entry = paths.entry.Get();
  std::ranges::replace(entry, '\\', '/');
  return ReadXexTitleId(rex::platform::ResolveEntryCase(game_root, entry));
}

}  // namespace

void TitleApp::RegisterLaunchMenuDefaults() {
  launch::LaunchMenu& menu = launch::GetLaunchMenu();
  menu.Clear();
  (void)menu.AddOption({
      .id = "show_at_start",
      .label = "Show at start",
      .group = "Launch",
      .order = 900,
      .help = "Show this menu at every start. When off, hold a pad button during boot to see it.",
      .choices = {{.label = "Yes", .values = {{"launch.show_at_start", "true"}}},
                  {.label = "No", .values = {{"launch.show_at_start", "false"}}}},
      .beside_play = true,  // A tick box right of Play (Yes ticked).
  });
  menu.SetInfoLine(
      "Version",
      [] {
        std::string stamp = GetBuildStamp();
        if (stamp.starts_with("build: ")) {
          stamp.erase(0, 7);
        }
        return stamp;
      },
      0);
  menu.SetInfoLine(
      "Title update",
      [this] {
        const std::filesystem::path update = GetTitleRuntime().GetTitlePaths().update_root.Get();
        return update.empty() ? std::string()
                              : std::format("from {}", rex::string::PathToUTF8(update.filename()));
      },
      10);
  menu.SetInfoLine(
      "Add-on packs",
      [this] { return CountPacks(GetTitleRuntime().GetTitlePaths().content_install_dir.Get()); },
      20);
}

bool TitleApp::RunLaunchMenu() {
  launch::LaunchMenu& menu = launch::GetLaunchMenu();
  launch::LaunchSettings& settings = menu.GetSettings();
  if (!settings.menu.Get()) {
    return true;  // Not asked for: a development or harness run, as before.
  }
  if (settings.skip.Get()) {
    REXLOG_INFO("launch menu: skipped for this start (launch.skip)");
    return true;
  }
  ui::IUISystem* ui = FindUI();
  if (!ui || !ui->HasWindow() || IsHeadlessRequested()) {
    REXLOG_INFO("launch menu: skipped, no window");
    return true;
  }
  if (std::string reason = menu.GetSkipReason(); !reason.empty()) {
    REXLOG_INFO("launch menu: skipped, {}", reason);
    return true;
  }
  hid::IInputSystem* input = FindInput();
  // Which saves to play is not known: the menu asks, hidden or not, and does not count down.
  // Not when saves.active names them.
  const std::string choice = HeldSaveSets() && launch::GetSaveSettings().active.Get().empty()
                                 ? HeldSaveSets()->GetChoiceReason()
                                 : std::string();
  if (!settings.show_at_start.Get() && choice.empty()) {
    // Hidden by the player: a pad button held during boot brings it back.
    // The window counts from the first real pad seen: a pad may enumerate late at boot, so with
    // none yet it waits up to kPadWait longer for one (a boot with no pad is that much slower).
    // hold_check_ms 0 turns the check off.
    constexpr f64 kPadWait = 1.0;
    const f64 window = settings.hold_check_ms.Get() / 1000.0;
    const f64 start = MenuNow();
    f64 until = start + window;
    bool pad_seen = false;
    bool held = false;
    while (window > 0.0) {
      // The title's view: ReadUIPad leaves out what is held since the pad connected.
      const ui::MenuPads pads = ui::ReadMenuPads(input, ui::PadView::kTitle);
      held = pads.buttons != 0;
      if (!pad_seen && pads.any_pad) {
        pad_seen = true;
        until = std::max(until, MenuNow() + window);
      }
      const f64 now = MenuNow();
      const bool waiting = now < until || (!pad_seen && now < start + window + kPadWait);
      if (held || !waiting || !RunFrame()) {
        break;
      }
    }
    if (!held) {
      REXLOG_INFO("launch menu: not shown (launch.show_at_start off; hold a pad button during "
                  "boot to show it)");
      return true;
    }
    REXLOG_INFO("launch menu: shown, a pad button was held during boot");
  }

  // Stage 6: work that does not depend on the menu's settings starts now, behind it (the
  // renderer's shader compile); it reports through status lines.
  const std::optional<u32> title_id = EntryTitleId(GetTitleRuntime());
  if (title_id) {
    REXLOG_INFO("launch menu: opening (title ID {:08X})", *title_id);
  } else {
    REXLOG_INFO("launch menu: opening (title ID not readable before the title loads)");
  }
  menu.RunOpenHooks({.title_id = title_id});

  // Save sets: the store opens here, first registering today's saves as "Main save". Its lock is
  // kept while the game runs.
  menu.RemoveOption("import_saves");
  menu.RemoveOption(kSaveSetRow);
  std::string store_error;
  if (!HeldSaveSets()) {
    if (auto opened = saves::SaveSetStore::Open(REX_PATHS().user_root.Get(), 2.0,
                                                SaveSetsState().default_player_name)) {
      HeldSaveSets() = std::move(*opened);
    } else {
      store_error = opened.error().message;
      REXLOG_WARN("save sets: not available, {}", store_error);
    }
  }
  SaveSetsState().menu = HeldSaveSets() != nullptr;
  saves::SaveSetStore* store = HeldSaveSets().get();
  std::optional<StoreModel> model;
  if (store) {
    model.emplace(*store, REX_INTERFACE(filesystem::IFileSystemFactory),
                  GetTitleRuntime().GetTitlePaths().save_import_dir.Get(), title_id);
  }
  SaveSetRow save_row = BuildSaveSetRow(store, store_error, model ? model->WaitingCount() : 0);
  if (auto added = menu.AddOption(save_row.option); !added) {
    REXLOG_WARN("launch menu: no Save set row, {}", added.error().message);
  }
  if (model && model->WaitingCount() > 0) {
    REXLOG_INFO("launch menu: {} save(s) waiting to be imported", model->WaitingCount());
  }
  std::vector<launch::LaunchOption> options = menu.GetOptions();
  menu.RefreshBase(REX_SETTINGS());
  const auto base = menu.GetBase();
  const launch::SettingLookup lookup = launch::RegistryLookup(REX_SETTINGS());
  std::vector<launch::LaunchRow> rows;
  for (const launch::LaunchOption& option : options) {
    rows.push_back(launch::EvaluateRow(option, lookup, base));
  }
  std::string title = settings.title_name.Get();
  if (title.empty()) {
    title = ui->GetSettings().title.Get();
  }
  if (title.empty()) {
    title = GetName();
  }
  // The first time the menu is seen it waits for the player: after a long first-run install they
  // may not be at the screen, and nothing has been chosen yet. The player's file says it was seen.
  const std::filesystem::path user_file = REX_PATHS().user_config_file.Get();
  std::error_code user_ec;
  const bool first_time = !user_file.empty() && !std::filesystem::exists(user_file, user_ec);
  const i32 timeout = first_time || !choice.empty() ? 0 : settings.menu_timeout.Get();
  launch::LaunchMenuState state(std::move(rows), timeout, MenuNow());
  std::unique_ptr<SaveSetsPage> page;
  // The set the row shows, or one by its id (the page's pick).
  const auto player_of = [&](std::string_view set_id) -> LaunchMenuPlayer {
    std::string id(set_id);
    for (size_t i = 0; id.empty() && i < state.GetRows().size(); ++i) {
      const i32 value = state.GetValue(i);
      if (state.GetRows()[i].id == kSaveSetRow && value >= 0 &&
          static_cast<size_t>(value) < save_row.ids.size()) {
        id = save_row.ids[static_cast<size_t>(value)];
      }
    }
    if (!store) {
      return {};
    }
    const saves::SetInfo* set = store->Find(id.empty() ? store->GetActiveId() : id);
    return set ? LaunchMenuPlayer{.name = saves::PlayerNameOf(*set), .set = set->name}
               : LaunchMenuPlayer{};
  };
  if (const std::string accent = settings.accent.Get(); !ui::ParseMenuColor(accent)) {
    REXLOG_WARN("launch menu: launch.accent '{}' is no #RRGGBB colour; {} is used", accent,
                ui::kDefaultMenuAccent);
  }
  std::vector<std::pair<std::string, std::string>> info_lines = menu.GetInfoLines();
  if (!choice.empty()) {
    info_lines.emplace_back("Choose a save set", choice);
  }
  LaunchMenuDialog dialog(
      state,
      {.title = title,
       .info = std::move(info_lines),
       .player = player_of,
       .waiting = [&model] { return model ? model->WaitingCount() : size_t{0}; }},
      page);
  std::atomic<bool> connected{false};
  ScopeGuard connection;
  if (input) {
    connection = input->OnConnectionChange([&connected](u32, bool now_connected) {
      if (now_connected) {
        connected.store(true, std::memory_order_relaxed);
      }
    });
    input->SetPointerMode(PointerMode::kHidden);
  }
  ScopeGuard shown = ui->AddDialog(dialog);
  REXLOG_INFO("launch menu: shown ({} rows, countdown {} s)", state.GetRows().size(),
              timeout);
  ui::MenuPadReader reader;
  ui::MenuExtraKeys extra_keys;
  while (state.IsOpen()) {
    const f64 now = MenuNow();
    // As a prompt reads them: what a pad holds as it connects, or as the focus returns, is no key.
    const ui::MenuPads pads = ui::ReadMenuPads(input, ui::PadView::kUI);
    // A real pad seen (it may come with no connection event, as with a keyboard on user 0);
    // PadConnected acts on the first one only.
    if (pads.any_pad) {
      state.PadConnected(now);
    }
    if (connected.exchange(false, std::memory_order_relaxed)) {
      state.PadConnected(now);
    }
    // A button already held at open (the one that brought the menu back) is not a press.
    bool other = false;
    std::vector<launch::MenuKey> keys = reader.Read(pads, now, &other);
    if (page && page->IsOpen()) {
      // The on-screen keyboard's own pad keys: X, the shoulders and the triggers.
      for (const launch::MenuKey key : extra_keys.Read(pads, reader.GetPressed())) {
        keys.push_back(key);
      }
      for (const launch::MenuKey key : keys) {
        page->Press(key);
      }
      if (!keys.empty() || other) {
        state.Touch(now);
      }
    } else {
      (void)extra_keys.Read(pads, 0);
      for (const launch::MenuKey key : keys) {
        state.Press(key, now);
      }
      if (other) {
        state.Touch(now);
      }
    }
    if (const std::optional<size_t> asked = state.TakePageRequest();
        asked && model && !page && state.GetRows()[*asked].id == kSaveSetRow) {
      const i32 value = state.GetValue(*asked);
      const std::string picked = value >= 0 && static_cast<size_t>(value) < save_row.ids.size()
                                     ? save_row.ids[static_cast<size_t>(value)]
                                     : store->GetActiveId();
      page = std::make_unique<SaveSetsPage>(*model, picked);
      REXLOG_INFO("launch menu: Game management opened");
    }
    if (page && !page->IsOpen()) {
      // The page may have added, renamed or removed sets: the row is built again, showing the
      // set picked for this start.
      const std::string picked = page->GetPicked();
      page.reset();
      menu.RemoveOption(kSaveSetRow);
      save_row = BuildSaveSetRow(store, store_error, model->WaitingCount());
      if (auto added = menu.AddOption(save_row.option); !added) {
        REXLOG_WARN("launch menu: the Save set row was not rebuilt, {}", added.error().message);
      }
      options = menu.GetOptions();
      for (size_t i = 0; i < options.size(); ++i) {
        if (options[i].id != kSaveSetRow) {
          continue;
        }
        i32 value = -1;
        for (size_t c = 0; c < save_row.ids.size(); ++c) {
          value = save_row.ids[c] == picked ? static_cast<i32>(c) : value;
        }
        state.ReplaceRow(i, launch::EvaluateRow(options[i], lookup, base), value);
      }
      REXLOG_INFO("launch menu: Game management closed (for this start: {})", picked);
    }
    state.Tick(now);
    if (!state.IsOpen() || !RunFrame()) {
      break;
    }
  }
  shown = {};
  connection = {};
  if (input) {
    input->SetPointerMode(PointerMode::kFree);
    // The press that started the game is not handed to the title as a press of its own.
    for (u32 user = 0; user < 4; ++user) {
      (void)input->TakePadPresses(user);
    }
  }
  if (state.IsOpen() || IsShutdownRequested()) {
    REXLOG_INFO("launch menu: closed by a shutdown request");
    return false;
  }

  std::vector<std::string> warnings;
  const SaveSelection selection = launch::ApplyChoices(state, options, REX_SETTINGS(), &warnings);
  for (const std::string& warning : warnings) {
    REXLOG_WARN("launch menu: {}", warning);
  }
  REXLOG_INFO("launch menu: started with {} ({})", launch::DescribeChoices(state),
              state.GetOutcome() == launch::LaunchMenuState::Outcome::kTimeout ? "countdown"
                                                                               : "Play");
  if (!selection.write.empty() || !selection.remove.empty()) {
    const std::filesystem::path file = REX_PATHS().user_config_file.Get();
    if (file.empty()) {
      REXLOG_INFO("launch menu: not saved, app.user_config_file is empty");
    } else {
      std::error_code ec;
      std::filesystem::create_directories(file.parent_path(), ec);
      if (auto saved = REX_SETTINGS().Save(file, selection); !saved) {
        REXLOG_WARN("launch menu: could not save {}: {}", rex::string::PathToUTF8(file),
                    saved.error().GetDescription());
      } else {
        REXLOG_INFO("launch menu: saved {} (written: {}; back to default: {})",
                    rex::string::PathToUTF8(file), selection.write.size(),
                    selection.remove.size());
      }
    }
  }
  // Nothing changed on the first time: leave an empty file, so the next start counts down.
  if (first_time && !std::filesystem::exists(user_file, user_ec)) {
    std::filesystem::create_directories(user_file.parent_path(), user_ec);
    if (!std::ofstream(user_file)) {
      REXLOG_WARN("launch menu: could not write {}", rex::string::PathToUTF8(user_file));
    }
  }
  if (state.NeedsRestart() && !detail::CanRelaunchProcess()) {
    REXLOG_WARN("launch menu: a changed setting applies on the next start, and this process "
                "cannot restart itself; starting the title now");
  } else if (state.NeedsRestart()) {
    std::vector<std::string> args(GetCommandLine().GetAll().begin(),
                                  GetCommandLine().GetAll().end());
    REXLOG_INFO("launch menu: a changed setting applies on the next start, restarting");
    // The set for this start is made active first, so the new process finds it on disk. If it
    // cannot be, there is no restart: the launch stops with the reason (LaunchTitle).
    if (std::string stop = ApplySaveSetChoice(); !stop.empty()) {
      REXLOG_ERROR("launch menu: not restarting, {}", stop);
      return true;
    }
    args = WithoutSaveSetArguments(args);
    // Not saved to the player's file, so the next process is told on its command line.
    if (GetTitleRuntime().GetTitlePaths().import_saves.Get()) {
      args.push_back("--title.import_saves=true");
    }
    ::rex::app::RequestRestart(launch::RestartArguments(args));
    return false;
  }
  return true;
}

std::string TitleApp::HoldSaveSets() {
  SaveSetsState() = {};
  SaveSetsState().default_player_name =
      saves::ReadDefaultPlayerName(launch::GetSaveSettings().default_player_name_file.Get());
  const std::filesystem::path root = REX_PATHS().user_root.Get();
  // A process this one replaced (a restart: launch.skip) may still hold the lock for a moment.
  const bool restarted = launch::GetLaunchMenu().GetSettings().skip.Get();
  const launch::SaveSettings& settings = launch::GetSaveSettings();
  const std::string game = settings.game_name.Get();
  const auto central = saves::ResolveCentralFolder(settings.root.Get(), settings.root_file.Get(),
                                                   game.empty() ? GetName() : game);
  if (!central) {
    REXLOG_ERROR("save sets: no central folder, {}", central.error().message);
    return std::format("The folder for saves cannot be used: {}. Nothing was started.",
                       central.error().message);
  }
  if (!central->empty()) {
    auto opened = saves::SaveSetStore::Open(root, restarted ? 10.0 : 2.0,
                                            SaveSetsState().default_player_name, *central);
    if (!opened) {
      REXLOG_ERROR("save sets: '{}' cannot be used, {}", rex::string::PathToUTF8(*central),
                   opened.error().message);
      return std::format("The saves in {} cannot be used: {}. Nothing was started.",
                         rex::string::PathToUTF8(*central), opened.error().message);
    }
    HeldSaveSets() = std::move(*opened);
    return {};
  }
  const bool pending = saves::SaveSetStore::HasPendingSwitch(root);
  std::error_code ec;
  if (!pending && !std::filesystem::is_directory(root / saves::kSavesDirName, ec)) {
    return {};  // No save sets yet: nothing is read, written or held.
  }
  if (pending) {
    REXLOG_INFO("save sets: a switch was cut off at the last start; finishing it");
  }
  auto opened = saves::SaveSetStore::Open(root, pending || restarted ? 10.0 : 2.0,
                                          SaveSetsState().default_player_name);
  if (!opened) {
    if (pending) {
      REXLOG_ERROR("save sets: the switch cut off at the last start cannot be finished, {}",
                   opened.error().message);
      return std::format(
          "A change of save set was cut off and cannot be finished ({}). The "
          "saves are all kept in {}; the game does not start until this is solved.",
          opened.error().message, rex::string::PathToUTF8(root));
    }
    if (saves::IsInUse(opened.error())) {
      // Running unheld would let the other window switch sets under this one (its switch
      // renames the folders this game has open), so the start stops instead.
      REXLOG_ERROR("save sets: not held for this run, {}", opened.error().message);
      return std::format(
          "The save sets in {} cannot be used now ({}). If another game window is "
          "open, close it and start again.",
          rex::string::PathToUTF8(root), opened.error().message);
    }
    // They cannot be opened at all here (no permission, a read-only disk, a store that cannot
    // be repaired): no other process can take their lock either, so the game runs on the live
    // saves as they are, without a switch.
    REXLOG_ERROR(
        "save sets: '{}' cannot be used ({}); the game runs on the live saves without "
        "save sets",
        rex::string::PathToUTF8(root / saves::kSavesDirName), opened.error().message);
    return {};
  }
  HeldSaveSets() = std::move(*opened);
  return {};
}

void TitleApp::UseSaveFolder(rex::kernel::TitleRuntime& title) {
  const saves::SaveSetStore* store = HeldSaveSets().get();
  const bool central = store && store->IsCentral();
  title.SetSaveRoot(central ? store->GetLiveRoot() : std::filesystem::path());
  if (central) {
    REXLOG_INFO("title: saves in '{}'", rex::string::PathToUTF8(store->GetLiveRoot()));
  }
}

std::string TitleApp::ActivePlayerName() const {
  const saves::SaveSetStore* store = HeldSaveSets().get();
  if (store && store->IsCentral()) {
    const saves::SetInfo* set = store->Find(store->GetActiveId());
    return set ? saves::PlayerNameOf(*set) : std::string(saves::kDefaultPlayerName);
  }
  return saves::ReadActivePlayerName(REX_PATHS().user_root.Get());
}

std::string TitleApp::ApplySaveSetChoice() {
  SaveSetsRun& run = SaveSetsState();
  if (!run.stop.empty()) {
    return run.stop;
  }
  const std::string wanted = launch::GetSaveSettings().active.Get();
  const bool central = run.store && run.store->IsCentral();
  if (wanted.empty() && !run.menu && !central) {
    // Not asked for, and no menu: no switch. The set about to be played is still marked, which
    // locks its player name.
    if (run.store) {
      run.store->MarkPlayed(run.store->GetActiveId());
    }
    return {};
  }
  const auto stop = [&run, &wanted](const std::string& why) {
    REXLOG_ERROR("save sets: the set for this start ('{}') is not active, {}",
                 wanted.empty() ? std::string("the active one") : wanted, why);
    run.stop = std::format(
        "The save set for this start could not be made active ({}). Nothing was started, so "
        "no other saves are played or changed; see the log.",
        why);
    return run.stop;
  };
  if (!run.store) {
    auto opened = saves::SaveSetStore::Open(REX_PATHS().user_root.Get(), 5.0,
                                            run.default_player_name);
    if (!opened) {
      return stop(opened.error().message);
    }
    run.store = std::move(*opened);
  }
  saves::SaveSetStore& store = *run.store;
  if (wanted.empty() && !run.menu && !store.GetChoiceReason().empty()) {
    return stop(std::format("{}. Choose one in the launch menu, or with saves.active",
                            store.GetChoiceReason()));
  }
  if (auto applied = saves::ApplyChoice(store, wanted); !applied) {
    return stop(applied.error().message);
  }
  const saves::SetInfo* playing = store.Find(store.GetActiveId());
  REXLOG_INFO("save sets: playing '{}' ({})", playing ? playing->name : std::string("?"),
              store.GetActiveId());
  return {};
}

}  // namespace rex::app
