// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/environment/local/output_collector.h"

#include <algorithm>

namespace miniswe::environment {

std::string_view OutputCollector::Append(std::string_view data) {
  total_ += data.size();
  const size_t room = limit_ - std::min(limit_, data_.size());
  const std::string_view kept = data.substr(0, std::min(room, data.size()));
  data_.append(kept);
  return kept;
}

}  // namespace miniswe::environment
