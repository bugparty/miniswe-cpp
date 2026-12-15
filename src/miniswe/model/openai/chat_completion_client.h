// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Asynchronous OpenAI-compatible Chat Completions client.
///
/// Ownership and lifetime
///  * The client owns an HttpClient and every in-flight request. If
///    ClientConfig::url_request_context is set it is only borrowed and must outlive
///    the client; otherwise the client owns a long-lived context.
///  * A request is accepted by every CreateCompletion()/StreamCompletion() call: the
///    call always returns a handle and the completion callback always runs exactly
///    once, even for invalid configuration, invalid requests, the concurrency limit,
///    cancellation, timeouts, HTTP/parse errors and client destruction.
///  * The completion callback never runs inside CreateCompletion(), StreamCompletion()
///    or RequestHandle::Cancel(); it runs from a later task on the client's sequence,
///    except when the client is destroyed: then still-pending completions run
///    synchronously inside ~ChatCompletionClient() (with kCancelled), and those
///    callbacks must not use the client. The same holds for FetchReasoningEfforts(),
///    whose answer is then nullopt.
///  * The delta callback runs on the client's sequence, only before the completion
///    callback, and never after the request reached a terminal state.
///  * A RequestHandle is a weak control. Destroying it does NOT cancel the request;
///    call Cancel(). It may outlive the request or the client; Cancel() is then a
///    no-op.
///  * Sequence affinity: create, use and destroy the client on one sequence that runs
///    an IO message pump (base::SingleThreadTaskExecutor(MessagePumpType::IO)).
///    Calling Cancel() from the delta callback is supported. Destroying the client
///    from inside a delta callback is not.
///
/// Redirects are never followed (see http_client.h). Retries are not performed.

#ifndef MINISWE_MODEL_OPENAI_CHAT_COMPLETION_CLIENT_H_
#define MINISWE_MODEL_OPENAI_CHAT_COMPLETION_CLIENT_H_

#include <cstddef>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "base/types/expected.h"
#include "miniswe/model/openai/chat_completion_result.h"
#include "miniswe/model/openai/chat_completion_types.h"
#include "miniswe/model/openai/reasoning_efforts.h"
#include "miniswe/transport/http_client.h"
#include "url/gurl.h"

namespace net {
class URLRequestContext;
}

namespace miniswe::openai {

struct ClientConfig {
  /// e.g. https://api.openai.com/v1 ; "/chat/completions" is appended unless the path
  /// already ends with it. The path is otherwise used as given, so include /v1 where
  /// the provider needs it.
  std::string base_url;
  std::string api_key;
  /// An empty api_key is an error unless this is set (local inference servers).
  bool allow_unauthenticated = false;
  /// An API key is only sent over https, or over http to localhost, unless set.
  bool allow_insecure_http_credentials = false;
  /// Extra request headers. Authorization, Content-Type, Content-Length, Host,
  /// Transfer-Encoding and Connection are managed by the client and rejected here.
  std::vector<std::pair<std::string, std::string>> extra_headers;
  std::string user_agent = "miniswe-chat-client/0.1";

  /// Deadlines. header_timeout bounds the time until response headers arrive; for a
  /// non-streaming request that includes the model's whole generation time.
  base::TimeDelta header_timeout = base::Seconds(120);
  base::TimeDelta idle_timeout = base::Seconds(120);  ///< gap between body reads
  base::TimeDelta request_timeout = base::Seconds(600);  ///< whole request

  /// Resource limits.
  size_t max_request_bytes = 8 << 20;
  size_t max_response_bytes = 32 << 20;  ///< raw response bytes of one request
  size_t max_error_body_bytes = 64 << 10;
  size_t max_sse_line_bytes = 1 << 20;
  size_t max_sse_event_bytes = 4 << 20;
  size_t max_stream_content_bytes = 16 << 20;
  size_t max_tool_arguments_bytes = 1 << 20;
  size_t max_concurrent_requests = 16;
  /// After "data: [DONE]" the client waits this long for the server to end the
  /// response (so the connection can be reused) before closing it.
  base::TimeDelta done_grace_period = base::Milliseconds(500);
  /// Total time FetchReasoningEfforts() waits for the server.
  base::TimeDelta reasoning_efforts_timeout = base::Seconds(3);

