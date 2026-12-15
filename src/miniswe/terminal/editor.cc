// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/terminal/editor.h"

#include <algorithm>
#include <utility>

#include "miniswe/terminal/width.h"

namespace miniswe::terminal {
namespace {

bool IsNewline(const std::string& text) { return text == "\n"; }

/// A final line end does not start another line.
int CountLines(std::string_view text) {
  int lines = 1;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\n' && i + 1 < text.size()) ++lines;
  }
  return lines;
}

}  // namespace

/// The items laid out in rows for |columns_|.
struct Editor::Grid {
  struct Row {
    std::string text;
    int width = 0;
    /// Where each unit that has a width starts: its item and its column.
    std::vector<std::pair<size_t, int>> starts;
    size_t end_item = 0;       ///< the item after the row
    bool ends_line = false;    ///< a line end or the end of the text, not a wrap
  };
  std::vector<Row> rows;
  int cursor_row = 0;
  int cursor_column = 0;
};

void Editor::SetColumns(int columns) { columns_ = std::max(columns, 1); }

Editor::Grid Editor::MakeGrid() const {
  Grid grid;
  grid.rows.emplace_back();
  for (size_t i = 0; i <= items_.size(); ++i) {
    Grid::Row* row = &grid.rows.back();
    if (i == cursor_) {
      // The cursor before a unit goes where the unit goes, which may be the next row.
      grid.cursor_row = static_cast<int>(grid.rows.size()) - 1;
      grid.cursor_column = row->width;
    }
    if (i == items_.size()) break;
    const Item& item = items_[i];
    if (IsNewline(item.text) && item.paste == 0) {
      row->end_item = i;
      row->ends_line = true;
      grid.rows.emplace_back();
      continue;
    }
    // A unit wider than a row (a paste mark in a narrow box) is split by characters.
    std::string shown = item.paste ? item.label : item.text == "\t" ? "    " : item.text;
    std::vector<std::pair<std::string, int>> pieces;
    if (item.columns <= columns_) {
      pieces.emplace_back(shown, item.columns);
    } else {
      for (size_t at = 0; at < shown.size();) {
        char32_t code = 0;
        const int length = std::max(DecodeUtf8(shown, at, &code), 1);
        pieces.emplace_back(shown.substr(at, static_cast<size_t>(length)),
                            std::max(ColumnsOf(code), 0));
        at += static_cast<size_t>(length);
      }
    }
    for (size_t p = 0; p < pieces.size(); ++p) {
      const int width = pieces[p].second;
      if (width > 0 && row->width > 0 && row->width + width > columns_) {
        row->end_item = i;
        grid.rows.emplace_back();
        row = &grid.rows.back();
        if (p == 0 && i == cursor_) {
          grid.cursor_row = static_cast<int>(grid.rows.size()) - 1;
          grid.cursor_column = 0;
        }
      }
      if (p == 0 && width > 0) row->starts.emplace_back(i, row->width);
      row->text += pieces[p].first;
      row->width += width;
    }
  }
  grid.rows.back().end_item = items_.size();
  grid.rows.back().ends_line = true;
  return grid;
}

Editor::Rows Editor::Layout(int max_rows) const {
  const Grid grid = MakeGrid();
  const int total = static_cast<int>(grid.rows.size());
  max_rows = std::max(max_rows, 1);
  scroll_ = std::clamp(scroll_, 0, std::max(total - max_rows, 0));
  if (grid.cursor_row < scroll_) scroll_ = grid.cursor_row;
  if (grid.cursor_row >= scroll_ + max_rows) scroll_ = grid.cursor_row - max_rows + 1;
  Rows rows;
  for (int i = scroll_; i < std::min(total, scroll_ + max_rows); ++i)
    rows.rows.push_back(grid.rows[static_cast<size_t>(i)].text);
  rows.cursor_row = grid.cursor_row - scroll_;
  rows.cursor_column = grid.cursor_column;
  return rows;
}

bool Editor::has_paste() const {
  return std::any_of(items_.begin(), items_.end(), [](const Item& item) { return item.paste != 0; });
}

