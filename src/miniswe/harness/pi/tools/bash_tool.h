// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The bash tool. Port of pi's core/tools/bash.ts on top of Environment.

#ifndef MINISWE_HARNESS_PI_TOOLS_BASH_TOOL_H_
#define MINISWE_HARNESS_PI_TOOLS_BASH_TOOL_H_

#include <cstdint>
#include <memory>

#include "miniswe/environment/environment.h"
#include "miniswe/harness/pi/tool.h"

namespace miniswe::pi {

/// The model sees the end of the output. If that is not all, the output is also saved to a
/// temporary file (mode 0600), up to |max_saved_bytes|; the file is not deleted.
std::unique_ptr<Tool> CreateBashTool(environment::Environment* environment,
                                     environment::CommandRequest defaults,
                                     uint64_t max_saved_bytes = 256 << 20);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_TOOLS_BASH_TOOL_H_
