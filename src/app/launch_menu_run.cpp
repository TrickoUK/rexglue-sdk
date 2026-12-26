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
#include <cfloat>
#include <cmath>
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

#include <imgui.h>
#include <imgui_internal.h>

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
#include <rex/ui/dialog.h>
#include <rex/ui/menu_font.h>
#include <rex/ui/menu_title.h>
#include <rex/ui/wrap_text.h>
#include <rex/ui/ui_system.h>
#include <rex/version.h>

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

// "2026-12-18 15:30:12" as "18 Dec 2026 15:30".
std::string ShortTime(std::string_view text) {
  static constexpr std::string_view kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  if (text.size() < 16) {
    return std::string(text);
  }
  const i32 month = (text[5] - '0') * 10 + (text[6] - '0');
  if (month < 1 || month > 12) {
    return std::string(text);
  }
  const std::string_view day = text[8] == '0' ? text.substr(9, 1) : text.substr(8, 2);
  return std::format("{} {} {} {}", day, kMonths[month - 1], text.substr(0, 4), text.substr(11, 5));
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
        store_.GetRoot() / std::format("{:08X}", *title_id_) / "profile", ec);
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
      waiting == 0 ? std::string()
                   : std::format("{} Xbox 360 save{} waiting", waiting, waiting == 1 ? "" : "s");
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
    std::string choice_note =
        std::format("{}player: {}", set.active ? "active, " : "", saves::PlayerNameOf(set));
    if (!note.empty()) {
      choice_note += std::format(", {}", note);
    }
    row.option.choices.push_back(
        {.label = set.name, .values = {{"saves.active", value}}, .note = choice_note});
    row.ids.push_back(set.id);
  }
  return row;
}

/** Draws the menu state; keyboard keys read here go to the state too (both on the UI thread). */
class LaunchMenuDialog final : public ui::DialogBase {
 public:
  LaunchMenuDialog(launch::LaunchMenuState& state, std::string title,
                   std::vector<std::pair<std::string, std::string>> info,
                   std::unique_ptr<SaveSetsPage>& page, std::function<size_t()> waiting)
      : state_(state),
        title_(std::move(title)),
        info_(std::move(info)),
        page_(page),
        waiting_(std::move(waiting)) {}

  bool Draw(ImGuiIO& io) override {
    if (!state_.IsOpen()) {
      return false;
    }
    // The keyboard is read once a frame, by the page while it is open, else by the main menu: an
    // Esc or Enter that closes the page is not seen by the main menu too.
    const bool on_page = page_ && page_->IsOpen();
    const std::vector<launch::MenuKey> keys =
        on_page ? ReadPageKeyboard(io) : ui::ReadMenuKeyboard();
    RouteMenuKeys(on_page ? page_.get() : nullptr, state_, keys, MenuNow());
    const ui::MenuFontScope menu_font;
    if (page_ && page_->IsOpen()) {
      DrawPage(io);
    } else {
      DrawMenu(io);
    }
    return true;
  }

 private:
  // The page's keys from a keyboard. On the on-screen keyboard typed text goes in directly,
  // Backspace erases, the arrows move the cursor, Enter is Done and Esc cancels.
  std::vector<launch::MenuKey> ReadPageKeyboard(ImGuiIO& io) {
    using launch::MenuKey;
    const f64 now = MenuNow();
    std::vector<MenuKey> keys;
    if (page_->GetView() == SaveSetsPage::View::kKeyboard) {
      // Asks the window for characters, as ImGui's own text field does.
      ImGuiPlatformImeData& ime = ImGui::GetCurrentContext()->PlatformImeData;
      ime.WantVisible = true;
      ime.WantTextInput = true;
      ime.ViewportId = ImGui::GetMainViewport()->ID;
      std::string typed;
      for (const ImWchar character : io.InputQueueCharacters) {
        if (character >= 0x20 && character < 0x7F) {
          typed.push_back(static_cast<char>(character));
        }
      }
      io.InputQueueCharacters.resize(0);
      if (!typed.empty()) {
        page_->Type(typed);
        state_.Touch(now);
      }
      static constexpr std::pair<ImGuiKey, MenuKey> kKeys[] = {
          {ImGuiKey_Backspace, MenuKey::kX},
          {ImGuiKey_LeftArrow, MenuKey::kLeftShoulder},
          {ImGuiKey_RightArrow, MenuKey::kRightShoulder},
          {ImGuiKey_Enter, MenuKey::kStart},
          {ImGuiKey_KeypadEnter, MenuKey::kStart},
          {ImGuiKey_Escape, MenuKey::kBack},
      };
      for (const auto& [key, menu_key] : kKeys) {
        const bool repeat = menu_key != MenuKey::kStart && menu_key != MenuKey::kBack;
        if (ImGui::IsKeyPressed(key, repeat)) {
          keys.push_back(menu_key);
        }
      }
    } else {
      keys = ui::ReadMenuKeyboard();
    }
    return keys;
  }

