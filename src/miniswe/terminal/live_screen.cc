// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/terminal/live_screen.h"

#include <algorithm>
#include <cstddef>

#include "miniswe/terminal/width.h"

namespace miniswe::terminal {
namespace {

constexpr std::string_view kReset = "\x1b[0m";
constexpr int kTabStop = 8;

std::string Csi(int number, char final_byte) {
  return "\x1b[" + std::to_string(number) + final_byte;
}

/// Text for the terminal: line ends are CR LF, as the terminal is in raw mode.
std::string ForTerminal(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    if (c == '\n') out += '\r';
    out += c;
  }
  return out;
}

/// Keeps colors and text, and tabs and line ends if |lines|; without it a tab is four
/// spaces. What it cannot decide yet because |text| ends inside it is left out and counted
/// in |held|.
std::string Clean(std::string_view text, bool lines, size_t* held) {
  std::string out;
  size_t i = 0;
  for (; i < text.size();) {
    const char c = text[i];
    if (c == '\x1b') {
      if (i + 1 < text.size() && text[i + 1] != '[') {
        ++i;  // a sequence we do not know: the escape goes, the rest is text
        continue;
      }
      size_t j = i + 2;
      while (j < text.size() && text[j] >= 0x20 && text[j] <= 0x3F) ++j;
      if (j >= text.size()) {
        if (held && text.size() - i < 64) break;  // may continue in the next call
        i = text.size();
        continue;
      }
      if (text[j] == 'm') {
        if (ColorSequenceLength(text, i)) out.append(text.substr(i, j + 1 - i));
        i = j + 1;
      } else {
        i = text[j] >= 0x40 && text[j] <= 0x7E ? j + 1 : j;
      }
      continue;
    }
    if (c == '\n' || c == '\t') {
      if (lines) out += c;
      else if (c == '\t') out += "    ";
      ++i;
      continue;
    }
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
      ++i;
      continue;
    }
    char32_t code = 0;
    const int length = DecodeUtf8(text, i, &code);
    if (length == 0) {
      if (held) break;
      i = text.size();
    } else if (length < 0) {
      out += "\xEF\xBF\xBD";
      ++i;
    } else {
      if (ColumnsOf(code) >= 0) out.append(text.substr(i, static_cast<size_t>(length)));
      i += static_cast<size_t>(length);
    }
  }
  if (held) *held = text.size() - i;
  return out;
}

/// Follows the colors in |text|: |state| is what must be written to get them back.
void FollowColors(std::string& state, std::string_view text) {
  for (size_t i = 0; i < text.size(); ++i) {
    const size_t length = ColorSequenceLength(text, i);
    if (!length) continue;
    const std::string_view params = text.substr(i + 2, length - 3);
    if (params.find_first_not_of('0') == std::string_view::npos) state.clear();
    else state.append(text.substr(i, length));
    i += length - 1;
  }
  if (state.size() > 1024) state.clear();  // pathological: better plain than slow
}

struct Unit {
  size_t begin = 0;
  int width = 0;
};

/// The characters of |text| that show; colors are skipped.
std::vector<Unit> UnitsOf(std::string_view text) {
  std::vector<Unit> units;
  for (size_t i = 0; i < text.size();) {
    if (const size_t color = ColorSequenceLength(text, i)) {
      i += color;
      continue;
    }
    char32_t code = 0;
    const int length = std::max(DecodeUtf8(text, i, &code), 1);
    units.push_back({i, std::max(ColumnsOf(code), 0)});
    i += static_cast<size_t>(length);
  }
  return units;
}

struct Position {
  int row = 0;
  int column = 0;  ///< |columns| after a character at the margin: the wrap is pending
};

/// Where a terminal that wraps puts characters: one that does not fit starts the next
/// row, also a wide one with a column left.
class Flow {
 public:
  explicit Flow(int columns) : columns_(columns) {}
  Position Place(int width) const {
    if (width > 0 && column_ > 0 && column_ + width > columns_) return {row_ + 1, 0};
    return {row_, column_};
  }
  void Add(int width) {
    const Position at = Place(width);
    row_ = at.row;
    column_ = at.column + width;
  }
  Position end() const { return {row_, column_}; }
  int rows() const { return row_ + 1; }

 private:
  int columns_;
  int row_ = 0;
  int column_ = 0;
};

int RowsOf(std::string_view text, int columns) {
  Flow flow(columns);
  for (const Unit& unit : UnitsOf(text)) flow.Add(unit.width);
  return flow.rows();
}

/// The row, counted from the first row of |text|, where the cursor stands when it is in
/// |column| of the unwrapped row.
int CursorRow(std::string_view text, int column, int columns) {
  const std::vector<Unit> units = UnitsOf(text);
  Flow flow(columns);
  size_t i = 0;
  int used = 0;
  for (; i < units.size() && used + units[i].width <= column; ++i) {
    used += units[i].width;
    flow.Add(units[i].width);
  }
  // Left of a character that moves to the next row, the cursor moves with it.
  return i < units.size() ? flow.Place(units[i].width).row : flow.end().row;
}

/// |text| cut into rows of |columns|: where each row starts.
std::vector<size_t> RowStarts(std::string_view text, int columns) {
  std::vector<size_t> starts(1, 0);
  Flow flow(columns);
  for (const Unit& unit : UnitsOf(text)) {
    flow.Add(unit.width);
    if (flow.rows() > static_cast<int>(starts.size())) starts.push_back(unit.begin);
  }
  return starts;
}

void DropRows(LiveScreen::Block& block, int limit) {
  const int excess = static_cast<int>(block.rows.size()) - limit;
  if (excess <= 0) return;
  const int top = std::min(excess, block.cursor_row);
  block.rows.erase(block.rows.begin(), block.rows.begin() + top);
  block.cursor_row -= top;
  block.rows.resize(static_cast<size_t>(limit));
}

