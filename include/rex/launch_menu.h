/**
 * @file        launch_menu.h
 * @brief       The launch menu: options a title and its renderer register, and the menu's state
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/platform.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>

/** LaunchMenu has AddOpenHook and SetStatusLine (LAUNCH-MENU-PLAN.md stage 6). */
#define REX_LAUNCH_MENU_STATUS_LINES 1
/** LaunchMenu has SetAccent. */
#define REX_LAUNCH_MENU_ACCENT 1

namespace rex::launch {

/**
 * The launch.* settings (LAUNCH-MENU-PLAN.md). launch.menu decides whether this start may show
 * the menu and read the player's settings file; the launcher of a retail build passes it, a
 * development run passes it by hand, the harness never does.
 */
class REX_API LaunchSettings final : public SettingOwner {
 public:
  LaunchSettings() : SettingOwner("launch") {}

  REX_SETTING(bool, menu, false,
              "Show the launch menu before the title starts and read the player's settings file "
              "(app.user_config_file); the launcher of a retail build turns it on",
              kInitOnly, kNoSave);
  REX_SETTING(bool, show_at_start, true,
              "Show the launch menu at every start; when off, hold a pad button during boot to "
              "show it");
  REX_SETTING(bool, skip, false,
              "Skip the launch menu for this start only, keeping the player's settings file "
              "(a restart from the menu passes it)",
              kNoSave);
  REX_SETTING(i32, menu_timeout, 10,
              "Seconds before the launch menu starts the game on its own; any button stops the "
              "countdown, 0 waits for the player",
              Range{0, 600}, kNoSave);
  REX_SETTING(i32, hold_check_ms, 500,
              "With show_at_start off: milliseconds to look for a held pad button at boot",
              Range{0, 5000}, kNoSave);
  REX_SETTING(std::string, title_name, "",
              "The title shown at the top of the launch menu; the window title or the app name "
              "when empty",
              kNoSave);
  REX_SETTING(std::string, accent, "#FF7A30",
              "The accent colour of the launch menu and the other screens around the game, as "
              "#RRGGBB; a title may set its own",
              kNoSave);
};

/**
 * The saves.* settings (SAVE-MANAGEMENT-PLAN.md). The launch menu's Save set row sets
 * saves.active; the command line can give it too. Never written to the player's file: the save
 * set store records the active set.
 */
class REX_API SaveSettings final : public SettingOwner {
 public:
  SaveSettings() : SettingOwner("saves") {}

