// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Data model for the OpenAI-compatible Chat Completions API. Plain data only: no
/// networking, no parsing. Types that hold JSON (base::DictValue) are move-only;
/// use Clone() to duplicate them.

#ifndef MINISWE_MODEL_OPENAI_CHAT_COMPLETION_TYPES_H_
#define MINISWE_MODEL_OPENAI_CHAT_COMPLETION_TYPES_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/time/time.h"
#include "base/values.h"

namespace miniswe::openai {

enum class Role { kSystem, kDeveloper, kUser, kAssistant, kTool };

const char* RoleToString(Role role);
std::optional<Role> RoleFromString(std::string_view role);

/// One piece of message content. Only text exists today; the representation is a list
/// of typed parts so that image/audio parts can be added without changing ChatMessage.
struct ContentPart {
  enum class Type { kText };
  Type type = Type::kText;
  std::string text;
};

/// A function call requested by the model. |arguments| is the exact string the model
/// produced (not necessarily valid JSON); it is never re-serialized.
struct ToolCall {
  std::string id;
  std::string type = "function";
  std::string name;
  std::string arguments;
};

struct ChatMessage {
  Role role = Role::kUser;
  /// nullopt serializes as JSON null for assistant messages (tool-call-only turns).
  std::optional<std::vector<ContentPart>> content;
  std::optional<std::string> name;
  std::vector<ToolCall> tool_calls;  ///< assistant only
  std::string tool_call_id;          ///< tool only
  /// Filled from responses. Never sent back to the provider by the encoder.
  std::optional<std::string> reasoning_content;
  std::optional<std::string> refusal;
  /// Unrecognized message fields from a response; on requests, extra message fields to
  /// send (they must not collide with fields the encoder writes).
  base::DictValue extra;

  static ChatMessage System(std::string text);
  static ChatMessage Developer(std::string text);
  static ChatMessage User(std::string text);
  static ChatMessage Assistant(std::string text);
  /// Assistant turn that only calls tools.
  static ChatMessage AssistantToolCalls(std::vector<ToolCall> calls);
  static ChatMessage Tool(std::string tool_call_id, std::string text);

  /// Concatenation of all text parts (empty when content is null).
  std::string Text() const;
  ChatMessage Clone() const;
};

struct ToolDefinition {
  std::string name;
  std::optional<std::string> description;
  base::DictValue parameters;  ///< JSON Schema object
  std::optional<bool> strict;

  ToolDefinition Clone() const;
};

struct ToolChoice {
  enum class Mode { kAuto, kNone, kRequired, kFunction };
  Mode mode = Mode::kAuto;
  std::string function_name;  ///< for kFunction
};

struct ChatCompletionRequest {
  std::string model;
  std::vector<ChatMessage> messages;

  std::optional<double> temperature;
  std::optional<double> top_p;
  std::optional<int> max_completion_tokens;
  std::optional<int> max_tokens;
  std::optional<int> n;
  std::vector<std::string> stop;

  std::vector<ToolDefinition> tools;
  std::optional<ToolChoice> tool_choice;
  std::optional<bool> parallel_tool_calls;
  /// Sent as given (`none`, `minimal`, `low`, ...); absent: the server's default.
  std::optional<std::string> reasoning_effort;

  bool stream = false;
  /// Streaming only: sends stream_options.include_usage so the last chunk carries usage.
  bool stream_include_usage = false;

  /// Provider-specific fields merged into the request body. A key that the encoder
  /// writes for this request (see ChatCompletionEncoder) is a conflict and makes the
  /// request invalid; extension fields never overwrite typed fields.
  base::DictValue extra_body;

  ChatCompletionRequest Clone() const;
};

enum class FinishReason {
  kNone,  ///< absent / null
  kStop,
  kLength,
  kToolCalls,
  kContentFilter,
  kFunctionCall,
  kUnknown,  ///< a value this client does not know; see the raw string
};

FinishReason ParseFinishReason(std::string_view raw);

/// Missing values stay nullopt; "unknown" is never reported as zero.
struct Usage {
  std::optional<int64_t> prompt_tokens;
  std::optional<int64_t> completion_tokens;
  std::optional<int64_t> total_tokens;
  std::optional<int64_t> cached_tokens;     ///< prompt_tokens_details.cached_tokens
  std::optional<int64_t> reasoning_tokens;  ///< completion_tokens_details.reasoning_tokens
  std::optional<double> cost;               ///< provider extension (OpenRouter)
};

struct Choice {
  int index = 0;
  ChatMessage message;  ///< role assistant
  FinishReason finish_reason = FinishReason::kNone;
  std::string finish_reason_raw;  ///< empty when absent
  base::DictValue extra;        ///< unrecognized choice fields
};

struct ChatCompletion {
  std::string id;
  std::string model;
  std::optional<int64_t> created;  ///< seconds since the Unix epoch
  std::optional<std::string> system_fingerprint;
  std::optional<std::string> service_tier;
  std::vector<Choice> choices;
  std::optional<Usage> usage;
  base::DictValue extra;  ///< unrecognized top-level fields (provider metadata)

  const Choice* FirstChoice() const {
    return choices.empty() ? nullptr : &choices.front();
  }
};

/// One incremental update delivered to a streaming consumer.
struct ToolCallFragment {
  int index = 0;           ///< position of the call within its choice
  std::string id;          ///< usually only in the first fragment
  std::string name;        ///< usually only in the first fragment
  std::string arguments;   ///< appended to the call's argument string
};

struct ChatCompletionDelta {
  int choice_index = 0;  ///< -1 for chunks without a choice (usage-only chunks)
  std::optional<Role> role;
  std::string content;            ///< visible assistant text
  std::string reasoning_content;  ///< reasoning text; never mixed into |content|
  std::string refusal;
  std::vector<ToolCallFragment> tool_calls;
  FinishReason finish_reason = FinishReason::kNone;
  std::string finish_reason_raw;
  std::optional<Usage> usage;
  std::string completion_id;
  std::string model;
};

}  // namespace miniswe::openai

#endif  // MINISWE_MODEL_OPENAI_CHAT_COMPLETION_TYPES_H_
