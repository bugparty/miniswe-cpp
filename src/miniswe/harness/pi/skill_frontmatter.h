// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The part of YAML that the frontmatter of a skill needs, without a YAML library: the
/// fields of the top level whose values are text or `true`. Everything else is skipped.

#ifndef MINISWE_HARNESS_PI_SKILL_FRONTMATTER_H_
#define MINISWE_HARNESS_PI_SKILL_FRONTMATTER_H_

#include <optional>
#include <string>
#include <string_view>

namespace miniswe::pi {

struct SkillFile {
  /// Unset if missing or not text (a list, a number). May hold invalid UTF-8.
  std::optional<std::string> name;
  std::optional<std::string> description;
  bool disable_model_invocation = false;
  std::string body;  ///< what follows the frontmatter, trimmed
};

/// Splits a skill file. Text may be plain, quoted or a `|` or `>` block, over several lines
/// and with comments. nullopt if the frontmatter does not end or cannot be read. A file
/// without frontmatter is all body.
std::optional<SkillFile> ParseSkillFile(std::string_view raw);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_SKILL_FRONTMATTER_H_
