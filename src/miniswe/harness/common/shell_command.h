// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// What both harnesses do with a command: merge its output streams, and decode its output.

#ifndef MINISWE_HARNESS_COMMON_SHELL_COMMAND_H_
#define MINISWE_HARNESS_COMMON_SHELL_COMMAND_H_

#include <string>
#include <string_view>

#include "miniswe/environment/environment_types.h"

namespace miniswe::harness {

/// Invalid UTF-8 becomes U+FFFD and `\r\n` / `\r` become `\n`, like Python's text mode.
std::string DecodeOutput(std::string_view bytes);

/// The request that runs |command| with stderr merged into stdout.
environment::CommandRequest CommandFor(const environment::CommandRequest& defaults,
                                       const std::string& command);

}  // namespace miniswe::harness

#endif  // MINISWE_HARNESS_COMMON_SHELL_COMMAND_H_
