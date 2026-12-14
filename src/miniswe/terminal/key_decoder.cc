// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/terminal/key_decoder.h"

#include <algorithm>
#include <cstddef>
#include <optional>

#include "miniswe/terminal/width.h"

namespace miniswe::terminal {
namespace {

constexpr char kEsc = '\x1b';
constexpr std::string_view kPasteEnd = "\x1b[201~";

std::string Utf8(char32_t code) {
  std::string out;
  if (code < 0x80) {
    out += static_cast<char>(code);
  } else if (code < 0x800) {
    out += static_cast<char>(0xC0 | (code >> 6));
    out += static_cast<char>(0x80 | (code & 0x3F));
  } else if (code < 0x10000) {
    out += static_cast<char>(0xE0 | (code >> 12));
    out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (code & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (code >> 18));
    out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (code & 0x3F));
  }
  return out;
}

/// Whether a terminal may show |code| as a character of text.
bool IsText(char32_t code) {
  if (code < 0x20 || (code >= 0x7F && code < 0xA0)) return false;
  if (code >= 0xE000 && code <= 0xF8FF) return false;  // Kitty's keys without text
  if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) return false;
  return ColumnsOf(code) >= 0;
}

Key Plain(Key::Code code) {
  Key key;
  key.code = code;
  return key;
}

struct Modifiers {
  bool shift = false;
  bool alt = false;
  bool ctrl = false;
};

/// The key for a code point with modifiers (Kitty `CSI u` and modifyOtherKeys alike).
std::optional<Key> FromCodePoint(char32_t code, Modifiers mods) {
  Key key;
  key.shift = mods.shift;
  key.alt = mods.alt;
  // 57414 to 57426 are the keys of the number pad while Num Lock is off.
  if (code == 13 || code == 57414) key.code = Key::Code::kEnter;
  else if (code == 57417) key.code = Key::Code::kLeft;
  else if (code == 57418) key.code = Key::Code::kRight;
  else if (code == 57419) key.code = Key::Code::kUp;
  else if (code == 57420) key.code = Key::Code::kDown;
  else if (code == 57423) key.code = Key::Code::kHome;
  else if (code == 57424) key.code = Key::Code::kEnd;
  else if (code == 57426) key.code = Key::Code::kDelete;
  else if (code == 9) key.code = Key::Code::kTab;
  else if (code == 27) key.code = Key::Code::kEscape;
  else if (code == 127 || code == 8) key.code = Key::Code::kBackspace;
  else if (mods.ctrl && ((code >= 'a' && code <= 'z') || (code >= 'A' && code <= 'Z'))) {
    key.code = Key::Code::kControl;
    key.text = std::string(1, static_cast<char>(code | 0x20));
    return key;
  } else if (mods.ctrl || !IsText(code)) {
    return std::nullopt;
  } else {
    key.code = Key::Code::kText;
    if (mods.shift && code >= 'a' && code <= 'z') code -= 0x20;  // flag 1 sends no shifted key
    key.text = Utf8(code);
    return key;
  }
  if (mods.ctrl) return std::nullopt;
  return key;
}

/// The numbers of `1;5:3`: fields split by `;`, each split by `:`.
std::vector<std::vector<int>> Fields(std::string_view params) {
  std::vector<std::vector<int>> fields(1, std::vector<int>(1, 0));
  for (char c : params) {
    if (c == ';') {
      fields.emplace_back(1, 0);
    } else if (c == ':') {
      fields.back().push_back(0);
    } else if (c >= '0' && c <= '9' && fields.back().back() < 1000000) {
      fields.back().back() = fields.back().back() * 10 + (c - '0');
    }
  }
  return fields;
}

}  // namespace

KeyDecoder::Pending KeyDecoder::pending() const {
  if (in_paste_ || buffer_.empty()) return Pending::kNone;
  return buffer_.find_first_not_of(kEsc) == std::string::npos ? Pending::kEscape
                                                              : Pending::kSequence;
}

std::vector<Key> KeyDecoder::Feed(std::string_view bytes) {
  const bool clean = buffer_.empty() && !in_paste_;
  buffer_.append(bytes);
  std::vector<Key> keys;
  const size_t units = Run(false, keys);
  if (clean && units == 1 && keys.size() == 1 && buffer_.empty()) keys[0].alone = true;
  return keys;
}

