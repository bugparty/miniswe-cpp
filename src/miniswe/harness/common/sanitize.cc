// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/common/sanitize.h"

#include <cstddef>
#include <cstdio>

#include "base/strings/utf_string_conversion_utils.h"

namespace miniswe::harness {

std::string SanitizeForTerminal(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    base_icu::UChar32 c = 0;
    if (!base::ReadUnicodeCharacter(text, &i, &c)) c = 0xFFFD;
    const bool control = (c < 0x20 && c != '\n' && c != '\t') || (c >= 0x7F && c <= 0x9F);
    const bool bidi = (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
    if (control || bidi) {
      char buffer[16];
      std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
      out += buffer;
    } else {
      base::WriteUnicodeCharacter(c, &out);
    }
  }
  return out;
}

std::string SanitizeOutput(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '\r') {
      const size_t end = text.find_first_not_of('\r', i);
      const bool line_end = end == std::string_view::npos || text[end] == '\n';
      if (!line_end) out.append(text.substr(i, end - i));
      i = end == std::string_view::npos ? text.size() : end;
      continue;
    }
    if (text.substr(i, 2) == "\x1b[") {
      const size_t end = text.find_first_not_of("0123456789;:", i + 2);
      if (end != std::string_view::npos && (text[end] == 'm' || text[end] == 'K')) {
        i = end + 1;
        continue;
      }
    }
    out += text[i++];
  }
  return SanitizeForTerminal(out);
}

}  // namespace miniswe::harness
