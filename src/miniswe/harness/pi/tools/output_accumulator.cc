// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/tools/output_accumulator.h"

#include <algorithm>

namespace miniswe::pi {

OutputAccumulator::OutputAccumulator(size_t max_lines, size_t max_bytes)
    : max_lines_(max_lines), max_bytes_(max_bytes) {}

void OutputAccumulator::Append(std::string_view data) {
  if (data.empty()) return;
  total_bytes_ += data.size();
  newlines_ += static_cast<uint64_t>(std::count(data.begin(), data.end(), '\n'));
  const size_t last = data.rfind('\n');
  line_bytes_ = last == std::string_view::npos ? line_bytes_ + data.size() : data.size() - last - 1;

  tail_ += data;
  const size_t keep = max_bytes_ * 2;
  if (tail_.size() > keep * 2) {
    const size_t start = NextCharacterStart(tail_, tail_.size() - keep);
    tail_starts_line_ = tail_[start - 1] == '\n';
    tail_.erase(0, start);
  }
}

Truncation OutputAccumulator::Tail() const {
  std::string_view text = tail_;
  if (!tail_starts_line_) {
    // Drop the partial first line, unless nothing but blanks would be left.
    const size_t newline = text.find('\n');
    if (newline != std::string_view::npos &&
        text.find_first_not_of(" \t\r\n\f\v", newline) != std::string_view::npos)
      text.remove_prefix(newline + 1);
  }
  Truncation tail = TruncateTail(ToValidUtf8(text), max_lines_, max_bytes_);
  if (exceeded() && !tail.truncated())
    tail.by = total_bytes_ > max_bytes_ ? Truncation::By::kBytes : Truncation::By::kLines;
  return tail;
}

}  // namespace miniswe::pi
