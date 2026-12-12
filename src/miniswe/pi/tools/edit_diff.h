// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Text replacement of the edit tool. Port of the matching part of pi's
/// core/tools/edit-diff.ts; its diffs for display are not ported.

#ifndef MINISWE_PI_TOOLS_EDIT_DIFF_H_
#define MINISWE_PI_TOOLS_EDIT_DIFF_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "base/types/expected.h"

namespace miniswe::pi {

struct Edit {
  std::string old_text;
  std::string new_text;
};

/// |length| bytes at |offset| become |text|.
struct Replacement {
  size_t offset = 0;
  size_t length = 0;
  std::string text;
};

struct AppliedEdits {
  std::vector<Replacement> replacements;  ///< of the text passed in, sorted, disjoint
  std::string content;                    ///< the text with them applied
};

std::string NormalizeToLF(std::string_view text);

/// Trailing blanks of lines removed; typographic quotes, dashes and spaces and fullwidth
/// ASCII forms replaced by their ASCII counterparts. The number of lines stays the same.
/// pi applies Unicode NFKC here, for which the Foundation has no data.
std::string NormalizeForFuzzyMatch(std::string_view text);

/// Matches all |edits| against |content|, which has LF line ends only: exactly if
/// possible, otherwise loosely. Every edit must match once and none may overlap. The error
/// is the message for the model; |path| is only used there.
base::expected<AppliedEdits, std::string> ApplyEditsToNormalizedContent(
    const std::string& content, const std::vector<Edit>& edits, const std::string& path);

/// Applies replacements found in NormalizeToLF(original) to |original| itself. Other text
/// keeps its bytes; new lines get the line end of the place where they are inserted.
std::string ApplyReplacementsToOriginal(std::string_view original,
                                        const std::vector<Replacement>& replacements);

/// The new content of a file, keeping its byte order mark, line ends and untouched bytes.
base::expected<std::string, std::string> ApplyEdits(std::string_view original,
                                                    const std::vector<Edit>& edits,
                                                    const std::string& path);

}  // namespace miniswe::pi

#endif  // MINISWE_PI_TOOLS_EDIT_DIFF_H_
