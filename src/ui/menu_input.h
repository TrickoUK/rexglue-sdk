/**
 * @file        ui/menu_input.h
 * @brief       The pad, keyboard and scaling parts shared by the SDK's full-screen menus: the
 *              launch menu and the prompts
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <utility>
#include <vector>

#include <imgui.h>

#include <rex/hid/input_system.h>
#include <rex/hid/pad.h>
#include <rex/launch_menu.h>
#include <rex/types.h>

namespace rex::ui {

/** The colours of the menus. */
namespace menu_colors {
inline constexpr ImU32 kPanel = IM_COL32(12, 14, 18, 255);
inline constexpr ImU32 kText = IM_COL32(230, 232, 236, 255);
inline constexpr ImU32 kDim = IM_COL32(140, 146, 156, 255);
inline constexpr ImU32 kAccent = IM_COL32(90, 165, 240, 255);
inline constexpr ImU32 kWarn = IM_COL32(230, 190, 90, 255);
inline constexpr ImU32 kRule = IM_COL32(60, 64, 72, 255);
inline constexpr ImU32 kButton = IM_COL32(40, 44, 52, 255);
inline constexpr ImU32 kButtonFocused = IM_COL32(60, 130, 210, 255);
}  // namespace menu_colors

/** The time the menus run on, in seconds. */
inline f64 MenuNow() {
  using namespace std::chrono;
  return duration<f64>(steady_clock::now().time_since_epoch()).count();
}

/**
 * The size of one layout unit: a 720th of the window height, so that a menu whose every font and
 * gap is a multiple of it looks the same at 720p, 1080p and 4K.
 */
inline f32 MenuUnit(const ImVec2& display) {
  return std::max(display.y / 720.0f, 0.5f);
}

/** Every pad merged: the buttons held on any, the left stick furthest from the centre. */
struct MenuPads {
  bool any_pad = false; /**< A real pad on some user. */
  u16 buttons = 0;
  u16 presses = 0; /**< Went down since the last read, short taps too (PadView::kUI only). */
  i32 x = 0;
  i32 y = 0;
  u8 left_trigger = 0; /**< The most pressed of any pad. */
  u8 right_trigger = 0;
};

enum class PadView : u8 {
  kTitle, /**< As the title reads them: neutral during a UI block. */
  kUI,    /**< As a dialog of the host reads them: a UI block does not hide them (ReadUIPad). */
};

inline MenuPads ReadMenuPads(hid::IInputSystem* input, PadView view) {
  MenuPads pads;
  if (!input) {
    return pads;
  }
  const auto merge = [&pads](const hid::PadState& state) {
    pads.buttons |= state.buttons;
    pads.left_trigger = std::max(pads.left_trigger, state.left_trigger);
    pads.right_trigger = std::max(pads.right_trigger, state.right_trigger);
    const i32 x = state.thumb_lx;
    const i32 y = state.thumb_ly;
    if (std::abs(x) + std::abs(y) > std::abs(pads.x) + std::abs(pads.y)) {
      pads.x = x;
      pads.y = y;
    }
  };
  for (u32 user = 0; user < hid::IInputSystem::kMaxUsers; ++user) {
    if (view == PadView::kUI) {
      if (const auto reading = input->ReadUIPad(user)) {
        pads.any_pad = true;
        pads.presses |= reading->presses;
        merge(reading->state);
      }
      continue;
    }
    // GetState answers for user 0 even with no pad (the neutral and keyboard sources), GetPadInfo
    // only for a real device.
    if (input->GetPadInfo(user)) {
      pads.any_pad = true;
    }
    if (const auto reading = input->GetState(user)) {
      merge(reading->state);
    }
  }
  return pads;
}

/**
 * Turns the merged pads into menu keys. The first read gives none: what is held then, and what was
 * pressed before it, belongs to whatever opened the menu. A tap shorter than a read counts.
 */
