// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// What a server says about a model: which values of `reasoning_effort` it takes, and the
/// size of its context window. Says where to ask, and reads the reply. Knows no networking:
/// the client sends the request.

#ifndef MINISWE_MODEL_OPENAI_MODEL_INFO_H_
#define MINISWE_MODEL_OPENAI_MODEL_INFO_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/values.h"
#include "url/gurl.h"

namespace miniswe::openai {

struct ModelInfo {
  /// As `reasoning_effort` takes them, `none` first (when the model can do without
  /// thinking), then rising. May be empty: the server's default is all there is. Only
  /// meaningful if |values_known|.
  std::vector<std::string> values;
  bool values_known = false;  ///< the reply told which values the model takes
  /// The window of the model in tokens: for llama-server what one slot has (`n_ctx`), for
  /// OpenRouter `context_length`. Not set if the reply has none or not a positive integer.
  std::optional<int64_t> context_window;
};

/// Where to ask: OpenRouter's entry of |model|, or llama-server's `/props`. OpenRouter is
/// the host `openrouter.ai` or a subdomain of it, and its path is the one of
/// |chat_endpoint| with `/chat/completions` replaced by `/model/<model>`; for any other
/// host it is `/props` at the root, without a query.
GURL ModelInfoUrl(const GURL& chat_endpoint, std::string_view model);

/// The shape of |reply| tells the server: `data.id` is OpenRouter's, `chat_template_caps`
/// is llama-server's (whose `default_generation_settings` has the window). Values that are
/// not one of `none`, `minimal`, `low`, `medium`, `high`, `xhigh` and `max` are dropped.
/// nullopt: the reply tells neither the values nor the window.
std::optional<ModelInfo> ParseModelInfo(const base::DictValue& reply);

}  // namespace miniswe::openai

#endif  // MINISWE_MODEL_OPENAI_MODEL_INFO_H_