  REX_SETTING(std::string, active, "",
              "The save set to use at this start, by id or name; empty keeps the active one. It "
              "becomes the active set before the title loads",
              kNoSave, kLockedInGame);
  REX_SETTING(bool, player_name_editable, false,
              "A title tested with a changed player name sets this: the name of a save set already "
              "played can then be changed (PLAYER-NAME-PLAN.md). The title sets it in its config "
              "(config file or OnConfigure), before the launch menu opens: OnLaunchSettings is "
              "too late",
              kNoSave, kLockedInGame);
  REX_SETTING(std::filesystem::path, root, "",
              "One folder for the saves of every game, as <root>/<game>/<profile>, to back up or "
              "synchronise as a whole. The folder above it has to exist. Add-ons, caches and "
              "settings stay in app.user_root. Empty reads saves.root_file, and with neither the "
              "saves stay in app.user_root",
              kNoSave, kLockedInGame);
  REX_SETTING(std::filesystem::path, root_file, "~/.xr-saves-root",
              "A text file whose first line is the saves.root of every game, used while saves.root "
              "is empty. ~/ is the home folder; empty reads no file",
              kNoSave, kLockedInGame);
  REX_SETTING(std::string, game_name, "",
              "The name of this game's folder under saves.root; empty: the app name. A title sets "
              "it in OnConfigure",
              kNoSave, kLockedInGame);
  REX_SETTING(std::filesystem::path, default_player_name_file, "~/.xr-default-username",
              "A text file whose first line is the player name of every game's new saves, in place "
              "of User: 1 to 15 letters, digits and spaces. A save set takes it when first played "
              "and keeps it. ~/ is the home folder; empty reads no file",
              kNoSave, kLockedInGame);
};

/** Returns the saves.* settings, registered on the first call. */
REX_API SaveSettings& GetSaveSettings();

/** One value of an option. A choice sets one or more settings. */
struct LaunchChoice {
  std::string label;                                       /**< "60 fps". */
  std::vector<std::pair<std::string, std::string>> values; /**< Setting full name -> text. */
  // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers omit this field
  std::string note = {}; /**< Shown next to the value, such as "not checked on this game". */
};

/**
 * One row of the menu. Adding an option is one AddOption call next to the setting it changes; the
 * menu code does not change.
 */
struct LaunchOption {
  std::string id;    /**< "frame_rate", "resolution_scale", later "anisotropy". */
  std::string label; /**< "Frame rate". */
  std::string group; /**< "Display", "Performance", "Enhancements", "Launch". */
  i32 order = 0;     /**< Rows sort by order; a group sorts by its smallest order. */
  i32 priority = 0;  /**< A later option with the same id replaces this one only when higher. */
  // NOLINTBEGIN(readability-redundant-member-init): designated initializers omit these fields
  std::string help = {}; /**< One line shown for the focused row. */
  std::vector<LaunchChoice> choices = {};
  /** Optional extra lock, such as an environment override the registry cannot see. */
  std::function<std::string()> locked_reason = {};
  /** Optional: false hides the row for this start, such as a renderer option on another backend. */
  std::function<bool()> available = {};
  /** Optional: the row is greyed out unless the option of this id shows the value needs_value. */
  std::string needs_option = {};
  std::string needs_value = {}; /**< That option's choice label, such as "FSR 1". */
  /** Optional: A on the row opens this page (the launch run shows it) instead of a next value. */
  std::string page = {};
  // NOLINTEND(readability-redundant-member-init)
  /**
   * Optional: a tick box beside the Play button instead of a row of the list, for a yes/no option
   * (two choices: the first is ticked, the second not). Right from Play focuses it, Left goes back,
   * A toggles it; Up and Down skip it.
   */
  bool beside_play = false;
};

/** The menu's view of one option, read from the settings when the menu opens. */
struct LaunchRow {
  std::string id;
  std::string label;
  std::string group;
  std::string help;
  std::vector<std::string> labels; /**< One per choice. */
  std::vector<std::string> notes;  /**< One per choice. */
  i32 current = -1;     /**< The choice whose values all match the settings, -1 for none. */
  std::string custom;   /**< "Custom (<value>)" when current is -1. */
  i32 base = -1;        /**< The choice matching the values before the player's file. */
  std::string locked;   /**< Why the row cannot change, empty when it can. */
  bool restart = false; /**< A setting of the row applies only on the next start. */
  std::string needs_option; /**< LaunchOption::needs_option. */
  std::string needs_value;
  std::string page; /**< LaunchOption::page. */
  bool beside_play = false; /**< LaunchOption::beside_play. */
};

/** Reads a setting's text and layer for the menu; the registry, or a fake in tests. */
struct SettingLookup {
  std::function<std::optional<std::string>(std::string_view name)> text;
  /** Why the setting cannot change from the menu (its layer, frozen), empty when it can. */
  std::function<std::string(std::string_view name)> lock;
  std::function<bool(std::string_view name)> restart;
};

/** A lookup over the process settings registry. */
REX_API SettingLookup RegistryLookup(ISettingsRegistry& registry);

/**
 * Checks an option: an id, a label, at least one choice, and every named setting registered and
 * accepting its text.
 *
 * @return Ok, or the reason it is refused.
 */
[[nodiscard]] REX_API Result<void> CheckOption(const LaunchOption& option,
                                               ISettingsRegistry& registry);

/**
 * Builds a row from an option.
 *
 * @param base Setting texts before the player's file; a setting missing here uses its current text.
 */
REX_API LaunchRow EvaluateRow(const LaunchOption& option, const SettingLookup& lookup,
                              const std::map<std::string, std::string, std::less<>>& base);

/**
 * A line at the bottom of the menu for work that goes on behind it (LAUNCH-MENU-PLAN.md stage 6: the
 * renderer's shader compile). The menu asks for it every frame.
 */
struct LaunchStatus {
  std::string text;      /**< "Compiling shaders  1234 of 4407". Empty hides the line. */
  f32 fraction = -1.0f;  /**< 0 to 1 draws a bar under the text; below 0, no bar. */
};

/** What the menu tells its open hooks, before it shows. */
struct LaunchMenuOpening {
  /**
   * The title ID in the entry executable's header, read before the title loads; empty when it
   * cannot be read (a package or disc image game source, a missing file).
   */
  std::optional<u32> title_id;
};

/** The options, title name and information lines the launch menu shows. */
class REX_API LaunchMenu {
 public:
  LaunchMenu();
  ~LaunchMenu();

  /**
   * Adds an option, or replaces one with the same id and a lower priority. A refused option is
   * dropped with a warning in the log, never fatal.
   *
   * @return Ok, or why the option was dropped.
   */
  Result<void> AddOption(LaunchOption option);

  /** Removes an option. @return True when there was one. */
  bool RemoveOption(std::string_view id);

  /** Sets launch.title_name at the title layer. */
  void SetTitleName(std::string_view name);

  /** Sets launch.accent ("#RRGGBB") at the title layer: the game's own menu colour. */
  void SetAccent(std::string_view color);

