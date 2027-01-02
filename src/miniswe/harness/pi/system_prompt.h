// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The system prompt of the pi port and the project's context files. Port of
/// coding-agent's core/system-prompt.ts and the loading in core/resource-loader.ts.

#ifndef MINISWE_HARNESS_PI_SYSTEM_PROMPT_H_
#define MINISWE_HARNESS_PI_SYSTEM_PROMPT_H_

#include <memory>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "miniswe/harness/pi/skills.h"
#include "miniswe/harness/pi/tool.h"

namespace miniswe::pi {

struct ContextFile {
  base::FilePath path;
  std::string content;  ///< valid UTF-8, without a byte order mark
};

struct ContextFiles {
  std::vector<ContextFile> files;
  std::vector<std::string> warnings;  ///< files that were not used, and why
};

/// The first of AGENTS.override.md, AGENTS.md, AGENTS.MD, CLAUDE.md and CLAUDE.MD in
/// |global_directory| (may be empty), then in every directory from the root to |cwd|.
/// Blocks; call it before the message loop runs.
ContextFiles LoadContextFiles(const base::FilePath& cwd, const base::FilePath& global_directory);

std::string BuildSystemPrompt(const std::vector<std::unique_ptr<Tool>>& tools,
                              const std::vector<ContextFile>& context_files,
                              const base::FilePath& cwd,
                              const std::vector<Skill>& skills = {});

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_SYSTEM_PROMPT_H_
