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
#include <cmath>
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
#include <rex/ui/ui_system.h>
#include <rex/version.h>

#include "lifecycle.h"

namespace rex::app {

namespace {

f64 Now() {
  using namespace std::chrono;
  return duration<f64>(steady_clock::now().time_since_epoch()).count();
}

/**
 * Every pad merged: the buttons held on any, the left stick furthest from the centre. any_pad is a
 * real pad on some user: GetState answers for user 0 even with none (the neutral and keyboard
 * sources), GetPadInfo only for a real device.
 */
struct PadSample {
  bool any_pad = false;
  u16 buttons = 0;
  i32 x = 0;
  i32 y = 0;
};

PadSample ReadPads(hid::IInputSystem* input) {
  PadSample sample;
  if (!input) {
    return sample;
  }
  for (u32 user = 0; user < 4; ++user) {
    if (input->GetPadInfo(user)) {
      sample.any_pad = true;
    }
    auto reading = input->GetState(user);
    if (!reading) {
      continue;
    }
    sample.buttons |= reading->state.buttons;
    const i32 x = reading->state.thumb_lx;
    const i32 y = reading->state.thumb_ly;
    if (std::abs(x) + std::abs(y) > std::abs(sample.x) + std::abs(sample.y)) {
      sample.x = x;
      sample.y = y;
    }
  }
  return sample;
}

/** Draws the menu state; keyboard keys read here go to the state too (both on the UI thread). */
class LaunchMenuDialog final : public ui::DialogBase {
 public:
  LaunchMenuDialog(launch::LaunchMenuState& state, std::string title,
                   std::vector<std::pair<std::string, std::string>> info)
      : state_(state), title_(std::move(title)), info_(std::move(info)) {}

  bool Draw(ImGuiIO& io) override {
    if (!state_.IsOpen()) {
      return false;
    }
    ReadKeyboard(io);
    DrawMenu(io);
    return true;
  }

 private:
  void ReadKeyboard(ImGuiIO&) {
    const f64 now = Now();
    const std::pair<ImGuiKey, launch::MenuKey> kKeys[] = {
        {ImGuiKey_UpArrow, launch::MenuKey::kUp},       {ImGuiKey_DownArrow, launch::MenuKey::kDown},
        {ImGuiKey_LeftArrow, launch::MenuKey::kLeft},   {ImGuiKey_RightArrow, launch::MenuKey::kRight},
        {ImGuiKey_Enter, launch::MenuKey::kAccept},     {ImGuiKey_KeypadEnter, launch::MenuKey::kAccept},
        {ImGuiKey_Escape, launch::MenuKey::kBack},
    };
    for (const auto& [key, menu_key] : kKeys) {
      // Arrows repeat while held; Enter and Esc act once per press.
      const bool repeat = menu_key != launch::MenuKey::kAccept && menu_key != launch::MenuKey::kBack;
      if (ImGui::IsKeyPressed(key, repeat)) {
        state_.Press(menu_key, now);
      }
    }
  }

