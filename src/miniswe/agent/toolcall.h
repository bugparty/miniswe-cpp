// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The behaviour mini-swe-agent keeps in its model and environment classes: the bash
/// tool, parsing of tool calls, observation and format-error texts, decoding of command
/// output, and detection of the submission marker. Mirrors
/// models/utils/actions_toolcall.py, environments/local.py and config/mini.yaml.

#ifndef MINISWE_AGENT_TOOLCALL_H_
#define MINISWE_AGENT_TOOLCALL_H_

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/types/expected.h"
#include "miniswe/environment/environment_types.h"
#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::agent {

struct Action {
  std::string command;
  std::optional<std::string> tool_call_id;  ///< nullopt for commands typed by the user
};

struct CommandOutput {
  std::string output;  ///< UTF-8, stderr merged into stdout
  int returncode = -1;
  std::string exception_info;
  std::string exception_type;
};

openai::ToolDefinition BashTool();

/// All tool calls must be valid, otherwise none is executed; the error is upstream's.
base::expected<std::vector<Action>, std::string> ParseToolcallActions(
    const std::vector<openai::ToolCall>& tool_calls);

std::string FormatErrorMessage(const std::string& error, bool has_tool_calls,
                               const std::string& finish_reason);
std::string FormatObservation(const CommandOutput& output);

/// Invalid UTF-8 becomes U+FFFD and `\r\n` / `\r` become `\n`, like Python's text mode.
std::string DecodeOutput(std::string_view bytes);

/// The request that runs |command| with stderr merged into stdout.
environment::CommandRequest CommandFor(const environment::CommandRequest& defaults,
                                       const std::string& command);
CommandOutput ToCommandOutput(const environment::CommandResult& result,
                              const std::string& command,
                              const environment::CommandRequest& request);

/// The submission, if |output| announces one (first line is the marker and exit code 0).
std::optional<std::string> SubmissionFrom(const CommandOutput& output);

/// Renders a Jinja template; unknown variables are errors (strict, like upstream).
base::expected<std::string, std::string> RenderTemplate(
    const std::string& text, const std::map<std::string, std::string>& variables);

/// Python's json.dumps() as used by Jinja's `tojson` filter.
std::string ToJsonString(std::string_view utf8);

}  // namespace miniswe::agent

#endif  // MINISWE_AGENT_TOOLCALL_H_
