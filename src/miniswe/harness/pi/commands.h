// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The slash commands of the pi port: one table of their names and descriptions, which
/// the menu and /h read, and the split of a line into a command and its argument.

#ifndef MINISWE_HARNESS_PI_COMMANDS_H_
#define MINISWE_HARNESS_PI_COMMANDS_H_

#include <optional>
#include <string>
#include <string_view>

#include "base/containers/span.h"

namespace miniswe::pi {

struct CommandInfo {
  const char* name;         ///< without the slash
  const char* hint;         ///< of the argument, or ""
  const char* description;
  bool idle_only;           ///< refused while the agent works
  bool live_only;           ///< /quit
  bool argument_list;       ///< the menu goes on with the arguments
};

/// All commands, in the order of the menu.
base::span<const CommandInfo> Commands();

/// null: there is no such command.
const CommandInfo* FindCommand(std::string_view name);

struct CommandLine {
  std::string name;
  std::string argument;  ///< trimmed
};

/// The trimmed |line| is `/`, then one or more of `[a-z0-9_-]`, then the end or white
/// space. `/skill:name` is a command too: the name is `skill:` and the skill name.
/// nullopt: |line| is a message, such as a path. The name need not be one of
/// Commands().
std::optional<CommandLine> ParseCommand(std::string_view line);

/// Whether |text| is `/h`, `/y` or `/c`, the commands that answer a question about a call.
bool IsApprovalCommand(std::string_view text);

/// "default", which sends nothing and leaves it to the server, and pi's levels, lowest
/// first.
base::span<const std::string_view> ThinkingLevelNames();
bool IsThinkingLevel(std::string_view level);
/// What |level| does, for a client's menu; a level that is not one of the names is "sent to
/// the server as is".
std::string_view ThinkingLevelDescription(std::string_view level);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_COMMANDS_H_
