// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_MODEL_OPENAI_CHAT_COMPLETION_ENCODER_H_
#define MINISWE_MODEL_OPENAI_CHAT_COMPLETION_ENCODER_H_

#include <string>

#include "base/types/expected.h"
#include "base/values.h"
#include "miniswe/model/openai/chat_completion_result.h"
#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::openai {

/// Builds the JSON request body. Fails with kInvalidRequest for requests the API
/// cannot accept (empty model or messages, a tool message without tool_call_id,
/// extra_body keys that collide with fields written for this request, ...).
///
/// Keys written by the encoder: model, messages, stream, and (when set)
/// temperature, top_p, max_completion_tokens, max_tokens, n, stop, tools,
/// tool_choice, parallel_tool_calls, reasoning_effort, stream_options (streaming with
/// stream_include_usage). Inside messages: role, content, name, tool_calls,
/// tool_call_id. A key of extra_body or of a message's |extra| equal to one of those
/// is rejected, never silently overwritten.
base::expected<base::DictValue, ChatError> EncodeRequestValue(
    const ChatCompletionRequest& request);

base::expected<std::string, ChatError> EncodeRequest(
    const ChatCompletionRequest& request);

}  // namespace miniswe::openai

#endif  // MINISWE_MODEL_OPENAI_CHAT_COMPLETION_ENCODER_H_
