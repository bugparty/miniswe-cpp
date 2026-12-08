// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_MODEL_OPENAI_CHAT_COMPLETION_DECODER_H_
#define MINISWE_MODEL_OPENAI_CHAT_COMPLETION_DECODER_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/types/expected.h"
#include "base/values.h"
#include "miniswe/model/openai/chat_completion_result.h"
#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::openai {

/// A tool call fragment as it appears on the wire. Some providers omit |index|.
struct ChunkToolCall {
  std::optional<int> index;
  std::string id;
  std::string name;
  std::string arguments;
};

/// A parsed streaming chunk ("chat.completion.chunk").
struct ChunkChoice {
  int index = 0;
  std::optional<Role> role;
  std::string content;
  std::string reasoning_content;
  std::string refusal;
  std::vector<ChunkToolCall> tool_calls;
  std::string finish_reason_raw;  ///< empty when absent or null
};

struct ChatCompletionChunk {
  std::string id;
  std::string model;
  std::optional<int64_t> created;
  std::vector<ChunkChoice> choices;
  std::optional<Usage> usage;
  /// Set when the chunk carries an error object (some providers report failures
  /// in-band, mid-stream).
  std::optional<ChatError> error;
};

/// Decodes a non-streaming response body. A body that is a provider error object
/// yields kProviderApi. Unknown fields are kept in |extra| members.
base::expected<ChatCompletion, ChatError> DecodeCompletion(std::string_view body);

/// Decodes the JSON payload of one streaming event (never "[DONE]").
base::expected<ChatCompletionChunk, ChatError> DecodeChunk(std::string_view json);

/// Extracts a provider error from {"error": {...}} (or a bare string). Returns
/// nullopt when |root| holds no error. The result has category kProviderApi.
std::optional<ChatError> ExtractProviderError(const base::DictValue& root);

/// Parses an HTTP error body (best effort) into provider_* fields of |error|.
void FillProviderErrorFromBody(std::string_view body, ChatError& error);

Usage ParseUsage(const base::DictValue& usage);

}  // namespace miniswe::openai

#endif  // MINISWE_MODEL_OPENAI_CHAT_COMPLETION_DECODER_H_
