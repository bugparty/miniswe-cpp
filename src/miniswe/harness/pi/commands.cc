// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/commands.h"

#include <algorithm>
#include <array>
#include <iterator>

#include "base/strings/string_util.h"

namespace miniswe::pi {
namespace {

constexpr CommandInfo kCommands[] = {
    {"resume", "[id]", "Continue another saved conversation", true, false, true},
    {"session", "", "Show where the conversation is saved and how large it is", false, false,
     false},
    {"thinking", "[level]", "Set how much the model thinks before it answers", false, false,
     true},
    {"new", "", "Start another conversation", true, false, false},
    {"compact", "[focus]", "Summarize the older messages", true, false, false},
    {"y", "", "Run tool calls without asking", false, false, false},
    {"c", "", "Ask before tool calls", false, false, false},
    {"h", "", "Show this help", false, false, false},
    {"quit", "", "Quit", false, true, false},
};

/// A level of `thinking` with what it does, for a client's menu.
struct LevelInfo {
  std::string_view name;
  std::string_view description;
};

constexpr LevelInfo kLevelInfo[] = {
    {"default", "The server decides"},
    {"off", "No thinking"},
    {"minimal", "Thinks as little as it can"},
    {"low", "Thinks a little"},
    {"medium", "Thinks some"},
    {"high", "Thinks a lot"},
    {"xhigh", "Thinks very much"},
    {"max", "Thinks as much as it can"},
};

constexpr auto kLevels = [] {
  std::array<std::string_view, std::size(kLevelInfo)> names;
  for (size_t i = 0; i < names.size(); ++i) names[i] = kLevelInfo[i].name;
  return names;
}();

bool IsNameCharacter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

}  // namespace

base::span<const CommandInfo> Commands() {
  return kCommands;
}

const CommandInfo* FindCommand(std::string_view name) {
  for (const CommandInfo& command : kCommands) {
    if (name == command.name) return &command;
  }
  return nullptr;
}

std::optional<CommandLine> ParseCommand(std::string_view line) {
  line = base::TrimWhitespaceASCII(line, base::TRIM_ALL);
  if (line.size() < 2 || line[0] != '/') return std::nullopt;
  // `/skill:name` — the colon is part of the command name.
  if (line.starts_with("/skill:")) {
    size_t end = 7;
    while (end < line.size() && !base::IsAsciiWhitespace(line[end])) ++end;
    if (end == 7) return std::nullopt;
    CommandLine command;
    command.name = std::string(line.substr(1, end - 1));
    command.argument = std::string(base::TrimWhitespaceASCII(line.substr(end), base::TRIM_ALL));
    return command;
  }
  size_t end = 1;
  while (end < line.size() && IsNameCharacter(line[end])) ++end;
  if (end == 1) return std::nullopt;
  if (end < line.size() && !base::IsAsciiWhitespace(line[end])) return std::nullopt;
  CommandLine command;
  command.name = std::string(line.substr(1, end - 1));
  command.argument = std::string(base::TrimWhitespaceASCII(line.substr(end), base::TRIM_ALL));
  return command;
}

bool IsApprovalCommand(std::string_view text) {
  return text == "/h" || text == "/y" || text == "/c";
}

base::span<const std::string_view> ThinkingLevelNames() {
  return kLevels;
}

bool IsThinkingLevel(std::string_view level) {
  return std::ranges::contains(kLevels, level);
}

std::string_view ThinkingLevelDescription(std::string_view level) {
  for (const LevelInfo& info : kLevelInfo) {
    if (info.name == level) return info.description;
  }
  return "Sent to the server as is";
}

}  // namespace miniswe::pi