std::string Editor::text() const {
  std::string out;
  for (const Item& item : items_) out += item.text;
  return out;
}

void Editor::Insert(std::string_view text, int paste) {
  Item item;
  item.text = std::string(text);
  item.paste = paste;
  if (text == "\n") {
    item.columns = 1;
  } else if (text == "\t") {
    item.columns = 4;
  } else if (paste) {
    const int lines = CountLines(text);
    int chars = 0;
    for (char c : text) chars += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    item.label = "[paste #" + std::to_string(paste) +
                 (lines > kPasteLines ? " +" + std::to_string(lines) + " lines]"
                                      : " " + std::to_string(chars) + " chars]");
    item.columns = ColumnsOf(item.label);
  } else {
    char32_t code = 0;
    DecodeUtf8(text, 0, &code);
    item.columns = std::max(ColumnsOf(code), 0);
  }
  items_.insert(items_.begin() + static_cast<ptrdiff_t>(cursor_), std::move(item));
  ++cursor_;
}

void Editor::InsertText(std::string_view text) {
  for (size_t i = 0; i < text.size();) {
    char32_t code = 0;
    const int length = DecodeUtf8(text, i, &code);
    if (length <= 0) {
      ++i;
      continue;
    }
    const std::string_view one = text.substr(i, static_cast<size_t>(length));
    i += static_cast<size_t>(length);
    if (code == '\r') {
      if (i < text.size() && text[i] == '\n') continue;
      Insert("\n", 0);
    } else if (code == '\n' || code == '\t') {
      Insert(one, 0);
    } else if (code >= 0x20 && ColumnsOf(code) >= 0) {
      Insert(one, 0);
    }
  }
}

void Editor::Show(const std::string& text) {
  const int index = history_index_;
  SetText(text);
  history_index_ = index;
}

void Editor::SetText(std::string_view text) {
  items_.clear();
  cursor_ = 0;
  InsertText(text);
  Edited();
}

void Editor::Clear() {
  items_.clear();
  cursor_ = 0;
  next_paste_ = 1;
  Edited();
}

void Editor::Edited() {
  history_index_ = -1;
  wanted_column_ = -1;
}

void Editor::AddHistory(std::string text) {
  history_index_ = -1;
  if (text.empty() || (!history_.empty() && history_.back() == text)) return;
  history_.push_back(std::move(text));
  if (history_.size() > kHistorySize) history_.erase(history_.begin());
}

void Editor::Erase(size_t from, size_t to) {
  if (from >= to) return;
  items_.erase(items_.begin() + static_cast<ptrdiff_t>(from),
               items_.begin() + static_cast<ptrdiff_t>(to));
  cursor_ = from;
  Edited();
}

size_t Editor::LineStart(size_t index) const {
  while (index > 0 && !(IsNewline(items_[index - 1].text) && items_[index - 1].paste == 0))
    --index;
  return index;
}

size_t Editor::LineEnd(size_t index) const {
  while (index < items_.size() &&
         !(IsNewline(items_[index].text) && items_[index].paste == 0))
    ++index;
  return index;
}

namespace {
bool Combining(const std::string& text, int columns, int paste) {
  return paste == 0 && columns == 0 && !text.empty();
}
}  // namespace

size_t Editor::NextBoundary(size_t index) const {
  if (index >= items_.size()) return items_.size();
  ++index;
  while (index < items_.size() &&
         Combining(items_[index].text, items_[index].columns, items_[index].paste))
    ++index;
  return index;
}

size_t Editor::PreviousBoundary(size_t index) const {
  if (index == 0) return 0;
  --index;
  while (index > 0 &&
         Combining(items_[index].text, items_[index].columns, items_[index].paste))
    --index;
  return index;
}

void Editor::BrowseHistory(int direction) {
  if (direction < 0) {
    if (history_.empty()) return;
    if (history_index_ < 0) {
      unsent_ = text();
      history_index_ = static_cast<int>(history_.size()) - 1;
    } else if (history_index_ > 0) {
      --history_index_;
    } else {
      return;
    }
    Show(history_[static_cast<size_t>(history_index_)]);
    return;
  }
  if (history_index_ < 0) return;
  if (history_index_ + 1 < static_cast<int>(history_.size())) {
    ++history_index_;
    Show(history_[static_cast<size_t>(history_index_)]);
  } else {
    history_index_ = -1;
    Show(unsent_);
  }
}