  void DrawPage(ImGuiIO& io) {
    using ui::menu_colors::kAccent;
    using ui::menu_colors::kDim;
    using ui::menu_colors::kText;
    using ui::menu_colors::kWarn;
    const ImVec2 size = io.DisplaySize;
    const f32 unit = ui::MenuUnit(size);
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui::menu_colors::kPanel);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    constexpr ImGuiWindowFlags kFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::Begin("##rex_game_management", nullptr, kFlags)) {
      ImDrawList* draw = ImGui::GetWindowDrawList();
      const f32 left = size.x * 0.12f;
      const f32 right = size.x * 0.88f;
      const auto centred = [&](const std::string& text, ImU32 colour) {
        const f32 w = ImGui::CalcTextSize(text.c_str()).x;
        ImGui::SetCursorPosX(std::max((size.x - w) * 0.5f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopStyleColor();
      };
      const auto rule = [&] {
        const f32 y = ImGui::GetCursorScreenPos().y;
        draw->AddLine(ImVec2(left, y), ImVec2(right, y), ui::menu_colors::kRule, 1.5f * unit);
        ImGui::Dummy(ImVec2(0.0f, 10.0f * unit));
      };
      const auto text_at = [&](f32 x, const std::string& text, ImU32 colour) {
        ImGui::SameLine(x);
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopStyleColor();
      };
      // `extra` makes the bar cover what follows the first line.
      const auto highlight = [&](bool focused, f32 x0, f32 x1, f32 extra = 0.0f) {
        if (focused) {
          const ImVec2 at = ImGui::GetCursorScreenPos();
          draw->AddRectFilled(
              ImVec2(x0 - 8.0f * unit, at.y - 2.0f * unit),
              ImVec2(x1 + 8.0f * unit,
                     at.y + ImGui::GetTextLineHeightWithSpacing() + extra + 2.0f * unit),
              IM_COL32(40, 62, 92, 255), 6.0f * unit);
        }
      };

      ui::DrawMenuTitle(title_, kText);
      ImGui::PushFont(nullptr, 20.0f * unit);
      centred("Game management: save sets", kDim);
      ImGui::PopFont();
      ImGui::Dummy(ImVec2(0.0f, 8.0f * unit));
      rule();

      const SaveSetsPage::View view = page_->GetView();
      std::string legend;
      if (view == SaveSetsPage::View::kKeyboard) {
        DrawKeyboard(*page_->GetKeyboard(), unit, left, right);
        legend = std::format(
            "A: type   X: backspace   Y: space   LT: shift   RT: symbols   LB/RB: cursor   "
            "Start: done   B: {}",
            page_->IsSecondStep() ? "back" : "cancel");
      } else {
        // The list, scrolled to keep the focus in view.
        ImGui::PushFont(nullptr, 22.0f * unit);
        const auto& sets = page_->GetSets();
        // Two lines a set: a name and a "copy of <name>" note can each be 32 characters or more,
        // so one line has no room for both beside the play time.
        const i32 shown = 6;
        const i32 count = static_cast<i32>(sets.size());
        const i32 first = std::clamp(page_->GetFocus() - shown / 2, 0, std::max(count - shown, 0));
        if (first > 0) {
          centred(std::format("{} more above", first), kDim);
        }
        for (i32 i = first; i < std::min(count, first + shown); ++i) {
          const saves::SetInfo& set = sets[static_cast<size_t>(i)];
          ImGui::PushFont(nullptr, 17.0f * unit);
          const f32 second_line = ImGui::GetTextLineHeightWithSpacing();
          ImGui::PopFont();
          highlight(page_->GetFocus() == i, left, right, second_line);
          ImGui::SetCursorPosX(left + 16.0f * unit);
          ImGui::PushStyleColor(ImGuiCol_Text, kText);
          ImGui::TextUnformatted(set.name.c_str());
          ImGui::PopStyleColor();
          std::string mark;
          if (set.active) {
            mark = "ACTIVE";
          }
          if (set.id == page_->GetPicked() && !set.active) {
            mark = "FOR THIS START *";
          }
          if (!mark.empty()) {
            text_at(right - 16.0f * unit - ImGui::CalcTextSize(mark.c_str()).x, mark, kAccent);
          }
          std::string about = set.last_played.empty()
                                  ? std::string("     never played")
                                  : std::format("     played {}", ShortTime(set.last_played));
          if (!set.source_note.empty()) {
            about += std::format("     {}", set.source_note);
          }
          ImGui::PushFont(nullptr, 17.0f * unit);
          ImGui::SetCursorPosX(left + 32.0f * unit);
          ImGui::PushStyleColor(ImGuiCol_Text, kText);
          ImGui::TextUnformatted(std::format("Player: {}", saves::PlayerNameOf(set)).c_str());
          ImGui::PopStyleColor();
          ImGui::SameLine(0.0f, 0.0f);
          ImGui::PushStyleColor(ImGuiCol_Text, kDim);
          ImGui::TextUnformatted(about.c_str());
          ImGui::PopStyleColor();
          ImGui::PopFont();
        }
        if (first + shown < count) {
          centred(std::format("{} more below", count - first - shown), kDim);
        }
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, 4.0f * unit));
        rule();
        ImGui::PushFont(nullptr, 22.0f * unit);
        highlight(page_->IsNewFocused(), left, right);
        ImGui::SetCursorPosX(left + 16.0f * unit);
        ImGui::TextUnformatted("New empty save set");
        highlight(page_->IsImportFocused(), left, right);
        ImGui::SetCursorPosX(left + 16.0f * unit);
        ImGui::TextUnformatted("Import from Xbox 360");
        if (const size_t waiting = waiting_ ? waiting_() : 0; waiting > 0) {
          text_at(size.x * 0.58f, std::format("{} save{} waiting", waiting, waiting == 1 ? "" : "s"),
                  kWarn);
        }
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, 4.0f * unit));
        rule();
        ImGui::PushFont(nullptr, 18.0f * unit);
        if (std::string details = page_->GetDetails(); !details.empty()) {
          ImGui::SetCursorPosX(left);
          ImGui::PushStyleColor(ImGuiCol_Text, kDim);
          ImGui::PushTextWrapPos(right);
          ImGui::TextWrapped("%s", details.c_str());
          ImGui::PopTextWrapPos();
          ImGui::PopStyleColor();
        }
        if (!page_->GetStatus().empty()) {
          ImGui::SetCursorPosX(left);
          ImGui::PushStyleColor(ImGuiCol_Text, page_->IsStatusError() ? kWarn : kAccent);
          ImGui::PushTextWrapPos(right);
          ImGui::TextWrapped("%s", page_->GetStatus().c_str());
          ImGui::PopTextWrapPos();
          ImGui::PopStyleColor();
        }
        ImGui::PopFont();
        legend = "A: options     B: back to the menu";
        if (view != SaveSetsPage::View::kList) {
          DrawChoices(view, size, unit);
          legend = "A: choose     B: cancel";
        }
      }
      ImGui::PushFont(nullptr, 17.0f * unit);
      ImGui::SetCursorPosY(size.y - 40.0f * unit);
      centred(legend, kDim);
      ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
  }

  // The action list, confirmation and import choices, in a box over the list.
  void DrawChoices(SaveSetsPage::View view, const ImVec2& size, f32 unit) {
    using ui::menu_colors::kDim;
    using ui::menu_colors::kText;
    using ui::menu_colors::kWarn;
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    std::vector<std::pair<std::string, ImU32>> lines;
    lines.emplace_back(page_->GetPrompt(), kText);
    if (!page_->GetChoiceNote().empty()) {
      lines.emplace_back(page_->GetChoiceNote(), kDim);
    }
    if (view == SaveSetsPage::View::kImport) {
      const SaveSetsImport& waiting = page_->GetImport();
      for (const std::string& line : waiting.lines) {
        lines.emplace_back(line, kDim);
      }
      if (waiting.ignored > 0) {
        lines.emplace_back(std::format("{} package{} for other games, profiles or add-ons are "
                                       "left where they are.",
                                       waiting.ignored, waiting.ignored == 1 ? "" : "s"),
                           kDim);
      }
      if (waiting.partial) {
        lines.emplace_back(
            "This game also keeps progress in its profile, which is not imported: only "
            "its saved games are.",
            kWarn);
      }
    }
    const f32 font = 22.0f * unit;
    const f32 line_h = font * 1.4f;
    const auto& choices = page_->GetChoices();
    const f32 w = size.x * 0.64f;
    // Long lines wrap inside the box (draw list text does not wrap by itself).
    const f32 text_w = w - 48.0f * unit;
    ImFont* face = ImGui::GetFont();
    const auto measure = [&](std::string_view s) {
      return face->CalcTextSizeA(font, FLT_MAX, 0.0f, s.data(), s.data() + s.size()).x;
    };
    std::vector<std::pair<std::string, ImU32>> wrapped;
    for (const auto& [text, colour] : lines) {
      for (std::string& part : ui::WrapText(text, text_w, measure)) {
        wrapped.emplace_back(std::move(part), colour);
      }
    }
    lines = std::move(wrapped);
    const f32 h = line_h * static_cast<f32>(lines.size() + choices.size()) + 40.0f * unit;
    const ImVec2 p0((size.x - w) * 0.5f, (size.y - h) * 0.5f);
    draw->AddRectFilled(p0, ImVec2(p0.x + w, p0.y + h), IM_COL32(24, 28, 36, 255), 10.0f * unit);
    draw->AddRect(p0, ImVec2(p0.x + w, p0.y + h), ui::menu_colors::kRule, 10.0f * unit, 0,
                  1.5f * unit);
    f32 y = p0.y + 16.0f * unit;
    for (const auto& [text, colour] : lines) {
      draw->AddText(nullptr, font, ImVec2(p0.x + 24.0f * unit, y), colour, text.c_str());
      y += line_h;
    }
    for (size_t i = 0; i < choices.size(); ++i) {
      const bool focused = static_cast<i32>(i) == page_->GetChoiceFocus();
      const bool locked = page_->IsChoiceLocked(static_cast<i32>(i));
      if (focused) {
        draw->AddRectFilled(ImVec2(p0.x + 16.0f * unit, y - 2.0f * unit),
                            ImVec2(p0.x + w - 16.0f * unit, y + line_h - 4.0f * unit),
                            // Grey text cannot be read on the bright bar: a locked row gets the
                            // main menu's darker one.
                            locked ? IM_COL32(40, 62, 92, 255) : ui::menu_colors::kButtonFocused,
                            6.0f * unit);
      }
      draw->AddText(nullptr, font, ImVec2(p0.x + 40.0f * unit, y), locked ? kDim : kText,
                    choices[i].c_str());
      y += line_h;
    }
  }

  void DrawKeyboard(const NameKeyboard& keyboard, f32 unit, f32 left, f32 right) {
    using ui::menu_colors::kDim;
    using ui::menu_colors::kText;
    using ui::menu_colors::kWarn;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    ImGui::PushFont(nullptr, 24.0f * unit);
    ImGui::SetCursorPosX(left);
    ImGui::TextUnformatted(keyboard.GetTitle().c_str());
    if (!keyboard.GetHint().empty()) {
      ImGui::PushFont(nullptr, 18.0f * unit);
      ImGui::SetCursorPosX(left);
      ImGui::TextColored(ImColor(kDim), "%s", keyboard.GetHint().c_str());
      ImGui::PopFont();
    }
    std::string shown = keyboard.GetText();
    size_t at = 0;
    for (size_t chars = 0; at < shown.size() && chars < keyboard.GetCursor(); ++chars) {
      do {
        ++at;
      } while (at < shown.size() && (static_cast<u8>(shown[at]) & 0xC0) == 0x80);
    }
    shown.insert(at, "|");
    ImGui::SetCursorPosX(left);
    ImGui::TextUnformatted(std::format("Name:  {}", shown).c_str());
    ImGui::SameLine(right - 90.0f * unit);
    ImGui::TextColored(ImColor(kDim), "%zu / %zu", keyboard.GetLength(), keyboard.GetMaxLength());
    ImGui::PopFont();
    ImGui::PushFont(nullptr, 18.0f * unit);
    ImGui::SetCursorPosX(left);
    ImGui::TextColored(ImColor(kWarn), "%s", keyboard.GetError().c_str());
    std::string mode = keyboard.IsShift() ? "Shift on" : "";
    if (keyboard.IsSymbols()) {
      mode += mode.empty() ? "Symbols" : ", symbols";
    }
    ImGui::SetCursorPosX(left);
    ImGui::TextColored(ImColor(kDim), "%s", mode.c_str());
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0.0f, 8.0f * unit));

    const f32 key_h = 46.0f * unit;
    const f32 font = 24.0f * unit;
    f32 y = ImGui::GetCursorScreenPos().y;
    for (u32 row = 0; row < NameKeyboard::kRows; ++row) {
      const u32 keys = NameKeyboard::GetKeyCount(row);
      const f32 w = (right - left) / static_cast<f32>(keys);
      for (u32 key = 0; key < keys; ++key) {
        const bool focused = keyboard.GetFocusRow() == row && keyboard.GetFocusKey() == key;
        const ImVec2 p0(left + w * static_cast<f32>(key) + 3.0f * unit, y);
        const ImVec2 p1(p0.x + w - 6.0f * unit, y + key_h - 6.0f * unit);
        draw->AddRectFilled(p0, p1,
                            focused ? ui::menu_colors::kButtonFocused : ui::menu_colors::kButton,
                            6.0f * unit);
        const std::string label = keyboard.GetLabel(row, key);
        const ImVec2 text = ImGui::GetFont()->CalcTextSizeA(font, FLT_MAX, 0.0f, label.c_str());
        draw->AddText(
            nullptr, font,
            ImVec2(p0.x + (p1.x - p0.x - text.x) * 0.5f, p0.y + (p1.y - p0.y - text.y) * 0.5f),
            kText, label.c_str());
      }
      y += key_h;
    }
    ImGui::SetCursorScreenPos(ImVec2(left, y + 8.0f * unit));
  }

  void DrawMenu(ImGuiIO& io) {
    const ImVec2 size = io.DisplaySize;
    const f32 unit = ui::MenuUnit(size);
    const f64 now = MenuNow();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ui::menu_colors::kPanel);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    constexpr ImGuiWindowFlags kFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::Begin("##rex_launch_menu", nullptr, kFlags)) {
      using ui::menu_colors::kAccent;
      using ui::menu_colors::kDim;
      using ui::menu_colors::kText;
      using ui::menu_colors::kWarn;
      ImDrawList* draw = ImGui::GetWindowDrawList();
      const auto centred = [&](const std::string& text, ImU32 colour) {
        const f32 w = ImGui::CalcTextSize(text.c_str()).x;
        ImGui::SetCursorPosX(std::max((size.x - w) * 0.5f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopStyleColor();
      };
      const f32 left = size.x * 0.14f;
      const f32 value_x = size.x * 0.44f;
      const f32 right = size.x * 0.86f;

      ui::DrawMenuTitle(title_, kText);
      // The first info line (the version) on its own, the rest side by side under it.
      ImGui::PushFont(nullptr, 17.0f * unit);
      std::string shared;
      for (size_t i = 0; i < info_.size(); ++i) {
        const std::string line = std::format("{}: {}", info_[i].first, info_[i].second);
        if (i == 0) {
          centred(line, kDim);
        } else {
          shared += shared.empty() ? line : "      " + line;
        }
      }
      if (!shared.empty()) {
        centred(shared, kDim);
      }
      ImGui::PopFont();
      ImGui::Dummy(ImVec2(0.0f, 8.0f * unit));
      const auto rule = [&] {
        const f32 y = ImGui::GetCursorScreenPos().y;
        draw->AddLine(ImVec2(left, y), ImVec2(right, y), ui::menu_colors::kRule, 1.5f * unit);
        ImGui::Dummy(ImVec2(0.0f, 12.0f * unit));
      };
      rule();

      ImGui::PushFont(nullptr, 22.0f * unit);
      const auto& rows = state_.GetRows();
      std::string group;
      for (size_t i = 0; i < rows.size(); ++i) {
        const launch::LaunchRow& row = rows[i];
        if (row.beside_play) {
          continue;  // A tick box beside Play, drawn there.
        }
        if (row.group != group) {
          group = row.group;
          ImGui::PushFont(nullptr, 18.0f * unit);
          ImGui::SetCursorPosX(left);
          ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
          ImGui::TextUnformatted(group.c_str());
          ImGui::PopStyleColor();
          ImGui::PopFont();
        }
        const bool focused = state_.GetFocus() == static_cast<i32>(i);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const f32 h = ImGui::GetTextLineHeightWithSpacing() + 4.0f * unit;
        if (focused) {
          draw->AddRectFilled(ImVec2(left - 8.0f * unit, at.y - 2.0f * unit),
                              ImVec2(right + 8.0f * unit, at.y + h - 4.0f * unit),
                              IM_COL32(40, 62, 92, 255), 6.0f * unit);
        }
        // Greyed out: locked, or of no use with what another row shows.
        const bool locked = !row.locked.empty() || !state_.IsEnabled(i);
        ImGui::SetCursorPosX(left + 24.0f * unit);
        ImGui::PushStyleColor(ImGuiCol_Text, locked ? kDim : kText);
        ImGui::TextUnformatted(row.label.c_str());
        ImGui::SameLine(value_x);
        const i32 value = state_.GetValue(i);
        const std::string shown =
            value >= 0 ? row.labels[static_cast<size_t>(value)] : row.custom;
        if (locked) {
          ImGui::TextUnformatted(shown.c_str());
        } else {
          const bool first = value == 0;
          const bool last = value == static_cast<i32>(row.labels.size()) - 1;
          ImGui::TextColored(ImColor(first ? IM_COL32(70, 74, 82, 255) : kDim), "<");
          ImGui::SameLine();
          ImGui::TextUnformatted(std::format(" {} ", shown).c_str());
          ImGui::SameLine();
          ImGui::TextColored(ImColor(last ? IM_COL32(70, 74, 82, 255) : kDim), ">");
        }
        ImGui::PopStyleColor();
        std::string tail;
        if (locked) {
          if (!row.locked.empty()) {
            tail = std::format("({})", row.locked);
          }
        } else if (value >= 0 && !row.notes[static_cast<size_t>(value)].empty()) {
          tail = std::format("({})", row.notes[static_cast<size_t>(value)]);
        }
        if (row.restart) {
          tail += tail.empty() ? "[restart]" : " [restart]";
        }
        if (state_.IsChanged(i)) {
          tail += tail.empty() ? "*" : " *";
        }
        if (!tail.empty()) {
          ImGui::SameLine();
          ImGui::PushFont(nullptr, 16.0f * unit);
          ImGui::TextColored(ImColor(locked ? kDim : kWarn), "  %s", tail.c_str());
          ImGui::PopFont();
        }
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + h));
      }
      ImGui::PopFont();
      ImGui::Dummy(ImVec2(0.0f, 8.0f * unit));
      rule();

      // Play, and the tick boxes beside it (LaunchRow::beside_play) to its right.
      ImGui::PushFont(nullptr, 30.0f * unit);
      const std::string play = "Play";
      const ImVec2 text = ImGui::CalcTextSize(play.c_str());
      const f32 bw = std::max(text.x + 80.0f * unit, size.x * 0.18f);
      const f32 bh = text.y + 18.0f * unit;
      const ImVec2 b0((size.x - bw) * 0.5f, ImGui::GetCursorScreenPos().y);
      const bool play_focused = state_.IsPlayFocused();
      draw->AddRectFilled(b0, ImVec2(b0.x + bw, b0.y + bh),
                          play_focused ? ui::menu_colors::kButtonFocused : ui::menu_colors::kButton,
                          8.0f * unit);
      draw->AddText(nullptr, 30.0f * unit,
                    ImVec2(b0.x + (bw - text.x) * 0.5f, b0.y + (bh - text.y) * 0.5f), kText,
                    play.c_str());
      ImGui::PopFont();
      {
        const f32 font = 20.0f * unit;
        const f32 box = 20.0f * unit;
        f32 x = b0.x + bw + 28.0f * unit;
        for (size_t i = 0; i < rows.size(); ++i) {
          const launch::LaunchRow& row = rows[i];
          if (!row.beside_play) {
            continue;
          }
          const bool focused = state_.GetFocus() == static_cast<i32>(i);
          const bool locked = !row.locked.empty() || !state_.IsEnabled(i);
          const bool ticked = state_.GetValue(i) == 0;
          std::string label = row.label;
          if (state_.IsChanged(i)) {
            label += " *";
          }
          const ImVec2 label_size =
              ImGui::GetFont()->CalcTextSizeA(font, FLT_MAX, 0.0f, label.c_str());
          const f32 w = box + 10.0f * unit + label_size.x;
          const f32 cy = b0.y + bh * 0.5f;
          if (focused) {
            draw->AddRectFilled(ImVec2(x - 10.0f * unit, b0.y),
                                ImVec2(x + w + 10.0f * unit, b0.y + bh), IM_COL32(40, 62, 92, 255),
                                6.0f * unit);
          }
          const ImVec2 q0(x, cy - box * 0.5f);
          const ImVec2 q1(x + box, cy + box * 0.5f);
          draw->AddRect(q0, q1, locked ? kDim : kText, 3.0f * unit, 0, 2.0f * unit);
          if (ticked) {
            const ImVec2 tick[3] = {ImVec2(q0.x + box * 0.22f, cy),
                                    ImVec2(q0.x + box * 0.42f, q1.y - box * 0.24f),
                                    ImVec2(q1.x - box * 0.2f, q0.y + box * 0.24f)};
            draw->AddPolyline(tick, 3, locked ? kDim : kAccent, 0, 3.0f * unit);
          }
          draw->AddText(nullptr, font, ImVec2(x + box + 10.0f * unit, cy - label_size.y * 0.5f),
                        locked ? kDim : (state_.IsChanged(i) ? kWarn : kText), label.c_str());
          x += w + 32.0f * unit;
        }
      }
      ImGui::Dummy(ImVec2(0.0f, bh + 14.0f * unit));

      ImGui::PushFont(nullptr, 18.0f * unit);
      std::string help = "Start the game with these settings.";
      if (!play_focused) {
        const launch::LaunchRow& row = rows[static_cast<size_t>(state_.GetFocus())];
        help = row.help;
        if (row.beside_play && !row.locked.empty()) {
          help = std::format("{} ({})", help, row.locked);
        }
      }
      if (state_.IsConfirmingDefaults()) {
        centred("Press Y again to set every row to its default.", kWarn);
      } else {
        centred(help, kDim);
      }
      ImGui::PopFont();

      // Work going on behind the menu (stage 6: the renderer's shader compile), in the space
      // between the help text and the countdown: one line each, with a bar when it reports a
      // fraction. Never above the end of the help text (a tall menu or a long help line pushed
      // the old fixed position over it); the countdown and the legend move down if needed.
      f32 bottom_y = ImGui::GetCursorPosY() + 16.0f * unit;
      const std::vector<launch::LaunchStatus> status = launch::GetLaunchMenu().GetStatusLines();
      if (!status.empty()) {
        ImGui::PushFont(nullptr, 18.0f * unit);
        const f32 line_h = ImGui::GetTextLineHeightWithSpacing() + 10.0f * unit;
        f32 y = std::max(bottom_y, size.y - 150.0f * unit - line_h * static_cast<f32>(status.size() - 1));
        for (const launch::LaunchStatus& line : status) {
          ImGui::SetCursorPosY(y);
          centred(line.text, kDim);
          if (line.fraction >= 0.0f) {
            const f32 bar_w = size.x * 0.30f;
            const f32 x0 = (size.x - bar_w) * 0.5f;
            const f32 y0 = ImGui::GetCursorScreenPos().y + 2.0f * unit;
            const f32 fill = std::clamp(line.fraction, 0.0f, 1.0f);
            draw->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + bar_w, y0 + 5.0f * unit),
                                IM_COL32(40, 44, 52, 255), 2.0f * unit);
            draw->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + bar_w * fill, y0 + 5.0f * unit),
                                kAccent, 2.0f * unit);
          }
          y += line_h;
        }
        bottom_y = y + 4.0f * unit;
        ImGui::PopFont();
      }

      // Countdown, then the button legend at the bottom, each below whatever is above it.
      if (const auto left_s = state_.GetSecondsLeft(now)) {
        ImGui::PushFont(nullptr, 24.0f * unit);
        const f32 y = std::max(bottom_y, size.y - 96.0f * unit);
        ImGui::SetCursorPosY(y);
        centred(std::format("Starting in {} s", static_cast<i32>(std::ceil(*left_s))), kWarn);
        bottom_y = ImGui::GetCursorPosY() + 6.0f * unit;
        ImGui::PopFont();
      }
      ImGui::PushFont(nullptr, 17.0f * unit);
      ImGui::SetCursorPosY(std::max(bottom_y, size.y - 44.0f * unit));
      centred("A / Start: Play     D-pad: move, change     B: undo changes     Y: defaults", kDim);
      ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
  }

  launch::LaunchMenuState& state_;
  std::string title_;
  std::vector<std::pair<std::string, std::string>> info_;
  std::unique_ptr<SaveSetsPage>& page_;
  std::function<size_t()> waiting_;
};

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
  if (!settings.show_at_start.Get()) {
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
  const i32 timeout = first_time ? 0 : settings.menu_timeout.Get();
  launch::LaunchMenuState state(std::move(rows), timeout, MenuNow());
  std::unique_ptr<SaveSetsPage> page;
  LaunchMenuDialog dialog(state, title, menu.GetInfoLines(), page,
                          [&model] { return model ? model->WaitingCount() : size_t{0}; });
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
  const bool pending = saves::SaveSetStore::HasPendingSwitch(root);
  std::error_code ec;
  if (!pending && !std::filesystem::is_directory(root / saves::kSavesDirName, ec)) {
    return {};  // No save sets yet: nothing is read, written or held.
  }
  if (pending) {
    REXLOG_INFO("save sets: a switch was cut off at the last start; finishing it");
  }
  // A process this one replaced (a restart: launch.skip) may still hold the lock for a moment.
  const bool restarted = launch::GetLaunchMenu().GetSettings().skip.Get();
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

std::string TitleApp::ApplySaveSetChoice() {
  SaveSetsRun& run = SaveSetsState();
  if (!run.stop.empty()) {
    return run.stop;
  }
  const std::string wanted = launch::GetSaveSettings().active.Get();
  if (wanted.empty() && !run.menu) {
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
  if (auto applied = saves::ApplyChoice(store, wanted); !applied) {
    return stop(applied.error().message);
  }
  const saves::SetInfo* playing = store.Find(store.GetActiveId());
  REXLOG_INFO("save sets: playing '{}' ({})", playing ? playing->name : std::string("?"),
              store.GetActiveId());
  return {};
}

}  // namespace rex::app
