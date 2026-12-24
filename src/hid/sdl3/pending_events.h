/**
 * @file        hid/sdl3/pending_events.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include <SDL3/SDL_events.h>

#include <rex/types.h>

namespace rex::hid::sdl3 {

/** How many waiting events are thinned out, reached only while nothing reads the pads. */
inline constexpr size_t kPendingEventLimit = 1024;

/** Reports whether the driver does anything with an event of a type. */
inline bool IsHandledEvent(u32 type) {
  switch (type) {
    case SDL_EVENT_JOYSTICK_ADDED:
    case SDL_EVENT_GAMEPAD_ADDED:
    case SDL_EVENT_GAMEPAD_REMOVED:
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
      return true;
    default:
      return false;
  }
}

/**
 * Removes the events a later one makes useless: all but the last of each axis, and all but the last
 * two of each button, which hold its state and whether it was pressed. The order stays.
 */
inline void ThinOutEvents(std::vector<SDL_Event>& events) {
  std::vector<std::pair<u64, int>> seen;
  // From the last event back, so the ones kept are the latest.
  const auto useless = [&seen](const SDL_Event& event) {
    u64 key = 0;
    int kept = 0;
    if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
      key = u64{event.gaxis.which} << 32 | event.gaxis.axis;
      kept = 1;
    } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
               event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
      key = u64{event.gbutton.which} << 32 | 0x100u | event.gbutton.button;
      kept = 2;
    } else {
      return false;
    }
    auto found = std::ranges::find(seen, key, &std::pair<u64, int>::first);
    if (found == seen.end()) {
      found = seen.insert(seen.end(), {key, 0});
    }
    return ++found->second > kept;
  };
  auto keep = events.end();
  for (auto at = events.end(); at != events.begin();) {
    --at;
    if (!useless(*at)) {
      *--keep = *at;
    }
  }
  events.erase(events.begin(), keep);
}

/** Adds an event to the ones that wait for a reader, whose number stays bounded without one. */
inline void AddPendingEvent(std::vector<SDL_Event>& pending, const SDL_Event& event) {
  if (!IsHandledEvent(event.type)) {
    return;
  }
  if (!pending.empty() && pending.size() % kPendingEventLimit == 0) {
    ThinOutEvents(pending);
  }
  pending.push_back(event);
}

}  // namespace rex::hid::sdl3
