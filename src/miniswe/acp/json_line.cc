// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/acp/json_line.h"

#include "base/json/json_writer.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversion_utils.h"

namespace miniswe::acp {

std::string ToValidUtf8(std::string_view text) {
  if (base::IsStringUTF8AllowingNoncharacters(text)) return std::string(text);
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    const size_t start = i;
    base_icu::UChar32 code_point = 0;
    if (base::ReadUnicodeCharacter(text, &i, &code_point)) {
      base::WriteUnicodeCharacter(code_point, &out);
    } else {
      out += "\xef\xbf\xbd";
      i = start;  // each offending byte becomes one U+FFFD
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
