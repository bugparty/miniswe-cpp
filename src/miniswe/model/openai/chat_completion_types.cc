// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::openai {

const char* RoleToString(Role role) {
  switch (role) {
    case Role::kSystem: return "system";
    case Role::kDeveloper: return "developer";
    case Role::kUser: return "user";
    case Role::kAssistant: return "assistant";
    case Role::kTool: return "tool";
  }
  return "user";
}

std::optional<Role> RoleFromString(std::string_view role) {
  if (role == "system") return Role::kSystem;
  if (role == "developer") return Role::kDeveloper;
  if (role == "user") return Role::kUser;
  if (role == "assistant") return Role::kAssistant;
  if (role == "tool") return Role::kTool;
  return std::nullopt;
}

namespace {
ChatMessage TextMessage(Role role, std::string text) {
  ChatMessage message;
  message.role = role;
  message.content.emplace();
  message.content->push_back({ContentPart::Type::kText, std::move(text)});
  return message;
}
}  // namespace

ChatMessage ChatMessage::System(std::string text) {
  return TextMessage(Role::kSystem, std::move(text));
}
ChatMessage ChatMessage::Developer(std::string text) {
  return TextMessage(Role::kDeveloper, std::move(text));
}
ChatMessage ChatMessage::User(std::string text) {
  return TextMessage(Role::kUser, std::move(text));
}
ChatMessage ChatMessage::Assistant(std::string text) {
  return TextMessage(Role::kAssistant, std::move(text));
}
ChatMessage ChatMessage::AssistantToolCalls(std::vector<ToolCall> calls) {
  ChatMessage message;
  message.role = Role::kAssistant;
  message.tool_calls = std::move(calls);
  return message;
}
ChatMessage ChatMessage::Tool(std::string tool_call_id, std::string text) {
  ChatMessage message = TextMessage(Role::kTool, std::move(text));
  message.tool_call_id = std::move(tool_call_id);
  return message;
}

std::string ChatMessage::Text() const {
  std::string text;
  if (content) {
    for (const ContentPart& part : *content) {
      if (part.type == ContentPart::Type::kText) text += part.text;
    }
  }
  return text;
}

ChatMessage ChatMessage::Clone() const {
  ChatMessage copy;
  copy.role = role;
  copy.content = content;
  copy.name = name;
  copy.tool_calls = tool_calls;
  copy.tool_call_id = tool_call_id;
  copy.reasoning_content = reasoning_content;
  copy.refusal = refusal;
  copy.extra = extra.Clone();
  return copy;
}

ToolDefinition ToolDefinition::Clone() const {
  ToolDefinition copy;
  copy.name = name;
  copy.description = description;
  copy.parameters = parameters.Clone();
  copy.strict = strict;
  return copy;
}

ChatCompletionRequest ChatCompletionRequest::Clone() const {
  ChatCompletionRequest copy;
  copy.model = model;
  for (const ChatMessage& message : messages) {
    copy.messages.push_back(message.Clone());
  }
  copy.temperature = temperature;
  copy.top_p = top_p;
  copy.max_completion_tokens = max_completion_tokens;
  copy.max_tokens = max_tokens;
  copy.n = n;
  copy.stop = stop;
  for (const ToolDefinition& tool : tools) copy.tools.push_back(tool.Clone());
  copy.tool_choice = tool_choice;
  copy.parallel_tool_calls = parallel_tool_calls;
  copy.reasoning_effort = reasoning_effort;
  copy.stream = stream;
  copy.stream_include_usage = stream_include_usage;
  copy.extra_body = extra_body.Clone();
  return copy;
}

FinishReason ParseFinishReason(std::string_view raw) {
  if (raw.empty()) return FinishReason::kNone;
  if (raw == "stop") return FinishReason::kStop;
  if (raw == "length") return FinishReason::kLength;
  if (raw == "tool_calls") return FinishReason::kToolCalls;
  if (raw == "content_filter") return FinishReason::kContentFilter;
  if (raw == "function_call") return FinishReason::kFunctionCall;
  return FinishReason::kUnknown;
}

}  // namespace miniswe::openai
