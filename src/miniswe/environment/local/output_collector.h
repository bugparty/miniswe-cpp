// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_ENVIRONMENT_LOCAL_OUTPUT_COLLECTOR_H_
#define MINISWE_ENVIRONMENT_LOCAL_OUTPUT_COLLECTOR_H_

#include <cstdint>
#include <string>
#include <string_view>

namespace miniswe::environment {

/// Keeps a bounded prefix of one stream and counts every byte seen. Memory use is at
/// most |limit| bytes plus the caller's current chunk; bytes past the limit are counted
/// and dropped (the caller keeps draining the pipe, so the child never blocks on us).
class OutputCollector {
 public:
  explicit OutputCollector(size_t limit) : limit_(limit) {}

  /// Returns the leading part of |data| that was retained (empty once the limit has
  /// been reached). Live output callbacks are given exactly this part.
  std::string_view Append(std::string_view data);

  const std::string& data() const { return data_; }
  std::string TakeData() { return std::move(data_); }
  uint64_t total_bytes() const { return total_; }
  bool truncated() const { return total_ > data_.size(); }
  size_t limit() const { return limit_; }

 private:
  const size_t limit_;
  std::string data_;
  uint64_t total_ = 0;
};

}  // namespace miniswe::environment

#endif  // MINISWE_ENVIRONMENT_LOCAL_OUTPUT_COLLECTOR_H_
