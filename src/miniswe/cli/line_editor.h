// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A minimal line editor for a terminal in non-canonical, no-echo mode. The kernel's own
/// editing erases one column per character, which leaves half of a CJK character on
/// screen. Keys: Left/Right (Ctrl+B/F), Home/End (Ctrl+A/E), Backspace, Delete, Ctrl+W
/// (word before the cursor), Ctrl+U / Ctrl+K (to the start / end), Ctrl+D (delete, or end
/// of input on an empty line). Up/Down and other escape sequences are ignored.

#ifndef MINISWE_CLI_LINE_EDITOR_H_
#define MINISWE_CLI_LINE_EDITOR_H_

#include <locale.h>
#include <wchar.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace miniswe::cli {

/// Terminal columns of a code point (0 for combining marks, -1 if not printable).
inline int ColumnsOf(char32_t c) {
  static const locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", static_cast<locale_t>(0));
  if (!utf8) return c < 0x80 ? 1 : 2;
  const locale_t previous = uselocale(utf8);
  const int columns = wcwidth(static_cast<wchar_t>(c));
  uselocale(previous);
  return columns;
}

class LineEditor {
 public:
  enum class State { kEditing, kDone, kEndOfInput };

  /// |prompt_column| is where the cursor is when editing starts.
  LineEditor(int prompt_column, int terminal_width)
      : width_(std::max(terminal_width, 2)), start_(prompt_column % width_) {}

  /// Takes one input byte and appends what must be written to the terminal to |echo|.
  State Feed(unsigned char byte, std::string& echo) {
    if (escape_ == Escape::kStarted) {
      escape_ = byte == '[' || byte == 'O' ? Escape::kSequence : Escape::kNone;
      parameters_.clear();
      return State::kEditing;
    }
    if (escape_ == Escape::kSequence) {
      if (byte >= 0x40 && byte <= 0x7E) {
        escape_ = Escape::kNone;
        Key(static_cast<char>(byte), echo);
      } else if (parameters_.size() < 16) {
        parameters_ += static_cast<char>(byte);
      }
      return State::kEditing;
    }
    if (pending_ > 0) {
      if ((byte & 0xC0) == 0x80) {
        bytes_ += static_cast<char>(byte);
        code_ = (code_ << 6) | (byte & 0x3F);
        if (--pending_ == 0) Add(echo);
        return State::kEditing;
      }
      pending_ = 0;  // truncated character: drop it and handle |byte| normally
    }
    switch (byte) {
      case '\n':
      case '\r':
        MoveCursor(chars_.size(), echo);  // output must continue below the whole line
        echo += "\n";
        return State::kDone;
      case 0x04:  // Ctrl+D
        if (chars_.empty()) return State::kEndOfInput;
        Delete(echo);
        return State::kEditing;
      case 0x7F:
      case 0x08:
        if (cursor_ > 0) Erase(cursor_ - 1, cursor_, echo);
        return State::kEditing;
      case 0x15:  // Ctrl+U
        Erase(0, cursor_, echo);
        return State::kEditing;
      case 0x0B:  // Ctrl+K
        Erase(cursor_, chars_.size(), echo);
        return State::kEditing;
      case 0x17: {  // Ctrl+W
        size_t from = cursor_;
        while (from > 0 && chars_[from - 1].bytes == " ") --from;
        while (from > 0 && chars_[from - 1].bytes != " ") --from;
        Erase(from, cursor_, echo);
        return State::kEditing;
      }
      case 0x01:  // Ctrl+A
        MoveCursor(0, echo);
        return State::kEditing;
      case 0x05:  // Ctrl+E
        MoveCursor(chars_.size(), echo);
        return State::kEditing;
      case 0x02:  // Ctrl+B
        Left(echo);
        return State::kEditing;
      case 0x06:  // Ctrl+F
        Right(echo);
        return State::kEditing;
      case 0x1B:
        escape_ = Escape::kStarted;
        return State::kEditing;
      case '\t':
        byte = ' ';
        break;
      default:
        break;
    }
    if (byte < 0x20) return State::kEditing;
    pending_ = byte < 0x80 ? 0 : (byte & 0xE0) == 0xC0 ? 1 : (byte & 0xF0) == 0xE0 ? 2
               : (byte & 0xF8) == 0xF0 ? 3 : -1;
    if (pending_ < 0) {
      pending_ = 0;
      return State::kEditing;
    }
    bytes_.assign(1, static_cast<char>(byte));
    code_ = byte & (pending_ == 0 ? 0x7F : 0x3F >> pending_);
    if (pending_ == 0) Add(echo);
    return State::kEditing;
  }

