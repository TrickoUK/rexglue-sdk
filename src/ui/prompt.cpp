#include "ui/prompt.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include <rex/string/text.h>
#include <rex/ui/menu_font.h>

namespace rex::ui {

using launch::MenuKey;

/**
 * Where everything in the panel goes, in window pixels. Every size is a multiple of MenuUnit, so
 * the panel takes the same part of the screen at every resolution.
 */
struct PromptLayout {
  f32 unit = 1.0f;
  MenuStyle style;
  ImVec2 panel;       /**< The size of the panel. */
  f32 inner = 0.0f;   /**< The width between the margins. */
  f32 body_font = 0.0f;
  f32 title_height = 0.0f;
  f32 body_height = 0.0f;
  bool button_row = true;             /**< Side by side, or one under the other when too wide. */
  f32 button_width = 0.0f;            /**< The same for every button. */
  std::vector<f32> button_heights;
};

namespace {

/** The height a text takes at a font size, wrapped at a width. */
ImVec2 MeasureText(const std::string& text, f32 font_size, f32 wrap_width) {
  ImGui::PushFont(nullptr, font_size);
  const ImVec2 size = ImGui::CalcTextSize(text.c_str(), nullptr, false, wrap_width);
  ImGui::PopFont();
  return size;
}

void DrawText(const std::string& text, f32 font_size, ImVec2 at, f32 wrap_width, ImU32 color) {
  ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), font_size, at, color, text.c_str(), nullptr,
                                      wrap_width);
}

/** Draws a text in the middle of a box. */
void DrawCentered(const std::string& text, f32 font_size, ImVec2 at, ImVec2 size, f32 wrap_width,
                  ImU32 color) {
  const ImVec2 text_size = MeasureText(text, font_size, wrap_width);
  DrawText(text, font_size,
           ImVec2(at.x + std::max((size.x - text_size.x) * 0.5f, 0.0f),
                  at.y + (size.y - text_size.y) * 0.5f),
           wrap_width, color);
}

/** One button: a click on it, and the mouse moving over it. */
struct ButtonMouse {
  bool clicked = false;
  bool hovered = false;
};

ButtonMouse DrawMenuButton(const char* id, const std::string& label, f32 font_size, ImVec2 at,
                           ImVec2 size, f32 wrap_width, bool focused, f32 unit,
                           const MenuStyle& style) {
  ImGui::SetCursorScreenPos(at);
  ButtonMouse mouse;
  mouse.clicked = ImGui::InvisibleButton(id, size);
  const ImVec2 moved = ImGui::GetIO().MouseDelta;
  mouse.hovered = ImGui::IsItemHovered() && (moved.x != 0.0f || moved.y != 0.0f);
  ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(at.x + size.x, at.y + size.y),
                                            focused ? style.accent : menu_colors::kButton,
                                            6.0f * unit);
  DrawCentered(label, font_size, at, size, wrap_width,
               focused ? style.on_accent : menu_colors::kText);
  return mouse;
}

// In units.
constexpr f32 kPanelWidth = 720.0f;
constexpr f32 kKeysPanelWidth = 840.0f;
constexpr f32 kKeyHeight = 46.0f;
constexpr f32 kKeyGap = 6.0f;
constexpr f32 kKeyFont = 24.0f;
constexpr f32 kWideKeyFont = 19.0f;
constexpr f32 kMargin = 32.0f;
constexpr f32 kTitleFont = 30.0f;
constexpr f32 kBodyFonts[] = {22.0f, 19.0f, 16.0f, 13.0f};  // The largest that fits the window.
constexpr f32 kFieldFont = 26.0f;
constexpr f32 kFieldHeight = 48.0f;
constexpr f32 kButtonFont = 24.0f;
constexpr f32 kButtonPad = 10.0f;
constexpr f32 kButtonGap = 12.0f;
constexpr f32 kHintFont = 16.0f;
constexpr f32 kGap = 20.0f;