bool Same(const LiveScreen::Block& a, const LiveScreen::Block& b) {
  return a.rows == b.rows && a.cursor_row == b.cursor_row && a.cursor_column == b.cursor_column;
}

}  // namespace

LiveScreen::LiveScreen(int columns, int rows)
    : columns_(std::max(columns, 1)), rows_(std::max(rows, 1)) {}

void LiveScreen::Append(std::string_view text) {
  const std::string input = held_ + std::string(text);
  size_t held = 0;
  const std::string clean = Clean(input, true, &held);
  held_ = input.substr(input.size() - held);
  if (clean.empty()) return;
  dirty_ = true;
  for (size_t start = 0; start < clean.size();) {
    const size_t end = std::min(clean.find_first_of("\n\t", start), clean.size());
    tail_.append(clean, start, end - start);
    if (end < clean.size() && clean[end] == '\t') {
      const int column = given_up_ + ColumnsOf(tail_);
      tail_.append(static_cast<size_t>(kTabStop - column % kTabStop), ' ');
    } else if (end < clean.size()) {
      FinishRow(tail_.size());
      given_up_ = 0;
    }
    start = end + 1;
  }
}

void LiveScreen::FinishRow(size_t length) {
  ready_.append(tail_, 0, length);
  ready_ += '\n';
  tail_.erase(0, length);
}

void LiveScreen::MeasureBlock() {
  above_ = 0;
  for (int i = 0; i < shown_.cursor_row; ++i)
    above_ += RowsOf(shown_.rows[static_cast<size_t>(i)], columns_);
  above_ += CursorRow(shown_.rows[static_cast<size_t>(shown_.cursor_row)],
                      shown_.cursor_column, columns_);
}

void LiveScreen::Resize(int columns, int rows) {
  columns_ = std::max(columns, 1);
  rows_ = std::max(rows, 1);
  dirty_ = true;
  if (drawn_) MeasureBlock();
}

std::string LiveScreen::ReplaceBlock() {
  std::string out = "\x1b[?2026h";
  if (drawn_ && above_ > 0) out += Csi(above_, 'A');
  out += "\r\x1b[J\x1b[?7h";
  out += color_;
  out += ForTerminal(ready_);
  FollowColors(color_, ready_);
  if (!color_.empty() || ready_.find('\x1b') != std::string::npos) out += kReset;
  ready_.clear();
  return out;
}

std::string LiveScreen::Draw(const Block& block_in) {
  Block block;
  for (const std::string& row : block_in.rows)
    block.rows.push_back(CutToColumns(Clean(row, false, nullptr), columns_));
  if (block.rows.empty()) block.rows.emplace_back();
  block.cursor_row = std::clamp(block_in.cursor_row, 0, static_cast<int>(block.rows.size()) - 1);
  block.cursor_column = std::clamp(block_in.cursor_column, 0, columns_ - 1);
  if (drawn_ && !dirty_ && Same(block, requested_)) return std::string();
  requested_ = block;

  // The unfinished line gives up its upper rows when it takes more than half the screen
  // or more than the block leaves. What it keeps are the first rows of the block.
  if (!UnitsOf(tail_).empty()) {
    const int room = rows_ - 1 - static_cast<int>(block.rows.size());
    const size_t allowed = static_cast<size_t>(std::clamp(room, 1, std::max(rows_ / 2, 1)));
    std::vector<size_t> starts = RowStarts(tail_, columns_);
    for (; starts.size() > allowed; starts = RowStarts(tail_, columns_)) {
      given_up_ += ColumnsOf(std::string_view(tail_).substr(0, starts[1]));
      FinishRow(starts[1]);
    }
    std::string color = color_;
    FollowColors(color, ready_);
    std::vector<std::string> rows;
    for (size_t i = 0; i < starts.size(); ++i) {
      const size_t end = i + 1 < starts.size() ? starts[i + 1] : tail_.size();
      const std::string row = tail_.substr(starts[i], end - starts[i]);
      rows.push_back(color + row);
      FollowColors(color, row);
    }
    block.rows.insert(block.rows.begin(), rows.begin(), rows.end());
    block.cursor_row += static_cast<int>(rows.size());
  }
  DropRows(block, std::max(rows_ - 1, 1));

  // Rows are cut to the width and wrapping is off: each is exactly one row, even if the
  // terminal does not agree with us about the width of a character.
  std::string out = ReplaceBlock() + "\x1b[?7l";
  for (size_t i = 0; i < block.rows.size(); ++i) {
    if (i > 0) out += "\r\n";
    out += block.rows[i];
    if (block.rows[i].find('\x1b') != std::string::npos) out += kReset;
  }
  const int up = static_cast<int>(block.rows.size()) - 1 - block.cursor_row;
  if (up > 0) out += Csi(up, 'A');
  out += Csi(block.cursor_column + 1, 'G');
  out += "\x1b[?7h\x1b[?2026l";

  drawn_ = true;
  dirty_ = false;
  shown_ = std::move(block);
  MeasureBlock();
  return out;
}

std::string LiveScreen::Leave() {
  if (!UnitsOf(tail_).empty()) FinishRow(tail_.size());
  tail_.clear();
  given_up_ = 0;
  held_.clear();
  if (!drawn_ && ready_.empty()) return std::string();
  const std::string out = ReplaceBlock() + "\x1b[?2026l";
  color_.clear();
  drawn_ = false;
  dirty_ = true;
  above_ = 0;
  return out;
}

}  // namespace miniswe::terminal
