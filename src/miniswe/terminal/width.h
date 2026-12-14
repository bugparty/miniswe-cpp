// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// How many terminal columns text takes, and UTF-8 helpers the other parts share. Color
/// sequences (`CSI ... m`) take no column. Knows nothing about the agent.

#ifndef MINISWE_TERMINAL_WIDTH_H_
#define MINISWE_TERMINAL_WIDTH_H_

#include <locale.h>
#include <wchar.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

namespace miniswe::terminal {

/// Terminal columns of a code point (0 for combining marks, -1 if not printable).
inline int ColumnsOf(char32_t c) {
  static const locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", static_cast<locale_t>(0));
  if (!utf8) return c < 0x80 ? 1 : 2;
  const locale_t previous = uselocale(utf8);
  const int columns = wcwidth(static_cast<wchar_t>(c));
  uselocale(previous);
  return columns;
}

/// Decodes the UTF-8 character at |pos| into |code|. Returns its length in bytes, 0 if
/// |text| ends inside a character that could still become valid, or -1 if the byte at
/// |pos| cannot start a valid character (the caller skips one byte).
inline int DecodeUtf8(std::string_view text, size_t pos, char32_t* code) {
  const unsigned char lead = static_cast<unsigned char>(text[pos]);
  if (lead < 0x80) {
    *code = lead;
    return 1;
  }
  int length = 0;
  if (lead >= 0xC2 && lead <= 0xDF) length = 2;
  else if (lead >= 0xE0 && lead <= 0xEF) length = 3;
  else if (lead >= 0xF0 && lead <= 0xF4) length = 4;
  else return -1;
  char32_t value = lead & (0x7F >> length);
  for (int i = 1; i < length; ++i) {
    if (pos + i >= text.size()) return 0;
    const unsigned char next = static_cast<unsigned char>(text[pos + i]);
    // The second byte is the one that rules out overlong forms, surrogates and > U+10FFFF.
    unsigned char low = 0x80;
    unsigned char high = 0xBF;
    if (i == 1) {
      if (lead == 0xE0) low = 0xA0;
      if (lead == 0xED) high = 0x9F;
      if (lead == 0xF0) low = 0x90;
      if (lead == 0xF4) high = 0x8F;
    }
    if (next < low || next > high) return -1;
    value = (value << 6) | (next & 0x3F);
  }
  *code = value;
  return length;
}

/// The length of the color sequence (`CSI`, digits, `;` and `:`, `m`) at |pos|, or 0.
inline size_t ColorSequenceLength(std::string_view text, size_t pos) {
  if (pos + 1 >= text.size() || text[pos] != '\x1b' || text[pos + 1] != '[') return 0;
  size_t i = pos + 2;
  while (i < text.size() && ((text[i] >= '0' && text[i] <= '9') || text[i] == ';' ||
                             text[i] == ':')) {
    ++i;
  }
  return i < text.size() && text[i] == 'm' ? i + 1 - pos : 0;
}

/// Columns of |text|; color sequences take none, a tab takes 4, an invalid byte one.
inline int ColumnsOf(std::string_view text) {
  int columns = 0;
  for (size_t i = 0; i < text.size();) {
    if (const size_t color = ColorSequenceLength(text, i)) {
      i += color;
    } else if (text[i] == '\t') {
      columns += 4;
      ++i;
    } else {
      char32_t code = 0;
      const int length = DecodeUtf8(text, i, &code);
      if (length <= 0) {
        ++columns;
        ++i;
      } else {
        columns += std::max(ColumnsOf(code), 0);
        i += static_cast<size_t>(length);
      }
    }
  }
  return columns;
}

/// The start of |text| that fits in |columns|, with the color sequences kept (also those
/// after the cut, so that a closing reset is not lost).
inline std::string CutToColumns(std::string_view text, int columns) {
  std::string out;
  int used = 0;
  bool full = false;
  for (size_t i = 0; i < text.size();) {
    if (const size_t color = ColorSequenceLength(text, i)) {
      out.append(text.substr(i, color));
      i += color;
      continue;
    }
    size_t length = 1;
    int width = 1;
    if (text[i] == '\t') {
      width = 4;
    } else {
      char32_t code = 0;
      const int decoded = DecodeUtf8(text, i, &code);
      if (decoded > 0) {
        length = static_cast<size_t>(decoded);
        width = std::max(ColumnsOf(code), 0);
      }
    }
    if (!full && used + width <= columns) {
      out.append(text.substr(i, length));
      used += width;
    } else if (width > 0) {
      full = true;  // later narrower characters must not jump the queue
    } else if (!full) {
      out.append(text.substr(i, length));
    }
    i += length;
  }
  return out;
}

}  // namespace miniswe::terminal

#endif  // MINISWE_TERMINAL_WIDTH_H_
