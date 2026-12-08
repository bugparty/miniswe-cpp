// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_MODEL_OPENAI_STREAM_ACCUMULATOR_H_
#define MINISWE_MODEL_OPENAI_STREAM_ACCUMULATOR_H_

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/types/expected.h"
#include "miniswe/model/openai/chat_completion_decoder.h"
#include "miniswe/model/openai/chat_completion_result.h"
#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::openai {

/// Folds streaming chunks into a final ChatCompletion and reports each chunk as
/// deltas. Tool calls are accumulated per (choice index, tool call index); argument
/// strings are concatenated verbatim and never parsed here.
class StreamAccumulator {
 public:
  struct Limits {
    size_t max_content_bytes = 16 << 20;        ///< content + reasoning + refusal
    size_t max_tool_arguments_bytes = 1 << 20;  ///< per tool call
    size_t max_choices = 64;
    size_t max_tool_calls = 256;                ///< per choice
  };

  StreamAccumulator();
  explicit StreamAccumulator(Limits limits);
  ~StreamAccumulator();

  /// One delta per choice entry in the chunk; a chunk that only has usage yields one
  /// delta with choice_index -1. Fails with kResponseTooLarge when a limit is hit and
  /// with kProviderApi when the chunk carries an error object. After a failure the
  /// accumulated state stays available through Snapshot().
  base::expected<std::vector<ChatCompletionDelta>, ChatError> AddChunk(
      ChatCompletionChunk chunk);

  /// True once any choice reported a finish reason.
  bool has_finish_reason() const;
  /// True when at least one choice exists and every choice has a finish reason.
  bool all_choices_finished() const;
  /// True once any content, reasoning, refusal or tool call fragment arrived.
  bool has_output() const { return has_output_; }

  /// Builds the response from what has been accumulated so far.
  ChatCompletion Snapshot() const;

 private:
  struct ChoiceState {
    int index = 0;
    Role role = Role::kAssistant;
    std::string content;
    bool has_content = false;
    std::string reasoning;
    std::string refusal;
    std::vector<ToolCall> calls;
    std::map<int, size_t> call_by_index;  ///< wire index -> position in |calls|
    std::vector<int> call_wire_index;     ///< position -> wire index
    std::string finish_raw;
  };

  ChoiceState& StateFor(int index);

  Limits limits_;
  std::map<int, ChoiceState> choices_;
  std::string id_;
  std::string model_;
  std::optional<int64_t> created_;
  std::optional<Usage> usage_;
  size_t text_bytes_ = 0;
  bool has_output_ = false;
};

}  // namespace miniswe::openai

#endif  // MINISWE_MODEL_OPENAI_STREAM_ACCUMULATOR_H_
