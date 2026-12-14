// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The text of a message being typed: cursor, history, pastes shown as one mark, and the
/// rows to draw for a width. Does no I/O.

#ifndef MINISWE_TERMINAL_EDITOR_H_
#define MINISWE_TERMINAL_EDITOR_H_

#include <string>
#include <string_view>
#include <vector>

#include "miniswe/terminal/key_decoder.h"

namespace miniswe::terminal {

class Editor {
 public:
  struct Rows {
    std::vector<std::string> rows;  ///< at least one
    int cursor_row = 0;
    int cursor_column = 0;
  };

  /// A pasted text longer than this many lines or characters is one unit, shown as
  /// `[paste #1 +123 lines]` or `[paste #1 1234 chars]`.
  static constexpr int kPasteLines = 10;
  static constexpr int kPasteChars = 1000;
  static constexpr size_t kHistorySize = 100;

  /// The width of a row; the cursor may stand after the last column.
  void SetColumns(int columns);
  /// Returns whether |key| was one for editing. Enter without Shift, Alt+Up and the keys
  /// of the program (Esc, Tab, Ctrl+C, Ctrl+D in an empty box, Ctrl+Z) are not.
  bool Handle(const Key& key);
  /// With the pastes in full.
  std::string text() const;
  bool empty() const { return items_.empty(); }
  /// Whether the cursor stands after the last character.
  bool cursor_at_end() const { return cursor_ == items_.size(); }
  /// Whether a paste is in the text, shown as a mark.
  bool has_paste() const;
  /// The cursor goes to the end. Control characters other than tab and line end are
  /// dropped.
  void SetText(std::string_view text);
  /// Also numbers pastes from 1 again.
  void Clear();
  /// Not twice in a row; the last 100.
  void AddHistory(std::string text);
  /// |max_rows| must be at least 1. Scrolled so that the cursor is visible.
  Rows Layout(int max_rows) const;

 private:
  /// A character, or a whole paste (|paste| is its number, |text| all of it).
  struct Item {
    std::string text;
    std::string label;  ///< what a paste shows
    int paste = 0;
    int columns = 0;    ///< of what is shown; a line end counts 1
  };
  struct Grid;

  Grid MakeGrid() const;
  void Insert(std::string_view text, int paste);
  void InsertText(std::string_view text);
  void Erase(size_t from, size_t to);
  void MoveVertically(int direction);
  void Edited();
  size_t LineStart(size_t index) const;
  size_t LineEnd(size_t index) const;
  /// Moves over the combining marks that belong to the character at |index|.
  size_t NextBoundary(size_t index) const;
  size_t PreviousBoundary(size_t index) const;
  void BrowseHistory(int direction);
  void Show(const std::string& text);

  std::vector<Item> items_;
  size_t cursor_ = 0;  ///< before |items_[cursor_]|
  int columns_ = 80;
  int next_paste_ = 1;
  int wanted_column_ = -1;  ///< kept while moving up and down
  std::vector<std::string> history_;
  int history_index_ = -1;  ///< -1: not browsing
  std::string unsent_;      ///< what was typed before the history was entered
  mutable int scroll_ = 0;  ///< the first row shown by Layout()
};

}  // namespace miniswe::terminal

#endif  // MINISWE_TERMINAL_EDITOR_H_