PromptLayout MakeLayout(const PromptState& state, const ImVec2& display) {
  PromptLayout layout;
  const f32 unit = layout.unit = MenuUnit(display);
  const bool keys = state.GetView() == PromptState::View::kKeys;
  layout.panel.x = std::min((keys ? kKeysPanelWidth : kPanelWidth) * unit, display.x * 0.96f);
  layout.inner = layout.panel.x - 2.0f * kMargin * unit;
  layout.title_height = MeasureText(state.GetTitle(), kTitleFont * unit, layout.inner).y;

  const auto& buttons = state.GetButtons();
  const auto count = static_cast<f32>(buttons.size());
  f32 widest = 0.0f;
  for (const std::string& label : buttons) {
    widest = std::max(widest, MeasureText(label, kButtonFont * unit, 0.0f).x);
  }
  layout.button_width = std::max(widest + 48.0f * unit, 150.0f * unit);
  layout.button_row =
      layout.button_width * count + kButtonGap * unit * (count - 1.0f) <= layout.inner;
  f32 buttons_height = 0.0f;
  if (!layout.button_row) {
    layout.button_width = layout.inner;
  }
  for (const std::string& label : buttons) {
    const f32 wrap = layout.button_row ? 0.0f : layout.inner - 2.0f * kButtonPad * unit;
    const f32 height =
        MeasureText(label, kButtonFont * unit, wrap).y + 2.0f * kButtonPad * unit;
    layout.button_heights.push_back(height);
    buttons_height = layout.button_row ? std::max(buttons_height, height)
                                       : buttons_height + height + kButtonGap * unit;
  }

  if (keys) {
    buttons_height = KeyGrid::kRows * (kKeyHeight + kKeyGap) * unit;
  }

  const f32 fixed = kMargin * unit + layout.title_height + kGap * unit +
                    (state.IsTextInput() ? (kFieldHeight + kGap) * unit : 0.0f) + buttons_height +
                    kGap * unit + kHintFont * unit + kGap * unit;
  for (const f32 font : kBodyFonts) {
    layout.body_font = font * unit;
    layout.body_height = state.GetBody().empty()
                             ? 0.0f
                             : MeasureText(state.GetBody(), layout.body_font, layout.inner).y +
                                   kGap * unit;
    layout.panel.y = fixed + layout.body_height;
    if (layout.panel.y <= display.y * 0.94f) {
      break;
    }
  }
  return layout;
}

/** The text field: the text, its end in view when it is too long, the caret and the length. */
void DrawField(const PromptState& state, const PromptLayout& layout, ImVec2 at) {
  const f32 unit = layout.unit;
  const ImVec2 end(at.x + layout.inner, at.y + kFieldHeight * unit);
  ImDrawList* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(at, end, menu_colors::kButton, 6.0f * unit);
  draw->AddRect(at, end, layout.style.accent_text, 6.0f * unit, 0, 1.5f * unit);
  const std::string count = std::format("{}/{}", state.GetTextLength(), state.GetMaxLength());
  const f32 pad = 14.0f * unit;
  f32 right = end.x - pad;
  if (state.GetMaxLength() < PromptState::kDefaultTextLength) {
    const ImVec2 size = MeasureText(count, kHintFont * unit, 0.0f);
    right -= size.x;
    const bool full = state.GetTextLength() >= state.GetMaxLength();
    DrawText(count, kHintFont * unit, ImVec2(right, at.y + (kFieldHeight * unit - size.y) * 0.5f),
             0.0f, full ? menu_colors::kWarn : menu_colors::kDim);
    right -= pad;
  }
  const std::string text = state.GetText();
  const ImVec2 size = MeasureText(text, kFieldFont * unit, 0.0f);
  const f32 room = right - (at.x + pad) - 4.0f * unit;
  const f32 x = at.x + pad - std::max(size.x - room, 0.0f);
  const f32 y = at.y + (kFieldHeight - kFieldFont) * 0.5f * unit;
  draw->PushClipRect(ImVec2(at.x + pad, at.y), ImVec2(right, end.y), true);
  DrawText(text, kFieldFont * unit, ImVec2(x, y), 0.0f, menu_colors::kText);
  if (std::fmod(MenuNow(), 1.0) < 0.6) {
    draw->AddRectFilled(ImVec2(x + size.x + 1.0f * unit, y),
                        ImVec2(x + size.x + 3.0f * unit, y + kFieldFont * unit),
                        layout.style.accent_text);
  }
  draw->PopClipRect();
}

}  // namespace

PromptDialog::PromptDialog(PromptConfig config, PromptDone done, hid::IInputSystem* input)
    : state_(std::move(config)), done_(std::move(done)), input_(input) {
  label_ = std::format("###prompt{}", reinterpret_cast<u64>(this));
}

PromptDialog::~PromptDialog() {
  Complete({});
}

void PromptDialog::Complete(PromptResult result) {
  done_(std::move(result));
}

