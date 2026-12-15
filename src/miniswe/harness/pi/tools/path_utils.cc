// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/tools/path_utils.h"

#include <string_view>
#include <vector>

#include "base/strings/string_split.h"
#include "base/strings/utf_string_conversion_utils.h"

namespace miniswe::pi {

base::FilePath ResolveToCwd(const std::string& path, const base::FilePath& cwd,
                            const std::string& home) {
  std::string text;
  for (size_t i = 0; i < path.size(); ++i) {
    const size_t start = i;
    base_icu::UChar32 c = 0;
    const bool valid = base::ReadUnicodeCharacter(path, &i, &c);
    if (valid && (c == 0xA0 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F ||
                  c == 0x3000)) {
      text += ' ';
    } else {
      text += path.substr(start, i - start + 1);
    }
  }
  if (text.starts_with('@')) text.erase(0, 1);
  if (!home.empty() && (text == "~" || text.starts_with("~/"))) text.replace(0, 1, home);
  if (!text.starts_with('/')) text = cwd.value() + "/" + text;

  std::vector<std::string_view> parts;
  for (std::string_view part : base::SplitStringPiece(text, "/", base::KEEP_WHITESPACE,
                                                      base::SPLIT_WANT_NONEMPTY)) {
    if (part == ".") continue;
    if (part != "..") {
      parts.push_back(part);
    } else if (!parts.empty()) {
      parts.pop_back();
    }
  }
  std::string out;
  for (std::string_view part : parts) {
    out += '/';
    out += part;
  }
  return base::FilePath(out.empty() ? "/" : out);
}

bool IsWithin(const base::FilePath& path, const base::FilePath& directory) {
  return path == directory || directory.IsParent(path);
}

}  // namespace miniswe::pi
