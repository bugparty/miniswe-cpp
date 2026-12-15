// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Counts a command's output and keeps its end, in bounded memory. Port of pi's
/// core/tools/output-accumulator.ts without the file, which bash_tool writes.

#ifndef MINISWE_HARNESS_PI_TOOLS_OUTPUT_ACCUMULATOR_H_
#define MINISWE_HARNESS_PI_TOOLS_OUTPUT_ACCUMULATOR_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::pi {

class OutputAccumulator {
 public:
  explicit OutputAccumulator(size_t max_lines = kMaxLines, size_t max_bytes = kMaxBytes);

  void Append(std::string_view data);

  /// The last lines within the limits, as valid UTF-8.
  Truncation Tail() const;
  /// Whether the limits were exceeded, so that Tail() is not everything.
  bool exceeded() const { return total_bytes_ > max_bytes_ || total_lines() > max_lines_; }
  uint64_t total_lines() const { return newlines_ + (line_bytes_ > 0 ? 1 : 0); }
  uint64_t last_line_bytes() const { return line_bytes_; }  ///< after the last newline
  size_t retained_bytes() const { return tail_.size(); }

 private:
  const size_t max_lines_;
  const size_t max_bytes_;
  std::string tail_;
  bool tail_starts_line_ = true;
  uint64_t total_bytes_ = 0;
  uint64_t newlines_ = 0;
  uint64_t line_bytes_ = 0;
};

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_TOOLS_OUTPUT_ACCUMULATOR_H_
