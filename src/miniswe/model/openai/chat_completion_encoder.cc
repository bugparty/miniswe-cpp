// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/model/openai/chat_completion_encoder.h"

#include <utility>

#include "base/json/json_writer.h"
#include "base/strings/strcat.h"

namespace miniswe::openai {

namespace {

base::unexpected<ChatError> Invalid(std::string message) {
  ChatError error;
  error.category = ErrorCategory::kInvalidRequest;
  error.message = std::move(message);
  return base::unexpected(std::move(error));
}

/// Merges |extra| into |target|; a key already present is a conflict.
std::optional<std::string> MergeExtra(const base::DictValue& extra,
                                      base::DictValue& target,
                                      const std::string& where) {
  for (auto [key, value] : extra) {
    if (target.contains(key)) {
      return base::StrCat({where, " field \"", key,
                           "\" conflicts with a field set by the client"});
    }
    target.Set(key, value.Clone());
  }
  return std::nullopt;
}

base::expected<base::DictValue, ChatError> EncodeMessage(
    const ChatMessage& message, size_t index) {
  const std::string where = base::StrCat({"messages[", std::to_string(index), "]"});
  base::DictValue dict;
  dict.Set("role", RoleToString(message.role));

  if (message.content.has_value()) {
    const auto& parts = *message.content;
    if (parts.size() == 1) {
      dict.Set("content", parts[0].text);
    } else if (parts.empty()) {
      dict.Set("content", "");
    } else {
      base::ListValue list;
      for (const ContentPart& part : parts) {
        base::DictValue item;
        item.Set("type", "text");
        item.Set("text", part.text);
        list.Append(std::move(item));
      }
      dict.Set("content", std::move(list));
    }
  } else if (message.role == Role::kAssistant) {
    if (message.tool_calls.empty()) {
      return Invalid(where + ": assistant message needs content or tool_calls");
    }
    dict.Set("content", base::Value());  // explicit null with tool calls
  } else {
    return Invalid(where + ": " + RoleToString(message.role) +
                   " message needs content");
  }

  if (message.name) dict.Set("name", *message.name);

  if (!message.tool_calls.empty()) {
    if (message.role != Role::kAssistant) {
      return Invalid(where + ": only assistant messages can have tool_calls");
    }
    base::ListValue calls;
    for (const ToolCall& call : message.tool_calls) {
      if (call.id.empty() || call.name.empty()) {
        return Invalid(where + ": tool call needs an id and a function name");
      }
      base::DictValue function;
      function.Set("name", call.name);
      function.Set("arguments", call.arguments);
      base::DictValue item;
      item.Set("id", call.id);
      item.Set("type", call.type.empty() ? "function" : call.type);
      item.Set("function", std::move(function));
      calls.Append(std::move(item));
    }
    dict.Set("tool_calls", std::move(calls));
  }

  if (message.role == Role::kTool) {
    if (message.tool_call_id.empty()) {
      return Invalid(where + ": tool message needs tool_call_id");
    }
    dict.Set("tool_call_id", message.tool_call_id);
  } else if (!message.tool_call_id.empty()) {
    return Invalid(where + ": tool_call_id is only valid on tool messages");
  }

  if (auto conflict = MergeExtra(message.extra, dict, where)) {
    return Invalid(*conflict);
  }
  return dict;
}

}  // namespace

base::expected<base::DictValue, ChatError> EncodeRequestValue(
    const ChatCompletionRequest& request) {
  if (request.model.empty()) return Invalid("model must not be empty");
  if (request.messages.empty()) return Invalid("messages must not be empty");
  if (request.n && *request.n < 1) return Invalid("n must be at least 1");
  if (request.stream_include_usage && !request.stream) {
    return Invalid("stream_include_usage requires stream");
  }

  base::DictValue body;
  body.Set("model", request.model);

  base::ListValue messages;
  for (size_t i = 0; i < request.messages.size(); ++i) {
    auto encoded = EncodeMessage(request.messages[i], i);
    if (!encoded.has_value()) return base::unexpected(std::move(encoded.error()));
    messages.Append(std::move(*encoded));
  }
  body.Set("messages", std::move(messages));
  body.Set("stream", request.stream);

  if (request.temperature) body.Set("temperature", *request.temperature);
  if (request.top_p) body.Set("top_p", *request.top_p);
  if (request.max_completion_tokens) {
    body.Set("max_completion_tokens", *request.max_completion_tokens);
  }
  if (request.max_tokens) body.Set("max_tokens", *request.max_tokens);
  if (request.n) body.Set("n", *request.n);
  if (!request.stop.empty()) {
    base::ListValue stop;
    for (const std::string& s : request.stop) stop.Append(s);
    body.Set("stop", std::move(stop));
  }

  if (!request.tools.empty()) {
    base::ListValue tools;
    for (const ToolDefinition& tool : request.tools) {
      if (tool.name.empty()) return Invalid("tool definition needs a name");
      base::DictValue function;
      function.Set("name", tool.name);
      if (tool.description) function.Set("description", *tool.description);
      if (!tool.parameters.empty()) {
        function.Set("parameters", tool.parameters.Clone());
      }
      if (tool.strict) function.Set("strict", *tool.strict);
      base::DictValue item;
      item.Set("type", "function");
      item.Set("function", std::move(function));
      tools.Append(std::move(item));
    }
    body.Set("tools", std::move(tools));
  }
  if (request.tool_choice) {
    const ToolChoice& choice = *request.tool_choice;
    switch (choice.mode) {
      case ToolChoice::Mode::kAuto: body.Set("tool_choice", "auto"); break;
      case ToolChoice::Mode::kNone: body.Set("tool_choice", "none"); break;
      case ToolChoice::Mode::kRequired: body.Set("tool_choice", "required"); break;
      case ToolChoice::Mode::kFunction: {
        if (choice.function_name.empty()) {
          return Invalid("tool_choice function needs a name");
        }
        base::DictValue function;
        function.Set("name", choice.function_name);
        base::DictValue item;
        item.Set("type", "function");
        item.Set("function", std::move(function));
        body.Set("tool_choice", std::move(item));
        break;
      }
    }
  }
  if (request.parallel_tool_calls) {
    body.Set("parallel_tool_calls", *request.parallel_tool_calls);
  }
  if (request.reasoning_effort) body.Set("reasoning_effort", *request.reasoning_effort);
  if (request.stream && request.stream_include_usage) {
    base::DictValue options;
    options.Set("include_usage", true);
    body.Set("stream_options", std::move(options));
  }

  if (auto conflict = MergeExtra(request.extra_body, body, "extra_body")) {
    return Invalid(*conflict);
  }
  return body;
}

base::expected<std::string, ChatError> EncodeRequest(
    const ChatCompletionRequest& request) {
  auto value = EncodeRequestValue(request);
  if (!value.has_value()) return base::unexpected(std::move(value.error()));
  std::optional<std::string> json = base::WriteJson(*value);
  if (!json) return Invalid("request could not be serialized as JSON");
  return std::move(*json);
}

}  // namespace miniswe::openai