class MenuPadReader {
 public:
  /**
   * @param other Set true when a button that maps to no key went down. May be null.
   */
  std::vector<launch::MenuKey> Read(const MenuPads& pads, f64 now, bool* other = nullptr) {
    if (other) {
      *other = false;
    }
    const bool primed = !first_ && pad_seen_;
    const u16 tapped = static_cast<u16>(pads.presses & ~pads.buttons);
    pressed_ = primed ? static_cast<u16>((pads.buttons & ~held_) | tapped) : u16{0};
    held_ = pads.buttons;
    pad_seen_ = pads.any_pad;
    if (first_) {
      first_ = false;
      (void)reader_.Sample(pads.buttons, pads.x, pads.y, now, nullptr, pads.any_pad);
      return {};
    }
    std::vector<launch::MenuKey> keys =
        reader_.Sample(static_cast<u16>(pads.buttons | tapped), pads.x, pads.y, now, other,
                       pads.any_pad);
    if (tapped != 0) {
      // Up again already, so that the next press of the same button counts.
      (void)reader_.Sample(pads.buttons, pads.x, pads.y, now, nullptr, pads.any_pad);
    }
    return keys;
  }

  /** The buttons that went down in the last read, for one that maps to no menu key, such as X. */
  u16 GetPressed() const { return pressed_; }

 private:
  launch::PadKeyReader reader_;
  bool first_ = true;
  bool pad_seen_ = false;
  u16 held_ = 0;
  u16 pressed_ = 0;
};

/**
 * The on-screen keyboard's own pad keys (X, LB, RB, LT, RT) from a read of MenuPadReader: buttons
 * that went down, and triggers pulled past half way (again once let go below a quarter).
 */
class MenuExtraKeys {
 public:
  std::vector<launch::MenuKey> Read(const MenuPads& pads, u16 pressed) {
    using launch::MenuKey;
    std::vector<MenuKey> keys;
    if (pressed & hid::kPadX) {
      keys.push_back(MenuKey::kX);
    }
    if (pressed & hid::kPadLeftShoulder) {
      keys.push_back(MenuKey::kLeftShoulder);
    }
    if (pressed & hid::kPadRightShoulder) {
      keys.push_back(MenuKey::kRightShoulder);
    }
    const auto trigger = [&keys](u8 value, bool& down, MenuKey key) {
      if (!down && value >= kPull) {
        down = true;
        keys.push_back(key);
      } else if (down && value < kRelease) {
        down = false;
      }
    };
    if (first_) {
      // A trigger held as the reader starts is no press.
      first_ = false;
      left_down_ = pads.left_trigger >= kPull;
      right_down_ = pads.right_trigger >= kPull;
      return keys;
    }
    trigger(pads.left_trigger, left_down_, MenuKey::kLeftTrigger);
    trigger(pads.right_trigger, right_down_, MenuKey::kRightTrigger);
    return keys;
  }

 private:
  static constexpr u8 kPull = 128;
  static constexpr u8 kRelease = 64;
  bool first_ = true;
  bool left_down_ = false;
  bool right_down_ = false;
};

/**
 * The menu keys pressed on the keyboard this frame. Arrows repeat while held, Enter and Esc act
 * once per press. Call it while a frame is built.
 */
inline std::vector<launch::MenuKey> ReadMenuKeyboard() {
  using launch::MenuKey;
  static constexpr std::pair<ImGuiKey, MenuKey> kKeys[] = {
      {ImGuiKey_UpArrow, MenuKey::kUp},       {ImGuiKey_DownArrow, MenuKey::kDown},
      {ImGuiKey_LeftArrow, MenuKey::kLeft},   {ImGuiKey_RightArrow, MenuKey::kRight},
      {ImGuiKey_Enter, MenuKey::kAccept},     {ImGuiKey_KeypadEnter, MenuKey::kAccept},
      {ImGuiKey_Escape, MenuKey::kBack},
  };
  std::vector<MenuKey> pressed;
  for (const auto& [key, menu_key] : kKeys) {
    const bool repeat = menu_key != MenuKey::kAccept && menu_key != MenuKey::kBack;
    if (ImGui::IsKeyPressed(key, repeat)) {
      pressed.push_back(menu_key);
    }
  }
  return pressed;
}

}  // namespace rex::ui
