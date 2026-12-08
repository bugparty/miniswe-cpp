// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Minimal asynchronous HTTP transport over Chromium's net::URLRequest. It carries
/// bytes: no JSON, no SSE and no OpenAI knowledge lives here.
///
/// Threading: an HttpClient is bound to the sequence it was created on (the thread
/// running the IO message pump) and must be used and destroyed there. All callbacks
/// run on that sequence.
///
/// Redirects are never followed. A redirect response ends the request with
/// HttpFailure::kRedirectBlocked, so credentials in headers can never reach another
/// origin. TLS certificate verification is Chromium's default and cannot be disabled
/// through this interface. Cookies and HTTP auth caches are not used.

#ifndef MINISWE_TRANSPORT_HTTP_CLIENT_H_
#define MINISWE_TRANSPORT_HTTP_CLIENT_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "net/http/http_response_headers.h"
#include "url/gurl.h"

namespace net {
class URLRequestContext;
}

namespace miniswe {

struct HttpRequest {
  std::string method = "POST";
  GURL url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;

  /// Zero disables a timeout.
  base::TimeDelta header_timeout;  ///< start until the response headers arrive
  base::TimeDelta idle_timeout;    ///< longest gap between body reads, after headers
  base::TimeDelta total_timeout;   ///< start until completion
  /// The request fails with kResponseTooLarge once more body bytes than this
  /// arrive. Zero means unlimited.
  size_t max_response_bytes = 0;
};

struct HttpResponseHead {
  int status = 0;
  scoped_refptr<net::HttpResponseHeaders> headers;
  std::string GetHeader(const std::string& name) const;
};

enum class HttpFailure {
  kNone,
  kNetError,          ///< see HttpResult::net_error
  kHeaderTimeout,
  kIdleTimeout,
  kTotalTimeout,
  kCancelled,         ///< Cancel() or client destruction
  kResponseTooLarge,
  kRedirectBlocked,   ///< see HttpResult::redirect_location
};

struct HttpResult {
  HttpFailure failure = HttpFailure::kNone;
  int net_error = 0;  ///< net::Error; 0 on success
  std::string redirect_location;
  bool headers_received = false;
  int64_t body_bytes = 0;
  base::TimeTicks start_time;
  std::optional<base::TimeTicks> headers_time;
  std::optional<base::TimeTicks> first_byte_time;
  base::TimeTicks end_time;
};

struct HttpCallbacks {
  /// Called once, when response headers arrive (any status code).
  base::OnceCallback<void(const HttpResponseHead&)> on_head;
  /// Called for each piece of the body, in order. The span is only valid during the
  /// call. Not called after the request reached a terminal state.
  base::RepeatingCallback<void(base::span<const uint8_t>)> on_data;
  /// Called exactly once per started request, on a fresh stack (never from inside
  /// Start() or Cancel()), after the last on_data. During ~HttpClient it is called
  /// synchronously with HttpFailure::kCancelled for requests still pending.
  base::OnceCallback<void(HttpResult)> on_complete;
};

class HttpRequestHandle {
 public:
  virtual ~HttpRequestHandle() = default;
  /// Stops the request; on_complete then reports kCancelled (unless the request had
  /// already finished). Safe to call from inside on_head / on_data, repeatedly, and
  /// after the request completed. Destroying the handle does NOT cancel the request.
  virtual void Cancel() = 0;
};

class HttpClient {
 public:
  /// Uses |context|, which must outlive this client. Not owned.
  explicit HttpClient(net::URLRequestContext* context);
  /// Owns a long-lived context configured for direct connections with no HTTP
  /// cache, so requests share connections and TLS sessions.
  static std::unique_ptr<HttpClient> CreateWithOwnContext();

  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;
  ~HttpClient();

  std::unique_ptr<HttpRequestHandle> Start(HttpRequest request,
                                           HttpCallbacks callbacks);

  size_t active_requests() const { return requests_.size(); }

  class Request;  ///< implementation detail

 private:
  friend class Request;

  void Retire(Request* request);
  void Reap();

  SEQUENCE_CHECKER(sequence_checker_);
  std::unique_ptr<net::URLRequestContext> owned_context_;
  raw_ptr<net::URLRequestContext> context_;
  std::vector<std::unique_ptr<Request>> requests_;
  std::vector<std::unique_ptr<Request>> retired_;
  base::WeakPtrFactory<HttpClient> weak_factory_{this};
};

}  // namespace miniswe

#endif  // MINISWE_TRANSPORT_HTTP_CLIENT_H_
