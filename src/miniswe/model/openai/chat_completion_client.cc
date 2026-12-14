// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/model/openai/chat_completion_client.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/environment.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/strings/string_util.h"
#include "base/strings/strcat.h"
#include "base/task/sequenced_task_runner.h"
#include "base/timer/timer.h"
#include "miniswe/model/openai/chat_completion_decoder.h"
#include "miniswe/model/openai/chat_completion_encoder.h"
#include "miniswe/model/openai/stream_accumulator.h"
#include "miniswe/transport/sse_decoder.h"
#include "net/base/net_errors.h"
#include "net/base/url_util.h"
#include "net/http/http_util.h"

namespace miniswe::openai {

const char* ErrorCategoryToString(ErrorCategory category) {
  switch (category) {
    case ErrorCategory::kInvalidConfig: return "invalid_config";
    case ErrorCategory::kInvalidRequest: return "invalid_request";
    case ErrorCategory::kNetwork: return "network";
    case ErrorCategory::kDns: return "dns";
    case ErrorCategory::kTls: return "tls";
    case ErrorCategory::kHttp: return "http";
    case ErrorCategory::kAuthentication: return "authentication";
    case ErrorCategory::kRateLimited: return "rate_limited";
    case ErrorCategory::kProviderApi: return "provider_api";
    case ErrorCategory::kJsonParse: return "json_parse";
    case ErrorCategory::kSseParse: return "sse_parse";
    case ErrorCategory::kIncomplete: return "incomplete";
    case ErrorCategory::kResponseTooLarge: return "response_too_large";
    case ErrorCategory::kTimeout: return "timeout";
    case ErrorCategory::kCancelled: return "cancelled";
    case ErrorCategory::kTooManyRequests: return "too_many_requests";
    case ErrorCategory::kRedirectBlocked: return "redirect_blocked";
  }
  return "unknown";
}

namespace {

ChatError MakeError(ErrorCategory category, std::string message) {
  ChatError error;
  error.category = category;
  error.message = std::move(message);
  return error;
}

bool IsReservedHeader(const std::string& name) {
  for (const char* reserved : {"authorization", "content-type", "content-length",
                               "host", "transfer-encoding", "connection"}) {
    if (base::EqualsCaseInsensitiveASCII(name, reserved)) return true;
  }
  return false;
}

ErrorCategory ClassifyNetError(int error) {
  switch (error) {
    case net::ERR_NAME_NOT_RESOLVED:
    case net::ERR_NAME_RESOLUTION_FAILED:
    case net::ERR_DNS_TIMED_OUT:
    case net::ERR_DNS_MALFORMED_RESPONSE:
    case net::ERR_DNS_SERVER_FAILURE:
      return ErrorCategory::kDns;
    case net::ERR_SSL_PROTOCOL_ERROR:
    case net::ERR_SSL_VERSION_OR_CIPHER_MISMATCH:
    case net::ERR_SSL_CLIENT_AUTH_CERT_NEEDED:
    case net::ERR_BAD_SSL_CLIENT_AUTH_CERT:
      return ErrorCategory::kTls;
    default:
      return net::IsCertificateError(error) ? ErrorCategory::kTls
                                            : ErrorCategory::kNetwork;
  }
}

std::optional<base::TimeDelta> ParseRetryAfter(const std::string& value) {
  if (value.empty()) return std::nullopt;
  int64_t seconds = 0;
  for (char c : value) {
    if (c < '0' || c > '9' || seconds > 31536000) return std::nullopt;
    seconds = seconds * 10 + (c - '0');
  }
  return base::Seconds(seconds);
}

}  // namespace

std::string ApiKeyFromEnvironment(const std::string& name) {
  std::unique_ptr<base::Environment> env = base::Environment::Create();
  return env->GetVar(name).value_or(std::string());
}

base::expected<GURL, ChatError> ResolveChatCompletionsUrl(std::string_view base_url) {
  GURL url{std::string(base_url)};
  if (!url.is_valid() || !url.SchemeIsHTTPOrHTTPS() || url.host().empty()) {
    return base::unexpected(MakeError(
        ErrorCategory::kInvalidConfig, "base_url must be a valid http(s) URL"));
  }
  if (url.has_username() || url.has_password()) {
    return base::unexpected(MakeError(ErrorCategory::kInvalidConfig,
                                      "base_url must not contain credentials"));
  }
  if (url.has_ref()) {
    return base::unexpected(MakeError(ErrorCategory::kInvalidConfig,
                                      "base_url must not contain a fragment"));
  }
  std::string path(url.path());
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  if (path == "/") path.clear();
  constexpr std::string_view kSuffix = "/chat/completions";
  if (!base::EndsWith(path, kSuffix)) path += kSuffix;
  GURL::Replacements replacements;
  replacements.SetPathStr(path);
  return url.ReplaceComponents(replacements);
}

std::optional<ChatError> ValidateClientConfig(const ClientConfig& config) {
  auto url = ResolveChatCompletionsUrl(config.base_url);
  if (!url.has_value()) return url.error();
  if (config.api_key.empty() && !config.allow_unauthenticated) {
    return MakeError(ErrorCategory::kInvalidConfig,
                     "no API key configured (set allow_unauthenticated for "
                     "endpoints that need none)");
  }
  if (!config.api_key.empty() &&
      config.api_key.find_first_of("\r\n") != std::string::npos) {
    return MakeError(ErrorCategory::kInvalidConfig,
                     "API key contains a line break");
  }
  if (!config.api_key.empty() && !url->SchemeIs("https") &&
      !net::IsLocalhost(*url) && !config.allow_insecure_http_credentials) {
    return MakeError(ErrorCategory::kInvalidConfig,
                     "refusing to send an API key over plain http to a "
                     "non-local host");
  }
  for (const auto& [name, value] : config.extra_headers) {
    if (!net::HttpUtil::IsValidHeaderName(name) ||
        !net::HttpUtil::IsValidHeaderValue(value)) {
      return MakeError(ErrorCategory::kInvalidConfig,
                       "invalid extra header \"" + name + "\"");
    }
    if (IsReservedHeader(name)) {
      return MakeError(ErrorCategory::kInvalidConfig,
                       "header \"" + name + "\" is managed by the client");
    }
  }
  if (config.max_concurrent_requests == 0 || config.max_request_bytes == 0 ||
      config.max_response_bytes == 0 || config.max_sse_line_bytes == 0 ||
      config.max_sse_event_bytes == 0 || config.max_stream_content_bytes == 0 ||
      config.max_tool_arguments_bytes == 0) {
    return MakeError(ErrorCategory::kInvalidConfig, "limits must be positive");
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------

class ChatCompletionClient::Call {
 public:
  Call(ChatCompletionClient* client, uint64_t id, bool stream, DeltaCallback on_delta,
       CompletionCallback on_complete)
      : client_(client),
        id_(id),
        stream_(stream),
        on_delta_(std::move(on_delta)),
        on_complete_(std::move(on_complete)),
        decoder_(MakeSseLimits(client->config_)),
        accumulator_(MakeAccumulatorLimits(client->config_)) {}

  base::WeakPtr<Call> GetWeakPtr() { return weak_factory_.GetWeakPtr(); }
  uint64_t id() const { return id_; }

  void Start(std::string body) {
    const ClientConfig& config = client_->config_;
    HttpRequest request;
    request.method = "POST";
    request.url = client_->endpoint_;
    request.body = std::move(body);
    request.headers.emplace_back("Content-Type", "application/json");
    request.headers.emplace_back(
        "Accept", stream_ ? "text/event-stream, application/json"
                          : "application/json");
    request.headers.emplace_back("User-Agent", config.user_agent);
    if (!config.api_key.empty()) {
      request.headers.emplace_back("Authorization", "Bearer " + config.api_key);
    }
    for (const auto& header : config.extra_headers) {
      request.headers.push_back(header);
    }
    request.header_timeout = config.header_timeout;
    request.idle_timeout = stream_ ? config.idle_timeout : base::TimeDelta();
    request.total_timeout = config.request_timeout;
    request.max_response_bytes = config.max_response_bytes;

    HttpCallbacks callbacks;
    callbacks.on_head =
        base::BindOnce(&Call::OnHead, base::Unretained(this));
    callbacks.on_data = base::BindRepeating(&Call::OnData, base::Unretained(this));
    callbacks.on_complete =
        base::BindOnce(&Call::OnTransportComplete, base::Unretained(this));
    transport_ = client_->http_client_->Start(std::move(request),
                                              std::move(callbacks));
  }

  /// RequestHandle::Cancel().
  void UserCancel() {
    if (finished_) return;
    cancel_requested_ = true;
    if (transport_) transport_->Cancel();
  }

 private:
  enum class Mode { kUndecided, kBuffer, kSse, kErrorBody };

  static SseDecoder::Limits MakeSseLimits(const ClientConfig& config) {
    SseDecoder::Limits limits;
    limits.max_line_bytes = config.max_sse_line_bytes;
    limits.max_event_bytes = config.max_sse_event_bytes;
    limits.max_buffered_bytes = config.max_sse_event_bytes * 2;
    return limits;
  }
  static StreamAccumulator::Limits MakeAccumulatorLimits(const ClientConfig& config) {
    StreamAccumulator::Limits limits;
    limits.max_content_bytes = config.max_stream_content_bytes;
    limits.max_tool_arguments_bytes = config.max_tool_arguments_bytes;
    return limits;
  }

  void OnHead(const HttpResponseHead& head) {
    status_ = head.status;
    request_id_ = head.GetHeader("x-request-id");
    if (request_id_.empty()) request_id_ = head.GetHeader("request-id");
    retry_after_ = ParseRetryAfter(head.GetHeader("retry-after"));
    if (head.status < 200 || head.status >= 300) {
      mode_ = Mode::kErrorBody;
    } else if (stream_ && base::ToLowerASCII(head.GetHeader("content-type"))
                                   .find("text/event-stream") != std::string::npos) {
      mode_ = Mode::kSse;
    } else {
      // Non-streaming request, or a server that ignored "stream": buffer the body.
      mode_ = Mode::kBuffer;
    }
  }

  void OnData(base::span<const uint8_t> bytes) {
    if (finished_ || failure_) return;
    switch (mode_) {
      case Mode::kErrorBody: {
        const size_t room = client_->config_.max_error_body_bytes > body_.size()
                                ? client_->config_.max_error_body_bytes - body_.size()
                                : 0;
        body_.append(reinterpret_cast<const char*>(bytes.data()),
                     std::min(room, bytes.size()));
        break;
      }
      case Mode::kBuffer:
        body_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        break;
      case Mode::kSse:
        FeedSse(bytes);
        break;
      case Mode::kUndecided:
        break;
    }
  }

  void FeedSse(base::span<const uint8_t> bytes) {
    if (done_seen_) return;  // ignore anything after [DONE]
    SseDecoder::Error sse_error = decoder_.Feed(bytes);
    ProcessEvents();
    if (failure_ || done_seen_) return;
    if (sse_error != SseDecoder::Error::kNone) {
      ChatError error = MakeError(
          sse_error == SseDecoder::Error::kLineTooLong ||
                  sse_error == SseDecoder::Error::kEventTooLarge ||
                  sse_error == SseDecoder::Error::kBufferFull
              ? ErrorCategory::kResponseTooLarge
              : ErrorCategory::kSseParse,
          "server-sent event exceeds the configured size limit");
      error.incomplete = true;
      Fail(std::move(error));
    }
  }

  void ProcessEvents() {
    for (SseEvent& event : decoder_.TakeEvents()) {
      if (finished_ || failure_ || cancel_requested_) return;
      std::string_view data = base::TrimWhitespaceASCII(event.data, base::TRIM_ALL);
      if (data == "[DONE]") {
        done_seen_ = true;
        grace_timer_.Start(
            FROM_HERE, client_->config_.done_grace_period,
            base::BindOnce(&Call::OnGraceExpired, base::Unretained(this)));
        return;
      }
      if (data.empty()) continue;
      auto chunk = DecodeChunk(data);
      if (!chunk.has_value()) {
        chunk.error().incomplete = true;
        Fail(std::move(chunk.error()));
        return;
      }
      auto deltas = accumulator_.AddChunk(std::move(*chunk));
      if (!deltas.has_value()) {
        Fail(std::move(deltas.error()));
        return;
      }
      for (ChatCompletionDelta& delta : *deltas) {
        if (!first_content_time_ &&
            (!delta.content.empty())) {
          first_content_time_ = base::TimeTicks::Now();
        }
        if (on_delta_) on_delta_.Run(std::move(delta));
        // The consumer may have cancelled from inside the callback.
        if (finished_ || failure_ || cancel_requested_) return;
      }
    }
  }

  void OnGraceExpired() {
    if (transport_) transport_->Cancel();
  }

  /// Records the reason, then stops the transport; the completion arrives through
  /// OnTransportComplete.
  void Fail(ChatError error) {
    if (failure_ || finished_) return;
    failure_ = std::move(error);
    if (transport_) transport_->Cancel();
  }

  void OnTransportComplete(HttpResult result) {
    grace_timer_.Stop();
    CompletionResult out;
    if (cancel_requested_) {
      out.error = MakeError(ErrorCategory::kCancelled, "request cancelled");
      out.error->incomplete = true;
    } else if (failure_) {
      out.error = std::move(failure_);
    } else if (done_seen_) {
      // The response was complete when [DONE] arrived; how the connection ended
      // afterwards does not matter.
    } else if (result.failure == HttpFailure::kNone) {
      // Handled below by mode.
    } else {
      out.error = ClassifyTransportFailure(result);
    }

    if (!out.error) FinishNormally(result, out);
    if (out.error) {
      out.error->http_status = status_ ? std::optional<int>(status_) : out.error->http_status;
      if (out.error->request_id.empty()) out.error->request_id = request_id_;
      if (!out.error->retry_after) out.error->retry_after = retry_after_;
    }
    if (out.error && mode_ == Mode::kSse && accumulator_.has_output()) {
      out.completion = accumulator_.Snapshot();
      out.partial = true;
    }
    Complete(std::move(out), result);
  }

  ChatError ClassifyTransportFailure(const HttpResult& result) {
    switch (result.failure) {
      case HttpFailure::kHeaderTimeout:
      case HttpFailure::kIdleTimeout:
      case HttpFailure::kTotalTimeout: {
        ChatError error = MakeError(ErrorCategory::kTimeout, "request timed out");
        error.timeout_kind = result.failure == HttpFailure::kHeaderTimeout ? "headers"
                             : result.failure == HttpFailure::kIdleTimeout ? "idle"
                                                                           : "request";
        error.message = "request timed out waiting for " +
                        std::string(error.timeout_kind == "headers"
                                        ? "response headers"
                                        : error.timeout_kind == "idle"
                                              ? "more response data"
                                              : "completion");
        error.incomplete = result.headers_received;
        return error;
      }
      case HttpFailure::kCancelled:
        return MakeError(ErrorCategory::kCancelled, "request cancelled");
      case HttpFailure::kResponseTooLarge: {
        ChatError error = MakeError(ErrorCategory::kResponseTooLarge,
                                    "response exceeds the configured size limit");
        error.incomplete = true;
        return error;
      }
      case HttpFailure::kRedirectBlocked: {
        ChatError error = MakeError(
            ErrorCategory::kRedirectBlocked,
            "server redirected to " + result.redirect_location +
                "; redirects are not followed");
        return error;
      }
      case HttpFailure::kNetError:
      case HttpFailure::kNone: {
        ErrorCategory category = ClassifyNetError(result.net_error);
        // Connection loss after the response started is a truncated response.
        if (result.headers_received && category == ErrorCategory::kNetwork) {
          category = ErrorCategory::kIncomplete;
        }
        ChatError error = MakeError(
            category, std::string(category == ErrorCategory::kIncomplete
                                      ? "response ended prematurely: "
                                      : "network error: ") +
                          net::ErrorToShortString(result.net_error));
        error.net_error = result.net_error;
        error.incomplete = result.headers_received;
        return error;
      }
    }
    return MakeError(ErrorCategory::kNetwork, "unknown transport failure");
  }

  /// The transport finished cleanly (or [DONE] was seen): interpret the response.
  void FinishNormally(const HttpResult& result, CompletionResult& out) {
    if (mode_ == Mode::kErrorBody) {
      out.error = HttpStatusError();
      return;
    }
    if (mode_ == Mode::kSse) {
      decoder_.Finish();
      if (!done_seen_) {
        // Drain events the final Feed() completed.
        ProcessEvents();
        if (failure_) {
          out.error = std::move(failure_);
          return;
        }
      }
      if (done_seen_ || accumulator_.all_choices_finished()) {
        out.completion = accumulator_.Snapshot();
        return;
      }
      ChatError error = MakeError(
          decoder_.has_incomplete_event() ? ErrorCategory::kSseParse
                                          : ErrorCategory::kIncomplete,
          decoder_.has_incomplete_event()
              ? "stream ended inside an event"
              : "stream ended before the response was complete");
      error.incomplete = true;
      out.error = std::move(error);
      return;
    }
    // Buffered body (non-streaming).
    auto decoded = DecodeCompletion(body_);
    if (!decoded.has_value()) {
      out.error = std::move(decoded.error());
      return;
    }
    if (stream_ && on_delta_) EmitFallbackDeltas(*decoded);
    out.completion = std::move(*decoded);
  }

  /// A server that ignored "stream": true and sent one JSON document: present it as a
  /// single set of deltas so streaming consumers still see the content.
  void EmitFallbackDeltas(const ChatCompletion& completion) {
    for (const Choice& choice : completion.choices) {
      ChatCompletionDelta delta;
      delta.choice_index = choice.index;
      delta.role = choice.message.role;
      delta.content = choice.message.Text();
      delta.reasoning_content = choice.message.reasoning_content.value_or("");
      for (size_t i = 0; i < choice.message.tool_calls.size(); ++i) {
        const ToolCall& call = choice.message.tool_calls[i];
        delta.tool_calls.push_back({static_cast<int>(i), call.id, call.name,
                                    call.arguments});
      }
      delta.finish_reason = choice.finish_reason;
      delta.finish_reason_raw = choice.finish_reason_raw;
      delta.completion_id = completion.id;
      delta.model = completion.model;
      if (!delta.content.empty() && !first_content_time_) {
        first_content_time_ = base::TimeTicks::Now();
      }
      on_delta_.Run(std::move(delta));
    }
  }

  ChatError HttpStatusError() {
    ErrorCategory category = ErrorCategory::kHttp;
    if (status_ == 401 || status_ == 403) category = ErrorCategory::kAuthentication;
    if (status_ == 429) category = ErrorCategory::kRateLimited;
    ChatError error = MakeError(category, "HTTP " + std::to_string(status_));
    FillProviderErrorFromBody(body_, error);
    if (!error.provider_message.empty()) {
      error.message += ": " + error.provider_message;
    }
    error.http_status = status_;
    return error;
  }

  void Complete(CompletionResult out, const HttpResult& result) {
    if (finished_) return;
    finished_ = true;
    RequestMetrics& m = out.metrics;
    m.total_duration = result.end_time - result.start_time;
    if (result.headers_time) m.time_to_headers = *result.headers_time - result.start_time;
    if (result.first_byte_time) {
      m.time_to_first_byte = *result.first_byte_time - result.start_time;
    }
    if (first_content_time_) {
      m.time_to_first_content = *first_content_time_ - result.start_time;
    }
    m.response_bytes = result.body_bytes;
    m.http_status = status_;
    m.net_error = result.net_error;
    m.request_id = request_id_;
    m.success = out.ok();
    if (out.error) m.error_category = out.error->category;
    const ChatCompletion* completion = out.completion ? &*out.completion : nullptr;
    if (completion && completion->usage) {
      m.prompt_tokens = completion->usage->prompt_tokens;
      m.completion_tokens = completion->usage->completion_tokens;
    }
    // Hands the result to the client, which delivers it from a later task. This
    // object is retired and destroyed after that.
    client_->Finished(this, std::move(on_complete_), std::move(out));
  }

  raw_ptr<ChatCompletionClient> client_;
  uint64_t id_;
  bool stream_;
  DeltaCallback on_delta_;
  CompletionCallback on_complete_;
  std::unique_ptr<HttpRequestHandle> transport_;

  Mode mode_ = Mode::kUndecided;
  int status_ = 0;
  std::string request_id_;
  std::optional<base::TimeDelta> retry_after_;
  std::string body_;
  SseDecoder decoder_;
  StreamAccumulator accumulator_;
  bool done_seen_ = false;
  std::optional<ChatError> failure_;
  bool cancel_requested_ = false;
  bool finished_ = false;
  std::optional<base::TimeTicks> first_content_time_;
  base::OneShotTimer grace_timer_;
  base::WeakPtrFactory<Call> weak_factory_{this};
};

// Asks for the reasoning efforts; everything but an answer that tells is nullopt.
class ChatCompletionClient::EffortsCall {
 public:
  EffortsCall(ChatCompletionClient* client, uint64_t id, ReasoningEffortsCallback done)
      : client_(client), id_(id), done_(std::move(done)) {}

  uint64_t id() const { return id_; }

  void Start(const GURL& url) {
    const ClientConfig& config = client_->config_;
    HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.headers.emplace_back("Accept", "application/json");
    request.headers.emplace_back("User-Agent", config.user_agent);
    if (!config.api_key.empty()) {
      request.headers.emplace_back("Authorization", "Bearer " + config.api_key);
    }
    for (const auto& header : config.extra_headers) request.headers.push_back(header);
    request.total_timeout = config.reasoning_efforts_timeout;
    request.max_response_bytes = kMaxBytes;
    HttpCallbacks callbacks;
    callbacks.on_head = base::BindOnce(&EffortsCall::OnHead, base::Unretained(this));
    callbacks.on_data = base::BindRepeating(&EffortsCall::OnData, base::Unretained(this));
    callbacks.on_complete =
        base::BindOnce(&EffortsCall::OnComplete, base::Unretained(this));
    transport_ = client_->http_client_->Start(std::move(request), std::move(callbacks));
  }

 private:
  static constexpr size_t kMaxBytes = 1 << 20;

  void OnHead(const HttpResponseHead& head) { status_ = head.status; }

  void OnData(base::span<const uint8_t> bytes) {
    body_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  }

  void OnComplete(HttpResult result) {
    std::optional<ReasoningEfforts> efforts;
    if (result.failure == HttpFailure::kNone && status_ >= 200 && status_ < 300) {
      std::optional<base::Value> reply = base::JSONReader::Read(body_, base::JSON_PARSE_RFC);
      if (reply && reply->is_dict()) efforts = ParseReasoningEfforts(reply->GetDict());
    }
    client_->EffortsFinished(this, std::move(done_), std::move(efforts));
  }

  raw_ptr<ChatCompletionClient> client_;
  uint64_t id_;
  ReasoningEffortsCallback done_;
  std::unique_ptr<HttpRequestHandle> transport_;
  int status_ = 0;
  std::string body_;
};

namespace {
class CallHandle final : public RequestHandle {
 public:
  explicit CallHandle(base::WeakPtr<ChatCompletionClient::Call> call)
      : call_(std::move(call)) {}
  void Cancel() override {
    if (call_) call_->UserCancel();
  }

 private:
  base::WeakPtr<ChatCompletionClient::Call> call_;
};

class NoopHandle final : public RequestHandle {
 public:
  void Cancel() override {}
};
}  // namespace

ChatCompletionClient::ChatCompletionClient(ClientConfig config)
    : config_(std::move(config)) {
  config_error_ = ValidateClientConfig(config_);
  if (!config_error_) {
    endpoint_ = *ResolveChatCompletionsUrl(config_.base_url);
    if (config_.url_request_context) {
      http_client_ = std::make_unique<HttpClient>(config_.url_request_context);
    } else {
      http_client_ = HttpClient::CreateWithOwnContext();
    }
  }
}

ChatCompletionClient::~ChatCompletionClient() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // Completes every pending request (synchronously, kCancelled) before the
  // transport goes away, then delivers the queued completions.
  http_client_.reset();
  std::deque<base::OnceClosure> ready = std::move(ready_);
  ready_.clear();
  for (base::OnceClosure& closure : ready) std::move(closure).Run();
  calls_.clear();
  retired_.clear();
  efforts_calls_.clear();
  retired_efforts_.clear();
}

std::unique_ptr<RequestHandle> ChatCompletionClient::CreateCompletion(
    ChatCompletionRequest request, CompletionCallback on_complete) {
  return Begin(std::move(request), /*stream=*/false, DeltaCallback(),
               std::move(on_complete));
}

std::unique_ptr<RequestHandle> ChatCompletionClient::StreamCompletion(
    ChatCompletionRequest request, DeltaCallback on_delta,
    CompletionCallback on_complete) {
  return Begin(std::move(request), /*stream=*/true, std::move(on_delta),
               std::move(on_complete));
}

std::unique_ptr<RequestHandle> ChatCompletionClient::Begin(
    ChatCompletionRequest request, bool stream, DeltaCallback on_delta,
    CompletionCallback on_complete) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto reject = [&](ChatError error) {
    CompletionResult result;
    result.metrics.success = false;
    result.metrics.error_category = error.category;
    result.error = std::move(error);
    Enqueue(std::move(on_complete), std::move(result));
    return std::make_unique<NoopHandle>();
  };

  if (config_error_) return reject(*config_error_);
  if (calls_.size() >= config_.max_concurrent_requests) {
    return reject(MakeError(ErrorCategory::kTooManyRequests,
                            "too many concurrent requests"));
  }
  request.stream = stream;
  if (!stream) request.stream_include_usage = false;
  auto body = EncodeRequest(request);
  if (!body.has_value()) return reject(std::move(body.error()));
  if (body->size() > config_.max_request_bytes) {
    return reject(MakeError(ErrorCategory::kInvalidRequest,
                            "request body exceeds max_request_bytes"));
  }

  const uint64_t id = next_call_id_++;
  auto call = std::make_unique<Call>(this, id, stream, std::move(on_delta),
                                     std::move(on_complete));
  Call* raw = call.get();
  auto handle = std::make_unique<CallHandle>(raw->GetWeakPtr());
  calls_[id] = std::move(call);
  raw->Start(std::move(*body));
  return handle;
}

void ChatCompletionClient::FetchReasoningEfforts(std::string model,
                                                 ReasoningEffortsCallback done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (config_error_ || model.empty()) {
    EnqueueClosure(base::BindOnce(std::move(done), std::nullopt));
    return;
  }
  const uint64_t id = next_call_id_++;
  auto call = std::make_unique<EffortsCall>(this, id, std::move(done));
  EffortsCall* raw = call.get();
  efforts_calls_[id] = std::move(call);
  raw->Start(ReasoningEffortsUrl(endpoint_, model));
}

void ChatCompletionClient::EffortsFinished(EffortsCall* call, ReasoningEffortsCallback done,
                                           std::optional<ReasoningEfforts> result) {
  auto it = efforts_calls_.find(call->id());
  if (it != efforts_calls_.end()) {
    retired_efforts_.push_back(std::move(it->second));
    efforts_calls_.erase(it);
  }
  EnqueueClosure(base::BindOnce(std::move(done), std::move(result)));
}

void ChatCompletionClient::Finished(Call* call, CompletionCallback callback,
                                    CompletionResult result) {
  auto it = calls_.find(call->id());
  if (it != calls_.end()) {
    retired_.push_back(std::move(it->second));
    calls_.erase(it);
  }
  Enqueue(std::move(callback), std::move(result));
}

void ChatCompletionClient::Enqueue(CompletionCallback callback,
                                   CompletionResult result) {
  EnqueueClosure(base::BindOnce(
      [](CompletionCallback cb, CompletionResult r) {
        if (cb) std::move(cb).Run(std::move(r));
      },
      std::move(callback), std::move(result)));
}

void ChatCompletionClient::EnqueueClosure(base::OnceClosure closure) {
  ready_.push_back(std::move(closure));
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE,
      base::BindOnce(&ChatCompletionClient::DrainReady, weak_factory_.GetWeakPtr()));
}

void ChatCompletionClient::DrainReady() {
  base::WeakPtr<ChatCompletionClient> weak = weak_factory_.GetWeakPtr();
  while (weak && !ready_.empty()) {
    base::OnceClosure closure = std::move(ready_.front());
    ready_.pop_front();
    std::move(closure).Run();
  }
  if (weak) {
    retired_.clear();
    retired_efforts_.clear();
  }
}

}  // namespace miniswe::openai