std::vector<Key> KeyDecoder::Flush() {
  std::vector<Key> keys;
  switch (pending()) {
    case Pending::kNone:
      break;
    case Pending::kEscape:
      Run(true, keys);
      if (keys.size() == 1) keys[0].alone = true;
      break;
    case Pending::kSequence:
      buffer_.clear();
      break;
  }
  return keys;
}

size_t KeyDecoder::Run(bool flush, std::vector<Key>& out) {
  size_t units = 0;
  while (in_paste_ || !buffer_.empty()) {
    if (in_paste_) {
      const size_t end = buffer_.find(kPasteEnd);
      if (end == std::string::npos) {
        // The end marker may be split across reads: keep what could be its start.
        const size_t keep = std::min(buffer_.size(), kPasteEnd.size() - 1);
        paste_.append(buffer_, 0, buffer_.size() - keep);
        buffer_.erase(0, buffer_.size() - keep);
        break;
      }
      paste_.append(buffer_, 0, end);
      buffer_.erase(0, end + kPasteEnd.size());
      in_paste_ = false;
      ++units;
      Key key = Plain(Key::Code::kPaste);
      for (size_t i = 0; i < paste_.size();) {
        char32_t code = 0;
        const int length = DecodeUtf8(paste_, i, &code);
        if (length <= 0) {
          ++i;  // broken or cut off: dropped
          continue;
        }
        if (code == '\r') {
          if (i + 1 >= paste_.size() || paste_[i + 1] != '\n') key.text += '\n';
        } else if (code == '\n' || code == '\t' || IsText(code)) {
          key.text.append(paste_, i, static_cast<size_t>(length));
        }
        i += static_cast<size_t>(length);
      }
      paste_.clear();
      if (!key.text.empty()) out.push_back(std::move(key));
      continue;
    }
    const size_t used = Parse(buffer_, flush, out);
    if (used == 0) break;
    buffer_.erase(0, used);
    ++units;
  }
  return units;
}

size_t KeyDecoder::Parse(std::string_view in, bool flush, std::vector<Key>& out) {
  const unsigned char first = static_cast<unsigned char>(in[0]);
  if (first == kEsc) {
    if (in.size() == 1) {
      if (!flush) return 0;
      out.push_back(Plain(Key::Code::kEscape));
      return 1;
    }
    const char next = in[1];
    if (next == '[') return ParseCsi(in, out);
    if (next == 'O') {
      if (in.size() < 3) return 0;
      static constexpr std::string_view kFinals = "ABCDHF";
      static constexpr Key::Code kCodes[] = {Key::Code::kUp,   Key::Code::kDown,
                                             Key::Code::kRight, Key::Code::kLeft,
                                             Key::Code::kHome, Key::Code::kEnd};
      const size_t at = kFinals.find(in[2]);
      if (at != std::string_view::npos) out.push_back(Plain(kCodes[at]));
      return 3;
    }
    if (next == ']' || next == 'P' || next == '_' || next == '^' || next == 'X') {
      // A string: ends at ST (ESC \), an OSC also at BEL. Dropped.
      for (size_t i = 2; i < in.size(); ++i) {
        if (in[i] == '\a' && next == ']') return i + 1;
        if (in[i] != kEsc) continue;
        if (i + 1 >= in.size()) return 0;
        return in[i + 1] == '\\' ? i + 2 : i;  // another ESC starts something new
      }
      return in.size() > 65536 ? in.size() : 0;
    }
    if (next == kEsc && in.size() > 2 && in[2] == kEsc) return 1;  // bounds the recursion
    const size_t before = out.size();
    const size_t used = Parse(in.substr(1), flush, out);
    if (used == 0) return 0;
    for (size_t i = before; i < out.size(); ++i) out[i].alt = true;
    return 1 + used;
  }
  switch (first) {
    case 0x0D: out.push_back(Plain(Key::Code::kEnter)); return 1;
    case 0x09: out.push_back(Plain(Key::Code::kTab)); return 1;
    case 0x08:
    case 0x7F: out.push_back(Plain(Key::Code::kBackspace)); return 1;
    default: break;
  }
  if (first >= 0x01 && first <= 0x1A) {  // includes Ctrl+J (LF)
    Key key = Plain(Key::Code::kControl);
    key.text = std::string(1, static_cast<char>('a' + first - 1));
    out.push_back(std::move(key));
    return 1;
  }
  if (first < 0x20) return 1;  // NUL, Ctrl+\ ] ^ _
  char32_t code = 0;
  const int length = DecodeUtf8(in, 0, &code);
  if (length == 0) return 0;
  if (length < 0) return 1;
  if (IsText(code)) {
    Key key = Plain(Key::Code::kText);
    key.text = std::string(in.substr(0, static_cast<size_t>(length)));
    out.push_back(std::move(key));
  }
  return static_cast<size_t>(length);
}