  /**
   * Adds a line under the title ("Version", "Add-on packs"), or replaces the line with the same
   * label. The function runs when the menu opens; an empty result hides the line. The menu shows
   * the first line shown (by order) at the foot of its panel and the others under the title.
   */
  void SetInfoLine(std::string label, std::function<std::string()> text, i32 order = 0);

  /**
   * Adds a check run before the menu shows; a non-empty result skips the menu with that reason in
   * the log (the emulated backend, which has no presenter before launch).
   */
  void AddSkipCheck(std::function<std::string()> reason);

  /**
   * Adds a function run once when the menu is about to show (not when it is skipped or hidden), on
   * the thread that runs the launch, so work that does not depend on the menu's settings can start
   * behind it (the renderer's shader compile).
   */
  void AddOpenHook(std::function<void(const LaunchMenuOpening&)> hook);

  /** Runs the open hooks (the launch does, as the menu opens). */
  void RunOpenHooks(const LaunchMenuOpening& opening) const;

  /**
   * Adds a status line at the bottom of the menu, or replaces the one with the same id. The
   * function runs every frame on the UI thread while the menu shows; an empty text hides the line.
   */
  void SetStatusLine(std::string id, std::function<LaunchStatus()> status, i32 order = 0);

  /** Returns the shown status lines (non-empty text), by order. */
  std::vector<LaunchStatus> GetStatusLines() const;

  /** Returns the available options, by group then order. */
  std::vector<LaunchOption> GetOptions() const;

  /** Returns the first skip reason, empty when the menu may show. */
  std::string GetSkipReason() const;

  /** Returns the shown information lines, label and text. */
  std::vector<std::pair<std::string, std::string>> GetInfoLines() const;

  /**
   * Keeps the current texts of every setting the options name, before the player's file is read:
   * the values "defaults" returns to and that are not written to the player's file.
   */
  void CaptureBase(ISettingsRegistry& registry);

  /**
   * Updates the kept texts to the current value of every setting whose value now comes from the
   * title layer: a title default set after CaptureBase (in OnInit) that the player's file did not
   * override. Called when the menu opens. A title default for a row's setting set in OnInit is
   * lost when the player's file names that setting (the file layer is higher), so titles set
   * such defaults in OnConfigure, before CaptureBase, or derive them in OnLaunchSettings.
   */
  void RefreshBase(ISettingsRegistry& registry);

  /** Returns the texts CaptureBase kept. */
  std::map<std::string, std::string, std::less<>> GetBase() const;

  /** Forgets options, lines, checks, hooks and the kept texts, for a new app. */
  void Clear();

  LaunchSettings& GetSettings();

 private:
  struct Info {
    std::string label;
    std::function<std::string()> text;
    i32 order = 0;
  };
  mutable std::mutex mutex_;
  std::vector<LaunchOption> options_;
  std::vector<Info> info_;
  struct Status {
    std::string id;
    std::function<LaunchStatus()> status;
    i32 order = 0;
  };
  std::vector<std::function<std::string()>> skip_checks_;
  std::vector<std::function<void(const LaunchMenuOpening&)>> open_hooks_;
  std::vector<Status> status_;
  std::map<std::string, std::string, std::less<>> base_;
};

/** Returns the process launch menu. The first call registers the launch.* settings. */
REX_API LaunchMenu& GetLaunchMenu();

/** The keys the menu acts on, from a pad, the keyboard or a test. */
enum class MenuKey : u8 {
  kUp,
  kDown,
  kLeft,
  kRight,
  kAccept,   /**< A, Enter: start on Play, next value on a row. */
  kStart,    /**< Start: start from anywhere. */
  kBack,     /**< B, Esc: undo this session's changes. */
  kDefaults, /**< Y: reset unlocked rows to their defaults, after a second press. */
  // The on-screen keyboard's own keys; the launch menu and the prompts ignore them.
  kX,             /**< X: backspace. */
  kLeftShoulder,  /**< LB: cursor left. */
  kRightShoulder, /**< RB: cursor right. */
  kLeftTrigger,   /**< LT: shift. */
  kRightTrigger,  /**< RT: symbols. */
};

/** The menu's state: focus, values, countdown. ImGui only draws it, so it is tested without one. */
class REX_API LaunchMenuState {
 public:
  enum class Outcome : u8 { kOpen, kPlay, kTimeout };

  /**
   * @param rows The rows, in order. Play is the focus position after the last row. Rows beside
   *        Play (LaunchRow::beside_play) keep their place in the order but are reached only from
   *        Play, with Right.
   * @param timeout_seconds The countdown, 0 for none.
   * @param now The time in seconds.
   */
  LaunchMenuState(std::vector<LaunchRow> rows, i32 timeout_seconds, f64 now);

  /** Handles a key. Any key stops the countdown for good. */
  void Press(MenuKey key, f64 now);

  /** Input that is not a key (a stick moved, a key the menu ignores) stops the countdown too. */
  void Touch(f64 now);

