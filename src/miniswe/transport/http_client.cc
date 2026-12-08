// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/transport/http_client.h"

#include <algorithm>
#include <utility>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/task/sequenced_task_runner.h"
#include "base/timer/timer.h"
#include "net/base/elements_upload_data_stream.h"
#include "net/base/io_buffer.h"
#include "net/base/load_flags.h"
#include "net/base/net_errors.h"
#include "net/base/network_handle.h"
#include "net/base/request_priority.h"
#include "net/base/upload_bytes_element_reader.h"
#include "net/cookies/cookie_store.h"
#include "net/http/http_request_headers.h"
#include "net/log/net_log.h"
#include "net/proxy_resolution/configured_proxy_resolution_service.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "net/url_request/redirect_info.h"
#include "net/url_request/url_request.h"
#include "net/url_request/url_request_context.h"
#include "net/url_request/url_request_context_builder.h"
#include "url/origin.h"

namespace miniswe {

namespace {
constexpr int kReadBufferSize = 16 * 1024;
}  // namespace

std::string HttpResponseHead::GetHeader(const std::string& name) const {
  if (!headers) return std::string();
  std::optional<std::string_view> value = headers->EnumerateHeader(nullptr, name);
  return value ? std::string(*value) : std::string();
}

/// One in-flight request. Owned by HttpClient (|requests_| until terminal, then
/// |retired_| until the next turn of the message loop).
class HttpClient::Request final : public net::URLRequest::Delegate {
 public:
  Request(HttpClient* client, net::URLRequestContext* context, HttpRequest request,
          HttpCallbacks callbacks)
      : client_(client),
        context_(context),
        request_(std::move(request)),
        callbacks_(std::move(callbacks)),
        buffer_(base::MakeRefCounted<net::IOBufferWithSize>(kReadBufferSize)) {}

  ~Request() override = default;

  base::WeakPtr<Request> GetWeakPtr() { return weak_factory_.GetWeakPtr(); }

  void Start() {
    result_.start_time = base::TimeTicks::Now();
    url_request_ = context_->CreateRequest(
        request_.url, net::DEFAULT_PRIORITY, this,
        net::DefineNetworkTrafficAnnotation("miniswe_http_client",
                                            "Chat completion HTTP request"),
        net::handles::kInvalidNetworkHandle);
    url_request_->set_method(request_.method);
    // No HTTP cache; never store cookies.
    url_request_->SetLoadFlags(net::LOAD_DISABLE_CACHE | net::LOAD_BYPASS_CACHE |
                               net::LOAD_DO_NOT_SAVE_COOKIES);
    for (const auto& [name, value] : request_.headers) {
      url_request_->SetExtraRequestHeaderByName(name, value, /*overwrite=*/true);
    }
    if (!request_.body.empty()) {
      std::vector<char> bytes(request_.body.begin(), request_.body.end());
      url_request_->set_upload(net::ElementsUploadDataStream::CreateWithReader(
          std::make_unique<net::UploadOwnedBytesElementReader>(&bytes)));
    }
    StartTimer(header_timer_, request_.header_timeout, HttpFailure::kHeaderTimeout);
    StartTimer(total_timer_, request_.total_timeout, HttpFailure::kTotalTimeout);
    url_request_->Start();
  }

  void Cancel() { Finish(HttpFailure::kCancelled, net::ERR_ABORTED); }

  /// Called from ~HttpClient: complete synchronously, never post.
  void Shutdown() {
    client_ = nullptr;
    Finish(HttpFailure::kCancelled, net::ERR_ABORTED, /*post=*/false);
    DeliverNow();
  }

  // net::URLRequest::Delegate:
  void OnReceivedRedirect(net::URLRequest* request,
                          const net::RedirectInfo& info,
                          bool* defer_redirect) override {
    // Never follow: credentials stay with the origin they were configured for.
    *defer_redirect = true;
    result_.redirect_location = url::Origin::Create(info.new_url).Serialize();
    Finish(HttpFailure::kRedirectBlocked, net::ERR_ABORTED);
  }

  /// The default implementation only cancels, which would be reported as ERR_ABORTED (and
  /// retried as a network error). Keep the certificate error; never continue past it.
  void OnSSLCertificateError(net::URLRequest* request,
                             int net_error,
                             const net::SSLInfo& ssl_info,
                             bool fatal) override {
    Finish(HttpFailure::kNetError, net_error);
  }

  void OnResponseStarted(net::URLRequest* request, int net_error) override {
    if (terminal_) return;
    if (net_error != net::OK) {
      Finish(HttpFailure::kNetError, net_error);
      return;
    }
    header_timer_.Stop();
    result_.headers_received = true;
    result_.headers_time = base::TimeTicks::Now();
    HttpResponseHead head;
    head.status = request->GetResponseCode();
    head.headers = request->response_headers();
    StartTimer(idle_timer_, request_.idle_timeout, HttpFailure::kIdleTimeout);
    if (callbacks_.on_head) std::move(callbacks_.on_head).Run(head);
    if (terminal_) return;
    ReadLoop();
  }

  void OnReadCompleted(net::URLRequest* request, int bytes_read) override {
    if (terminal_) return;
    if (HandleRead(bytes_read)) ReadLoop();
  }

 private:
  void StartTimer(base::OneShotTimer& timer, base::TimeDelta delay,
                  HttpFailure failure) {
    if (delay.is_zero() || delay.is_negative()) return;
    timer.Start(FROM_HERE, delay,
                base::BindOnce(&Request::OnTimeout, base::Unretained(this), failure));
  }