  void DrawMenu(ImGuiIO& io) {
    const ImVec2 size = io.DisplaySize;
    const f32 unit = std::max(size.y / 720.0f, 0.5f);
    const f64 now = Now();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(12, 14, 18, 255));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    constexpr ImGuiWindowFlags kFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::Begin("##rex_launch_menu", nullptr, kFlags)) {
      constexpr ImU32 kText = IM_COL32(230, 232, 236, 255);
      constexpr ImU32 kDim = IM_COL32(140, 146, 156, 255);
      constexpr ImU32 kAccent = IM_COL32(90, 165, 240, 255);
      constexpr ImU32 kWarn = IM_COL32(230, 190, 90, 255);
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

      ImGui::SetCursorPosY(size.y * 0.06f);
      ImGui::PushFont(nullptr, 44.0f * unit);
      centred(title_, kText);
      ImGui::PopFont();
      ImGui::PushFont(nullptr, 17.0f * unit);
      for (const auto& [label, text] : info_) {
        centred(std::format("{}: {}", label, text), kDim);
      }
      ImGui::PopFont();
      ImGui::Dummy(ImVec2(0.0f, 10.0f * unit));
      const auto rule = [&] {
        const f32 y = ImGui::GetCursorScreenPos().y;
        draw->AddLine(ImVec2(left, y), ImVec2(right, y), IM_COL32(60, 64, 72, 255), 1.5f * unit);
        ImGui::Dummy(ImVec2(0.0f, 12.0f * unit));
      };
      rule();

      ImGui::PushFont(nullptr, 24.0f * unit);
      const auto& rows = state_.GetRows();
      std::string group;
      for (size_t i = 0; i < rows.size(); ++i) {
        const launch::LaunchRow& row = rows[i];
        if (row.group != group) {
          group = row.group;
          ImGui::PushFont(nullptr, 19.0f * unit);
          ImGui::SetCursorPosX(left);
          ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
          ImGui::TextUnformatted(group.c_str());
          ImGui::PopStyleColor();
          ImGui::PopFont();
        }
        const bool focused = state_.GetFocus() == static_cast<i32>(i);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const f32 h = ImGui::GetTextLineHeightWithSpacing() + 6.0f * unit;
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
          ImGui::PushFont(nullptr, 17.0f * unit);
          ImGui::TextColored(ImColor(locked ? kDim : kWarn), "  %s", tail.c_str());
          ImGui::PopFont();
        }
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + h));
      }
      ImGui::PopFont();
      ImGui::Dummy(ImVec2(0.0f, 8.0f * unit));
      rule();

      // Play
      ImGui::PushFont(nullptr, 30.0f * unit);
      const std::string play = "Play";
      const ImVec2 text = ImGui::CalcTextSize(play.c_str());
      const f32 bw = std::max(text.x + 80.0f * unit, size.x * 0.18f);
      const f32 bh = text.y + 18.0f * unit;
      const ImVec2 b0((size.x - bw) * 0.5f, ImGui::GetCursorScreenPos().y);
      const bool play_focused = state_.IsPlayFocused();
      draw->AddRectFilled(b0, ImVec2(b0.x + bw, b0.y + bh),
                          play_focused ? IM_COL32(60, 130, 210, 255) : IM_COL32(40, 44, 52, 255),
                          8.0f * unit);
      draw->AddText(nullptr, 30.0f * unit,
                    ImVec2(b0.x + (bw - text.x) * 0.5f, b0.y + (bh - text.y) * 0.5f), kText,
                    play.c_str());
      ImGui::Dummy(ImVec2(0.0f, bh + 14.0f * unit));
      ImGui::PopFont();

      ImGui::PushFont(nullptr, 18.0f * unit);
      std::string help = "Start the game with these settings.";
      if (!play_focused) {
        help = rows[static_cast<size_t>(state_.GetFocus())].help;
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

// The save names ImportSaves would take from the drop folder: saved games of the title, done/ not
// searched. Read with the package headers alone, before the title and its content manager exist.
size_t CountWaitingSaves(const std::filesystem::path& folder, u32 title_id) {
  auto* files = REX_INTERFACE(rex::filesystem::IFileSystemFactory);
  if (!files) {
    return 0;
  }
  std::vector<std::string> names;
  std::error_code ec;
  const std::filesystem::recursive_directory_iterator end;
  for (std::filesystem::recursive_directory_iterator it(
           folder, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (it->path() == folder / "done") {
      it.disable_recursion_pending();
      continue;
    }
    if (!it->is_regular_file(file_ec)) {
      continue;
    }
    const auto header = files->ReadPackageHeader(it->path());
    const std::string name = rex::string::PathToUTF8(it->path().filename());
    if (header && header->metadata.execution_info.title_id == title_id &&
        static_cast<kernel::XContentType>(header->metadata.content_type) ==
            kernel::XContentType::kSavedGame &&
        name.size() <= sizeof(kernel::XCONTENT_AGGREGATE_DATA::file_name_raw) &&
        std::ranges::none_of(names, [&](const std::string& other) {
          return rex::string::utf8_equal_case(other, name);
        })) {
      names.push_back(name);
    }
  }
  return names.size();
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

// Offers the saves waiting in title.save_import_dir, so that they are imported only when the player
// asks. The row is there only when there is something to import.
void AddSaveImportRow(launch::LaunchMenu& menu, rex::kernel::TitleRuntime& title,
                      std::optional<u32> title_id) {
  menu.RemoveOption("import_saves");
  const auto& paths = title.GetTitlePaths();
  const std::filesystem::path game_root = paths.game_root.Get();
  const std::filesystem::path folder = paths.save_import_dir.Get();
  std::error_code ec;
  if (folder.empty() || game_root.empty() || !std::filesystem::is_directory(folder, ec)) {
    return;
  }
  if (!title_id) {
    // A package or disc image game source, for one.
    REXLOG_INFO("launch menu: no Import saves row, the game's title ID cannot be read from {}",
                rex::string::PathToUTF8(game_root));
    return;
  }
  const size_t count = CountWaitingSaves(folder, *title_id);
  if (count == 0) {
    return;
  }
  REXLOG_INFO("launch menu: {} save(s) waiting to be imported", count);
  (void)menu.AddOption({
      .id = "import_saves",
      .label = "Import saves",
      .group = "Saves",
      .order = 800,
      .help = "Console saves waiting to be imported. A save that is replaced is backed up first.",
      .choices = {{.label = "No", .values = {{"title.import_saves", "false"}}},
                  {.label = std::format("Yes, {}", count),
                   .values = {{"title.import_saves", "true"}},
                   .note = "replaces the current save"}},
  });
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
    const f64 start = Now();
    f64 until = start + window;
    bool pad_seen = false;
    bool held = false;
    while (window > 0.0) {
      const PadSample pads = ReadPads(input);
      held = pads.buttons != 0;
      if (!pad_seen && pads.any_pad) {
        pad_seen = true;
        until = std::max(until, Now() + window);
      }
      const f64 now = Now();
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
  AddSaveImportRow(menu, GetTitleRuntime(), title_id);
  const std::vector<launch::LaunchOption> options = menu.GetOptions();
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
  launch::LaunchMenuState state(std::move(rows), timeout, Now());
  LaunchMenuDialog dialog(state, title, menu.GetInfoLines());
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
  launch::PadKeyReader reader;
  bool first_sample = true;
  while (state.IsOpen()) {
    const f64 now = Now();
    const PadSample pads = ReadPads(input);
    // A real pad seen (it may come with no connection event, as with a keyboard on user 0);
    // PadConnected acts on the first one only.
    if (pads.any_pad) {
      state.PadConnected(now);
    }
    if (connected.exchange(false, std::memory_order_relaxed)) {
      state.PadConnected(now);
    }
    bool other = false;
    // The first sample only primes the reader: a button already held at open (the one that
    // brought the menu back) is not a press.
    std::vector<launch::MenuKey> keys = reader.Sample(pads.buttons, pads.x, pads.y, now, &other, pads.any_pad);
    if (!first_sample) {
      for (launch::MenuKey key : keys) {
        state.Press(key, now);
      }
      if (other) {
        state.Touch(now);
      }
    }
    first_sample = false;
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
    // Not saved to the player's file, so the next process is told on its command line.
    if (GetTitleRuntime().GetTitlePaths().import_saves.Get()) {
      args.push_back("--title.import_saves=true");
    }
    ::rex::app::RequestRestart(launch::RestartArguments(args));
    return false;
  }
  return true;
}

}  // namespace rex::app