void PromptDialog::Finish() {
  if (state_.IsOpen() || closing_) {
    return;
  }
  closing_ = true;
  if (state_.GetOutcome() == PromptState::Outcome::kCanceled) {
    Complete({});
  } else {
    Complete(PromptResult{
        .canceled = false, .button = state_.GetChosenButton(), .text = state_.GetText()});
  }
}

void PromptDialog::Choose(u32 button) {
  state_.ChooseButton(button);
  Finish();
}

void PromptDialog::ReadInput(ImGuiIO& io, bool first_draw) {
  const MenuPads pads = ReadMenuPads(input_, PadView::kUI);
  pad_seen_ = pad_seen_ || pads.any_pad;
  for (const MenuKey key : pads_.Read(pads, MenuNow())) {
    state_.Press(key);
  }
  if (state_.GetView() == PromptState::View::kKeys && (pads_.GetPressed() & hid::kPadX) != 0) {
    state_.Erase();
  }
  if (state_.IsTextInput()) {
    RequestTyping();
  }
  if (first_draw) {
    return;  // Keys pressed before the prompt was on screen are not answers to it.
  }
  if (state_.IsTextInput()) {
    ReadTyping(io);
  }
  for (const MenuKey key : ReadMenuKeyboard()) {
    if (key == MenuKey::kAccept) {
      state_.PressEnter();
    } else {
      state_.Press(key);
    }
  }
}

void PromptDialog::RequestTyping() {
  // Tells the window to send characters, as ImGui's own text field does (ImGui hands this to
  // Platform_SetImeDataFn at the end of the frame).
  ImGuiPlatformImeData& ime = ImGui::GetCurrentContext()->PlatformImeData;
  ime.WantVisible = true;
  ime.WantTextInput = true;
  ime.ViewportId = ImGui::GetMainViewport()->ID;
}

void PromptDialog::ReadTyping(ImGuiIO& io) {
  std::u16string typed;
  for (const ImWchar character : io.InputQueueCharacters) {
    typed.push_back(static_cast<char16_t>(character));
  }
  io.InputQueueCharacters.resize(0);
  state_.Type(typed);
  if (ImGui::IsKeyPressed(ImGuiKey_Backspace, true)) {
    state_.Erase();
  }
  if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V)) {
    if (const char* clipboard = ImGui::GetClipboardText()) {
      state_.Type(string::ToUTF16(clipboard));
    }
  }
}

/** Draws the buttons and returns where they end. */
f32 PromptDialog::DrawButtons(const PromptLayout& layout, ImVec2 at) {
  const auto& buttons = state_.GetButtons();
  const auto count = static_cast<f32>(buttons.size());
  const f32 unit = layout.unit;
  f32 x = at.x;
  f32 y = at.y;
  if (layout.button_row) {
    const f32 row = layout.button_width * count + kButtonGap * unit * (count - 1.0f);
    x += (layout.inner - row) * 0.5f;
  }
  f32 row_height = 0.0f;
  for (u32 i = 0; i < buttons.size(); ++i) {
    const f32 height = layout.button_heights[i];
    const f32 wrap = layout.button_row ? 0.0f : layout.inner - 2.0f * kButtonPad * unit;
    const ButtonMouse mouse =
        DrawMenuButton(std::format("##button{}", i).c_str(), buttons[i], kButtonFont * unit,
                       ImVec2(x, y), ImVec2(layout.button_width, height), wrap,
                       state_.GetFocus() == i, unit, layout.style);
    if (mouse.clicked) {
      state_.ChooseButton(i);
    } else if (mouse.hovered) {
      state_.FocusButton(i);
    }
    if (layout.button_row) {
      x += layout.button_width + kButtonGap * unit;
      row_height = std::max(row_height, height);
    } else {
      y += height + kButtonGap * unit;
    }
  }
  return y + row_height;
}

