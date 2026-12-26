/**
 * @file        ui/menu_painter.h
 * @brief       The drawing parts of the full-screen menus, in layout units: fitted text, value
 *              arrows, tick boxes, bars and the button legend
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

#include <rex/types.h>
#include <rex/ui/menu_style.h>
#include <rex/ui/wrap_text.h>

namespace rex::ui {

/** Where a text went, in pixels, for the layout tests. */
struct DrawnMenuText {
  std::string text;
  ImVec2 low;
  ImVec2 high;
  i32 layer = 0; /**< MenuPainter::SetLayer: a box over the page is a layer of its own. */
};

/** Set by the layout tests: every text drawn is added, also where it is off the screen. */
inline std::vector<DrawnMenuText>* g_drawn_menu_text = nullptr;

/** Adds ImGui's last item, a text drawn without a MenuPainter, for the layout tests. */
inline void RecordMenuItem(std::string_view text) {
  if (g_drawn_menu_text) {
    g_drawn_menu_text->push_back(
        {std::string(text), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), 0});
  }
}

enum class Align : u8 { kLeft, kCentre, kRight };

/** One entry of a button legend: a pad button ("A", "X", "D-pad", "Start") and its use. */
struct LegendKey {
  std::string_view button;
  std::string_view use;
};

/** Draws at positions and sizes in units, `unit` pixels each. Text is placed by its middle line. */
class MenuPainter {
 public:
  MenuPainter(ImDrawList* draw, f32 unit) : draw_(draw), unit_(unit) {}

  f32 GetUnit() const { return unit_; }
  ImDrawList* GetList() const { return draw_; }
  void SetLayer(i32 layer) { layer_ = layer; }

  /** Clips to a part of the screen, until PopClip. One at a time. */
  void PushClip(f32 x0, f32 y0, f32 x1, f32 y1) {
    clip_.emplace(x0 * unit_, y0 * unit_, x1 * unit_, y1 * unit_);
    draw_->PushClipRect(At(x0, y0), At(x1, y1), true);
  }
  void PopClip() {
    draw_->PopClipRect();
    clip_.reset();
  }
  ImVec2 At(f32 x, f32 y) const { return {x * unit_, y * unit_}; }

  void Box(f32 x, f32 y, f32 w, f32 h, ImU32 color, f32 radius = 0.0f) {
    draw_->AddRectFilled(At(x, y), At(x + w, y + h), color, radius * unit_);
  }
  void Outline(f32 x, f32 y, f32 w, f32 h, ImU32 color, f32 radius, f32 thickness) {
    draw_->AddRect(At(x, y), At(x + w, y + h), color, radius * unit_, 0, thickness * unit_);
  }

  f32 Width(std::string_view text, f32 size) const {
    return ImGui::GetFont()
               ->CalcTextSizeA(size * unit_, FLT_MAX, 0.0f, text.data(), text.data() + text.size())
               .x /
           unit_;
  }

  /** The text, its end replaced by "..." when it is wider than `width`. */
  std::string Fit(std::string_view text, f32 size, f32 width) const {
    if (Width(text, size) <= width) {
      return std::string(text);
    }
    size_t end = text.size();
    while (end > 0) {
      end = PreviousCharacter(text, end);
      std::string cut = std::string(text.substr(0, end));
      while (!cut.empty() && cut.back() == ' ') {
        cut.pop_back();
      }
      cut += "...";
      if (Width(cut, size) <= width) {
        return cut;
      }
    }
    return {};
  }

  /** Lines no wider than `width`: at spaces, and inside a word that is too long for a line. */
  std::vector<std::string> Wrap(std::string_view text, f32 size, f32 width) const {
    const auto measure = [&](std::string_view part) { return Width(part, size); };
    std::vector<std::string> lines;
    for (std::string& line : WrapText(text, width, measure)) {
      std::string_view rest = line;
      while (Width(rest, size) > width) {
        size_t end = rest.size();
        while (end > 0 && Width(rest.substr(0, end), size) > width) {
          end = PreviousCharacter(rest, end);
        }
        if (end == 0) {
          break;  // Not one character fits.
        }
        lines.emplace_back(rest.substr(0, end));
        rest.remove_prefix(end);
      }
      lines.emplace_back(rest);
    }
    return lines;
  }