  std::string line() const {
    std::string out;
    for (const Char& c : chars_) out += c.bytes;
    return out;
  }

 private:
  enum class Escape { kNone, kStarted, kSequence };
  struct Position {
    int row = 0;
    int column = 0;
  };
  struct Char {
    std::string bytes;
    int columns;
  };

  /// Wraps are written explicitly, so the cursor is always where |position| says.
  void Place(const Char& c, Position& position, std::string* echo) const {
    auto wrap = [&] {
      ++position.row;
      position.column = 0;
      if (echo) *echo += "\r\n";
    };
    if (position.column + c.columns > width_) wrap();
    if (echo) *echo += c.bytes;
    position.column += c.columns;
    if (position.column >= width_) wrap();
  }

  /// Where the cursor is on screen when it is before character |index|.
  Position PositionOf(size_t index) const {
    Position position{0, start_};
    for (size_t i = 0; i < index; ++i) Place(chars_[i], position, nullptr);
    if (index < chars_.size() && position.column + chars_[index].columns > width_)
      position = {position.row + 1, 0};  // a wide character that moved to the next row
    return position;
  }

  static void Move(Position from, Position to, std::string& echo) {
    if (to.row < from.row) echo += "\x1b[" + std::to_string(from.row - to.row) + "A";
    if (to.row > from.row) echo += "\x1b[" + std::to_string(to.row - from.row) + "B";
    echo += "\r";
    if (to.column > 0) echo += "\x1b[" + std::to_string(to.column) + "C";
  }

  void MoveCursor(size_t index, std::string& echo) {
    if (index == cursor_) return;
    Move(PositionOf(cursor_), PositionOf(index), echo);
    cursor_ = index;
  }

  /// Combining marks move together with the character they belong to.
  void Left(std::string& echo) {
    size_t index = cursor_;
    while (index > 0 && chars_[--index].columns == 0) {}
    MoveCursor(index, echo);
  }
  void Right(std::string& echo) {
    if (cursor_ == chars_.size()) return;
    size_t index = cursor_ + 1;
    while (index < chars_.size() && chars_[index].columns == 0) ++index;
    MoveCursor(index, echo);
  }
  void Delete(std::string& echo) {
    if (cursor_ < chars_.size()) Erase(cursor_, cursor_ + 1, echo);
  }

  /// The final byte of an escape sequence.
  void Key(char final_byte, std::string& echo) {
    const std::string first = parameters_.substr(0, parameters_.find(';'));
    if (final_byte == 'D') Left(echo);
    else if (final_byte == 'C') Right(echo);
    else if (final_byte == 'H') MoveCursor(0, echo);
    else if (final_byte == 'F') MoveCursor(chars_.size(), echo);
    else if (final_byte != '~') return;
    else if (first == "3") Delete(echo);
    else if (first == "1" || first == "7") MoveCursor(0, echo);
    else if (first == "4" || first == "8") MoveCursor(chars_.size(), echo);
  }

  /// Redraws the whole line; the screen cursor starts at |from| and ends at |cursor_|.
  void Redraw(Position from, std::string& echo) const {
    Move(from, {0, start_}, echo);
    echo += "\x1b[J";
    Position position{0, start_};
    for (const Char& c : chars_) Place(c, position, &echo);
    Move(position, PositionOf(cursor_), echo);
  }

  void Add(std::string& echo) {
    const int columns = ColumnsOf(code_);
    if (columns < 0) return;  // C1 controls and the like
    const Position from = PositionOf(cursor_);
    const bool at_end = cursor_ == chars_.size();
    chars_.insert(chars_.begin() + static_cast<ptrdiff_t>(cursor_), {bytes_, columns});
    ++cursor_;
    if (!at_end) {
      Redraw(from, echo);
      return;
    }
    Position position = PositionOf(cursor_ - 1);
    if (position.row > from.row) echo += "\r\n";
    Place(chars_.back(), position, &echo);
  }

  /// Removes the characters [from, to) and leaves the cursor at |from|.
  void Erase(size_t from, size_t to, std::string& echo) {
    if (from >= to) return;
    const Position at = PositionOf(cursor_);
    chars_.erase(chars_.begin() + static_cast<ptrdiff_t>(from),
                 chars_.begin() + static_cast<ptrdiff_t>(to));
    cursor_ = from;
    Redraw(at, echo);
  }

  const int width_;
  const int start_;
  std::vector<Char> chars_;
  size_t cursor_ = 0;
  std::string parameters_;
  Escape escape_ = Escape::kNone;
  std::string bytes_;
  char32_t code_ = 0;
  int pending_ = 0;
};

}  // namespace miniswe::cli

#endif  // MINISWE_CLI_LINE_EDITOR_H_
