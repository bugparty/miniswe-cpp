// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A model of a terminal for tests: cursor moves, `J`, colors, automatic wrapping with the
/// wrap pending after the last column, scrolling into a scrollback, and a resize that either
/// rewraps the text (most terminals) or cuts it (xterm). It also notes the modes that the
/// program asks for: bracketed paste, the Kitty keyboard protocol, modifyOtherKeys, the
/// cursor. A sequence it does not know is an error.

#ifndef MINISWE_TESTS_TERMINAL_MODEL_H_
#define MINISWE_TESTS_TERMINAL_MODEL_H_

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "miniswe/terminal/width.h"

namespace miniswe::testing {

using miniswe::terminal::ColumnsOf;
using miniswe::terminal::DecodeUtf8;

struct Cell {
  std::string text;  ///< empty: never written
  int width = 0;
  bool continuation = false;  ///< the second half of a wide character
  std::string color;          ///< the colors in force when it was written
};
struct Row {
  std::vector<Cell> cells;
  bool soft = false;  ///< the text goes on in the next row: a wrap, not a line end
};

Row BlankRow(int columns) {
  Row row;
  row.cells.resize(static_cast<size_t>(columns));
  return row;
}

std::string TextOf(const Row& row) {
  std::string out;
  for (const Cell& cell : row.cells) out += cell.text;
  return out;
}

bool IsBlank(const Row& row) {
  for (const Cell& cell : row.cells) {
    if (!cell.text.empty()) return false;
  }
  return true;
}

/// Wraps as VTE and most others do: text keeps its places in lines on a resize.
class Model {
 public:
  Model(int columns, int rows, bool rewrap) : columns_(columns), rows_(rows), rewrap_(rewrap) {
    for (int i = 0; i < rows; ++i) screen_.push_back(BlankRow(columns));
  }

  int columns() const { return columns_; }
  int rows() const { return rows_; }
  int row() const { return row_; }
  int column() const { return column_; }
  long absolute_row() const { return static_cast<long>(scrollback_.size()) + row_; }
  const std::string& color() const { return color_; }
  bool autowrap() const { return autowrap_; }
  const std::vector<std::string>& errors() const { return errors_; }
  /// What the program has asked of the terminal.
  bool bracketed_paste() const { return bracketed_paste_; }
  int kitty_depth() const { return kitty_depth_; }
  int modify_other_keys() const { return modify_other_keys_; }
  bool cursor_visible() const { return cursor_visible_; }
  int kitty_queries() const { return kitty_queries_; }
  int device_queries() const { return device_queries_; }

  /// All rows: scrollback, then the screen.
  std::vector<Row> All() const {
    std::vector<Row> all(scrollback_.begin(), scrollback_.end());
    all.insert(all.end(), screen_.begin(), screen_.end());
    return all;
  }
  size_t TotalRows() const { return scrollback_.size() + screen_.size(); }
  const Row& RowAt(size_t index) const {
    return index < scrollback_.size() ? scrollback_[index] : screen_[index - scrollback_.size()];
  }

  void Feed(std::string_view bytes) {
    for (size_t i = 0; i < bytes.size();) {
      const unsigned char c = static_cast<unsigned char>(bytes[i]);
      if (c == 0x1b) {
        i = Escape(bytes, i);
      } else if (c == '\r') {
        column_ = 0;
        ++i;
      } else if (c == '\n') {
        LineFeed();
        ++i;
      } else if (c < 0x20 || c == 0x7f) {
        errors_.push_back("control character " + std::to_string(c));
        ++i;
      } else {
        char32_t code = 0;
        const int length = DecodeUtf8(bytes, i, &code);
        if (length <= 0) {
          errors_.push_back("broken UTF-8");
          ++i;
          continue;
        }
        Write(code, std::string(bytes.substr(i, static_cast<size_t>(length))));
        i += static_cast<size_t>(length);
      }
    }
  }