  /** Draws a text whose middle line is at `middle`. @return Its width. */
  f32 Text(f32 x, f32 middle, f32 size, ImU32 color, std::string_view text,
           Align align = Align::kLeft) {
    if (text.empty()) {
      return 0.0f;
    }
    const f32 width = Width(text, size);
    x -= align == Align::kCentre ? width * 0.5f : align == Align::kRight ? width : 0.0f;
    const ImVec2 at(std::round(x * unit_), std::round((middle - size * 0.5f) * unit_));
    draw_->AddText(nullptr, size * unit_, at, color, text.data(), text.data() + text.size());
    if (g_drawn_menu_text) {
      ImVec2 low = at;
      ImVec2 high(at.x + width * unit_, at.y + size * unit_);
      if (clip_) {
        low = ImVec2(std::max(low.x, clip_->x), std::max(low.y, clip_->y));
        high = ImVec2(std::min(high.x, clip_->z), std::min(high.y, clip_->w));
      }
      g_drawn_menu_text->push_back({std::string(text), low, high, layer_});
    }
    return width;
  }

  /** Wrap, at most `max_lines` lines: the last one then ends in "...". */
  std::vector<std::string> WrapFit(std::string_view text, f32 size, f32 width,
                                   size_t max_lines) const {
    std::vector<std::string> lines = Wrap(text, size, width);
    if (max_lines > 0 && lines.size() > max_lines) {
      std::string rest;
      for (size_t i = max_lines - 1; i < lines.size(); ++i) {
        rest += (rest.empty() ? "" : " ") + lines[i];
      }
      lines[max_lines - 1] = Fit(rest, size, width);
    }
    lines.resize(std::min(lines.size(), max_lines));
    return lines;
  }

  /**
   * Draws wrapped text, at most `max_lines` lines (the last one then ends in "...").
   *
   * @return The middle of the line after it.
   */
  f32 Paragraph(f32 x, f32 middle, f32 size, ImU32 color, std::string_view text, f32 width,
                f32 pitch, size_t max_lines) {
    for (const std::string& line : WrapFit(text, size, width, max_lines)) {
      Text(x, middle, size, color, line);
      middle += pitch;
    }
    return middle;
  }

  /** A "<" or ">" (dx -1 or 1), or "^" or "v" (dy -1 or 1), `size` units from middle to tip. */
  void Chevron(f32 x, f32 y, f32 size, i32 dx, i32 dy, ImU32 color) {
    const f32 half = size * 0.5f;
    const auto tip_x = static_cast<f32>(dx) * half;
    const auto tip_y = static_cast<f32>(dy) * half;
    const f32 side_x = dx != 0 ? 0.0f : size;
    const f32 side_y = dx != 0 ? size : 0.0f;
    const ImVec2 points[3] = {At(x - tip_x - side_x, y - tip_y - side_y), At(x + tip_x, y + tip_y),
                              At(x - tip_x + side_x, y - tip_y + side_y)};
    draw_->AddPolyline(points, 3, color, 0, 2.0f * unit_);
  }

  void TickBox(f32 x, f32 middle, bool ticked, ImU32 frame, ImU32 tick) {
    constexpr f32 kSize = 20.0f;
    const f32 y = middle - kSize * 0.5f;
    Outline(x, y, kSize, kSize, frame, 3.0f, 1.8f);
    if (ticked) {
      const ImVec2 points[3] = {At(x + 4.4f, y + 10.4f), At(x + 8.6f, y + 14.8f),
                                At(x + 16.0f, y + 5.4f)};
      draw_->AddPolyline(points, 3, tick, 0, 2.6f * unit_);
    }
  }

