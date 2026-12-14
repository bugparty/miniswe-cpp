// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Colors and rules for terminal output (what mini-swe-agent uses `rich` for). Knows
/// nothing about the agent.
///
/// Only put text of our own, or text already made safe for a terminal, through this: it
/// adds escape sequences but does not remove any.

#ifndef MINISWE_TERMINAL_STYLE_H_
#define MINISWE_TERMINAL_STYLE_H_

#include <sys/ioctl.h>

#include <string>
#include <string_view>

namespace miniswe::terminal {

enum class Color { kRed = 31, kGreen = 32, kYellow = 33 };

class Style {
 public:
  /// Disabled, every method returns plain text and Rule() returns nothing.
  explicit Style(bool enabled) : enabled_(enabled) {}

  bool enabled() const { return enabled_; }

  std::string Paint(std::string_view text, Color color) const { return Wrap(text, color, ""); }
  std::string Bold(std::string_view text, Color color) const { return Wrap(text, color, "1;"); }
  /// Faint text, for what is of less interest.
  std::string Dim(std::string_view text) const {
    if (!enabled_ || text.empty()) return std::string(text);
    return "\x1b[2m" + std::string(text) + "\x1b[0m";
  }

  /// A horizontal line across |width| columns, with its newline.
  std::string Rule(int width) const {
    if (!enabled_) return std::string();
    std::string line = "\x1b[2m";
    for (int i = 0; i < width; ++i) line += "─";
    return line + "\x1b[0m\n";
  }

 private:
  std::string Wrap(std::string_view text, Color color, const char* weight) const {
    if (!enabled_ || text.empty()) return std::string(text);
    return "\x1b[" + std::string(weight) + std::to_string(static_cast<int>(color)) + "m" +
           std::string(text) + "\x1b[0m";
  }

  bool enabled_;
};

/// Color only for a terminal that can show it; a non-empty NO_COLOR turns it off
/// (https://no-color.org). The arguments may be null.
inline bool UseColor(bool is_terminal, const char* no_color, const char* term) {
  if (!is_terminal || (no_color && *no_color)) return false;
  return !term || std::string_view(term) != "dumb";
}

/// Columns of the terminal on |fd|, or 80 if unknown.
inline int Width(int fd) {
  winsize size = {};
  return ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 ? size.ws_col : 80;
}

}  // namespace miniswe::terminal

#endif  // MINISWE_TERMINAL_STYLE_H_
