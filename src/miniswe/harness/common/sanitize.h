// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Makes untrusted text safe to show in a terminal.

#ifndef MINISWE_HARNESS_COMMON_SANITIZE_H_
#define MINISWE_HARNESS_COMMON_SANITIZE_H_

#include <string>
#include <string_view>

namespace miniswe::harness {

/// Makes control and text-direction characters visible: model output is untrusted and
/// must not be able to disguise the command the user is asked to approve.
std::string SanitizeForTerminal(std::string_view text);

/// The same for what a command printed or a file holds, where Windows line ends and colors
/// are common and only disturb: CR before a line end, color sequences and the "erase to the
/// end of the line" that comes with them are left out. Everything else, also a CR inside a
/// line, stays visible. Not for what the user is asked to approve.
std::string SanitizeOutput(std::string_view text);

}  // namespace miniswe::harness

#endif  // MINISWE_HARNESS_COMMON_SANITIZE_H_
