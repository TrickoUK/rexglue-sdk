/**
 * @file        tests/unit/hid/sdl3_pending_events_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <vector>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>

#include <rex/types.h>

#include "hid/sdl3/pending_events.h"

namespace {

SDL_Event Axis(rex::u32 pad, rex::u8 axis, rex::i16 value) {
  SDL_Event event{};
  event.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
  event.gaxis.which = pad;
  event.gaxis.axis = axis;
  event.gaxis.value = value;
  return event;
}

SDL_Event Button(rex::u32 pad, rex::u8 button, bool down) {
  SDL_Event event{};
  event.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
  event.gbutton.which = pad;
  event.gbutton.button = button;
  event.gbutton.down = down;
  return event;
}

SDL_Event Device(SDL_EventType type, rex::u32 pad) {
  SDL_Event event{};
  event.type = type;
  event.gdevice.which = pad;
  return event;
}

}  // namespace

REX_TEST_CASE("sdl3 events nobody reads stay bounded and keep what a reader needs",
              "[hid][sdl3]") {
  using rex::hid::sdl3::AddPendingEvent;
  std::vector<SDL_Event> pending;
  AddPendingEvent(pending, Device(SDL_EVENT_GAMEPAD_ADDED, 1));
  AddPendingEvent(pending, Device(SDL_EVENT_GAMEPAD_ADDED, 2));
  AddPendingEvent(pending, Button(2, SDL_GAMEPAD_BUTTON_START, true));
  AddPendingEvent(pending, Button(2, SDL_GAMEPAD_BUTTON_START, false));
  AddPendingEvent(pending, Axis(2, SDL_GAMEPAD_AXIS_LEFTX, 77));
  AddPendingEvent(pending, Device(SDL_EVENT_GAMEPAD_REMOVED, 1));
  for (int i = 0; i < 20000; ++i) {
    AddPendingEvent(pending, Axis(2, SDL_GAMEPAD_AXIS_LEFTY, static_cast<rex::i16>(i)));
    AddPendingEvent(pending, Button(2, SDL_GAMEPAD_BUTTON_SOUTH, i % 2 == 0));
    AddPendingEvent(pending, Device(SDL_EVENT_JOYSTICK_AXIS_MOTION, 2));
  }
  CHECK(pending.size() <= rex::hid::sdl3::kPendingEventLimit);

  // What a reader makes of the rest.
  std::vector<rex::u32> pads;
  bool start_pressed = false;
  bool start_down = false;
  bool south_pressed = false;
  bool south_down = false;
  int left_x = 0;
  int left_y = 0;
  for (const SDL_Event& event : pending) {
    if (event.type == SDL_EVENT_GAMEPAD_ADDED) {
      pads.push_back(event.gdevice.which);
    } else if (event.type == SDL_EVENT_GAMEPAD_REMOVED) {
      std::erase(pads, event.gdevice.which);
    } else if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
      (event.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX ? left_x : left_y) = event.gaxis.value;
    } else if (event.gbutton.button == SDL_GAMEPAD_BUTTON_START) {
      start_down = event.gbutton.down;
      start_pressed = start_pressed || start_down;
    } else {
      south_down = event.gbutton.down;
      south_pressed = south_pressed || south_down;
    }
  }
  CHECK(pads == std::vector<rex::u32>{2});
  CHECK(start_pressed);
  CHECK_FALSE(start_down);
  CHECK(south_pressed);
  CHECK_FALSE(south_down);
  CHECK(left_x == 77);
  CHECK(left_y == 19999);
}