  void Resize(int columns, int rows) {
    if (rewrap_) {
      Rewrap(columns, rows);
    } else {
      Cut(columns, rows);
    }
  }

  /// From now on |c| takes two columns here, whatever ColumnsOf() says.
  void widen(char32_t c) { widened_ = c; }

  /// A place that moves with the text through a rewrapping resize.
  void SetMark(long row, int column) {
    mark_row_ = row;
    mark_column_ = column;
  }
  long mark_row() const { return mark_row_; }
  bool MarkOnScreen() const { return mark_row_ < 0 || mark_row_ >= static_cast<long>(scrollback_.size()); }

 private:
  void LineFeed() {
    if (row_ == rows_ - 1) {
      scrollback_.push_back(screen_.front());
      screen_.erase(screen_.begin());
      screen_.push_back(BlankRow(columns_));
      --last_row_;
    } else {
      ++row_;
    }
  }

  void Write(char32_t code, const std::string& bytes) {
    const int width = code == widened_ ? 2 : ColumnsOf(code);
    if (width < 0) return;
    if (width == 0) {  // a combining mark joins the character written last
      if (last_row_ >= 0) screen_[static_cast<size_t>(last_row_)].cells[static_cast<size_t>(last_column_)].text += bytes;
      else errors_.push_back("lone combining mark");
      return;
    }
    if (width > columns_) return;  // nothing can show it
    if (autowrap_) {
      if (column_ > 0 && column_ + width > columns_) {
        screen_[static_cast<size_t>(row_)].soft = true;
        LineFeed();
        column_ = 0;
      }
    } else if (column_ + width > columns_) {
      column_ = columns_ - width;
    }
    Row& row = screen_[static_cast<size_t>(row_)];
    for (int k = column_; k < column_ + width; ++k) {  // do not leave half a wide character
      if (row.cells[static_cast<size_t>(k)].continuation && k > 0) row.cells[static_cast<size_t>(k - 1)] = Cell();
      if (row.cells[static_cast<size_t>(k)].width == 2 && k + 1 < columns_) row.cells[static_cast<size_t>(k + 1)] = Cell();
    }
    Cell cell;
    cell.text = bytes;
    cell.width = width;
    cell.color = color_;
    row.cells[static_cast<size_t>(column_)] = cell;
    last_row_ = row_;
    last_column_ = column_;
    if (width == 2) {
      Cell second;
      second.continuation = true;
      row.cells[static_cast<size_t>(column_ + 1)] = second;
    }
    column_ += width;
    if (!autowrap_ && column_ >= columns_) column_ = columns_ - 1;
  }

  size_t Escape(std::string_view bytes, size_t i) {
    if (i + 1 >= bytes.size() || bytes[i + 1] != '[') {
      errors_.push_back("escape without CSI");
      return i + 1;
    }
    size_t j = i + 2;
    while (j < bytes.size() && bytes[j] >= 0x30 && bytes[j] <= 0x3F) ++j;
    if (j >= bytes.size()) {
      errors_.push_back("cut off sequence");
      return bytes.size();
    }
    const std::string params(bytes.substr(i + 2, j - i - 2));
    const char final_byte = bytes[j];
    const int number = params.empty() || params[0] == '?' ? 0 : std::atoi(params.c_str());
    if (final_byte == 'u' && params == ">1") {
      ++kitty_depth_;
    } else if (final_byte == 'u' && params == "<") {
      if (kitty_depth_ > 0) --kitty_depth_;
      else errors_.push_back("Kitty flags popped without a push");
    } else if (final_byte == 'u' && params == "?") {
      ++kitty_queries_;
    } else if (final_byte == 'c' && params.empty()) {
      ++device_queries_;
    } else if (final_byte == 'm' && params.rfind(">4;", 0) == 0) {
      modify_other_keys_ = std::atoi(params.c_str() + 3);
    } else if ((final_byte == 'h' || final_byte == 'l') && params == "?2004") {
      bracketed_paste_ = final_byte == 'h';
    } else if ((final_byte == 'h' || final_byte == 'l') && params == "?25") {
      cursor_visible_ = final_byte == 'h';
    } else if (final_byte == 'm') {
      if (params.empty() || params == "0") color_.clear();
      else color_ += std::string(bytes.substr(i, j + 1 - i));
    } else if (final_byte == 'A') {
      row_ = std::max(0, row_ - std::max(number, 1));
      column_ = std::min(column_, columns_ - 1);
    } else if (final_byte == 'G') {
      column_ = std::min(std::max(number, 1) - 1, columns_ - 1);
    } else if (final_byte == 'J' && params.empty()) {
      EraseDown();
    } else if ((final_byte == 'h' || final_byte == 'l') && params == "?7") {
      autowrap_ = final_byte == 'h';
    } else if ((final_byte == 'h' || final_byte == 'l') && params == "?2026") {
      // Synchronized output: no visible difference here.
    } else {
      errors_.push_back("unexpected sequence " + params + final_byte);
    }
    return j + 1;
  }

