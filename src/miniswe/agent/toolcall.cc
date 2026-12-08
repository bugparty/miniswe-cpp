// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/agent/toolcall.h"

#include <algorithm>
#include <cstdio>

#include "base/json/json_reader.h"
#include "base/strings/utf_string_conversion_utils.h"
#include "base/values.h"
#include "miniswe/agent/template_renderer.h"

namespace miniswe::agent {
namespace {

constexpr char kSubmitMarker[] = "COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT";
constexpr size_t kObservationLimit = 10000;  ///< characters (code points)
constexpr size_t kHalf = 5000;

/// Byte offset of code point number |n| of valid UTF-8.
size_t OffsetOfCodePoint(std::string_view s, size_t n) {
  size_t i = 0;
  while (i < s.size() && n > 0) {
    ++i;
    while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i;
    --n;
  }
  return i;
}

size_t CountCodePoints(std::string_view s) {
  size_t n = 0;
  for (unsigned char c : s)
    if ((c & 0xC0) != 0x80) ++n;
  return n;
}

std::string_view TrimSpace(std::string_view s) {
  const char* kSpace = " \t\n\r\f\v";
  const size_t a = s.find_first_not_of(kSpace);
  if (a == std::string_view::npos) return {};
  return s.substr(a, s.find_last_not_of(kSpace) - a + 1);
}

}  // namespace

openai::ToolDefinition BashTool() {
  openai::ToolDefinition tool;
  tool.name = "bash";
  tool.description = "Execute a bash command";
  tool.parameters = base::DictValue()
                        .Set("type", "object")
                        .Set("properties",
                             base::DictValue().Set(
                                 "command", base::DictValue()
                                                .Set("type", "string")
                                                .Set("description", "The bash command to execute")))
                        .Set("required", base::ListValue().Append("command"));
  return tool;
}

base::expected<std::vector<Action>, std::string> ParseToolcallActions(
    const std::vector<openai::ToolCall>& tool_calls) {
  if (tool_calls.empty())
    return base::unexpected(std::string(
        "No tool calls found in the response. Every response MUST include at least one tool call."));
  std::vector<Action> actions;
  for (const auto& call : tool_calls) {
    std::string error;
    std::optional<base::Value> args = base::JSONReader::Read(call.arguments, base::JSON_PARSE_RFC);
    if (!args) error = "Error parsing tool call arguments: invalid JSON.";
    if (call.name != "bash") error += "Unknown tool '" + call.name + "'.";
    const std::string* command =
        args && args->is_dict() ? args->GetDict().FindString("command") : nullptr;
    if (!command) error += "Missing 'command' argument in bash tool call.";
    if (call.id.empty()) error += "Tool call has no id.";
    if (!error.empty()) return base::unexpected(error);
    actions.push_back({*command, call.id});
  }
  return actions;
}

std::string FormatErrorMessage(const std::string& error, bool has_tool_calls,
                               const std::string& finish_reason) {
  if (finish_reason == "length" || (finish_reason == "tool_calls" && !has_tool_calls)) {
    return "Your previous response reached the output token limit (finish_reason=" + finish_reason +
           ") before you produced a tool call, so it was cut off. Respond more concisely and finish "
           "with exactly one bash tool call. If you need to think more, do so briefly.";
  }
  return "Tool call error:\n\n<error>\n" + error +
         "\n</error>\n\n"
         "Here is general guidance on how to submit correct toolcalls:\n\n"
         "Every response needs to use the 'bash' tool at least once to execute commands.\n\n"
         "Call the bash tool with your command as the argument:\n"
         "- Tool: bash\n"
         "- Arguments: {\"command\": \"your_command_here\"}\n\n"
         "If you want to end the task, please issue the following command: "
         "`echo COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT`\n"
         "without any other command.";
}

std::string ToJsonString(std::string_view utf8) {
  std::string out = "\"";
  char buf[16];
  auto escape = [&](unsigned int unit) {
    std::snprintf(buf, sizeof(buf), "\\u%04x", unit);
    out += buf;
  };
  for (size_t i = 0; i < utf8.size(); ++i) {
    base_icu::UChar32 c = 0;
    if (!base::ReadUnicodeCharacter(utf8, &i, &c)) c = 0xFFFD;
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      // Jinja additionally escapes these to be HTML safe.
      case '<': case '>': case '&': case '\'': escape(static_cast<unsigned>(c)); break;
      default:
        if (c >= 0x20 && c < 0x7F) {
          out += static_cast<char>(c);
        } else if (c < 0x10000) {
          escape(static_cast<unsigned>(c));
        } else {
          const unsigned v = static_cast<unsigned>(c) - 0x10000;
          escape(0xD800 + (v >> 10));
          escape(0xDC00 + (v & 0x3FF));
        }
    }
  }
  return out + "\"";
}

