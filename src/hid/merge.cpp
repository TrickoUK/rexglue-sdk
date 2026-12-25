/**
 * @file        hid/merge.cpp
 * @brief       Merging the pads of every driver
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "hid/input_internal.h"

namespace rex::hid::detail {

namespace {

constexpr f64 kThumbstickMax = 32767.0;

i16 LargerMagnitude(i16 a, i16 b) {
  return std::abs(static_cast<int>(a)) >= std::abs(static_cast<int>(b)) ? a : b;
}

bool PastDeadzone(i16 axis) {
  return std::abs(static_cast<int>(axis)) >= kThumbDeadzone;
}

i32 Deflection(i32 x, i32 y) {
  return static_cast<i32>(std::hypot(static_cast<f64>(x), static_cast<f64>(y)));
}

void MarkHeld(HeldAxis& axis, i32 x, i32 y, i32 threshold) {
  // The larger axis, as a menu reads a direction.
  if (std::max(std::abs(x), std::abs(y)) >= threshold) {
    const i32 deflection = Deflection(x, y);
    axis = {.held = true, .x = x, .y = y, .furthest = deflection, .nearest = deflection};
  }
}

void FollowHeld(HeldAxis& axis, i32 x, i32 y, i32 release, i32 threshold) {
  if (!axis.held) {
    return;
  }
  const i32 deflection = Deflection(x, y);
  // 120 degrees or more from where it was marked: a flick across, not a roll to the side.
  constexpr f64 kCosine = -0.5;
  const f64 dot = static_cast<f64>(x) * axis.x + static_cast<f64>(y) * axis.y;
  const bool opposite =
      deflection > 0 && dot <= kCosine * std::hypot(x, y) * std::hypot(axis.x, axis.y);
  // It must have eased below the threshold, or a wobble or a roll of a held stick would count.
  const i32 step = threshold - release;
  const bool pushed_again = axis.nearest < threshold && axis.furthest - axis.nearest >= step &&
                            deflection - axis.nearest >= step;
  if (deflection < release || opposite || pushed_again) {
    axis = {};
    return;
  }
  if (deflection > axis.furthest) {
    axis.furthest = deflection;
    axis.nearest = deflection;
  } else {
    axis.nearest = std::min(axis.nearest, deflection);
  }
}

void ApplyRadial(f64 percentage, i16& axis_x, i16& axis_y) {
  if (percentage <= 0.0 || percentage >= 1.0) {
    return;
  }
  const f64 deadzone = kThumbstickMax * percentage;
  const f64 theta = std::atan2(static_cast<f64>(axis_y), static_cast<f64>(axis_x));
  const f64 cutoff_x = std::cos(theta) * deadzone;
  const f64 cutoff_y = std::sin(theta) * deadzone;
  if (std::abs(static_cast<f64>(axis_x)) < std::abs(cutoff_x)) {
    axis_x = 0;
  }
  if (std::abs(static_cast<f64>(axis_y)) < std::abs(cutoff_y)) {
    axis_y = 0;
  }
}

}  // namespace

void MergeInto(rex::hid::PadState& dst, const rex::hid::PadState& src) {
  dst.buttons = static_cast<u16>(dst.buttons | src.buttons);
  dst.left_trigger = std::max(dst.left_trigger, src.left_trigger);
  dst.right_trigger = std::max(dst.right_trigger, src.right_trigger);
  dst.thumb_lx = LargerMagnitude(dst.thumb_lx, src.thumb_lx);
  dst.thumb_ly = LargerMagnitude(dst.thumb_ly, src.thumb_ly);
  dst.thumb_rx = LargerMagnitude(dst.thumb_rx, src.thumb_rx);
  dst.thumb_ry = LargerMagnitude(dst.thumb_ry, src.thumb_ry);
}

bool IsNeutral(const rex::hid::PadState& state) {
  if (state.buttons != 0) {
    return false;
  }
  if (state.left_trigger >= kTriggerThreshold || state.right_trigger >= kTriggerThreshold) {
    return false;
  }
  return !PastDeadzone(state.thumb_lx) && !PastDeadzone(state.thumb_ly) &&
         !PastDeadzone(state.thumb_rx) && !PastDeadzone(state.thumb_ry);
}

void AddHeld(HeldInput& held, const rex::hid::PadState& state) {
  held.buttons = static_cast<u16>(held.buttons | state.buttons);
  MarkHeld(held.left_stick, state.thumb_lx, state.thumb_ly, kHeldStickThreshold);
  MarkHeld(held.right_stick, state.thumb_rx, state.thumb_ry, kHeldStickThreshold);
  MarkHeld(held.left_trigger, state.left_trigger, 0, kHeldTriggerThreshold);
  MarkHeld(held.right_trigger, state.right_trigger, 0, kHeldTriggerThreshold);
}

void UpdateHeld(HeldInput& held, const rex::hid::PadState& state, u16 pressed) {
  held.buttons = static_cast<u16>(held.buttons & state.buttons & ~pressed);
  FollowHeld(held.left_stick, state.thumb_lx, state.thumb_ly, kHeldStickRelease,
             kHeldStickThreshold);
  FollowHeld(held.right_stick, state.thumb_rx, state.thumb_ry, kHeldStickRelease,
             kHeldStickThreshold);
  FollowHeld(held.left_trigger, state.left_trigger, 0, kHeldTriggerRelease, kHeldTriggerThreshold);
  FollowHeld(held.right_trigger, state.right_trigger, 0, kHeldTriggerRelease,
             kHeldTriggerThreshold);
}

void HideHeld(const HeldInput& held, rex::hid::PadState& state) {
  state.buttons = static_cast<u16>(state.buttons & ~held.buttons);
  if (held.left_stick.held) {
    state.thumb_lx = 0;
    state.thumb_ly = 0;
  }
  if (held.right_stick.held) {
    state.thumb_rx = 0;
    state.thumb_ry = 0;
  }
  if (held.left_trigger.held) {
    state.left_trigger = 0;
  }
  if (held.right_trigger.held) {
    state.right_trigger = 0;
  }
}

void ApplyDeadzones(rex::hid::PadState& state, f64 left, f64 right) {
  ApplyRadial(left, state.thumb_lx, state.thumb_ly);
  ApplyRadial(right, state.thumb_rx, state.thumb_ry);
}

bool IsSamePad(const rex::hid::PadIdentity& a, const rex::hid::PadIdentity& b) {
  if (a.xinput_slot >= 0 && b.xinput_slot >= 0) {
    return a.xinput_slot == b.xinput_slot;
  }
  return !a.serial.empty() && !b.serial.empty() && a.vendor == b.vendor && a.product == b.product &&
         a.serial == b.serial;
}

void ActiveDeviceTracker::Observe(u32 user, const DeviceKey& key, const rex::hid::PadState& state) {
  if (user >= kMaxUsers || IsNeutral(state)) {
    return;
  }
  active_[user] = key;
  has_[user] = true;
}

bool ActiveDeviceTracker::GetActive(u32 user, DeviceKey& out) const {
  if (user >= kMaxUsers || !has_[user]) {
    return false;
  }
  out = active_[user];
  return true;
}

void ActiveDeviceTracker::Forget(const DeviceKey& key) {
  for (u32 user = 0; user < kMaxUsers; ++user) {
    if (has_[user] && active_[user] == key) {
      has_[user] = false;
    }
  }
}

}  // namespace rex::hid::detail