/** Draws the on-screen keyboard and returns where it ends. */
f32 PromptDialog::DrawKeys(const PromptLayout& layout, ImVec2 at) {
  const f32 unit = layout.unit;
  const f32 gap = kKeyGap * unit;
  const f32 column = (layout.inner + gap) / static_cast<f32>(KeyGrid::kColumns);
  const KeyGrid& keys = state_.GetKeys();
  f32 y = at.y;
  for (u32 row = 0; row < KeyGrid::kRows; ++row) {
    const u32 count = KeyGrid::GetKeyCount(row);
    const f32 pitch = column * static_cast<f32>(KeyGrid::kColumns / count);
    for (u32 key = 0; key < count; ++key) {
      const KeyGrid::Position position{.row = row, .key = key};
      const KeyGrid::Action action = keys.GetAction(position);
      const ImVec2 corner(at.x + pitch * static_cast<f32>(key), y);
      const ImVec2 size(pitch - gap, kKeyHeight * unit);
      const f32 font = action == KeyGrid::Action::kCharacter ? kKeyFont : kWideKeyFont;
      const ButtonMouse mouse = DrawMenuButton(
          std::format("##key{}-{}", row, key).c_str(), keys.GetLabel(position), font * unit, corner,
          size, 0.0f, keys.GetFocus() == position, unit, layout.style);
      if (action == KeyGrid::Action::kShift && keys.GetShift() != KeyGrid::Shift::kOff) {
        ImGui::GetWindowDrawList()->AddRect(corner, ImVec2(corner.x + size.x, corner.y + size.y),
                                            layout.style.accent_text, 6.0f * unit, 0,
                                            2.0f * unit);
      }
      if (mouse.clicked) {
        state_.PressKey(position);
      } else if (mouse.hovered) {
        state_.FocusKey(position);
      }
    }
    y += (kKeyHeight + kKeyGap) * unit;
  }
  return y - gap;
}

bool PromptDialog::Draw(ImGuiIO& io) {
  const MenuFontScope menu_font;
  const bool first_draw = !opened_;
  if (first_draw) {
    ImGui::OpenPopup(label_.c_str());
    opened_ = true;
  }
  PromptLayout layout = MakeLayout(state_, io.DisplaySize);
  layout.style = GetMenuStyle();
  const f32 unit = layout.unit;
  ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x - layout.panel.x) * 0.5f,
                                 std::max((io.DisplaySize.y - layout.panel.y) * 0.5f, 0.0f)));
  ImGui::SetNextWindowSize(layout.panel);
  ImGui::PushStyleColor(ImGuiCol_PopupBg, menu_colors::kPanel);
  ImGui::PushStyleColor(ImGuiCol_Border, menu_colors::kRule);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f * unit);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * unit);
  const bool shown = ImGui::BeginPopupModal(
      label_.c_str(), nullptr,
      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
          ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollWithMouse);
  ImGui::PopStyleVar(3);
  ImGui::PopStyleColor(2);
  if (!shown) {
    // Another prompt took its place.
    Complete({});
    closing_ = true;
    return false;
  }
  ReadInput(io, first_draw);

  const ImVec2 window = ImGui::GetWindowPos();
  const f32 left = window.x + kMargin * unit;
  f32 y = window.y + kMargin * 0.75f * unit;
  DrawText(state_.GetTitle(), kTitleFont * unit, ImVec2(left, y), layout.inner, menu_colors::kText);
  y += layout.title_height + kGap * 0.5f * unit;
  ImGui::GetWindowDrawList()->AddLine(ImVec2(left, y), ImVec2(left + layout.inner, y),
                                      menu_colors::kRule, 1.5f * unit);
  y += kGap * 0.75f * unit;
  if (!state_.GetBody().empty()) {
    DrawText(state_.GetBody(), layout.body_font, ImVec2(left, y), layout.inner,
             menu_colors::kText);
    y += layout.body_height;
  }
  if (state_.IsTextInput()) {
    DrawField(state_, layout, ImVec2(left, y));
    y += (kFieldHeight + kGap) * unit;
  }

  if (state_.GetView() == PromptState::View::kKeys) {
    y = DrawKeys(layout, ImVec2(left, y));
  } else {
    y = DrawButtons(layout, ImVec2(left, y));
  }
  y += kGap * unit;

  DrawCentered(GetHint(), kHintFont * unit, ImVec2(left, y), ImVec2(layout.inner, kHintFont * unit),
               0.0f, menu_colors::kDim);

  if (!state_.IsOpen()) {
    ImGui::CloseCurrentPopup();
    Finish();
  }
  ImGui::EndPopup();
  return !closing_;
}

std::string PromptDialog::GetHint() const {
  if (state_.GetView() == PromptState::View::kKeys) {
    return pad_seen_ ? "A: Type     X: Delete     Y: Space     Start: Done     B: Back"
                     : "Type, then Enter: Done     Esc: Back";
  }
  std::string hint = pad_seen_ ? "A: Choose" : "Enter: Choose";
  if (state_.IsTextInput() && pad_seen_) {
    hint += "     Y: Edit";
  }
  if (state_.IsCancelable()) {
    hint += pad_seen_ ? "     B: Cancel" : "     Esc: Cancel";
  }
  return hint;
}

}  // namespace rex::ui