  /// Borrowed, optional; must outlive the client.
  raw_ptr<net::URLRequestContext> url_request_context = nullptr;
};

/// Joins the base URL and "/chat/completions".
base::expected<GURL, ChatError> ResolveChatCompletionsUrl(std::string_view base_url);
/// Checks everything that can be checked without sending a request.
std::optional<ChatError> ValidateClientConfig(const ClientConfig& config);
/// Returns the value of environment variable |name|, or an empty string.
std::string ApiKeyFromEnvironment(const std::string& name);

class RequestHandle {
 public:
  virtual ~RequestHandle() = default;
  /// Requests cancellation. The completion callback later reports kCancelled (with
  /// any partial output) unless the request had already finished. Safe to call from
  /// the delta callback, more than once, and after the request ended.
  virtual void Cancel() = 0;
};

using CompletionCallback = base::OnceCallback<void(CompletionResult)>;
using DeltaCallback = base::RepeatingCallback<void(ChatCompletionDelta)>;
using ReasoningEffortsCallback = base::OnceCallback<void(std::optional<ReasoningEfforts>)>;

class ChatCompletionClient {
 public:
  explicit ChatCompletionClient(ClientConfig config);
  ChatCompletionClient(const ChatCompletionClient&) = delete;
  ChatCompletionClient& operator=(const ChatCompletionClient&) = delete;
  ~ChatCompletionClient();

  /// |request.stream| is forced to false.
  std::unique_ptr<RequestHandle> CreateCompletion(ChatCompletionRequest request,
                                                  CompletionCallback on_complete);
  /// |request.stream| is forced to true. |on_delta| may be null.
  std::unique_ptr<RequestHandle> StreamCompletion(ChatCompletionRequest request,
                                                  DeltaCallback on_delta,
                                                  CompletionCallback on_complete);

  /// Asks the server which values of `reasoning_effort` it takes for |model|, with the
  /// credentials and headers of a chat request and for at most
  /// ClientConfig::reasoning_efforts_timeout. The answer is nullopt after a timeout, an
  /// error, a redirect, a body over 1 MB, or a reply that does not tell. |done| runs once,
  /// from a later task, or from the destructor, and then must not use the client. Does not
  /// count in active_requests().
  void FetchReasoningEfforts(std::string model, ReasoningEffortsCallback done);

  /// Requests that started and have not reached a terminal state yet.
  size_t active_requests() const { return calls_.size(); }

  class Call;  ///< implementation detail
  class EffortsCall;  ///< implementation detail

 private:
  friend class Call;
  friend class EffortsCall;

  std::unique_ptr<RequestHandle> Begin(ChatCompletionRequest request, bool stream,
                                       DeltaCallback on_delta,
                                       CompletionCallback on_complete);
  void Finished(Call* call, CompletionCallback callback, CompletionResult result);
  void Enqueue(CompletionCallback callback, CompletionResult result);
  void EnqueueClosure(base::OnceClosure closure);
  void EffortsFinished(EffortsCall* call, ReasoningEffortsCallback done,
                       std::optional<ReasoningEfforts> result);
  void DrainReady();

  SEQUENCE_CHECKER(sequence_checker_);
  ClientConfig config_;
  std::optional<ChatError> config_error_;
  GURL endpoint_;
  std::unique_ptr<HttpClient> http_client_;
  uint64_t next_call_id_ = 1;
  std::map<uint64_t, std::unique_ptr<Call>> calls_;
  std::vector<std::unique_ptr<Call>> retired_;
  std::map<uint64_t, std::unique_ptr<EffortsCall>> efforts_calls_;
  std::vector<std::unique_ptr<EffortsCall>> retired_efforts_;
  std::deque<base::OnceClosure> ready_;
  base::WeakPtrFactory<ChatCompletionClient> weak_factory_{this};
};

}  // namespace miniswe::openai

#endif  // MINISWE_MODEL_OPENAI_CHAT_COMPLETION_CLIENT_H_
