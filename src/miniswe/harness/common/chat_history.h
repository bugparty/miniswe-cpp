// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// What both agents do with a history of OpenAI-style messages: send them, record replies,
/// and write them to a trajectory file.

#ifndef MINISWE_HARNESS_COMMON_CHAT_HISTORY_H_
#define MINISWE_HARNESS_COMMON_CHAT_HISTORY_H_

#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/values.h"
#include "miniswe/model/openai/chat_completion_result.h"
#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::harness {

/// The message to send for |m|. Its `extra` member is ours and stays out.
openai::ChatMessage ToChatMessage(const base::DictValue& m);

/// The response as recorded in a trajectory.
base::DictValue ResponseToDict(const openai::ChatCompletion& c);

/// Whether the same request may succeed if it is sent again.
bool IsRetryable(const openai::ChatError& error);

/// Writes {"info", "messages", "trajectory_format"} to |path|, creating its directory.
/// |message_json| caches the JSON of the messages between calls, so that saving after
/// every step does not serialize the whole history again; |messages| may only grow.
bool SaveTrajectory(const base::FilePath& path, const base::DictValue& info,
                    const base::ListValue& messages, const std::string& format,
                    std::vector<std::string>& message_json);

}  // namespace miniswe::harness

#endif  // MINISWE_HARNESS_COMMON_CHAT_HISTORY_H_
