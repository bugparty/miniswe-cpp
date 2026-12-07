// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/model/openai/stream_accumulator.h"

#include <utility>

namespace miniswe::openai {

namespace {
base::unexpected<ChatError> TooLarge(std::string message) {
  ChatError error;
  error.category = ErrorCategory::kResponseTooLarge;
  error.message = std::move(message);
  error.incomplete = true;
  return base::unexpected(std::move(error));
}
}  // namespace

StreamAccumulator::StreamAccumulator() = default;
StreamAccumulator::StreamAccumulator(Limits limits) : limits_(limits) {}
StreamAccumulator::~StreamAccumulator() = default;

StreamAccumulator::ChoiceState& StreamAccumulator::StateFor(int index) {
  auto [it, inserted] = choices_.try_emplace(index);
  if (inserted) it->second.index = index;
  return it->second;
}

bool StreamAccumulator::has_finish_reason() const {
  for (const auto& [index, state] : choices_) {
    if (!state.finish_raw.empty()) return true;
  }
  return false;
}

bool StreamAccumulator::all_choices_finished() const {
  if (choices_.empty()) return false;
  for (const auto& [index, state] : choices_) {
    if (state.finish_raw.empty()) return false;
  }
  return true;
}

base::expected<std::vector<ChatCompletionDelta>, ChatError>
StreamAccumulator::AddChunk(ChatCompletionChunk chunk) {
  if (chunk.error) {
    ChatError error = std::move(*chunk.error);
    error.incomplete = has_output_;
    return base::unexpected(std::move(error));
  }
  if (id_.empty()) id_ = chunk.id;
  if (model_.empty()) model_ = chunk.model;
  if (!created_) created_ = chunk.created;
  if (chunk.usage) usage_ = chunk.usage;

  std::vector<ChatCompletionDelta> deltas;
  for (ChunkChoice& choice : chunk.choices) {
    if (!choices_.contains(choice.index) && choices_.size() >= limits_.max_choices) {
      return TooLarge("too many choices in stream");
    }
    ChoiceState& state = StateFor(choice.index);
    ChatCompletionDelta delta;
    delta.choice_index = choice.index;
    delta.completion_id = chunk.id;
    delta.model = chunk.model;

    if (choice.role) {
      state.role = *choice.role;
      delta.role = choice.role;
    }

    const size_t text_added = choice.content.size() +
                              choice.reasoning_content.size() +
                              choice.refusal.size();
    if (text_added > 0) {
      if (text_bytes_ + text_added > limits_.max_content_bytes) {
        return TooLarge("streamed content exceeds the configured limit");
      }
      text_bytes_ += text_added;
      has_output_ = true;
    }
    if (!choice.content.empty()) {
      state.content += choice.content;
      state.has_content = true;
      delta.content = std::move(choice.content);
    }
    if (!choice.reasoning_content.empty()) {
      state.reasoning += choice.reasoning_content;
      delta.reasoning_content = std::move(choice.reasoning_content);
    }
    if (!choice.refusal.empty()) {
      state.refusal += choice.refusal;
      delta.refusal = std::move(choice.refusal);
    }

    for (ChunkToolCall& fragment : choice.tool_calls) {
      size_t position;
      int wire_index;
      if (fragment.index) {
        wire_index = *fragment.index;
        auto it = state.call_by_index.find(wire_index);
        if (it == state.call_by_index.end()) {
          if (state.calls.size() >= limits_.max_tool_calls) {
            return TooLarge("too many tool calls in one choice");
          }
          position = state.calls.size();
          state.calls.emplace_back();
          state.call_by_index[wire_index] = position;
          state.call_wire_index.push_back(wire_index);
        } else {
          position = it->second;
        }
      } else {
        // Provider without indices: a new id starts a new call, anything else
        // continues the most recent one.
        bool start_new = state.calls.empty() ||
                         (!fragment.id.empty() && fragment.id != state.calls.back().id);
        if (start_new) {
          if (state.calls.size() >= limits_.max_tool_calls) {
            return TooLarge("too many tool calls in one choice");
          }
          wire_index = static_cast<int>(state.calls.size());
          state.calls.emplace_back();
          state.call_by_index[wire_index] = state.calls.size() - 1;
          state.call_wire_index.push_back(wire_index);
        }
        position = state.calls.size() - 1;
        wire_index = state.call_wire_index[position];
      }

      ToolCall& call = state.calls[position];
      if (!fragment.id.empty() && call.id.empty()) call.id = fragment.id;
      // Names normally arrive once; append fragments, but ignore a provider that
      // repeats the complete name in every chunk.
      const bool repeated_name = !fragment.name.empty() && fragment.name == call.name &&
                                 (fragment.id.empty() || fragment.id == call.id);
      if (!fragment.name.empty() && !repeated_name) call.name += fragment.name;
      if (call.arguments.size() + fragment.arguments.size() >
          limits_.max_tool_arguments_bytes) {
        return TooLarge("tool call arguments exceed the configured limit");
      }
      if (text_bytes_ + fragment.arguments.size() > limits_.max_content_bytes) {
        return TooLarge("streamed content exceeds the configured limit");
      }
      call.arguments += fragment.arguments;
      text_bytes_ += fragment.arguments.size();
      has_output_ = true;

      ToolCallFragment out;
      out.index = wire_index;
      out.id = std::move(fragment.id);
      out.name = std::move(fragment.name);
      out.arguments = std::move(fragment.arguments);
      delta.tool_calls.push_back(std::move(out));
    }

    if (!choice.finish_reason_raw.empty()) {
      state.finish_raw = choice.finish_reason_raw;
      delta.finish_reason_raw = state.finish_raw;
      delta.finish_reason = ParseFinishReason(state.finish_raw);
    }
    if (chunk.usage) delta.usage = chunk.usage;
    deltas.push_back(std::move(delta));
  }

  if (chunk.choices.empty() && chunk.usage) {
    ChatCompletionDelta delta;
    delta.choice_index = -1;
    delta.usage = chunk.usage;
    delta.completion_id = chunk.id;
    delta.model = chunk.model;
    deltas.push_back(std::move(delta));
  }
  return deltas;
}

ChatCompletion StreamAccumulator::Snapshot() const {
  ChatCompletion out;
  out.id = id_;
  out.model = model_;
  out.created = created_;
  out.usage = usage_;
  for (const auto& [index, state] : choices_) {
    Choice choice;
    choice.index = index;
    choice.message.role = state.role;
    if (state.has_content || state.calls.empty()) {
      choice.message.content.emplace();
      choice.message.content->push_back({ContentPart::Type::kText, state.content});
    }
    if (!state.reasoning.empty()) choice.message.reasoning_content = state.reasoning;
    if (!state.refusal.empty()) choice.message.refusal = state.refusal;
    choice.message.tool_calls = state.calls;
    choice.finish_reason_raw = state.finish_raw;
    choice.finish_reason = ParseFinishReason(state.finish_raw);
    out.choices.push_back(std::move(choice));
  }
  return out;
}

}  // namespace miniswe::openai