  void EraseDown() {
    Row& row = screen_[static_cast<size_t>(row_)];
    for (int k = std::min(column_, columns_); k < columns_; ++k) row.cells[static_cast<size_t>(k)] = Cell();
    row.soft = false;
    for (int r = row_ + 1; r < rows_; ++r) screen_[static_cast<size_t>(r)] = BlankRow(columns_);
  }

  /// Text the way a terminal that rewraps keeps it: the rows joined by wraps are one line
  /// and are laid out again; a line end stays a line end. The window ends where the text
  /// ends, and shows the cursor.
  void Rewrap(int columns, int rows) {
    struct Unit {
      std::string text;
      int width;
      std::string color;
    };
    struct Tracked {
      long row;
      int column;
      size_t line = 0;
      size_t unit = 0;
      int extra = 0;
      bool valid = false;
    };
    const std::vector<Row> all = All();
    Tracked tracked[2] = {{absolute_row(), column_}, {mark_row_, mark_column_}};
    tracked[0].valid = true;
    tracked[1].valid = mark_row_ >= 0;

    long last = absolute_row();
    for (size_t i = 0; i < all.size(); ++i) {
      if (!IsBlank(all[i])) last = std::max(last, static_cast<long>(i));
    }
    std::vector<std::vector<Unit>> lines;
    for (long i = 0; i <= last;) {
      std::vector<Unit> units;
      for (;;) {
        std::vector<Unit> in_row;
        int gap = 0;
        const Row& row = all[static_cast<size_t>(i)];
        for (int k = 0; k < columns_;) {
          const Cell& cell = row.cells[static_cast<size_t>(k)];
          if (cell.continuation) {
            ++k;
          } else if (cell.text.empty()) {
            ++gap;
            ++k;
          } else {
            for (; gap > 0; --gap) in_row.push_back({" ", 1, ""});
            in_row.push_back({cell.text, cell.width, cell.color});
            k += cell.width;
          }
        }
        for (Tracked& t : tracked) {
          if (!t.valid || t.row != i) continue;
          int used = 0;
          size_t n = 0;
          while (n < in_row.size() && used + in_row[n].width <= t.column) used += in_row[n++].width;
          t.line = lines.size();
          t.unit = units.size() + n;
          // Beyond the text (or a pending wrap): the cursor keeps its distance from it.
          t.extra = n < in_row.size() || t.column >= columns_ ? 0 : t.column - used;
        }
        units.insert(units.end(), in_row.begin(), in_row.end());
        const bool soft = row.soft;
        ++i;
        if (!soft || i > last) break;
      }
      lines.push_back(std::move(units));
    }

    std::vector<Row> flat;
    for (size_t l = 0; l < lines.size(); ++l) {
      const long base = static_cast<long>(flat.size());
      std::vector<std::pair<int, int>> at;
      int row = 0;
      int column = 0;
      for (const Unit& unit : lines[l]) {
        if (column > 0 && column + unit.width > columns) {
          ++row;
          column = 0;
        }
        at.emplace_back(row, column);
        column += unit.width;
      }
      for (Tracked& t : tracked) {
        if (!t.valid || t.line != l) continue;
        std::pair<int, int> place = t.unit < at.size() ? at[t.unit] : std::make_pair(row, column);
        if (t.extra > 0) place.second = std::min(place.second + t.extra, columns - 1);
        t.row = base + place.first;
        t.column = place.second;
      }
      for (int r = 0; r <= row; ++r) {
        flat.push_back(BlankRow(columns));
        flat.back().soft = r < row;
      }
      for (size_t u = 0; u < lines[l].size(); ++u) {
        Row& target = flat[static_cast<size_t>(base + at[u].first)];
        Cell cell;
        cell.text = lines[l][u].text;
        cell.width = lines[l][u].width;
        cell.color = lines[l][u].color;
        target.cells[static_cast<size_t>(at[u].second)] = cell;
        if (cell.width == 2) target.cells[static_cast<size_t>(at[u].second + 1)].continuation = true;
      }
    }
    const long cursor = tracked[0].row;
    const long end = std::max(static_cast<long>(flat.size()) - 1, cursor);
    while (static_cast<long>(flat.size()) <= end) flat.push_back(BlankRow(columns));
    long start = std::max(0L, end - rows + 1);
    if (cursor < start) start = cursor;
    scrollback_.assign(flat.begin(), flat.begin() + start);
    screen_.assign(flat.begin() + start, flat.begin() + std::min<long>(flat.size(), start + rows));
    while (static_cast<int>(screen_.size()) < rows) screen_.push_back(BlankRow(columns));
    columns_ = columns;
    rows_ = rows;
    row_ = static_cast<int>(cursor - start);
    column_ = tracked[0].column;
    if (tracked[1].valid) {
      mark_row_ = tracked[1].row;
      mark_column_ = tracked[1].column;
    }
  }