  void Bar(f32 x, f32 y, f32 w, f32 h, f32 fraction, ImU32 color) {
    Box(x, y, w, h, menu_colors::kRule, h * 0.5f);
    const f32 fill = w * std::clamp(fraction, 0.0f, 1.0f);
    if (fill > 0.0f) {
      Box(x, y, std::max(fill, h), h, color, h * 0.5f);
    }
  }

  /** The width of a pad button's picture. */
  f32 ButtonWidth(std::string_view button) const {
    return button.size() == 1 || button == "D-pad" ? 20.0f : Width(button, 12.0f) + 14.0f;
  }

  void PadButton(f32 x, f32 middle, std::string_view button) {
    constexpr ImU32 kGrey = IM_COL32(200, 205, 214, 255);
    constexpr ImU32 kInk = IM_COL32(16, 17, 21, 255);
    if (button == "D-pad") {
      Box(x + 6.5f, middle - 9.0f, 7.0f, 18.0f, kGrey, 2.0f);
      Box(x + 1.0f, middle - 3.5f, 18.0f, 7.0f, kGrey, 2.0f);
      return;
    }
    const f32 width = ButtonWidth(button);
    if (button.size() > 1) {
      Box(x, middle - 9.0f, width, 18.0f, kGrey, 6.0f);
    } else {
      const ImU32 color = button == "A"   ? IM_COL32(104, 182, 72, 255)
                          : button == "B" ? IM_COL32(222, 84, 76, 255)
                          : button == "X" ? IM_COL32(84, 148, 230, 255)
                                          : IM_COL32(236, 180, 48, 255);
      draw_->AddCircleFilled(At(x + 10.0f, middle), 10.0f * unit_, color, 32);
    }
    Text(x + width * 0.5f, middle, button.size() > 1 ? 12.0f : 14.0f, kInk, button, Align::kCentre);
  }

  /**
   * Draws a legend, its last line's middle at `middle`; more lines go above it when the keys do not
   * fit `width` on one.
   *
   * @param x The left end, the middle or the right end, as `align` says.
   */
  void Legend(f32 x, f32 middle, const std::vector<LegendKey>& keys, f32 width, Align align) {
    constexpr f32 kGap = 24.0f;
    constexpr f32 kFont = 15.0f;
    constexpr f32 kPitch = 26.0f;
    const auto key_width = [&](const LegendKey& key) {
      return ButtonWidth(key.button) + 7.0f + Width(key.use, kFont);
    };
    struct Line {
      size_t first;
      size_t end;
      f32 width;
    };
    std::vector<Line> lines;
    for (size_t i = 0; i < keys.size(); ++i) {
      const f32 more = key_width(keys[i]);
      if (lines.empty() || lines.back().width + kGap + more > width) {
        lines.push_back({i, i + 1, more});
      } else {
        lines.back().end = i + 1;
        lines.back().width += kGap + more;
      }
    }
    middle -= kPitch * static_cast<f32>(lines.empty() ? 0 : lines.size() - 1);
    for (const Line& line : lines) {
      f32 at = x - (align == Align::kCentre ? line.width * 0.5f
                                            : align == Align::kRight ? line.width : 0.0f);
      for (size_t i = line.first; i < line.end; ++i) {
        PadButton(at, middle, keys[i].button);
        Text(at + ButtonWidth(keys[i].button) + 7.0f, middle, kFont, menu_colors::kDim,
             keys[i].use);
        at += key_width(keys[i]) + kGap;
      }
      middle += kPitch;
    }
  }

 private:
  /** The start of the UTF-8 character that ends at `end`. */
  static size_t PreviousCharacter(std::string_view text, size_t end) {
    --end;
    while (end > 0 && (static_cast<u8>(text[end]) & 0xC0) == 0x80) {
      --end;
    }
    return end;
  }

  ImDrawList* draw_;
  f32 unit_;
  i32 layer_ = 0;
  std::optional<ImVec4> clip_;
};

}  // namespace rex::ui
