// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// An in-process HTTP/1.1 server (net::HttpServer) with explicit control over when
/// response bytes are sent, so integration tests are deterministic and need no sleeps.

#ifndef MINISWE_TESTS_INTEGRATION_MOCK_SERVER_H_
#define MINISWE_TESTS_INTEGRATION_MOCK_SERVER_H_

#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/check.h"
#include "net/base/ip_address.h"
#include "net/base/ip_endpoint.h"
#include "net/base/net_errors.h"
#include "net/log/net_log_source.h"
#include "net/server/http_server.h"
#include "net/server/http_server_request_info.h"
#include "net/socket/tcp_server_socket.h"
#include "net/traffic_annotation/network_traffic_annotation.h"

namespace miniswe::testing {

class MockServer final : public net::HttpServer::Delegate {
 public:
  struct Request {
    int connection = 0;
    std::string method;
    std::string path;
    std::string body;
    std::map<std::string, std::string> headers;  ///< lower-case names
  };
  using Handler = std::function<void(const Request&)>;

  MockServer() {
    auto socket = std::make_unique<net::TCPServerSocket>(nullptr, net::NetLogSource());
    CHECK_EQ(socket->Listen(net::IPEndPoint(net::IPAddress::IPv4Localhost(), 0), 16,
                            std::nullopt),
             net::OK);
    net::IPEndPoint endpoint;
    CHECK_EQ(socket->GetLocalAddress(&endpoint), net::OK);
    port_ = endpoint.port();
    server_ = std::make_unique<net::HttpServer>(std::move(socket), this);
  }

  /// e.g. http://127.0.0.1:PORT
  std::string origin() const { return "http://127.0.0.1:" + std::to_string(port_); }
  std::string base_url() const { return origin() + "/v1"; }
  int port() const { return port_; }

  void set_handler(Handler handler) { handler_ = std::move(handler); }
  const std::vector<Request>& requests() const { return requests_; }
  int connections_accepted() const { return connections_; }
  int connections_closed() const { return closed_; }
  bool IsOpen(int connection) const { return open_.contains(connection); }

  void SendJson(int connection, int status, const std::string& body,
                const std::string& extra_headers = "") {
    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + Reason(status) +
                       "\r\nContent-Type: application/json\r\nContent-Length: " +
                       std::to_string(body.size()) + "\r\n" + extra_headers + "\r\n";
    Raw(connection, head + body);
  }
  void Redirect(int connection, const std::string& location) {
    Raw(connection, "HTTP/1.1 302 Found\r\nLocation: " + location +
                        "\r\nContent-Length: 0\r\n\r\n");
  }
  void StartSse(int connection, const std::string& extra_headers = "") {
    Raw(connection,
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: "
        "no-cache\r\nTransfer-Encoding: chunked\r\n" +
            extra_headers + "\r\n");
  }
  void SendChunk(int connection, const std::string& data) {
    char size[32];
    std::snprintf(size, sizeof(size), "%zx\r\n", data.size());
    Raw(connection, std::string(size) + data + "\r\n");
  }
  void EndChunks(int connection) { Raw(connection, "0\r\n\r\n"); }
  void Raw(int connection, const std::string& data) {
    if (IsOpen(connection)) {
      server_->SendRaw(connection, data,
                       net::DefineNetworkTrafficAnnotation("miniswe_mock", ""));
    }
  }
  void Close(int connection) {
    if (IsOpen(connection)) server_->Close(connection);
  }

  // net::HttpServer::Delegate:
  void OnConnect(int connection_id) override {
    ++connections_;
    open_.insert(connection_id);
  }
  void OnHttpRequest(int connection_id,
                     const net::HttpServerRequestInfo& info) override {
    Request request;
    request.connection = connection_id;
    request.method = info.method;
    request.path = info.path;
    request.body = info.data;
    request.headers = info.headers;
    requests_.push_back(request);
    if (handler_) handler_(requests_.back());
  }
  void OnWebSocketRequest(int connection_id,
                          const net::HttpServerRequestInfo&) override {
    server_->Close(connection_id);
  }
  void OnWebSocketMessage(int, std::string) override {}
  void OnClose(int connection_id) override {
    open_.erase(connection_id);
    ++closed_;
  }

 private:
  static const char* Reason(int status) {
    switch (status) {
      case 200: return "OK";
      case 401: return "Unauthorized";
      case 429: return "Too Many Requests";
      case 500: return "Internal Server Error";
      default: return "Status";
    }
  }

  std::unique_ptr<net::HttpServer> server_;
  int port_ = 0;
  Handler handler_;
  std::vector<Request> requests_;
  std::set<int> open_;
  int connections_ = 0;
  int closed_ = 0;
};

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_INTEGRATION_MOCK_SERVER_H_
