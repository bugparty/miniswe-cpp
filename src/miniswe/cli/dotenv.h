// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A minimal .env reader for the CLI: `NAME=value` lines, optional `export `, `#`
/// comments, optional single or double quotes. No escapes, expansion or multiline values.

#ifndef MINISWE_CLI_DOTENV_H_
#define MINISWE_CLI_DOTENV_H_

#include <map>
#include <string>
#include <string_view>

namespace miniswe::cli {

/// Adds the file's variables to |variables|; names already present are kept.
inline void ParseDotenv(std::string_view text, std::map<std::string, std::string>& variables) {
  auto trim = [](std::string_view s) {
    const size_t a = s.find_first_not_of(" \t\r");
    if (a == std::string_view::npos) return std::string_view();
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
  };
  while (!text.empty()) {
    const size_t newline = text.find('\n');
    std::string_view line = trim(text.substr(0, newline));
    text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
    if (line.starts_with("export ")) line = trim(line.substr(7));
    const size_t equals = line.find('=');
    if (line.starts_with("#") || equals == std::string_view::npos) continue;
    const std::string_view name = trim(line.substr(0, equals));
    std::string_view value = trim(line.substr(equals + 1));
    if (!value.empty() && (value[0] == '"' || value[0] == '\'')) {
      const size_t close = value.find(value[0], 1);
      if (close == std::string_view::npos) continue;  // unterminated: ignore the line
      value = value.substr(1, close - 1);
    } else if (value.starts_with("#")) {
      value = {};
    } else {
      value = trim(value.substr(0, value.find(" #")));
    }
    if (!name.empty()) variables.emplace(std::string(name), std::string(value));
  }
}

}  // namespace miniswe::cli

#endif  // MINISWE_CLI_DOTENV_H_
