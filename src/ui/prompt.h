/**
 * @file        ui/prompt.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <concepts>
#include <string>
#include <type_traits>

#include <rex/types.h>
#include <rex/ui/ui_system.h>
#include <rex/ui/dialog.h>
#include <rex/utility.h>

#include "ui/menu_input.h"
#include "ui/prompt_state.h"

namespace rex::ui {

class PromptDone : public rex::MoveOnly {
 public:
  PromptDone() = default;

  template <typename F>
    requires(!std::same_as<std::remove_cvref_t<F>, PromptDone> && std::invocable<F&, PromptResult>)
  PromptDone(F&& done) : done_(std::forward<F>(done)) {}

  PromptDone(PromptDone&& other) noexcept : done_(std::move(other.done_)) { other.done_ = nullptr; }

  PromptDone& operator=(PromptDone&& other) noexcept {
    if (this != &other) {
      (*this)(PromptResult{});
      done_ = std::move(other.done_);
      other.done_ = nullptr;
    }
    return *this;
  }

  ~PromptDone() { (*this)(PromptResult{}); }

  void operator()(PromptResult result) {
    if (!done_) {
      return;
    }
    auto done = std::move(done_);
    done_ = nullptr;
    done(std::move(result));
  }

  explicit operator bool() const { return static_cast<bool>(done_); }

 private:
  rex::MoveOnlyFunction<void(PromptResult)> done_;
};

struct PromptLayout;

/**
 * Draws a PromptState in the middle of the window, sized by the window's height, and feeds it the
 * pads, the keyboard and the mouse. The pads are read past the UI block that hides them from the
 * title while the prompt is open.
 */
class PromptDialog final : public DialogBase {
 public:
  /**
   * @param input Where the pads are read, or null for a prompt without pads.
   */
  PromptDialog(PromptConfig config, PromptDone done, hid::IInputSystem* input = nullptr);
  ~PromptDialog() override;

  /** Presses a button. */
  void Choose(u32 button);
  std::string GetText() const { return state_.GetText(); }
  const PromptState& GetState() const { return state_; }

  bool Draw(ImGuiIO& io) override;

 private:
  void Complete(PromptResult result);
  /** Completes the prompt when the state has an answer. */
  void Finish();
  void ReadInput(ImGuiIO& io, bool first_draw);
  void RequestTyping();
  void ReadTyping(ImGuiIO& io);
  std::string GetHint() const;
  f32 DrawButtons(const PromptLayout& layout, ImVec2 at);
  f32 DrawKeys(const PromptLayout& layout, ImVec2 at);

  PromptState state_;
  PromptDone done_;
  hid::IInputSystem* input_;
  MenuPadReader pads_;
  std::string label_;
  bool pad_seen_ = false;
  bool opened_ = false;
  bool closing_ = false;
};

}  // namespace rex::ui