size_t KeyDecoder::ParseCsi(std::string_view in, std::vector<Key>& out) {
  if (in.size() < 3) return 0;
  if (in[2] == 'M') return in.size() >= 6 ? 6 : 0;  // old mouse report: three more bytes
  size_t i = 2;
  while (i < in.size() && in[i] >= 0x30 && in[i] <= 0x3F) ++i;
  const size_t params_end = i;
  while (i < in.size() && in[i] >= 0x20 && in[i] <= 0x2F) ++i;
  if (i >= in.size()) return in.size() > 256 ? in.size() : 0;
  const char final_byte = in[i];
  if (final_byte < 0x40 || final_byte > 0x7E) return i;  // malformed: the byte is read again
  const size_t used = i + 1;
  const bool plain = i == params_end;  // no intermediate bytes
  std::string_view params = in.substr(2, params_end - 2);
  char prefix = 0;
  if (!params.empty() && params[0] >= '<' && params[0] <= '?') {
    prefix = params[0];
    params.remove_prefix(1);
  }
  if (!plain) return used;
  if (prefix == '?') {
    if (final_byte == 'u') out.push_back(Plain(Key::Code::kKittyReply));
    if (final_byte == 'c') out.push_back(Plain(Key::Code::kDeviceAttributes));
    return used;
  }
  if (prefix != 0) return used;

  const std::vector<std::vector<int>> fields = Fields(params);
  if (final_byte == '~' && params == "200") {
    in_paste_ = true;
    return used;
  }
  // Modifiers are in the second field, plus one, with the event type after a colon.
  int modifier = fields.size() > 1 ? fields[1][0] : 1;
  const int event = fields.size() > 1 && fields[1].size() > 1 ? fields[1][1] : 1;
  const bool is_u = final_byte == 'u';
  const bool is_other = final_byte == '~' && fields[0][0] == 27;
  if (modifier < 1) modifier = 1;
  const int bits = (modifier - 1) & ~(64 | 128);  // lock keys do not count
  if (event == 3 || (modifier - 1) >= 256 || (bits & ~7) != 0) return used;
  Modifiers mods{(bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0};

  if (is_u || is_other) {
    const int at = is_u ? 0 : 2;
    if (static_cast<int>(fields.size()) <= at) return used;
    if (std::optional<Key> key = FromCodePoint(static_cast<char32_t>(fields[at][0]), mods))
      out.push_back(std::move(*key));
    return used;
  }
  std::optional<Key::Code> code;
  switch (final_byte) {
    case 'A': code = Key::Code::kUp; break;
    case 'B': code = Key::Code::kDown; break;
    case 'C': code = Key::Code::kRight; break;
    case 'D': code = Key::Code::kLeft; break;
    case 'H': code = Key::Code::kHome; break;
    case 'F': code = Key::Code::kEnd; break;
    case 'Z': code = Key::Code::kTab; mods.shift = true; break;
    case '~':
      switch (fields[0][0]) {
        case 1: case 7: code = Key::Code::kHome; break;
        case 4: case 8: code = Key::Code::kEnd; break;
        case 3: code = Key::Code::kDelete; break;
        default: break;
      }
      break;
    default: break;
  }
  if (code && !mods.ctrl) {
    Key key = Plain(*code);
    key.shift = mods.shift;
    key.alt = mods.alt;
    out.push_back(std::move(key));
  }
  return used;
}

}  // namespace miniswe::terminal