std::string FormatObservation(const CommandOutput& o) {
  std::string s = "{\n  \"returncode\": " + std::to_string(o.returncode) + ",\n";
  const size_t length = CountCodePoints(o.output);
  if (length < kObservationLimit) {
    s += "  \"output\": " + ToJsonString(o.output);
  } else {
    const std::string_view text = o.output;
    s += "  \"output_head\": " + ToJsonString(text.substr(0, OffsetOfCodePoint(text, kHalf))) + ",\n";
    s += "  \"output_tail\": " + ToJsonString(text.substr(OffsetOfCodePoint(text, length - kHalf))) + ",\n";
    s += "  \"elided_chars\": " + std::to_string(length - kObservationLimit) + ",\n";
    s += "  \"warning\": \"Output too long.\"";
  }
  if (!o.exception_info.empty()) s += ", \"exception_info\": " + ToJsonString(o.exception_info);
  return s + "\n}";
}

std::string DecodeOutput(std::string_view bytes) {
  std::string out;
  out.reserve(bytes.size());
  for (size_t i = 0; i < bytes.size(); ++i) {
    base_icu::UChar32 c = 0;
    if (!base::ReadUnicodeCharacter(bytes, &i, &c)) c = 0xFFFD;
    if (c == '\r') {
      if (i + 1 < bytes.size() && bytes[i + 1] == '\n') continue;  // "\r\n": keep the "\n"
      c = '\n';
    }
    base::WriteUnicodeCharacter(c, &out);
  }
  return out;
}

environment::CommandRequest CommandFor(const environment::CommandRequest& defaults,
                                       const std::string& command) {
  environment::CommandRequest request = defaults;
  // Upstream runs with stderr=STDOUT. Redirecting inside the shell keeps the two in
  // write order without changing the Environment.
  request.command = "exec 2>&1\n" + command;
  return request;
}

CommandOutput ToCommandOutput(const environment::CommandResult& r,
                              const std::string& command,
                              const environment::CommandRequest& request) {
  using environment::ExecutionStatus;
  CommandOutput out;
  out.output = DecodeOutput(r.stdout_data + r.stderr_data);
  const std::string prefix = "An error occurred while executing the command: ";
  switch (r.status) {
    case ExecutionStatus::kExited:
      out.returncode = r.exit_code.value_or(-1);
      break;
    case ExecutionStatus::kSignaled:
      out.returncode = -r.termination_signal.value_or(1);  // as Python reports it
      break;
    case ExecutionStatus::kTimedOut: {
      char seconds[32];
      std::snprintf(seconds, sizeof(seconds), "%g",
                    request.timeout.value_or(base::TimeDelta()).InSecondsF());
      out.exception_info = prefix + "Command '" + command + "' timed out after " + seconds + " seconds";
      out.exception_type = "TimeoutExpired";
      break;
    }
    default:
      out.exception_info = prefix + environment::ExecutionStatusToString(r.status) + ": " + r.error_message;
      out.exception_type = environment::ExecutionStatusToString(r.status);
      break;
  }
  auto note = [&](const std::string& text) {
    if (!out.exception_info.empty()) out.exception_info += " ";
    out.exception_info += text;
  };
  // Differences from upstream that the model must not be left to guess about.
  if (r.stdout_truncated)
    note("The output was larger than the capture limit; its end was not captured.");
  if (r.output_drain_incomplete)
    note("Background processes still holding the output were killed.");
  return out;
}

std::optional<std::string> SubmissionFrom(const CommandOutput& o) {
  if (o.returncode != 0) return std::nullopt;
  std::string_view text = o.output;
  const size_t start = text.find_first_not_of(" \t\n\r\f\v");
  if (start == std::string_view::npos) return std::nullopt;
  text.remove_prefix(start);
  const size_t newline = text.find('\n');
  if (TrimSpace(text.substr(0, newline)) != kSubmitMarker) return std::nullopt;
  return newline == std::string_view::npos ? std::string() : std::string(text.substr(newline + 1));
}

base::expected<std::string, std::string> RenderTemplate(
    const std::string& text, const std::map<std::string, std::string>& variables) {
  TemplateResult result = RenderJinja(text, variables);
  if (!result.ok) return base::unexpected(std::move(result.text));
  return base::ok(std::move(result.text));
}

}  // namespace miniswe::agent