  /** A pad connected. The first one restarts a running countdown from the full time. */
  void PadConnected(f64 now);

  /** Ends the menu when the countdown runs out. */
  void Tick(f64 now);

  /** The row whose page A asked for (LaunchRow::page), once; empty when none was. */
  std::optional<size_t> TakePageRequest();

  /**
   * Replaces a row, as a page that changed what it lists leaves it, with the value it shows. The
   * value it opened with (undo, "changed") is the new row's current one.
   */
  void ReplaceRow(size_t row, LaunchRow replacement, i32 value);

  Outcome GetOutcome() const { return outcome_; }
  bool IsOpen() const { return outcome_ == Outcome::kOpen; }
  i32 GetFocus() const { return focus_; }
  bool IsPlayFocused() const { return focus_ == static_cast<i32>(rows_.size()); }
  /** The focus is on a tick box beside Play (LaunchRow::beside_play). */
  bool IsBesidePlayFocused() const;
  const std::vector<LaunchRow>& GetRows() const { return rows_; }
  /** The chosen value of a row, -1 while it shows its custom value. */
  i32 GetValue(size_t row) const { return values_[row]; }
  bool IsChanged(size_t row) const { return values_[row] != rows_[row].current; }
  /** False while the row this one needs shows another value (or is not there to say). */
  bool IsEnabled(size_t row) const;
  bool IsConfirmingDefaults() const { return confirm_defaults_; }
  /** Seconds left, empty when no countdown runs. */
  std::optional<f64> GetSecondsLeft(f64 now) const;
  bool HasChanges() const;
  /** True when a changed row applies only on the next start. */
  bool NeedsRestart() const;

 private:
  void Move(i32 delta);
  /** Right and Left between Play and the tick boxes beside it (1 = right); false when not there. */
  bool MoveBeside(i32 delta);
  void Change(i32 delta, bool wrap);
  void StopCountdown();

  std::vector<LaunchRow> rows_;
  std::vector<i32> values_;
  i32 focus_ = 0;
  i32 timeout_ = 0;
  std::optional<f64> deadline_;
  bool stopped_ = false;
  bool pad_seen_ = false;
  bool confirm_defaults_ = false;
  std::optional<size_t> page_request_;
  Outcome outcome_ = Outcome::kOpen;
};

/** Turns pad samples into menu keys: edges, and hold-to-repeat for the directions. */
class REX_API PadKeyReader {
 public:
  static constexpr f64 kRepeatDelay = 0.40;
  static constexpr f64 kRepeatInterval = 0.12;
  static constexpr i32 kStickThreshold = 16000;

  /**
   * Reads one sample of every pad merged.
   *
   * @param buttons The PadButton bits held on any pad.
   * @param stick_x Left stick x of the pad furthest from the centre.
   * @param stick_y Left stick y, up positive.
   * @param now The time in seconds.
   * @param any_change Set true when anything went down that maps to no key.
   * @param pad_present A real pad exists now. The sample in which a pad first exists primes the
   *        reader: what it holds (a button held through boot, read from the pad as it opens)
   *        is already held, not a press, until it is released and pressed again; so is a
   *        d-pad direction or stick held then. The default (true) primes on the very first
   *        sample, so a button held then is not a press. A false sample forgets the pad: it is
   *        primed again when it comes back.
   * @return The keys, in order.
   */
  std::vector<MenuKey> Sample(u16 buttons, i32 stick_x, i32 stick_y, f64 now, bool* any_change,
                              bool pad_present = true);

 private:
  u16 held_ = 0;
  bool pad_seen_ = false;
  i32 dir_ = -1;  /**< The held direction, as MenuKey, -1 for none. */
  f64 next_repeat_ = 0;
};

/**
 * Applies the chosen values: writes every changed row's settings at the file layer, and returns
 * what the player's file must hold: a changed row equal to its default loses its entries, others
 * are written. Rows that did not change are left alone, so a later change of a shipped default
 * still reaches the player.
 *
 * @param state The closed menu.
 * @param options The options the rows came from, in the same order.
 * @param registry Where the values are written.
 * @param warnings Receives a line for each refused write.
 */
REX_API SaveSelection ApplyChoices(const LaunchMenuState& state,
                                   const std::vector<LaunchOption>& options,
                                   ISettingsRegistry& registry, std::vector<std::string>* warnings);

/** Describes the values a menu closed with, for the log: "Frame rate 60 fps (changed), ...". */
REX_API std::string DescribeChoices(const LaunchMenuState& state);

/**
 * The arguments for a restart after a change that applies on the next start: the original ones
 * with --launch.skip=true, so the new process starts the game without showing the menu again.
 */
REX_API std::vector<std::string> RestartArguments(const std::vector<std::string>& original);

}  // namespace rex::launch
