// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/acp/json_line.h"

#include "base/json/json_writer.h"

namespace miniswe::acp {

namespace {

/// The length of the well-formed UTF-8 sequence at the start of |s|, or 0.
size_t ValidSequenceLength(std::string_view s) {
  const unsigned char c = static_cast<unsigned char>(s[0]);
  if (c < 0x80) return 1;
  size_t length;
  unsigned char low = 0x80;
  unsigned char high = 0xBF;
  if (c >= 0xC2 && c <= 0xDF) {
    length = 2;
  } else if (c >= 0xE0 && c <= 0xEF) {
    length = 3;
    if (c == 0xE0) low = 0xA0;   // no overlong forms
    if (c == 0xED) high = 0x9F;  // no surrogates
  } else if (c >= 0xF0 && c <= 0xF4) {
    length = 4;
    if (c == 0xF0) low = 0x90;
    if (c == 0xF4) high = 0x8F;  // nothing above U+10FFFF
  } else {
    return 0;
  }
  if (s.size() < length) return 0;
  const unsigned char second = static_cast<unsigned char>(s[1]);
  if (second < low || second > high) return 0;
  for (size_t i = 2; i < length; ++i) {
    const unsigned char next = static_cast<unsigned char>(s[i]);
    if (next < 0x80 || next > 0xBF) return 0;
  }
  return length;
}

}  // namespace

std::string ToValidUtf8(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    const size_t length = ValidSequenceLength(text.substr(i));
    if (length == 0) {
      out += "\xef\xbf\xbd";
      ++i;  // each offending byte becomes one U+FFFD
    } else {
      out.append(text.substr(i, length));
      i += length;
    }
  }
  return out;
}

std::string EncodeLine(const base::Value& message) {
  std::optional<std::string> json = base::WriteJson(message);
  if (!json) return std::string();
  json->push_back('\n');
  return std::move(*json);
}

void LineSplitter::Feed(std::string_view bytes) {
  if (overflowed_) return;
  const size_t old_size = buffer_.size();
  buffer_.append(bytes);
  // The unfinished line at the end is the only part that can grow without limit.
  const size_t newline = bytes.rfind('\n');
  if (newline != std::string_view::npos) tail_start_ = old_size + newline + 1;
  if (buffer_.size() - tail_start_ > kMaxLine) Overflow();
}

void LineSplitter::Overflow() {
  overflowed_ = true;
  buffer_.clear();
  start_ = scan_ = tail_start_ = 0;
}

std::optional<std::string> LineSplitter::Next() {
  if (overflowed_) return std::nullopt;
  const size_t newline = buffer_.find('\n', scan_);
  if (newline == std::string::npos) {
    scan_ = buffer_.size();
    return std::nullopt;
  }
  if (newline - start_ > kMaxLine) {
    Overflow();
    return std::nullopt;
  }
  size_t end = newline;
  if (end > start_ && buffer_[end - 1] == '\r') --end;
  std::string line = buffer_.substr(start_, end - start_);
  start_ = scan_ = newline + 1;
  if (start_ == buffer_.size()) {
    buffer_.clear();
    start_ = scan_ = tail_start_ = 0;
  } else if (start_ > (1 << 20) && start_ > buffer_.size() / 2) {
    buffer_.erase(0, start_);
    tail_start_ -= start_;
    start_ = scan_ = 0;
  }
  return line;
}

}  // namespace miniswe::acp