  void OnTimeout(HttpFailure failure) { Finish(failure, net::ERR_TIMED_OUT); }

  void ReadLoop() {
    while (!terminal_) {
      int count = url_request_->Read(buffer_.get(), kReadBufferSize);
      if (count == net::ERR_IO_PENDING) return;
      if (!HandleRead(count)) return;
    }
  }

  /// Returns true if reading should continue.
  bool HandleRead(int count) {
    if (count < 0) {
      Finish(HttpFailure::kNetError, count);
      return false;
    }
    if (count == 0) {
      Finish(HttpFailure::kNone, net::OK);
      return false;
    }
    if (!result_.first_byte_time) result_.first_byte_time = base::TimeTicks::Now();
    result_.body_bytes += count;
    if (request_.max_response_bytes != 0 &&
        static_cast<size_t>(result_.body_bytes) > request_.max_response_bytes) {
      Finish(HttpFailure::kResponseTooLarge, net::ERR_FILE_TOO_BIG);
      return false;
    }
    if (idle_timer_.IsRunning()) idle_timer_.Reset();
    if (callbacks_.on_data) {
      callbacks_.on_data.Run(base::as_bytes(base::span<const char>(
                                 buffer_->data(), static_cast<size_t>(count))));
    }
    return !terminal_;
  }

  /// Marks the request terminal. The URLRequest is cancelled here but destroyed only
  /// when the completion is delivered, because this can run inside one of its own
  /// delegate callbacks.
  void Finish(HttpFailure failure, int net_error, bool post = true) {
    if (terminal_) return;
    terminal_ = true;
    result_.failure = failure;
    result_.net_error = net_error == net::OK ? 0 : net_error;
    result_.end_time = base::TimeTicks::Now();
    header_timer_.Stop();
    idle_timer_.Stop();
    total_timer_.Stop();
    if (failure != HttpFailure::kNone && url_request_) url_request_->Cancel();
    if (post) {
      base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
          FROM_HERE, base::BindOnce(&Request::DeliverNow, GetWeakPtr()));
    }
  }

  void DeliverNow() {
    if (delivered_) return;
    delivered_ = true;
    url_request_.reset();
    base::OnceCallback<void(HttpResult)> on_complete =
        std::move(callbacks_.on_complete);
    HttpResult result = std::move(result_);
    callbacks_ = HttpCallbacks();
    HttpClient* client = client_;
    // |this| may be destroyed by Retire()'s owner later or by the callback below;
    // nothing touches members after this point.
    if (client) client->Retire(this);
    if (on_complete) std::move(on_complete).Run(std::move(result));
  }

  raw_ptr<HttpClient> client_;
  raw_ptr<net::URLRequestContext> context_;
  HttpRequest request_;
  HttpCallbacks callbacks_;
  scoped_refptr<net::IOBufferWithSize> buffer_;
  std::unique_ptr<net::URLRequest> url_request_;
  HttpResult result_;
  base::OneShotTimer header_timer_;
  base::OneShotTimer idle_timer_;
  base::OneShotTimer total_timer_;
  bool terminal_ = false;
  bool delivered_ = false;
  base::WeakPtrFactory<Request> weak_factory_{this};
};

namespace {
class Handle final : public HttpRequestHandle {
 public:
  explicit Handle(base::WeakPtr<HttpClient::Request> request)
      : request_(std::move(request)) {}
  void Cancel() override {
    if (request_) request_->Cancel();
  }

 private:
  base::WeakPtr<HttpClient::Request> request_;
};
}  // namespace

HttpClient::HttpClient(net::URLRequestContext* context) : context_(context) {
  CHECK(context_);
}

/// static
std::unique_ptr<HttpClient> HttpClient::CreateWithOwnContext() {
  net::URLRequestContextBuilder builder;
  builder.set_net_log(net::NetLog::Get());
  builder.set_proxy_resolution_service(
      net::ConfiguredProxyResolutionService::CreateDirect());
  builder.DisableHttpCache();
  builder.SetCookieStore(nullptr);  // no cookies at all
  std::unique_ptr<net::URLRequestContext> context = builder.Build();
  auto client = std::make_unique<HttpClient>(context.get());
  client->owned_context_ = std::move(context);
  return client;
}

HttpClient::~HttpClient() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // Complete everything still pending before the URLRequestContext goes away.
  std::vector<std::unique_ptr<Request>> pending = std::move(requests_);
  requests_.clear();
  for (auto& request : pending) request->Shutdown();
  retired_.clear();
  pending.clear();
  // Requests must be gone before an owned context is destroyed (member order
  // handles the rest).
}

std::unique_ptr<HttpRequestHandle> HttpClient::Start(HttpRequest request,
                                                      HttpCallbacks callbacks) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  auto owned = std::make_unique<Request>(this, context_, std::move(request),
                                         std::move(callbacks));
  Request* raw = owned.get();
  auto handle = std::make_unique<Handle>(raw->GetWeakPtr());
  requests_.push_back(std::move(owned));
  raw->Start();
  return handle;
}

void HttpClient::Retire(Request* request) {
  auto it = std::find_if(requests_.begin(), requests_.end(),
                         [request](const auto& r) { return r.get() == request; });
  if (it == requests_.end()) return;
  retired_.push_back(std::move(*it));
  requests_.erase(it);
  base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&HttpClient::Reap, weak_factory_.GetWeakPtr()));
}

void HttpClient::Reap() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  retired_.clear();
}

}  // namespace miniswe
