/**
 * @file        app/install_run.cpp
 * @brief       First-run install at launch: progress and errors on a screen a pad can drive
 *              (FIRST-RUN-INSTALL-PLAN.md)
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/app/title_app.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <imgui.h>

#include <rex/filesystem/file_system_factory.h>
#include <rex/hid/input_system.h>
#include <rex/kernel/title_paths.h>
#include <rex/launch_menu.h>
#include <rex/logging/log_category.h>
#include <rex/module.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/ui/dialog.h>
#include <rex/ui/menu_font.h>
#include <rex/ui/menu_title.h>
#include <rex/ui/ui_system.h>

namespace rex::app {

namespace {

class InstallSettings final : public SettingOwner {
 public:
  InstallSettings() : SettingOwner("install") {}

  REX_SETTING(std::filesystem::path, dir, "",
              "Folder the title is installed into on first run and played from; empty: no install "
              "step, the title.* paths are used as they are",
              kInitOnly, kNoSave);
  REX_SETTING(std::filesystem::path, source, "import",
              "Folder holding the player's packages (loose or zipped) to install from",
              kInitOnly, kNoSave);
};

InstallSettings& GetInstallSettings() {
  static InstallSettings& settings = [] -> InstallSettings& {
    static InstallSettings owner;
    if (auto registered = REX_SETTINGS().Register(owner); !registered) {
      std::fprintf(stderr, "install settings are not registered, %s\n",
                   registered.error().message.c_str());
    }
    return owner;
  }();
  return settings;
}

/** What the install thread tells the screen. */
struct Status {
  std::mutex mutex;
  std::string what;
  std::string error;
  u64 done = 0;
  u64 total = 0;
  bool preparing = false; /**< done and total count items, not bytes. */
  bool finished = false;
};

class InstallDialog final : public ui::DialogBase {
 public:
  InstallDialog(Status& status, std::string title, std::string source)
      : status_(status), title_(std::move(title)), source_(std::move(source)) {}

  /** Keys pressed since the last call. Read while drawing: ImGui answers only inside a frame. */
  bool TakeAccept() { return std::exchange(accept_, false); }
  bool TakeBack() { return std::exchange(back_, false); }

  bool Draw(ImGuiIO& io) override {
    const ui::MenuFontScope menu_font;
    accept_ = accept_ || ImGui::IsKeyPressed(ImGuiKey_Enter, false);
    back_ = back_ || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    const ImVec2 size = io.DisplaySize;
    const f32 unit = std::max(size.y / 720.0f, 0.5f);
    std::string what, error;
    u64 done = 0, total = 0;
    bool preparing = false;
    {
      std::lock_guard lock(status_.mutex);
      what = status_.what;
      error = status_.error;
      done = status_.done;
      total = status_.total;
      preparing = status_.preparing;
    }
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(size);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(12, 14, 18, 255));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    constexpr ImGuiWindowFlags kFlags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    if (ImGui::Begin("##rex_install", nullptr, kFlags)) {
      const auto centred = [&](const std::string& text, ImU32 colour) {
        const f32 width = size.x * 0.72f;
        const f32 w = std::min(ImGui::CalcTextSize(text.c_str()).x, width);
        ImGui::SetCursorPosX((size.x - w) * 0.5f);
        ImGui::PushTextWrapPos((size.x + w) * 0.5f + 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, colour);
        ImGui::TextUnformatted(text.c_str());
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
      };
      constexpr ImU32 kText = IM_COL32(230, 232, 236, 255);
      constexpr ImU32 kDim = IM_COL32(140, 146, 156, 255);
      constexpr ImU32 kWarn = IM_COL32(230, 190, 90, 255);
      // The game's name where every screen has it; the rest where it was under the old title.
      ui::DrawMenuTitle(title_, kText);
      ImGui::SetCursorPosY(size.y * 0.18f + 92.0f * unit);
      ImGui::PushFont(nullptr, 24.0f * unit);
      if (!error.empty()) {
        centred(error, kWarn);
        ImGui::Dummy(ImVec2(0.0f, 24.0f * unit));
        centred("Game files are read from:", kDim);
        // Smaller, so that a long folder name stays on one line.
        ImGui::PushFont(nullptr, 17.0f * unit);
        centred(source_, kDim);
        ImGui::PopFont();
        ImGui::SetCursorPosY(size.y - 60.0f * unit);
        centred("A: Try again     B: Quit", kDim);
      } else if (total == 0 && !preparing) {
        centred("Looking for the game files...", kText);
      } else {
        centred(preparing ? what : std::format("Installing {}", what), kText);
        ImGui::Dummy(ImVec2(0.0f, 16.0f * unit));
        const f32 fraction =
            total == 0 ? 0.0f
                       : static_cast<f32>(static_cast<f64>(done) / static_cast<f64>(total));
        ImGui::SetCursorPosX(size.x * 0.2f);
        ImGui::ProgressBar(fraction, ImVec2(size.x * 0.6f, 30.0f * unit));
        if (!preparing) {
          centred(std::format("{:.1f} of {:.1f} GB", static_cast<f64>(done) / (1 << 30),
                              static_cast<f64>(total) / (1 << 30)),
                  kDim);
        } else if (total != 0) {
          centred(std::format("{} of {}", done, total), kDim);
        }
        ImGui::SetCursorPosY(size.y - 60.0f * unit);
        centred("This happens once. B: stop and quit", kDim);
      }
      ImGui::PopFont();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    return true;
  }

