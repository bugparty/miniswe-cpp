// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Errors, metrics and the terminal result of a request.

#ifndef MINISWE_MODEL_OPENAI_CHAT_COMPLETION_RESULT_H_
#define MINISWE_MODEL_OPENAI_CHAT_COMPLETION_RESULT_H_

#include <cstdint>
#include <optional>
#include <string>

#include "base/time/time.h"
#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::openai {

enum class ErrorCategory {
  kInvalidConfig,
  kInvalidRequest,
  kNetwork,
  kDns,
  kTls,
  kHttp,              ///< non-2xx status without a better category
  kAuthentication,    ///< 401 / 403
  kRateLimited,       ///< 429
  kProviderApi,       ///< the provider returned an error object
  kJsonParse,         ///< response is not the JSON we expect
  kSseParse,          ///< malformed server-sent events
  kIncomplete,        ///< stream ended before the response was complete
  kResponseTooLarge,  ///< a configured size limit was exceeded
  kTimeout,
  kCancelled,
  kTooManyRequests,   ///< client-side concurrent request limit
  kRedirectBlocked,   ///< the server redirected; redirects are never followed
};

const char* ErrorCategoryToString(ErrorCategory category);

struct ChatError {
  ErrorCategory category = ErrorCategory::kNetwork;
  std::string message;
  std::optional<int> http_status;
  std::optional<int> net_error;  ///< net::Error (negative), when Chromium reported one
  std::string provider_code;     ///< e.g. "invalid_api_key"
  std::string provider_message;
  std::string provider_type;
  std::string request_id;        ///< x-request-id style header, when present
  std::optional<base::TimeDelta> retry_after;
  /// True for failures after the response had started (the stream was truncated).
  bool incomplete = false;
  /// Which timeout fired: "headers", "idle" or "request" (kTimeout only).
  std::string timeout_kind;
};

/// Request-level timing, all from base::TimeTicks. nullopt means "did not happen".
struct RequestMetrics {
  std::optional<base::TimeDelta> time_to_headers;
  std::optional<base::TimeDelta> time_to_first_byte;  ///< first response body byte
  /// First visible assistant content delta (streaming). Reasoning and tool-call
  /// fragments do not count. Distinct from time_to_first_byte.
  std::optional<base::TimeDelta> time_to_first_content;
  base::TimeDelta total_duration;
  int64_t response_bytes = 0;
  std::optional<int64_t> prompt_tokens;
  std::optional<int64_t> completion_tokens;
  int http_status = 0;
  int net_error = 0;
  bool success = false;
  ErrorCategory error_category = ErrorCategory::kInvalidConfig;  ///< valid if !success
  std::string request_id;
};

struct CompletionResult {
  /// Success: |error| is nullopt and |completion| is the full response.
  /// Failure: |error| is set. For a streaming request that failed after producing
  /// output, |completion| holds what was accumulated and |partial| is true; it is not
  /// a complete response and must not be treated as one.
  std::optional<ChatError> error;
  std::optional<ChatCompletion> completion;
  bool partial = false;
  RequestMetrics metrics;

  bool ok() const { return !error.has_value(); }
};

}  // namespace miniswe::openai

#endif  // MINISWE_MODEL_OPENAI_CHAT_COMPLETION_RESULT_H_
