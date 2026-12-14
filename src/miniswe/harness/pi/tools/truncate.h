// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Limits on what tools show the model. Port of pi's core/tools/truncate.ts.

#ifndef MINISWE_HARNESS_PI_TOOLS_TRUNCATE_H_
#define MINISWE_HARNESS_PI_TOOLS_TRUNCATE_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace miniswe::pi {

inline constexpr size_t kMaxLines = 2000;
inline constexpr size_t kMaxBytes = 50 * 1024;

/// |bytes| with every invalid UTF-8 sequence replaced by U+FFFD. Line ends are kept.
std::string ToValidUtf8(std::string_view bytes);

/// |offset| moved forward to the next start of a UTF-8 character.
size_t NextCharacterStart(std::string_view text, size_t offset);

/// Lines as the model counts them: a trailing newline does not start another line.
size_t CountLines(std::string_view text);

std::string FormatSize(uint64_t bytes);  ///< "12B", "50.0KB", "1.5MB"
/// As pi prints token counts: 123, 1.2k, 12k, 1.2M, 12M.
std::string FormatTokens(int64_t count);

struct Truncation {
  enum class By { kNone, kLines, kBytes };
  std::string content;
  By by = By::kNone;
  size_t output_lines = 0;
  /// TruncateTail(): |content| starts inside a line that is longer than the limit.
  bool partial_line = false;
  /// TruncateHead(): the first line alone is too long; |content| is empty.
  bool first_line_too_long = false;

  bool truncated() const { return by != By::kNone; }
};

/// Keeps whole lines from the start. A line or byte limit ends it, whichever is first.
Truncation TruncateHead(std::string_view text, size_t max_lines = kMaxLines,
                        size_t max_bytes = kMaxBytes);
/// Keeps whole lines from the end, or the end of the last line if it is too long.
Truncation TruncateTail(std::string_view text, size_t max_lines = kMaxLines,
                        size_t max_bytes = kMaxBytes);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_TOOLS_TRUNCATE_H_
