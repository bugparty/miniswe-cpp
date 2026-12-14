// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// What to summarize when the context window fills up, and how. Port of core/compaction
/// and ai/src/utils/overflow.ts in pi, with another token estimate. Nothing here sends a
/// request or changes the history; pi::Agent does.
///
/// A compaction is a message of the role `compaction` in the history: its content is the
/// summary, and its `extra.first_kept` the index of the first message that is still sent.

#ifndef MINISWE_HARNESS_PI_COMPACTION_H_
#define MINISWE_HARNESS_PI_COMPACTION_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/values.h"
#include "miniswe/model/openai/chat_completion_result.h"
#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::pi {

struct CompactionSettings {
  bool enabled = true;              ///< compact without being asked
  int64_t context_window = 128000;  ///< of the model, in tokens
  int64_t reserve = 16384;          ///< room for the reply; compact when less is left
  int64_t keep_recent = 20000;      ///< at least this much of the end is not summarized
};

/// The system prompt of a request for a summary.
extern const char kSummarySystemPrompt[];

/// A guess at the tokens in |text|, for models whose tokenizer is not known.
int64_t EstimateTokens(std::string_view text);

/// The tokens that the next request needs: what the provider reported with the last reply
/// plus a guess for the messages after it. Without a report since the last compaction all
/// is guessed, with |tool_tokens| for the definitions of the tools.
int64_t EstimateContext(const base::ListValue& history, int64_t tool_tokens);

/// The history as it is sent: the last compaction stands for what it replaced, and replies
/// that did not arrive whole are left out.
std::vector<openai::ChatMessage> MessagesToSend(const base::ListValue& history);

struct CompactionPlan {
  /// What to summarize, as text. |history| is absent if there are only messages of the
  /// turn that is cut in two; |turn_prefix| is the beginning of such a turn.
  std::optional<std::string> history;
  std::optional<std::string> turn_prefix;
  std::string previous_summary;
  size_t first_kept = 0;
  int64_t tokens_before = 0;
  std::vector<std::string> read_files;  ///< and not modified
  std::vector<std::string> modified_files;
};

/// nullopt if there is nothing to summarize. |reply_failed|: the last request got a reply
/// that is left out, so the message before it may be summarized too.
std::optional<CompactionPlan> PlanCompaction(const base::ListValue& history,
                                             int64_t keep_recent,
                                             int64_t tool_tokens,
                                             bool reply_failed = false);

/// The user messages of the one or two requests for a summary. |focus| may be empty.
std::vector<std::string> SummaryPrompts(const CompactionPlan& plan, const std::string& focus);

/// The summary to keep, from the replies to SummaryPrompts().
std::string JoinSummaries(const CompactionPlan& plan, const std::vector<std::string>& replies);

/// Whether the request failed because it was too large for the model or the provider.
bool IsContextOverflow(const openai::ChatError& error);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_COMPACTION_H_
