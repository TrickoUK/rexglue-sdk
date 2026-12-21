/**
 * @file        ui/wrap_text.h
 * @brief       Word wrap for text drawn with a draw list (no ImGui window to wrap it), such as
 *              the launch menu's boxes over the save set list.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace rex::ui {

/** One line of WrapText: `text` has no '\n'. The spacing inside a line is kept as written. */
template <typename Measure>
std::vector<std::string> WrapLine(std::string_view text, float max_width, Measure& measure) {
  std::vector<std::string> lines;
  size_t line_start = std::string_view::npos;  // first character of the line being built
  size_t line_end = 0;                         // one past its last word
  size_t at = 0;
  while (at < text.size()) {
    while (at < text.size() && text[at] == ' ') {
      ++at;
    }
    if (at >= text.size()) {
      break;
    }
    size_t end = text.find(' ', at);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    if (line_start == std::string_view::npos) {
      line_start = at;
    } else if (!(measure(text.substr(line_start, end - line_start)) <= max_width)) {
      lines.emplace_back(text.substr(line_start, line_end - line_start));
      line_start = at;
    }
    line_end = end;
    at = end;
  }
  lines.emplace_back(line_start == std::string_view::npos
                         ? std::string_view()
                         : text.substr(line_start, line_end - line_start));
  return lines;
}

/**
 * Splits `text` into lines no wider than `max_width`, breaking at spaces, and always at '\n'.
 * `measure(s)` gives the drawn width of `s`. A word wider than `max_width` on its own gets a line
 * to itself (never split inside a word). Empty text gives one empty line, so a caller's line count
 * stays right.
 */
template <typename Measure>
std::vector<std::string> WrapText(std::string_view text, float max_width, Measure&& measure) {
  std::vector<std::string> lines;
  for (size_t start = 0;;) {
    const size_t nl = text.find('\n', start);
    const std::string_view part =
        text.substr(start, nl == std::string_view::npos ? std::string_view::npos : nl - start);
    std::vector<std::string> wrapped = WrapLine(part, max_width, measure);
    lines.insert(lines.end(), std::make_move_iterator(wrapped.begin()),
                 std::make_move_iterator(wrapped.end()));
    if (nl == std::string_view::npos) {
      return lines;
    }
    start = nl + 1;
  }
}

}  // namespace rex::ui
