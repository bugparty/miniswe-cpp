// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Which values of `reasoning_effort` a server takes, and where to ask for them. Knows
/// no networking: the client sends the request, this reads what comes back.

#ifndef MINISWE_MODEL_OPENAI_REASONING_EFFORTS_H_
#define MINISWE_MODEL_OPENAI_REASONING_EFFORTS_H_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/values.h"
#include "url/gurl.h"

namespace miniswe::openai {

struct ReasoningEfforts {
  /// As `reasoning_effort` takes them, `none` first (when the model can do without
  /// thinking), then rising. May be empty: the server's default is all there is.
  std::vector<std::string> values;
};

/// Where to ask: OpenRouter's entry of |model|, or llama-server's `/props`. OpenRouter is
/// the host `openrouter.ai` or a subdomain of it, and its path is the one of
/// |chat_endpoint| with `/chat/completions` replaced by `/model/<model>`; for any other
/// host it is `/props` at the root, without a query.
GURL ReasoningEffortsUrl(const GURL& chat_endpoint, std::string_view model);

/// The shape of |reply| tells the server: `data.id` is OpenRouter's, `chat_template_caps`
/// is llama-server's. Values that are not one of `none`, `minimal`, `low`, `medium`,
/// `high`, `xhigh` and `max` are dropped. nullopt: the reply does not tell.
std::optional<ReasoningEfforts> ParseReasoningEfforts(const base::DictValue& reply);

}  // namespace miniswe::openai

#endif  // MINISWE_MODEL_OPENAI_REASONING_EFFORTS_H_
