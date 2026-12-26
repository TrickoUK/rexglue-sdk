/**
 * @file        launch_menu.cpp
 * @brief       The launch menu's options, rows and state (LAUNCH-MENU-PLAN.md sections 3-5)
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/launch_menu.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <limits>
#include <set>
#include <utility>

#include <rex/hid/pad.h>
#include <rex/logging/log_category.h>
#include <rex/settings_registry.h>

namespace rex::launch {

namespace {

std::string LayerLock(SettingLayer layer, std::string_view name) {
  switch (layer) {
    case SettingLayer::kEnvironment: {
      std::string env = "REX_";
      for (const char c : name) {
        env += c == '.' ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      }
      return std::format("set by {}", env);
    }
    case SettingLayer::kCommandLine:
      return "set on the command line";
    case SettingLayer::kRuntime:
      return "set while running";
    case SettingLayer::kLock:
      return "locked by the game";
    default:
      return {};
  }
}

}  // namespace

SettingLookup RegistryLookup(ISettingsRegistry& registry) {
  SettingLookup lookup;
  lookup.text = [&registry](std::string_view name) -> std::optional<std::string> {
    auto found = registry.Find(name);
    if (!found) {
      return std::nullopt;
    }
    return (*found)->GetText();
  };
  lookup.lock = [&registry](std::string_view name) -> std::string {
    auto found = registry.Find(name);
    if (!found) {
      return "not registered";
    }
    const SettingBase& setting = **found;
    if (std::string reason = LayerLock(setting.GetLayer(), setting.GetName()); !reason.empty()) {
      return reason;
    }
    if (setting.IsFrozen()) {
      return "fixed at startup";
    }
    return {};
  };
  lookup.restart = [&registry](std::string_view name) {
    auto found = registry.Find(name);
    return found && (*found)->GetConstraints().mode == SettingMode::kRequiresRestart;
  };
  return lookup;
}

Result<void> CheckOption(const LaunchOption& option, ISettingsRegistry& registry) {
  const auto refuse = [&](std::string why) {
    return Err(ErrorCategory::kConfig,
               std::format("launch menu option '{}': {}", option.id, std::move(why)));
  };
  if (option.id.empty()) {
    return refuse("no id");
  }
  if (option.label.empty()) {
    return refuse("no label");
  }
  if (option.choices.empty()) {
    return refuse("no choices");
  }
  for (const LaunchChoice& choice : option.choices) {
    if (choice.label.empty() || choice.values.empty()) {
      return refuse("a choice has no label or sets no setting");
    }
    for (const auto& [name, text] : choice.values) {
      auto found = registry.Find(name);
      if (!found) {
        return refuse(std::format("no setting {}", name));
      }
      if (auto checked = (*found)->Check(text); !checked) {
        return refuse(checked.error().GetDescription());
      }
    }
  }
  return Ok();
}

LaunchRow EvaluateRow(const LaunchOption& option, const SettingLookup& lookup,
                      const std::map<std::string, std::string, std::less<>>& base) {
  LaunchRow row;
  row.id = option.id;
  row.label = option.label;
  row.group = option.group;
  row.help = option.help;
  row.needs_option = option.needs_option;
  row.needs_value = option.needs_value;
  row.page = option.page;
  row.beside_play = option.beside_play;
  std::vector<std::string> names;
  for (const LaunchChoice& choice : option.choices) {
    row.labels.push_back(choice.label);
    row.notes.push_back(choice.note);
    for (const auto& [name, text] : choice.values) {
      if (std::find(names.begin(), names.end(), name) == names.end()) {
        names.push_back(name);
      }
    }
  }
  const auto matches = [&](const LaunchChoice& choice, bool use_base) {
    for (const auto& [name, text] : choice.values) {
      std::optional<std::string> value;
      if (use_base) {
        if (const auto kept = base.find(name); kept != base.end()) {
          value = kept->second;
        }
      }
      if (!value) {
        value = lookup.text(name);
      }
      if (!value || *value != text) {
        return false;
      }
    }
    return true;
  };
  for (size_t i = 0; i < option.choices.size(); ++i) {
    if (row.current < 0 && matches(option.choices[i], false)) {
      row.current = static_cast<i32>(i);
    }
    if (row.base < 0 && matches(option.choices[i], true)) {
      row.base = static_cast<i32>(i);
    }
  }
  if (row.current < 0) {
    std::string shown;
    for (const std::string& name : names) {
      const std::optional<std::string> value = lookup.text(name);
      shown += shown.empty() ? "" : ", ";
      shown += value ? *value : std::string("?");
    }
    row.custom = std::format("Custom ({})", shown);
  }
  for (const std::string& name : names) {
    if (std::string reason = lookup.lock(name); !reason.empty()) {
      row.locked = std::move(reason);
      break;
    }
    row.restart = row.restart || (lookup.restart && lookup.restart(name));
  }
  if (row.locked.empty() && option.locked_reason) {
    row.locked = option.locked_reason();
  }
  return row;
}

LaunchMenu::LaunchMenu() = default;
LaunchMenu::~LaunchMenu() = default;

Result<void> LaunchMenu::AddOption(LaunchOption option) {
  if (auto checked = CheckOption(option, REX_SETTINGS()); !checked) {
    REXLOG_WARN("{}; the option is left out", checked.error().GetDescription());
    return checked;
  }
  std::lock_guard lock(mutex_);
  const auto same = std::find_if(options_.begin(), options_.end(),
                                 [&](const LaunchOption& o) { return o.id == option.id; });
  if (same == options_.end()) {
    options_.push_back(std::move(option));
    return Ok();
  }
  if (option.priority <= same->priority) {
    return Err(ErrorCategory::kConfig,
               std::format("launch menu option '{}': one with priority {} is already there, so "
                           "this one (priority {}) is left out",
                           option.id, same->priority, option.priority));
  }
  *same = std::move(option);
  return Ok();
}

bool LaunchMenu::RemoveOption(std::string_view id) {
  std::lock_guard lock(mutex_);
  const auto erased = std::erase_if(options_, [&](const LaunchOption& o) { return o.id == id; });
  return erased > 0;
}

void LaunchMenu::SetTitleName(std::string_view name) {
  if (auto set = GetSettings().title_name.SetText(SettingLayer::kTitle, name); !set) {
    REXLOG_WARN("launch menu: {}", set.error().GetDescription());
  }
}

void LaunchMenu::SetAccent(std::string_view color) {
  if (auto set = GetSettings().accent.SetText(SettingLayer::kTitle, color); !set) {
    REXLOG_WARN("launch menu: {}", set.error().GetDescription());
  }
}

void LaunchMenu::SetInfoLine(std::string label, std::function<std::string()> text, i32 order) {
  std::lock_guard lock(mutex_);
  for (Info& info : info_) {
    if (info.label == label) {
      info.text = std::move(text);
      info.order = order;
      return;
    }
  }
  info_.push_back({std::move(label), std::move(text), order});
}

void LaunchMenu::AddSkipCheck(std::function<std::string()> reason) {
  std::lock_guard lock(mutex_);
  skip_checks_.push_back(std::move(reason));
}

std::vector<LaunchOption> LaunchMenu::GetOptions() const {
  std::vector<LaunchOption> shown;
  {
    std::lock_guard lock(mutex_);
    shown = options_;
  }
  std::erase_if(shown, [](const LaunchOption& o) { return o.available && !o.available(); });
  std::map<std::string, i32> group_order;
  for (const LaunchOption& o : shown) {
    auto [it, added] = group_order.emplace(o.group, o.order);
    if (!added) {
      it->second = std::min(it->second, o.order);
    }
  }
  std::stable_sort(shown.begin(), shown.end(), [&](const LaunchOption& a, const LaunchOption& b) {
    const i32 ga = group_order[a.group];
    const i32 gb = group_order[b.group];
    if (ga != gb) {
      return ga < gb;
    }
    if (a.group != b.group) {
      return a.group < b.group;
    }
    return a.order < b.order;
  });
  return shown;
}

void LaunchMenu::AddOpenHook(std::function<void(const LaunchMenuOpening&)> hook) {
  std::lock_guard lock(mutex_);
  open_hooks_.push_back(std::move(hook));
}

void LaunchMenu::RunOpenHooks(const LaunchMenuOpening& opening) const {
  std::vector<std::function<void(const LaunchMenuOpening&)>> hooks;
  {
    std::lock_guard lock(mutex_);
    hooks = open_hooks_;
  }
  for (const auto& hook : hooks) {
    if (hook) {
      hook(opening);
    }
  }
}

void LaunchMenu::SetStatusLine(std::string id, std::function<LaunchStatus()> status, i32 order) {
  std::lock_guard lock(mutex_);
  for (Status& line : status_) {
    if (line.id == id) {
      line.status = std::move(status);
      line.order = order;
      return;
    }
  }
  status_.push_back({std::move(id), std::move(status), order});
}

std::vector<LaunchStatus> LaunchMenu::GetStatusLines() const {
  std::vector<Status> lines;
  {
    std::lock_guard lock(mutex_);
    lines = status_;
  }
  std::stable_sort(lines.begin(), lines.end(),
                   [](const Status& a, const Status& b) { return a.order < b.order; });
  std::vector<LaunchStatus> shown;
  for (const Status& line : lines) {
    if (LaunchStatus status = line.status ? line.status() : LaunchStatus{}; !status.text.empty()) {
      shown.push_back(std::move(status));
    }
  }
  return shown;
}

std::string LaunchMenu::GetSkipReason() const {
  std::vector<std::function<std::string()>> checks;
  {
    std::lock_guard lock(mutex_);
    checks = skip_checks_;
  }
  for (const auto& check : checks) {
    if (std::string reason = check(); !reason.empty()) {
      return reason;
    }
  }
  return {};
}

std::vector<std::pair<std::string, std::string>> LaunchMenu::GetInfoLines() const {
  std::vector<Info> lines;
  {
    std::lock_guard lock(mutex_);
    lines = info_;
  }
  std::stable_sort(lines.begin(), lines.end(),
                   [](const Info& a, const Info& b) { return a.order < b.order; });
  std::vector<std::pair<std::string, std::string>> shown;
  for (const Info& info : lines) {
    if (std::string text = info.text ? info.text() : std::string(); !text.empty()) {
      shown.emplace_back(info.label, std::move(text));
    }
  }
  return shown;
}

void LaunchMenu::CaptureBase(ISettingsRegistry& registry) {
  std::lock_guard lock(mutex_);
  base_.clear();
  for (const LaunchOption& option : options_) {
    for (const LaunchChoice& choice : option.choices) {
      for (const auto& [name, text] : choice.values) {
        if (auto found = registry.Find(name)) {
          base_.emplace(name, (*found)->GetText());
        }
      }
    }
  }
}

void LaunchMenu::RefreshBase(ISettingsRegistry& registry) {
  std::lock_guard lock(mutex_);
  for (auto& [name, text] : base_) {
    if (auto found = registry.Find(name)) {
      const SettingEntry entry = (*found)->GetEntry();
      if (entry.layer == SettingLayer::kTitle) {
        text = entry.text;
      }
    }
  }
}

std::map<std::string, std::string, std::less<>> LaunchMenu::GetBase() const {
  std::lock_guard lock(mutex_);
  return base_;
}

void LaunchMenu::Clear() {
  std::lock_guard lock(mutex_);
  options_.clear();
  info_.clear();
  skip_checks_.clear();
  open_hooks_.clear();
  status_.clear();
  base_.clear();
}

LaunchSettings& LaunchMenu::GetSettings() {
  static LaunchSettings& settings = [] -> LaunchSettings& {
    static LaunchSettings owner;
    if (auto registered = REX_SETTINGS().Register(owner); !registered) {
      std::fprintf(stderr, "launch settings are not registered, %s\n",
                   registered.error().message.c_str());
    }
    return owner;
  }();
  return settings;
}

SaveSettings& GetSaveSettings() {
  static SaveSettings& settings = [] -> SaveSettings& {
    static SaveSettings owner;
    if (auto registered = REX_SETTINGS().Register(owner); !registered) {
      std::fprintf(stderr, "save settings are not registered, %s\n",
                   registered.error().message.c_str());
    }
    return owner;
  }();
  return settings;
}

LaunchMenu& GetLaunchMenu() {
  static LaunchMenu menu;
  (void)menu.GetSettings();
  (void)GetSaveSettings();
  return menu;
}

// ---- state ----

LaunchMenuState::LaunchMenuState(std::vector<LaunchRow> rows, i32 timeout_seconds, f64 now)
    : rows_(std::move(rows)), timeout_(std::max(timeout_seconds, 0)) {
  values_.reserve(rows_.size());
  for (const LaunchRow& row : rows_) {
    values_.push_back(row.current);
  }
  focus_ = static_cast<i32>(rows_.size());  // Play
  if (timeout_ > 0) {
    deadline_ = now + timeout_;
  }
}

void LaunchMenuState::StopCountdown() {
  stopped_ = true;
  deadline_.reset();
}

void LaunchMenuState::Touch(f64) {
  if (IsOpen()) {
    StopCountdown();
  }
}

void LaunchMenuState::PadConnected(f64 now) {
  if (!IsOpen()) {
    return;
  }
  const bool first = !pad_seen_;
  pad_seen_ = true;
  if (first && !stopped_ && timeout_ > 0) {
    deadline_ = now + timeout_;
  }
}

void LaunchMenuState::Tick(f64 now) {
  if (IsOpen() && deadline_ && now >= *deadline_) {
    outcome_ = Outcome::kTimeout;
  }
}

std::optional<f64> LaunchMenuState::GetSecondsLeft(f64 now) const {
  if (!IsOpen() || !deadline_) {
    return std::nullopt;
  }
  return std::max(*deadline_ - now, 0.0);
}

bool LaunchMenuState::IsBesidePlayFocused() const {
  return focus_ >= 0 && focus_ < static_cast<i32>(rows_.size()) &&
         rows_[static_cast<size_t>(focus_)].beside_play;
}

void LaunchMenuState::Move(i32 delta) {
  // Up and Down walk the list and Play; the tick boxes beside Play are skipped. On one of those,
  // Up goes on as from Play and Down stays.
  const i32 play = static_cast<i32>(rows_.size());
  i32 at = focus_;
  if (IsBesidePlayFocused()) {
    if (delta > 0) {
      return;
    }
    at = play;
  }
  const i32 step = delta < 0 ? -1 : 1;
  for (i32 i = at + step; i >= 0 && i <= play; i += step) {
    if (i == play || !rows_[static_cast<size_t>(i)].beside_play) {
      focus_ = i;
      return;
    }
  }
  focus_ = at;  // Nothing further that way.
}

bool LaunchMenuState::MoveBeside(i32 delta) {
  const bool on_play = IsPlayFocused();
  if (!on_play && !IsBesidePlayFocused()) {
    return false;  // A row of the list: Left and Right change its value.
  }
  // Play, then the tick boxes in row order, from left to right.
  std::vector<i32> stops{static_cast<i32>(rows_.size())};
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (rows_[i].beside_play) {
      stops.push_back(static_cast<i32>(i));
    }
  }
  const auto at = std::find(stops.begin(), stops.end(), focus_);
  const i64 next = (at - stops.begin()) + (delta < 0 ? -1 : 1);
  if (next >= 0 && next < static_cast<i64>(stops.size())) {
    focus_ = stops[static_cast<size_t>(next)];
  }
  return true;
}

bool LaunchMenuState::IsEnabled(size_t row) const {
  const LaunchRow& asked = rows_[row];
  if (asked.needs_option.empty()) {
    return true;
  }
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (rows_[i].id == asked.needs_option) {
      return values_[i] >= 0 && rows_[i].labels[static_cast<size_t>(values_[i])] == asked.needs_value;
    }
  }
  return false;
}

void LaunchMenuState::Change(i32 delta, bool wrap) {
  if (IsPlayFocused()) {
    return;
  }
  const LaunchRow& row = rows_[focus_];
  if (!row.locked.empty() || row.labels.empty() || !IsEnabled(static_cast<size_t>(focus_))) {
    return;
  }
  const i32 count = static_cast<i32>(row.labels.size());
  i32& value = values_[focus_];
  if (value < 0) {
    value = delta > 0 ? 0 : count - 1;  // A custom value gives way to a listed choice.
    return;
  }
  i32 next = value + delta;
  if (wrap) {
    next = (next % count + count) % count;
  }
  value = std::clamp(next, 0, count - 1);
}

void LaunchMenuState::Press(MenuKey key, f64) {
  if (!IsOpen()) {
    return;
  }
  StopCountdown();
  if (key != MenuKey::kDefaults) {
    confirm_defaults_ = false;
  }
  switch (key) {
    case MenuKey::kUp:
      Move(-1);
      break;
    case MenuKey::kDown:
      Move(1);
      break;
    case MenuKey::kLeft:
      if (!MoveBeside(-1)) {
        Change(-1, false);
      }
      break;
    case MenuKey::kRight:
      if (!MoveBeside(1)) {
        Change(1, false);
      }
      break;
    case MenuKey::kAccept:
      if (IsPlayFocused()) {
        outcome_ = Outcome::kPlay;
      } else if (!rows_[static_cast<size_t>(focus_)].page.empty()) {
        page_request_ = static_cast<size_t>(focus_);
      } else {
        Change(1, true);
      }
      break;
    case MenuKey::kStart:
      outcome_ = Outcome::kPlay;
      break;
    case MenuKey::kBack:
      for (size_t i = 0; i < rows_.size(); ++i) {
        values_[i] = rows_[i].current;
      }
      break;
    case MenuKey::kDefaults:
      if (!confirm_defaults_) {
        confirm_defaults_ = true;
        break;
      }
      confirm_defaults_ = false;
      for (size_t i = 0; i < rows_.size(); ++i) {
        if (rows_[i].locked.empty() && rows_[i].base >= 0) {
          values_[i] = rows_[i].base;
        }
      }
      break;
    case MenuKey::kX:
    case MenuKey::kLeftShoulder:
    case MenuKey::kRightShoulder:
    case MenuKey::kLeftTrigger:
    case MenuKey::kRightTrigger:
      break;
  }
}

std::optional<size_t> LaunchMenuState::TakePageRequest() {
  return std::exchange(page_request_, std::nullopt);
}

void LaunchMenuState::ReplaceRow(size_t row, LaunchRow replacement, i32 value) {
  if (row >= rows_.size()) {
    return;
  }
  const i32 count = static_cast<i32>(replacement.labels.size());
  rows_[row] = std::move(replacement);
  values_[row] = value >= 0 && value < count ? value : rows_[row].current;
}

bool LaunchMenuState::HasChanges() const {
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (IsChanged(i)) {
      return true;
    }
  }
  return false;
}

bool LaunchMenuState::NeedsRestart() const {
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (IsChanged(i) && rows_[i].restart) {
      return true;
    }
  }
  return false;
}

// ---- pad keys ----

std::vector<MenuKey> PadKeyReader::Sample(u16 buttons, i32 stick_x, i32 stick_y, f64 now,
                                          bool* any_change, bool pad_present) {
  std::vector<MenuKey> keys;
  const bool priming = pad_present && !pad_seen_;
  pad_seen_ = pad_present;  // a pad that went away is primed again when it comes back
  if (priming) {
    held_ = buttons;
  }
  const u16 pressed = static_cast<u16>(buttons & ~held_);
  held_ = buttons;
  // The direction held now: the d-pad first, then the left stick past its threshold.
  i32 dir = -1;
  if (buttons & hid::kPadDPadUp) {
    dir = static_cast<i32>(MenuKey::kUp);
  } else if (buttons & hid::kPadDPadDown) {
    dir = static_cast<i32>(MenuKey::kDown);
  } else if (buttons & hid::kPadDPadLeft) {
    dir = static_cast<i32>(MenuKey::kLeft);
  } else if (buttons & hid::kPadDPadRight) {
    dir = static_cast<i32>(MenuKey::kRight);
  } else if (std::abs(stick_y) >= std::abs(stick_x)) {
    if (stick_y >= kStickThreshold) {
      dir = static_cast<i32>(MenuKey::kUp);
    } else if (stick_y <= -kStickThreshold) {
      dir = static_cast<i32>(MenuKey::kDown);
    }
  } else if (stick_x >= kStickThreshold) {
    dir = static_cast<i32>(MenuKey::kRight);
  } else if (stick_x <= -kStickThreshold) {
    dir = static_cast<i32>(MenuKey::kLeft);
  }
  if (priming) {
    // Held as the pad appeared: no key, and no repeat until it is let go.
    dir_ = dir;
    next_repeat_ = std::numeric_limits<f64>::infinity();
  } else if (dir != dir_) {
    dir_ = dir;
    if (dir >= 0) {
      keys.push_back(static_cast<MenuKey>(dir));
      next_repeat_ = now + kRepeatDelay;
    }
  } else if (dir >= 0 && now >= next_repeat_) {
    keys.push_back(static_cast<MenuKey>(dir));
    next_repeat_ = now + kRepeatInterval;
  }
  const std::pair<u16, MenuKey> kMap[] = {{hid::kPadA, MenuKey::kAccept},
                                          {hid::kPadStart, MenuKey::kStart},
                                          {hid::kPadB, MenuKey::kBack},
                                          {hid::kPadY, MenuKey::kDefaults}};
  u16 mapped = hid::kPadDPadUp | hid::kPadDPadDown | hid::kPadDPadLeft | hid::kPadDPadRight;
  for (const auto& [bit, key] : kMap) {
    mapped |= bit;
    if (pressed & bit) {
      keys.push_back(key);
    }
  }
  if (any_change) {
    *any_change = (pressed & ~mapped) != 0;
  }
  return keys;
}

// ---- results ----

SaveSelection ApplyChoices(const LaunchMenuState& state, const std::vector<LaunchOption>& options,
                           ISettingsRegistry& registry, std::vector<std::string>* warnings) {
  SaveSelection selection;
  const auto& rows = state.GetRows();
  std::set<std::string> written;
  std::set<std::string> removed;
  for (size_t i = 0; i < rows.size() && i < options.size(); ++i) {
    const i32 value = state.GetValue(i);
    if (!state.IsChanged(i) || value < 0 || !rows[i].locked.empty()) {
      continue;
    }
    const LaunchChoice& choice = options[i].choices[static_cast<size_t>(value)];
    for (const auto& [name, text] : choice.values) {
      if (auto set = registry.SetText(SettingLayer::kFile, name, text); !set && warnings) {
        warnings->push_back(set.error().GetDescription());
      }
      if (value == rows[i].base) {
        removed.insert(name);
      } else {
        written.insert(name);
      }
    }
  }
  for (const std::string& name : written) {
    removed.erase(name);
  }
  selection.write.assign(written.begin(), written.end());
  selection.remove.assign(removed.begin(), removed.end());
  return selection;
}

std::string DescribeChoices(const LaunchMenuState& state) {
  std::string out;
  const auto& rows = state.GetRows();
  for (size_t i = 0; i < rows.size(); ++i) {
    const i32 value = state.GetValue(i);
    const std::string shown =
        value >= 0 ? rows[i].labels[static_cast<size_t>(value)] : rows[i].custom;
    out += std::format("{}{} {}{}", out.empty() ? "" : ", ", rows[i].label, shown,
                       state.IsChanged(i) ? " (changed)" : "");
  }
  return out.empty() ? std::string("no options") : out;
}

std::vector<std::string> RestartArguments(const std::vector<std::string>& original) {
  std::vector<std::string> args;
  for (size_t i = 0; i < original.size(); ++i) {
    const std::string& arg = original[i];
    if (arg.starts_with("--launch.skip=") || arg.starts_with("--no-launch.skip=")) {
      continue;
    }
    if (arg == "--launch.skip" || arg == "--no-launch.skip") {
      // As the command-line parser: a next token without "--" is the option's value.
      if (i + 1 < original.size() && !original[i + 1].starts_with("--")) {
        ++i;
      }
      continue;
    }
    args.push_back(arg);
  }
  args.push_back("--launch.skip=true");
  return args;
}

}  // namespace rex::launch