void Editor::MoveVertically(int direction) {
  const Grid grid = MakeGrid();
  const int target = grid.cursor_row + direction;
  if (target < 0 || target >= static_cast<int>(grid.rows.size())) {
    BrowseHistory(direction);
    return;
  }
  const int wanted = wanted_column_ >= 0 ? wanted_column_ : grid.cursor_column;
  const Grid::Row& row = grid.rows[static_cast<size_t>(target)];
  // The last unit that starts at or before the wanted column, or the end of the line.
  size_t best = row.starts.empty() ? row.end_item : row.starts.front().first;
  for (const auto& [item, column] : row.starts) {
    if (column <= wanted) best = item;
  }
  if (row.ends_line && row.width <= wanted) best = row.end_item;
  cursor_ = best;
  wanted_column_ = wanted;
}

bool Editor::Handle(const Key& key) {
  if (key.alt) return false;
  const bool vertical = key.code == Key::Code::kUp || key.code == Key::Code::kDown;
  if (!vertical) wanted_column_ = -1;
  switch (key.code) {
    case Key::Code::kText:
      Insert(key.text, 0);
      Edited();
      return true;
    case Key::Code::kPaste: {
      Editor scratch;  // normalizes like the other ways in
      scratch.InsertText(key.text);
      const std::string clean = scratch.text();
      if (clean.empty()) return true;
      if (CountLines(clean) > kPasteLines ||
          static_cast<int>(scratch.items_.size()) > kPasteChars) {
        Insert(clean, next_paste_++);
      } else {
        InsertText(clean);
      }
      Edited();
      return true;
    }
    case Key::Code::kEnter:
      if (!key.shift) return false;
      Insert("\n", 0);
      Edited();
      return true;
    case Key::Code::kBackspace:
      Erase(PreviousBoundary(cursor_), cursor_);
      return true;
    case Key::Code::kDelete:
      Erase(cursor_, NextBoundary(cursor_));
      return true;
    case Key::Code::kLeft:
      cursor_ = PreviousBoundary(cursor_);
      return true;
    case Key::Code::kRight:
      cursor_ = NextBoundary(cursor_);
      return true;
    case Key::Code::kHome:
      cursor_ = LineStart(cursor_);
      return true;
    case Key::Code::kEnd:
      cursor_ = LineEnd(cursor_);
      return true;
    case Key::Code::kUp:
      MoveVertically(-1);
      return true;
    case Key::Code::kDown:
      MoveVertically(1);
      return true;
    case Key::Code::kControl:
      break;
    default:
      return false;
  }
  switch (key.text.empty() ? '\0' : key.text[0]) {
    case 'a': cursor_ = LineStart(cursor_); return true;
    case 'e': cursor_ = LineEnd(cursor_); return true;
    case 'b': cursor_ = PreviousBoundary(cursor_); return true;
    case 'f': cursor_ = NextBoundary(cursor_); return true;
    case 'j':
      Insert("\n", 0);
      Edited();
      return true;
    case 'd':
      if (items_.empty()) return false;
      Erase(cursor_, NextBoundary(cursor_));
      return true;
    case 'k': {
      const size_t end = LineEnd(cursor_);
      Erase(cursor_, cursor_ == end ? std::min(end + 1, items_.size()) : end);
      return true;
    }
    case 'u': {
      const size_t start = LineStart(cursor_);
      Erase(cursor_ == start && start > 0 ? start - 1 : start, cursor_);
      return true;
    }
    case 'w': {
      auto blank = [&](size_t i) {
        const Item& item = items_[i];
        return item.paste == 0 && (item.text == " " || item.text == "\t" || item.text == "\n");
      };
      size_t from = cursor_;
      while (from > 0 && blank(from - 1)) --from;
      while (from > 0 && !blank(from - 1)) --from;
      Erase(from, cursor_);
      return true;
    }
    default:
      return false;
  }
}

}  // namespace miniswe::terminal
