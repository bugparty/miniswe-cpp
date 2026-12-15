// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/tools/truncate.h"

#include <algorithm>
#include <cstdio>
#include <vector>

#include "base/strings/utf_string_conversion_utils.h"

namespace miniswe::pi {
namespace {

std::vector<std::string_view> Lines(std::string_view text) {
  std::vector<std::string_view> lines;
  while (!text.empty()) {
    const size_t end = text.find('\n');
    lines.push_back(text.substr(0, end));
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
  }
  return lines;
}

bool IsBlank(std::string_view line) {
  return line.find_first_not_of(" \t\r\f\v") == std::string_view::npos;
}

}  // namespace

std::string ToValidUtf8(std::string_view bytes) {
  std::string out;
  out.reserve(bytes.size());
  for (size_t i = 0; i < bytes.size(); ++i) {
    base_icu::UChar32 c = 0;
    if (!base::ReadUnicodeCharacter(bytes, &i, &c)) c = 0xFFFD;
    base::WriteUnicodeCharacter(c, &out);
  }
  return out;
}

size_t NextCharacterStart(std::string_view text, size_t offset) {
  while (offset < text.size() && (static_cast<unsigned char>(text[offset]) & 0xC0) == 0x80)
    ++offset;
  return offset;
}

size_t CountLines(std::string_view text) {
  if (text.empty()) return 0;
  return static_cast<size_t>(std::count(text.begin(), text.end(), '\n')) +
         (text.back() == '\n' ? 0 : 1);
}

std::string FormatSize(uint64_t bytes) {
  char buffer[32];
  if (bytes < 1024) {
    std::snprintf(buffer, sizeof(buffer), "%lluB", static_cast<unsigned long long>(bytes));
  } else if (bytes < 1024 * 1024) {
    std::snprintf(buffer, sizeof(buffer), "%.1fKB", static_cast<double>(bytes) / 1024);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%.1fMB", static_cast<double>(bytes) / (1024 * 1024));
  }
  return buffer;
}

std::string FormatTokens(int64_t count) {
  char text[32];
  if (count < 1000) {
    std::snprintf(text, sizeof(text), "%lld", static_cast<long long>(count));
  } else if (count < 10000) {
    std::snprintf(text, sizeof(text), "%.1fk", static_cast<double>(count) / 1000);
  } else if (count < 1000000) {
    std::snprintf(text, sizeof(text), "%lldk", static_cast<long long>((count + 500) / 1000));
  } else if (count < 10000000) {
    std::snprintf(text, sizeof(text), "%.1fM", static_cast<double>(count) / 1000000);
  } else {
    std::snprintf(text, sizeof(text), "%lldM", static_cast<long long>((count + 500000) / 1000000));
  }
  return text;
}

Truncation TruncateHead(std::string_view text, size_t max_lines, size_t max_bytes) {
  Truncation out;
  const std::vector<std::string_view> lines = Lines(text);
  if (lines.size() <= max_lines && text.size() <= max_bytes) {
    out.content = std::string(text);
    out.output_lines = lines.size();
    return out;
  }
  if (lines[0].size() > max_bytes) {
    out.by = Truncation::By::kBytes;
    out.first_line_too_long = true;
    return out;
  }
  out.by = Truncation::By::kLines;
  for (size_t i = 0; i < lines.size() && i < max_lines; ++i) {
    if (out.content.size() + lines[i].size() + (i > 0 ? 1 : 0) > max_bytes) {
      out.by = Truncation::By::kBytes;
      break;
    }
    if (i > 0) out.content += '\n';
    out.content += lines[i];
    ++out.output_lines;
  }
  return out;
}

Truncation TruncateTail(std::string_view text, size_t max_lines, size_t max_bytes) {
  Truncation out;
  const std::vector<std::string_view> lines = Lines(text);
  if (lines.size() <= max_lines && text.size() <= max_bytes) {
    out.content = std::string(text);
    out.output_lines = lines.size();
    return out;
  }
  out.by = Truncation::By::kLines;
  std::vector<std::string_view> kept;  // last line first
  size_t bytes = 0;
  for (size_t i = lines.size(); i-- > 0 && kept.size() < max_lines;) {
    const std::string_view line = lines[i];
    const size_t separator = kept.empty() ? 0 : 1;
    if (bytes + line.size() + separator > max_bytes) {
      out.by = Truncation::By::kBytes;
      // Nothing, or only blank lines, after this line: show its end rather than blanks.
      const size_t room = max_bytes > bytes + separator ? max_bytes - bytes - separator : 0;
      if (kept.empty() || (!IsBlank(line) && std::ranges::all_of(kept, IsBlank) && room > 0)) {
        kept.push_back(line.substr(
            NextCharacterStart(line, line.size() - std::min(room, line.size()))));
        out.partial_line = true;
      }
      break;
    }
    kept.push_back(line);
    bytes += line.size() + separator;
  }
  for (size_t i = kept.size(); i-- > 0;) {
    out.content += kept[i];
    if (i > 0) out.content += '\n';
  }
  out.output_lines = kept.size();
  return out;
}

}  // namespace miniswe::pi