 private:
  Status& status_;
  std::string title_;
  std::string source_;
  bool accept_ = false;
  bool back_ = false;
};

u16 HeldButtons(hid::IInputSystem* input) {
  u16 buttons = 0;
  if (input) {
    for (u32 user = 0; user < 4; ++user) {
      if (auto reading = input->GetState(user)) {
        buttons |= reading->state.buttons;
      }
    }
  }
  return buttons;
}

bool AnyPad(hid::IInputSystem* input) {
  if (input) {
    for (u32 user = 0; user < 4; ++user) {
      if (input->GetPadInfo(user)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

Result<void> TitleApp::PrepareInstall(const InstallPaths&, const PrepareReport&) {
  return Ok();
}

void TitleApp::RegisterInstallSettings() {
  GetInstallSettings();
}

bool TitleApp::RunInstall() {
  namespace stdfs = std::filesystem;
  InstallSettings& settings = GetInstallSettings();
  if (settings.dir.Get().empty()) {
    return true;
  }
  const std::optional<install::Spec> spec = GetInstallSpec();
  if (!spec) {
    REXLOG_WARN("install: install.dir is set, but this title has no install step");
    return true;
  }
  std::error_code ec;
  const stdfs::path dir = stdfs::absolute(settings.dir.Get(), ec);
  const stdfs::path source = stdfs::absolute(settings.source.Get(), ec);
  auto* files = REX_INTERFACE(rex::filesystem::IFileSystemFactory);
  if (!files) {
    ReportError("install: the file system module is not running");
    return false;
  }
  // The player's folder, made so there is somewhere to put the files.
  stdfs::create_directories(source, ec);
  ui::IUISystem* ui = FindUI();
  const bool window = ui && ui->HasWindow() && !IsHeadlessRequested();
  hid::IInputSystem* input = FindInput();

  std::string title = launch::GetLaunchMenu().GetSettings().title_name.Get();
  if (title.empty()) {
    title = GetName();
  }

  for (;;) {
    Status status;
    std::atomic<bool> cancel{false};
    std::thread worker([&] {
      const std::array<stdfs::path, 1> roots{source};
      const install::ScanResult scan = install::Scan(roots);
      for (const std::string& note : scan.notes) {
        REXLOG_WARN("install: {}", note);
      }
      auto report = install::Install(
          *spec, install::Select(*spec, scan), *files, dir,
          [&](u64 done, u64 total, std::string_view what) {
            std::lock_guard lock(status.mutex);
            status.done = done;
            status.total = total;
            status.what = what;
            return !cancel.load(std::memory_order_relaxed);
          });
      Result<void> prepared = Ok();
      if (report && !cancel.load(std::memory_order_relaxed)) {
        InstallPaths paths{.dir = dir, .game = dir / "game", .update = {}, .addons = {}};
        std::error_code exists_ec;
        if (stdfs::is_directory(dir / "update", exists_ec)) {
          paths.update = dir / "update";
        }
        if (stdfs::is_directory(dir / "addons", exists_ec)) {
          paths.addons = dir / "addons";
        }
        prepared = PrepareInstall(paths, [&](std::string_view what, u64 done, u64 total) {
          std::lock_guard lock(status.mutex);
          status.preparing = true;
          status.what = what;
          status.done = done;
          status.total = total;
          return !cancel.load(std::memory_order_relaxed);
        });
      }
      std::lock_guard lock(status.mutex);
      if (!prepared) {
        status.error = prepared.error().message;
      }
      if (!report) {
        status.error = report.error().message;
      } else {
        if (report->installed_game) {
          REXLOG_INFO("install: the game was installed into {}", rex::string::PathToUTF8(dir));
        }
        for (const std::string& name : report->installed_addons) {
          REXLOG_INFO("install: add-on installed: {}", name);
        }
        for (const std::string& note : report->notes) {
          REXLOG_WARN("install: {}", note);
        }
      }
      status.finished = true;
    });
    const auto finished = [&] {
      std::lock_guard lock(status.mutex);
      return status.finished;
    };
    if (window) {
      InstallDialog dialog(status, title, rex::string::PathToUTF8(source));
      // A start with nothing to install is over in a moment; show no screen for it.
      const auto start = std::chrono::steady_clock::now();
      ScopeGuard shown;
      bool open = false;
      // B stops; the loop goes on drawing until the install thread has stopped.
      launch::PadKeyReader stop_reader;
      bool stop_primed = false;
      while (!finished()) {
        bool other = false;
        const f64 now =
            std::chrono::duration<f64>(std::chrono::steady_clock::now().time_since_epoch()).count();
        for (launch::MenuKey key : stop_reader.Sample(HeldButtons(input), 0, 0, now, &other, AnyPad(input))) {
          if (stop_primed && open && key == launch::MenuKey::kBack) {
            cancel = true;
          }
        }
        stop_primed = true;
        if (dialog.TakeBack() && open) {
          cancel = true;
        }
        if (!open && std::chrono::steady_clock::now() - start > std::chrono::milliseconds(500)) {
          shown = ui->AddDialog(dialog);
          open = true;
        }
        if (!RunFrame()) {
          cancel = true;
          break;
        }
      }
      worker.join();
      if (cancel) {
        REXLOG_INFO("install: stopped by the player");
        ::rex::app::RequestShutdown(0);
        return false;
      }
      if (IsShutdownRequested()) {
        return false;
      }
      if (status.error.empty()) {
        break;
      }
      REXLOG_WARN("install: {}", status.error);
      if (!open) {
        shown = ui->AddDialog(dialog);
      }
      launch::PadKeyReader reader;
      // Nor is a key pressed while the work was still going on.
      dialog.TakeAccept();
      dialog.TakeBack();
      bool primed = false;
      bool retry = false;
      bool quit = false;
      while (!retry && !quit) {
        const f64 now = std::chrono::duration<f64>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
        bool other = false;
        for (launch::MenuKey key : reader.Sample(HeldButtons(input), 0, 0, now, &other, AnyPad(input))) {
          // A button already held when the message appeared is not an answer.
          retry = retry || (primed && key == launch::MenuKey::kAccept);
          quit = quit || (primed && key == launch::MenuKey::kBack);
        }
        primed = true;
        retry = dialog.TakeAccept() || retry;
        quit = dialog.TakeBack() || quit;
        if (!RunFrame()) {
          return false;
        }
      }
      if (quit) {
        ::rex::app::RequestShutdown(0);
        return false;
      }
    } else {
      worker.join();
      if (status.error.empty()) {
        break;
      }
      ReportError(std::format("install: {}", status.error));
      return false;
    }
  }

  rex::kernel::TitlePaths& paths = GetTitleRuntime().GetTitlePaths();
  // The installed folder is what was checked, so it replaces whatever another layer set, a folder
  // it lacks included. Locked, so that saving the settings never writes these paths to a file.
  const auto point = [&](auto& setting, const stdfs::path& path) {
    const std::string text =
        stdfs::is_directory(path, ec) ? rex::string::PathToUTF8(path) : std::string();
    if (auto set = setting.SetText(SettingLayer::kLock, text); !set) {
      REXLOG_WARN("install: {}", set.error().message);
    }
  };
  point(paths.game_root, dir / "game");
  point(paths.update_root, dir / "update");
  point(paths.content_install_dir, dir / "addons");
  return true;
}

}  // namespace rex::app