  /// A terminal that cuts: nothing is rewrapped, what does not fit is lost.
  void Cut(int columns, int rows) {
    auto fit = [&](Row& row) {
      row.cells.resize(static_cast<size_t>(columns));
      if (row.cells.back().width == 2) row.cells.back() = Cell();
    };
    for (Row& row : scrollback_) fit(row);
    for (Row& row : screen_) fit(row);
    column_ = std::min(column_, columns - 1);
    int remove = rows_ - rows;
    while (remove > 0 && static_cast<int>(screen_.size()) - 1 > row_ && IsBlank(screen_.back())) {
      screen_.pop_back();
      --remove;
    }
    for (; remove > 0; --remove) {
      scrollback_.push_back(screen_.front());
      screen_.erase(screen_.begin());
      --row_;
    }
    while (static_cast<int>(screen_.size()) < rows) screen_.push_back(BlankRow(columns));
    columns_ = columns;
    rows_ = rows;
  }

  int columns_;
  int rows_;
  bool rewrap_;
  std::deque<Row> scrollback_;
  std::vector<Row> screen_;
  int row_ = 0;
  int column_ = 0;  ///< |columns_| while a wrap is pending
  bool autowrap_ = true;
  char32_t widened_ = 0;
  int last_row_ = -1;  ///< where a character was written last
  int last_column_ = 0;
  std::string color_;
  std::vector<std::string> errors_;
  bool bracketed_paste_ = false;
  int kitty_depth_ = 0;
  int modify_other_keys_ = 0;
  bool cursor_visible_ = true;
  int kitty_queries_ = 0;
  int device_queries_ = 0;
  long mark_row_ = -1;
  int mark_column_ = 0;
};

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_TERMINAL_MODEL_H_
