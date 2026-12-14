/**
 * @file        app/game_files_check.h
 * @brief       What the app tells the player when the game files do not match the recompiled code,
 *              such as a game without the title update the code was built against
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <string>
#include <string_view>
#include <vector>

#include <rex/kernel/title_runtime.h>
#include <rex/types.h>

namespace rex::app {

/** Why a module of the game does not match its recompiled code. */
enum class GameFilesProblem : u8 {
  kUpdateMissing,    /**< No patch beside the module, and the title names a required update. */
  kOtherUpdate,      /**< A patch made for this module is beside it, and the result is not what
                          the code needs. */
  kOtherRelease,     /**< No patch, and the title names no required update. */
  kUnreadable,       /**< The module itself cannot be read. */
  kUpdateUnreadable, /**< The patch beside the module cannot be read, or cannot be applied. */
  kNotAPatch,        /**< The file beside the module, named as its patch, is no delta patch. */
  kBaseOtherRelease, /**< The patch beside the module was made for another release of it: the
                          module is of another release than the update and the code. */
};

/** The screen and the log line for a module that does not match. */
struct GameFilesReport {
  GameFilesProblem problem = GameFilesProblem::kOtherRelease;
  std::string heading;
  std::vector<std::string> lines; /**< The message, a paragraph each. */
  std::string detail;             /**< The module and both digests, for a bug report. */
  std::string log;                /**< One line for the log, with both digests. */
};

/** One user's pad, as the game files screen reads it each frame. */
struct PadSample {
  bool connected = false; /**< A pad is assigned to the user. */
  u16 held = 0;           /**< The buttons down now (GetState). */
  u16 presses = 0;        /**< The buttons that went down since the last read (TakePadPresses):
                               a tap shorter than a frame is here and not in held. */
};

/**
 * Tells a new pad press from buttons held, for each pad on its own. A pad's first sample, and its
 * first after it (re)connects, only records what it holds, and a button held on stays no press,
 * however long: unlike the menus' key reader, it never repeats. A button one pad holds does not
 * hide the same button pressed on another pad. A tap that went down and up between two samples
 * counts, from the input system's press queue.
 */
class PadPressReader {
 public:
  static constexpr u32 kPads = 4;

  /** @return True when a pad has a button down now, or tapped, that was up at its last sample. */
  bool Sample(const std::array<PadSample, kPads>& pads) {
    const u32 forgotten = forgotten_.exchange(0, std::memory_order_acq_rel);
    bool pressed = false;
    for (u32 pad = 0; pad < kPads; ++pad) {
      const PadSample& sample = pads[pad];
      if (!sample.connected || (forgotten & (1u << pad)) != 0) {
        primed_[pad] = false;
      }
      if (!sample.connected) {
        continue;
      }
      if (!primed_[pad]) {
        // A pad that is new to the screen: what it holds, or what its queue holds from before,
        // is not an answer.
        primed_[pad] = true;
        held_[pad] = sample.held;
        continue;
      }
      // A queued press of a button that was down at the last sample and still is cannot be told
      // from a pad reconnecting with it held: only a button up at either end counts.
      const u16 down = static_cast<u16>(sample.held & ~held_[pad]);
      const u16 tapped = static_cast<u16>(sample.presses & ~(held_[pad] & sample.held));
      pressed = pressed || down != 0 || tapped != 0;
      held_[pad] = sample.held;
    }
    return pressed;
  }

  /**
   * Forgets a pad that connected or disconnected, so that its next sample only records what it
   * holds. Safe from any thread (the input system's connection callback).
   */
  void Forget(u32 pad) {
    if (pad < kPads) {
      forgotten_.fetch_or(1u << pad, std::memory_order_acq_rel);
    }
  }

  /**
   * The reader before each pad was read on its own (REX_GAME_FILES_PAD_READER=merged): one edge
   * state over the buttons of all pads ORed.
   */
  bool SampleMerged(u16 buttons) {
    const bool pressed = merged_primed_ && (buttons & ~merged_held_) != 0;
    merged_held_ = buttons;
    merged_primed_ = true;
    return pressed;
  }

 private:
  std::array<u16, kPads> held_{};
  std::array<bool, kPads> primed_{};
  std::atomic<u32> forgotten_{0};
  u16 merged_held_ = 0;
  bool merged_primed_ = false;
};

/** How the game files screen reads the pads, from REX_GAME_FILES_PAD_READER. */
enum class PadReaderMode : u8 {
  kPads,   /**< Unset: each pad on its own, with taps and reconnects (the fix). */
  kMerged, /**< merged: one edge state over all pads ORed, as a9dd2ed6. */
  kRepeat, /**< repeat: the menus' key reader, whose held directions repeat, as before it. */
};

/** @return The mode REX_GAME_FILES_PAD_READER names, kPads when it is unset or unknown. */
PadReaderMode PadReaderModeFromEnv();

/** The number of frames the game files screen has sampled the pads, since the process started:
 * a test waits on it to know the screen has seen what it set. */
u64 GameFilesScreenSamples();

/**
 * Tells apart why a module does not match and words it for the player. REX_GAME_FILES_ERROR_FIRST=0
 * takes a patch beside the module as another update before any read error, as before df1caba2.
 *
 * @param mismatch The module, as TitleRuntime::GetImageMismatch gives it.
 * @param required_update The title update the code needs (title.required_update), empty when the
 *                        title names none: the message is then generic.
 */
GameFilesReport DescribeGameFilesMismatch(const kernel::ImageMismatch& mismatch,
                                          std::string_view required_update);

}  // namespace rex::app
