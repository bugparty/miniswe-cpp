// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/common/shell_command.h"

#include <cstddef>

#include "base/strings/utf_string_conversion_utils.h"

namespace miniswe::harness {

std::string DecodeOutput(std::string_view bytes) {
  std::string out;
  out.reserve(bytes.size());
  for (size_t i = 0; i < bytes.size(); ++i) {
    base_icu::UChar32 c = 0;
    if (!base::ReadUnicodeCharacter(bytes, &i, &c)) c = 0xFFFD;
    if (c == '\r') {
      if (i + 1 < bytes.size() && bytes[i + 1] == '\n') continue;  // "\r\n": keep the "\n"
      c = '\n';
    }
    base::WriteUnicodeCharacter(c, &out);
  }
  return out;
}

environment::CommandRequest CommandFor(const environment::CommandRequest& defaults,
                                       const std::string& command) {
  environment::CommandRequest request = defaults;
  // Upstream runs with stderr=STDOUT. Redirecting inside the shell keeps the two in
  // write order without changing the Environment.
  request.command = "exec 2>&1\n" + command;
  return request;
}

}  // namespace miniswe::harness
