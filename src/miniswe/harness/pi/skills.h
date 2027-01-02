// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Skills of the pi port: discovery, the system-prompt list, and `/skill:name`.
/// Port of coding-agent's core/skills.ts. A skill is a directory with `SKILL.md`,
/// or a Markdown file that pi would accept. The body stays out of the prompt
/// until the model reads the file or the user invokes the skill.

#ifndef MINISWE_HARNESS_PI_SKILLS_H_
#define MINISWE_HARNESS_PI_SKILLS_H_

#include <string>
#include <string_view>
#include <vector>

#include "base/files/file_path.h"

namespace miniswe::pi {

struct Skill {
  std::string name;
  std::string description;
  base::FilePath file_path;
  base::FilePath base_dir;  ///< the directory relative paths in the skill resolve against
  std::string body;         ///< `SKILL.md` without the frontmatter, trimmed
  bool disable_model_invocation = false;  ///< hidden from the prompt; `/skill:name` still works
};

struct Skills {
  std::vector<Skill> skills;          ///< in discovery order; the first of a name is kept
  std::vector<std::string> warnings;  ///< files that were not used, and collisions
};

struct SkillLoadOptions {
  base::FilePath cwd;
  /// The home directory. Empty: user skill directories are not read.
  base::FilePath home;
  /// `--skill` files or directories, in command-line order. Loaded even when
  /// |include_defaults| is false.
  std::vector<base::FilePath> extra_paths;
  /// Read the project and user skill directories. False for `--no-skills`.
  bool include_defaults = true;
};

/// Finds skills for |options|. Blocks; call it before the message loop runs, or
/// on a thread that may block. Only regular files are opened.
Skills LoadSkills(const SkillLoadOptions& options);

/// The `<skills>` section body, or empty if no skill is shown to the model.
/// |file_read_tool| is "read", "bash" or empty (the reader is reached only through
/// another tool).
std::string FormatSkillsForPrompt(const std::vector<Skill>& skills,
                                  std::string_view file_read_tool);

/// If |text| is `/skill:name` and that skill was loaded, the message to send:
/// the body in a `<skill>` block, then the arguments. Otherwise |text| unchanged.
std::string ExpandSkillCommand(std::string_view text, const std::vector<Skill>& skills);

/// The reverse, for what a person reads: a message that ExpandSkillCommand() made is told as
/// `/skill:name arguments`. Any other |text| is returned unchanged.
std::string CollapseSkillBlock(std::string_view text);

/// Whether |name| is `skill:` and a skill name, as ParseCommand() returns it.
bool IsSkillCommand(std::string_view name);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_SKILLS_H_
