// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A short list of choices that is filtered while one types, as in pi's `SelectList` with
/// its fuzzy filter. Does no I/O and knows no command; the caller feeds the entries and
/// the keys.

#ifndef MINISWE_TERMINAL_MENU_H_
#define MINISWE_TERMINAL_MENU_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "miniswe/terminal/style.h"

namespace miniswe::terminal {

class Menu {
 public:
  struct Entry {
    std::string value;        ///< what completes the text
    std::string label;        ///< shown and searched
    std::string description;
    std::string also;         ///< searched too, not shown
  };

  /// The most entries shown at once.
  static constexpr int kRows = 5;

  /// Replaces the entries and selects the first one that matches |filter|.
  void Open(std::vector<Entry> entries, std::string_view filter);
  /// Selects the first match.
  void SetFilter(std::string_view filter);
  void Close();
  /// Whether at least one entry matches.
  bool open() const { return !matches_.empty(); }
  /// Null when not open.
  const Entry* selected() const;
  /// |direction| is -1 or 1; wraps around.
  void Move(int direction);
  /// Empty when not open. Not cut to the width. At most |max_rows| rows, the count included,
  /// for a window that leaves little room; at least one entry is shown.
  std::vector<std::string> Rows(const Style& style, int max_rows = kRows + 1) const;

 private:
  std::vector<Entry> entries_;
  std::vector<size_t> matches_;  ///< indexes into |entries_|, best first
  size_t selection_ = 0;         ///< index into |matches_|
};

/// Lower is better; nullopt: no match. As pi's `fuzzyMatch()`, without its swap of digits:
/// the letters of |query| must occur in |text| in this order; contiguous runs and word
/// starts score best. ASCII letters compare without case.
std::optional<double> FuzzyScore(std::string_view query, std::string_view text);

}  // namespace miniswe::terminal

#endif  // MINISWE_TERMINAL_MENU_H_
