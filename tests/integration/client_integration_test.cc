// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// End-to-end tests of ChatCompletionClient against an in-process mock server.

#include <memory>
#include <string>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/test/bind.h"
#include "base/json/json_reader.h"
#include "base/time/time.h"
#include "net/base/io_buffer.h"
#include "net/base/ip_address.h"
#include "net/base/ip_endpoint.h"
#include "net/base/net_errors.h"
#include "net/cert/x509_certificate.h"
#include "net/cert/x509_util.h"
#include "net/log/net_log_source.h"
#include "net/socket/ssl_server_socket.h"
#include "net/socket/stream_socket.h"
#include "net/socket/tcp_server_socket.h"
#include "net/ssl/ssl_server_config.h"
#include "third_party/boringssl/src/include/openssl/bn.h"
#include "third_party/boringssl/src/include/openssl/evp.h"
#include "third_party/boringssl/src/include/openssl/rsa.h"
#include "tests/fixtures/stream_fixtures.h"
#include "tests/integration/integration_util.h"

namespace miniswe::testing {

namespace {

base::DictValue ParseBody(const std::string& body) {
  auto value = base::JSONReader::Read(body, base::JSON_PARSE_RFC);
  CHECK(value && value->is_dict());
  return std::move(value->GetDict());
}

/// Sends every event of |events| as its own chunk and ends the response.
void SendSse(MockServer& server, int conn, const std::vector<std::string>& events,
             bool end = true) {
  server.StartSse(conn);
  for (const std::string& event : events) server.SendChunk(conn, event);
  if (end) server.EndChunks(conn);
}

constexpr const char* kOkJson =
    "{\"id\":\"x\",\"model\":\"m\",\"choices\":[{\"index\":0,\"message\":{\"role\":"
    "\"assistant\",\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}";

}  // namespace

/// 1. Successful non-streaming completion (and what the client sent).
MINISWE_TEST(Integration_NonStreamingSuccess) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200, fixtures::kNonStreamingText,
                    "x-request-id: req_123\r\n");
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  ASSERT_TRUE(rec.result->ok());
  EXPECT_EQ(rec.result->completion->choices[0].message.Text(), std::string("Hello!"));
  EXPECT_TRUE(*rec.result->completion->usage->prompt_tokens == 9);
  EXPECT_EQ(rec.result->metrics.http_status, 200);
  EXPECT_TRUE(rec.result->metrics.success);
  EXPECT_EQ(rec.result->metrics.request_id, std::string("req_123"));
  EXPECT_TRUE(rec.result->metrics.time_to_headers.has_value());
  EXPECT_TRUE(rec.result->metrics.time_to_first_byte.has_value());
  EXPECT_FALSE(rec.result->metrics.time_to_first_content.has_value());
  EXPECT_TRUE(*rec.result->metrics.prompt_tokens == 9);
  EXPECT_TRUE(rec.result->metrics.response_bytes > 0);

  ASSERT_TRUE(server.requests().size() == 1);
  const auto& sent = server.requests()[0];
  EXPECT_EQ(sent.method, std::string("POST"));
  EXPECT_EQ(sent.path, std::string("/v1/chat/completions"));
  EXPECT_EQ(sent.headers.at("authorization"), std::string("Bearer test-key"));
  EXPECT_EQ(sent.headers.at("content-type"), std::string("application/json"));
  base::DictValue body = ParseBody(sent.body);
  EXPECT_EQ(*body.FindString("model"), std::string("test-model"));
  EXPECT_EQ(body.FindBool("stream").value_or(true), false);
  EXPECT_EQ(body.FindList("messages")->size(), size_t{2});
  Settle();
  EXPECT_EQ(rec.completions, 1);
}

/// Connection reuse: two sequential requests share one TCP connection.
MINISWE_TEST(Integration_ConnectionIsReused) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200, kOkJson);
  });
  ChatCompletionClient client(ConfigFor(server));
  for (int i = 0; i < 3; ++i) {
    Recorder rec;
    rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
    ASSERT_TRUE(WaitDone(rec));
    EXPECT_TRUE(rec.result->ok());
  }
  EXPECT_EQ(server.requests().size(), size_t{3});
  EXPECT_EQ(server.connections_accepted(), 1);
}

/// 2 + 20. Streaming success, usage, first-content timing.
MINISWE_TEST(Integration_StreamingSuccess) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    SendSse(server, r.connection, fixtures::TextStreamEvents());
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  ChatCompletionRequest request = SimpleRequest();
  request.stream_include_usage = true;
  rec.handle = client.StreamCompletion(std::move(request), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  ASSERT_TRUE(rec.result->ok());
  EXPECT_EQ(rec.Text(), std::string("Hello \xC3\xA9\xE4\xB8\x96\xF0\x9F\x98\x80"));
  const ChatCompletion& completion = *rec.result->completion;
  EXPECT_EQ(completion.choices[0].message.Text(), rec.Text());
  EXPECT_TRUE(completion.choices[0].message.reasoning_content == "think");
  EXPECT_TRUE(*completion.usage->total_tokens == 8);
  EXPECT_TRUE(rec.result->metrics.time_to_first_content.has_value());
  EXPECT_TRUE(*rec.result->metrics.completion_tokens == 3);
  base::DictValue body = ParseBody(server.requests()[0].body);
  EXPECT_EQ(body.FindBool("stream").value_or(false), true);
  EXPECT_EQ(body.FindDict("stream_options")->FindBool("include_usage").value_or(false), true);
  EXPECT_EQ(server.requests()[0].headers.at("accept").find("text/event-stream") !=
                std::string::npos,
            true);
  Settle();
  EXPECT_EQ(rec.completions, 1);
}

/// 3. Deltas reach the application before the server has finished the response.
MINISWE_TEST(Integration_StreamingDeliversBeforeServerFinishes) {
  MockServer server;
  auto events = fixtures::TextStreamEvents();
  int conn = -1;
  bool server_finished = false;
  server.set_handler([&](const MockServer::Request& r) {
    conn = r.connection;
    server.StartSse(conn);
    server.SendChunk(conn, events[0]);
    server.SendChunk(conn, events[2]);  // "Hel"; the rest is withheld
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  bool saw_hel_while_open = false;
  rec.on_delta_hook = [&](const ChatCompletionDelta& d) {
    if (d.content == "Hel" && !server_finished) {
      saw_hel_while_open = true;
      // Only now let the server finish.
      server_finished = true;
      for (size_t i = 3; i < events.size(); ++i) server.SendChunk(conn, events[i]);
      server.EndChunks(conn);
    }
  };
  rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(saw_hel_while_open);
  ASSERT_TRUE(rec.result->ok());
  EXPECT_EQ(rec.result->completion->choices[0].message.Text().substr(0, 6),
            std::string("Hello "));
}

/// [DONE] without the server ending the response: completes after the grace period.
MINISWE_TEST(Integration_DoneWithoutEndOfResponseCompletes) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    SendSse(server, r.connection, fixtures::TextStreamEvents(), /*end=*/false);
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->ok());
}

/// A provider that omits [DONE] but finishes the choices and closes cleanly.
MINISWE_TEST(Integration_CleanEndWithoutDoneIsSuccessIfFinished) {
  MockServer server;
  auto events = fixtures::TextStreamEvents();
  events.pop_back();  // no [DONE]
  server.set_handler([&](const MockServer::Request& r) {
    SendSse(server, r.connection, events);
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->ok());
}

/// A server that ignores "stream": a JSON body is still delivered as deltas.
MINISWE_TEST(Integration_StreamRequestAnsweredWithJson) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200, fixtures::kNonStreamingText);
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  ASSERT_TRUE(rec.result->ok());
  EXPECT_EQ(rec.Text(), std::string("Hello!"));
}

/// 4. Concurrent requests through one client; each gets its own answer.
MINISWE_TEST(Integration_ConcurrentRequests) {
  MockServer server;
  std::vector<int> waiting;
  std::vector<std::string> prompts;
  server.set_handler([&](const MockServer::Request& r) {
    waiting.push_back(r.connection);
    base::DictValue body = ParseBody(r.body);
    const auto& messages = *body.FindList("messages");
    prompts.push_back(*messages[1].GetDict().FindString("content"));
    if (waiting.size() == 4) {
      // Answer in reverse order once all four are in flight.
      for (int i = 3; i >= 0; --i) {
        server.SendJson(waiting[i], 200,
                        "{\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
                        "\"content\":\"re:" + prompts[i] + "\"},\"finish_reason\":\"stop\"}]}");
      }
    }
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder recs[4];
  for (int i = 0; i < 4; ++i) {
    recs[i].handle = client.CreateCompletion(SimpleRequest("q" + std::to_string(i)),
                                             recs[i].Completion());
  }
  EXPECT_EQ(client.active_requests(), size_t{4});
  ASSERT_TRUE(RunUntil([&] {
    return recs[0].done() && recs[1].done() && recs[2].done() && recs[3].done();
  }));
  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(recs[i].result->ok());
    EXPECT_EQ(recs[i].result->completion->choices[0].message.Text(),
              "re:q" + std::to_string(i));
  }
  EXPECT_EQ(server.connections_accepted(), 4);  // four requests were in flight at once
}

/// 5. Cancelling one request leaves the others alone.
MINISWE_TEST(Integration_IndependentCancellation) {
  MockServer server;
  auto events = fixtures::TextStreamEvents();
  std::vector<int> conns;
  server.set_handler([&](const MockServer::Request& r) {
    conns.push_back(r.connection);
    server.StartSse(r.connection);
    server.SendChunk(r.connection, events[0]);
    server.SendChunk(r.connection, events[2]);
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder a, b;
  a.handle = client.StreamCompletion(SimpleRequest("a"), a.Delta(), a.Completion());
  b.handle = client.StreamCompletion(SimpleRequest("b"), b.Delta(), b.Completion());
  ASSERT_TRUE(RunUntil([&] { return a.Text() == "Hel" && b.Text() == "Hel"; }));
  a.handle->Cancel();
  ASSERT_TRUE(WaitDone(a));
  EXPECT_FALSE(b.done());
  EXPECT_TRUE(a.result->error->category == ErrorCategory::kCancelled);
  EXPECT_TRUE(a.result->partial);
  EXPECT_EQ(a.result->completion->choices[0].message.Text(), std::string("Hel"));
  // b finishes normally.
  for (size_t i = 3; i < events.size(); ++i) server.SendChunk(conns[1], events[i]);
  server.EndChunks(conns[1]);
  ASSERT_TRUE(WaitDone(b));
  EXPECT_TRUE(b.result->ok());
  Settle();
  EXPECT_EQ(a.completions, 1);
  EXPECT_EQ(b.completions, 1);
}

/// Cancel() is a no-op after completion and when repeated.
MINISWE_TEST(Integration_CancelAfterCompletionAndTwice) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200, kOkJson);
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  rec.handle->Cancel();
  rec.handle->Cancel();
  Settle();
  EXPECT_EQ(rec.completions, 1);
  EXPECT_TRUE(rec.result->ok());

  // Cancel before anything arrived; dropping the handle alone does not cancel.
  MockServer slow;
  Recorder cancelled, dropped;  // must outlive the client: it completes pending
                                // requests (kCancelled) when it is destroyed
  ChatCompletionClient client2(ConfigFor(slow));
  cancelled.handle = client2.CreateCompletion(SimpleRequest(), cancelled.Completion());
  cancelled.handle->Cancel();
  cancelled.handle->Cancel();
  dropped.handle = client2.CreateCompletion(SimpleRequest(), dropped.Completion());
  dropped.handle.reset();
  ASSERT_TRUE(WaitDone(cancelled));
  EXPECT_TRUE(cancelled.result->error->category == ErrorCategory::kCancelled);
  EXPECT_FALSE(cancelled.result->partial);
  Settle();
  EXPECT_FALSE(dropped.done());
  EXPECT_EQ(cancelled.completions, 1);
}

/// 6. Timeout waiting for response headers.
MINISWE_TEST(Integration_HeaderTimeout) {
  MockServer server;  // never answers
  ClientConfig config = ConfigFor(server);
  config.header_timeout = base::Milliseconds(150);
  ChatCompletionClient client(config);
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kTimeout);
  EXPECT_EQ(rec.result->error->timeout_kind, std::string("headers"));
  EXPECT_FALSE(rec.result->error->incomplete);
}

/// 7. Timeout during streaming (idle) keeps the partial output.
MINISWE_TEST(Integration_StreamIdleTimeout) {
  MockServer server;
  auto events = fixtures::TextStreamEvents();
  server.set_handler([&](const MockServer::Request& r) {
    server.StartSse(r.connection);
    server.SendChunk(r.connection, events[0]);
    server.SendChunk(r.connection, events[2]);  // then silence
  });
  ClientConfig config = ConfigFor(server);
  config.idle_timeout = base::Milliseconds(200);
  ChatCompletionClient client(config);
  Recorder rec;
  rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kTimeout);
  EXPECT_EQ(rec.result->error->timeout_kind, std::string("idle"));
  EXPECT_TRUE(rec.result->error->incomplete);
  EXPECT_TRUE(rec.result->partial);
  EXPECT_EQ(rec.result->completion->choices[0].message.Text(), std::string("Hel"));
}

/// Whole-request deadline.
MINISWE_TEST(Integration_TotalTimeout) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.StartSse(r.connection);
    server.SendChunk(r.connection, fixtures::TextStreamEvents()[2]);
  });
  ClientConfig config = ConfigFor(server);
  config.request_timeout = base::Milliseconds(200);
  ChatCompletionClient client(config);
  Recorder rec;
  rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kTimeout);
  EXPECT_EQ(rec.result->error->timeout_kind, std::string("request"));
}

/// 8-10. HTTP error statuses with provider error bodies.
MINISWE_TEST(Integration_HttpErrors) {
  struct Case {
    int status;
    const char* body;
    const char* extra;
    ErrorCategory category;
  } cases[] = {
      {401, "{\"error\":{\"message\":\"Incorrect API key\",\"type\":\"invalid_request_error\","
            "\"code\":\"invalid_api_key\"}}",
       "x-request-id: req_401\r\n", ErrorCategory::kAuthentication},
      {429, "{\"error\":{\"message\":\"Rate limit reached\",\"type\":\"requests\","
            "\"code\":\"rate_limit_exceeded\"}}",
       "Retry-After: 7\r\n", ErrorCategory::kRateLimited},
      {500, "{\"error\":{\"message\":\"The server had an error\"}}", "",
       ErrorCategory::kHttp},
      {500, "<html>not json</html>", "", ErrorCategory::kHttp},
  };
  for (const Case& c : cases) {
    MockServer server;
    server.set_handler([&](const MockServer::Request& r) {
      server.SendJson(r.connection, c.status, c.body, c.extra);
    });
    ChatCompletionClient client(ConfigFor(server));
    for (bool stream : {false, true}) {
      Recorder rec;
      rec.handle = stream ? client.StreamCompletion(SimpleRequest(), rec.Delta(),
                                                    rec.Completion())
                          : client.CreateCompletion(SimpleRequest(), rec.Completion());
      ASSERT_TRUE(WaitDone(rec));
      ASSERT_TRUE(!rec.result->ok());
      const ChatError& e = *rec.result->error;
      EXPECT_TRUE(e.category == c.category);
      EXPECT_TRUE(e.http_status && *e.http_status == c.status);
      EXPECT_FALSE(rec.result->partial);
      if (c.status == 401) {
        EXPECT_EQ(e.provider_code, std::string("invalid_api_key"));
        EXPECT_EQ(e.provider_message, std::string("Incorrect API key"));
        EXPECT_EQ(e.request_id, std::string("req_401"));
        // The key never appears in the error text.
        EXPECT_TRUE(e.message.find("test-key") == std::string::npos);
      }
      if (c.status == 429) {
        EXPECT_TRUE(e.retry_after && *e.retry_after == base::Seconds(7));
      }
    }
  }
}

/// A 200 response whose body is a provider error object.
MINISWE_TEST(Integration_ProviderErrorInOkResponse) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200,
                    "{\"error\":{\"message\":\"model overloaded\",\"code\":503}}");
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kProviderApi);
  EXPECT_EQ(rec.result->error->provider_code, std::string("503"));
}

/// 11. Malformed JSON.
MINISWE_TEST(Integration_MalformedJson) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200, "{\"choices\": [ {oops");
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kJsonParse);
}

/// 12. Malformed streaming payloads.
MINISWE_TEST(Integration_MalformedStreamEvents) {
  {  // invalid JSON in an event, after some good output
    MockServer server;
    auto events = fixtures::TextStreamEvents();
    server.set_handler([&](const MockServer::Request& r) {
      server.StartSse(r.connection);
      server.SendChunk(r.connection, events[2]);
      server.SendChunk(r.connection, "data: {not json}\n\n");
      server.SendChunk(r.connection, events[4]);  // must not be delivered
      server.EndChunks(r.connection);
    });
    ChatCompletionClient client(ConfigFor(server));
    Recorder rec;
    rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
    ASSERT_TRUE(WaitDone(rec));
    EXPECT_TRUE(rec.result->error->category == ErrorCategory::kJsonParse);
    EXPECT_TRUE(rec.result->partial);
    EXPECT_EQ(rec.Text(), std::string("Hel"));
  }
  {  // an event larger than the configured limit
    MockServer server;
    server.set_handler([&](const MockServer::Request& r) {
      server.StartSse(r.connection);
      server.SendChunk(r.connection, "data: " + std::string(5000, 'x') + "\n\n");
    });
    ClientConfig config = ConfigFor(server);
    config.max_sse_line_bytes = 1000;
    ChatCompletionClient client(config);
    Recorder rec;
    rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
    ASSERT_TRUE(WaitDone(rec));
    EXPECT_TRUE(rec.result->error->category == ErrorCategory::kResponseTooLarge);
  }
  {  // an in-band provider error object
    MockServer server;
    server.set_handler([&](const MockServer::Request& r) {
      server.StartSse(r.connection);
      server.SendChunk(r.connection, fixtures::TextStreamEvents()[2]);
      server.SendChunk(r.connection,
                       "data: {\"error\":{\"message\":\"upstream died\",\"code\":\"x\"}}\n\n");
      server.EndChunks(r.connection);
    });
    ChatCompletionClient client(ConfigFor(server));
    Recorder rec;
    rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
    ASSERT_TRUE(WaitDone(rec));
    EXPECT_TRUE(rec.result->error->category == ErrorCategory::kProviderApi);
    EXPECT_EQ(rec.result->error->provider_message, std::string("upstream died"));
    EXPECT_TRUE(rec.result->partial);
  }
}

/// 13. Connection closed during streaming is never reported as success.
MINISWE_TEST(Integration_ConnectionClosedDuringStream) {
  for (int variant = 0; variant < 3; ++variant) {
    MockServer server;
    auto events = fixtures::TextStreamEvents();
    server.set_handler([&](const MockServer::Request& r) {
      server.StartSse(r.connection);
      server.SendChunk(r.connection, events[2]);
      if (variant == 1) server.SendChunk(r.connection, "data: {\"choi");  // cut mid-event
      if (variant == 2) server.EndChunks(r.connection);  // clean end, never finished
      if (variant != 2) server.Close(r.connection);
    });
    ChatCompletionClient client(ConfigFor(server));
    Recorder rec;
    rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
    ASSERT_TRUE(WaitDone(rec));
    ASSERT_TRUE(!rec.result->ok());
    EXPECT_TRUE(rec.result->error->category == ErrorCategory::kIncomplete ||
                rec.result->error->category == ErrorCategory::kSseParse);
    EXPECT_TRUE(rec.result->error->incomplete);
    EXPECT_TRUE(rec.result->partial);
    EXPECT_EQ(rec.result->completion->choices[0].message.Text(), std::string("Hel"));
  }
}

/// 14. Oversized response.
MINISWE_TEST(Integration_OversizedResponse) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200, std::string(100000, ' ') + kOkJson);
  });
  ClientConfig config = ConfigFor(server);
  config.max_response_bytes = 4096;
  ChatCompletionClient client(config);
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kResponseTooLarge);
}

/// 15. Streaming tool calls.
MINISWE_TEST(Integration_StreamingToolCalls) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    SendSse(server, r.connection, fixtures::ToolStreamEvents());
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  ChatCompletionRequest request = SimpleRequest("list files");
  ToolDefinition bash;
  bash.name = "bash";
  bash.description = "Execute a shell command.";
  bash.parameters = ParseBody(
      R"({"type":"object","properties":{"command":{"type":"string"}},"required":["command"]})");
  request.tools.push_back(std::move(bash));
  rec.handle = client.StreamCompletion(std::move(request), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  ASSERT_TRUE(rec.result->ok());
  const auto& calls = rec.result->completion->choices[0].message.tool_calls;
  ASSERT_TRUE(calls.size() == 2);
  EXPECT_EQ(calls[0].name, std::string("bash"));
  EXPECT_EQ(calls[0].arguments, std::string("{\"command\": \"ls -l\"}"));
  EXPECT_EQ(calls[1].arguments, std::string("{\"command\": \"pwd\"}"));
  // The tool definition was sent.
  base::DictValue body = ParseBody(server.requests()[0].body);
  EXPECT_EQ(body.FindList("tools")->size(), size_t{1});
  // Tool call fragments were delivered incrementally.
  int fragments = 0;
  for (const auto& d : rec.deltas) fragments += static_cast<int>(d.tool_calls.size());
  EXPECT_TRUE(fragments >= 5);
  EXPECT_FALSE(rec.result->metrics.time_to_first_content.has_value() &&
               rec.deltas.front().content.empty() && fragments == 0);
}

/// 16. A full tool-calling conversation: user -> assistant tool call -> tool result
/// -> final answer. The client never runs the tool; this test supplies a mock result.
MINISWE_TEST(Integration_MultiTurnToolConversation) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    if (server.requests().size() == 1) {
      SendSse(server, r.connection, fixtures::ToolStreamEvents());
    } else {
      server.SendJson(r.connection, 200,
                      "{\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
                      "\"content\":\"There is file.txt\"},\"finish_reason\":\"stop\"}]}");
    }
  });
  ChatCompletionClient client(ConfigFor(server));
  ChatCompletionRequest request = SimpleRequest("what is in this directory?");
  ToolDefinition bash;
  bash.name = "bash";
  request.tools.push_back(std::move(bash));

  Recorder first;
  first.handle = client.StreamCompletion(request.Clone(), first.Delta(), first.Completion());
  ASSERT_TRUE(WaitDone(first));
  ASSERT_TRUE(first.result->ok());
  ChatMessage assistant = first.result->completion->choices[0].message.Clone();
  ASSERT_TRUE(assistant.tool_calls.size() == 2);

  request.messages.push_back(assistant.Clone());
  for (const ToolCall& call : assistant.tool_calls) {
    request.messages.push_back(ChatMessage::Tool(call.id, "file.txt"));  // mock result
  }
  Recorder second;
  second.handle = client.CreateCompletion(std::move(request), second.Completion());
  ASSERT_TRUE(WaitDone(second));
  ASSERT_TRUE(second.result->ok());
  EXPECT_EQ(second.result->completion->choices[0].message.Text(),
            std::string("There is file.txt"));

  // What the server received in the second request.
  base::DictValue body = ParseBody(server.requests()[1].body);
  const base::ListValue& messages = *body.FindList("messages");
  ASSERT_TRUE(messages.size() == 5);
  const base::DictValue& sent_assistant = messages[2].GetDict();
  EXPECT_EQ(sent_assistant.FindList("tool_calls")->size(), size_t{2});
  EXPECT_EQ(*messages[3].GetDict().FindString("tool_call_id"), std::string("call_a"));
  EXPECT_EQ(*messages[4].GetDict().FindString("tool_call_id"), std::string("call_b"));
  EXPECT_EQ(*messages[3].GetDict().FindString("content"), std::string("file.txt"));
}

/// 17. Destroying the client with requests in flight completes each exactly once.
MINISWE_TEST(Integration_ClientDestructionWithActiveRequests) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.StartSse(r.connection);
    server.SendChunk(r.connection, fixtures::TextStreamEvents()[2]);
  });
  auto client = std::make_unique<ChatCompletionClient>(ConfigFor(server));
  Recorder a, b, c;
  a.handle = client->StreamCompletion(SimpleRequest(), a.Delta(), a.Completion());
  b.handle = client->StreamCompletion(SimpleRequest(), b.Delta(), b.Completion());
  ASSERT_TRUE(RunUntil([&] { return a.Text() == "Hel" && b.Text() == "Hel"; }));
  // A request that has not reached the server at all.
  c.handle = client->CreateCompletion(SimpleRequest(), c.Completion());
  client.reset();
  EXPECT_EQ(a.completions, 1);
  EXPECT_EQ(b.completions, 1);
  EXPECT_EQ(c.completions, 1);
  EXPECT_TRUE(a.result->error->category == ErrorCategory::kCancelled);
  EXPECT_TRUE(a.result->partial);
  EXPECT_TRUE(c.result->error->category == ErrorCategory::kCancelled);
  a.handle->Cancel();  // handles outlive the client safely
  Settle();
  EXPECT_EQ(a.completions, 1);
  EXPECT_EQ(b.completions, 1);
  EXPECT_EQ(c.completions, 1);
}

/// 18. Cancel from inside the delta callback.
MINISWE_TEST(Integration_CancelFromWithinDeltaCallback) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    // Everything in one write, so several events arrive together.
    std::string all;
    for (const auto& e : fixtures::TextStreamEvents()) all += e;
    server.StartSse(r.connection);
    server.SendChunk(r.connection, all);
  });
  ChatCompletionClient client(ConfigFor(server));
  Recorder rec;
  rec.on_delta_hook = [&](const ChatCompletionDelta& d) {
    if (d.content == "Hel") rec.handle->Cancel();
  };
  rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kCancelled);
  EXPECT_EQ(rec.Text(), std::string("Hel"));  // nothing after the cancelling delta
  EXPECT_EQ(rec.result->completion->choices[0].message.Text(), std::string("Hel"));
  Settle();
  EXPECT_EQ(rec.completions, 1);
}

/// 19. Rejected requests still complete exactly once, asynchronously.
MINISWE_TEST(Integration_RejectedRequestsCompleteOnceAsynchronously) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200, kOkJson);
  });
  {  // invalid request
    ChatCompletionClient client(ConfigFor(server));
    Recorder rec;
    ChatCompletionRequest bad = SimpleRequest();
    bad.model.clear();
    rec.handle = client.CreateCompletion(std::move(bad), rec.Completion());
    EXPECT_FALSE(rec.done());  // not inside the call
    ASSERT_TRUE(WaitDone(rec));
    EXPECT_TRUE(rec.result->error->category == ErrorCategory::kInvalidRequest);
    EXPECT_TRUE(server.requests().empty());
    rec.handle->Cancel();
    Settle();
    EXPECT_EQ(rec.completions, 1);
  }
  {  // invalid configuration
    ClientConfig config = ConfigFor(server);
    config.api_key.clear();
    ChatCompletionClient client(config);
    Recorder rec;
    rec.handle = client.StreamCompletion(SimpleRequest(), rec.Delta(), rec.Completion());
    ASSERT_TRUE(WaitDone(rec));
    EXPECT_TRUE(rec.result->error->category == ErrorCategory::kInvalidConfig);
    EXPECT_TRUE(server.requests().empty());
  }
  {  // concurrency limit
    MockServer silent;
    ClientConfig config = ConfigFor(silent);
    config.max_concurrent_requests = 1;
    ChatCompletionClient client(config);
    Recorder first, second;
    first.handle = client.CreateCompletion(SimpleRequest(), first.Completion());
    second.handle = client.CreateCompletion(SimpleRequest(), second.Completion());
    ASSERT_TRUE(WaitDone(second));
    EXPECT_TRUE(second.result->error->category == ErrorCategory::kTooManyRequests);
    EXPECT_FALSE(first.done());
    first.handle->Cancel();
    ASSERT_TRUE(WaitDone(first));
  }
  {  // oversized request
    ClientConfig config = ConfigFor(server);
    config.max_request_bytes = 64;
    ChatCompletionClient client(config);
    Recorder rec;
    rec.handle = client.CreateCompletion(SimpleRequest(std::string(500, 'a')),
                                         rec.Completion());
    ASSERT_TRUE(WaitDone(rec));
    EXPECT_TRUE(rec.result->error->category == ErrorCategory::kInvalidRequest);
  }
}

/// An untrusted certificate is a TLS error (not a retryable network error), and the
/// request is never sent. Key and certificate are made here; none is stored in the tree.
MINISWE_TEST(Integration_UntrustedCertificateIsATlsError) {
  bssl::UniquePtr<EVP_PKEY> key(EVP_PKEY_new());
  bssl::UniquePtr<RSA> rsa(RSA_new());
  bssl::UniquePtr<BIGNUM> exponent(BN_new());
  ASSERT_TRUE(BN_set_word(exponent.get(), RSA_F4));
  ASSERT_TRUE(RSA_generate_key_ex(rsa.get(), 2048, exponent.get(), nullptr));
  ASSERT_TRUE(EVP_PKEY_set1_RSA(key.get(), rsa.get()));
  std::string der;
  ASSERT_TRUE(net::x509_util::CreateSelfSignedCert(
      key.get(), net::x509_util::DIGEST_SHA256, "CN=localhost", 1,
      base::Time::Now() - base::Days(1), base::Time::Now() + base::Days(1), {}, &der));
  auto certificate = net::X509Certificate::CreateFromBytes(base::as_byte_span(der));
  ASSERT_TRUE(certificate);
  auto tls = net::CreateSSLServerContext(certificate.get(), key.get(), net::SSLServerConfig());

  net::TCPServerSocket listener(nullptr, net::NetLogSource());
  ASSERT_TRUE(listener.Listen(net::IPEndPoint(net::IPAddress::IPv4Localhost(), 0), 4,
                              std::nullopt) == net::OK);
  net::IPEndPoint endpoint;
  ASSERT_TRUE(listener.GetLocalAddress(&endpoint) == net::OK);

  std::unique_ptr<net::StreamSocket> accepted;
  std::unique_ptr<net::SSLServerSocket> server;
  auto handshake = [&] {
    server = tls->CreateSSLServerSocket(std::move(accepted));
    server->Handshake(base::BindOnce([](int) {}));
  };
  const int accepting = listener.Accept(
      &accepted, base::BindLambdaForTesting([&](int result) {
        if (result == net::OK) handshake();
      }));
  if (accepting == net::OK) handshake();

  ClientConfig config;
  config.base_url = "https://127.0.0.1:" + std::to_string(endpoint.port()) + "/v1";
  config.api_key = "test-key";
  ChatCompletionClient client(config);
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  ASSERT_TRUE(rec.result->error.has_value());
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kTls);
}

/// Redirects are never followed and credentials never leave the origin.
MINISWE_TEST(Integration_RedirectIsBlockedAndKeyNotForwarded) {
  MockServer target;
  MockServer origin;
  origin.set_handler([&](const MockServer::Request& r) {
    origin.Redirect(r.connection, target.origin() + "/steal");
  });
  ChatCompletionClient client(ConfigFor(origin));
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  EXPECT_TRUE(rec.result->error->category == ErrorCategory::kRedirectBlocked);
  Settle();
  EXPECT_TRUE(target.requests().empty());
  EXPECT_EQ(target.connections_accepted(), 0);
}

/// Transport failures: connection refused and DNS.
MINISWE_TEST(Integration_ConnectionRefusedAndDns) {
  std::string dead_url;
  {
    MockServer gone;
    dead_url = gone.base_url();
  }
  ClientConfig config;
  config.base_url = dead_url;
  config.api_key = "k";
  ChatCompletionClient client(config);
  Recorder refused;
  refused.handle = client.CreateCompletion(SimpleRequest(), refused.Completion());
  ASSERT_TRUE(WaitDone(refused));
  EXPECT_TRUE(refused.result->error->category == ErrorCategory::kNetwork);
  EXPECT_TRUE(refused.result->error->net_error.has_value() &&
              *refused.result->error->net_error == net::ERR_CONNECTION_REFUSED);

  ClientConfig dns;
  dns.base_url = "http://does-not-exist.invalid/v1";
  dns.allow_unauthenticated = true;
  ChatCompletionClient dns_client(dns);
  Recorder name;
  name.handle = dns_client.CreateCompletion(SimpleRequest(), name.Completion());
  ASSERT_TRUE(WaitDone(name));
  EXPECT_TRUE(name.result->error->category == ErrorCategory::kDns);
}

/// Credentials: no Authorization header for unauthenticated local endpoints, and
/// configured extra headers are sent.
MINISWE_TEST(Integration_HeadersUnauthenticatedAndExtra) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    server.SendJson(r.connection, 200, kOkJson);
  });
  ClientConfig config = ConfigFor(server);
  config.api_key.clear();
  config.allow_unauthenticated = true;
  config.extra_headers = {{"HTTP-Referer", "https://example.invalid"}, {"X-Title", "miniswe"}};
  config.user_agent = "agent-test/1";
  ChatCompletionClient client(config);
  Recorder rec;
  rec.handle = client.CreateCompletion(SimpleRequest(), rec.Completion());
  ASSERT_TRUE(WaitDone(rec));
  ASSERT_TRUE(rec.result->ok());
  const auto& h = server.requests()[0].headers;
  EXPECT_EQ(h.count("authorization"), size_t{0});
  EXPECT_EQ(h.at("x-title"), std::string("miniswe"));
  EXPECT_EQ(h.at("http-referer"), std::string("https://example.invalid"));
  EXPECT_EQ(h.at("user-agent"), std::string("agent-test/1"));
}

/// What FetchReasoningEfforts() reports.
struct EffortsRecorder {
  int answers = 0;
  std::optional<ReasoningEfforts> efforts;
  bool done() const { return answers > 0; }
  ReasoningEffortsCallback Callback() {
    return base::BindOnce(
        [](EffortsRecorder* self, std::optional<ReasoningEfforts> efforts) {
          ++self->answers;
          self->efforts = std::move(efforts);
          Poke();
        },
        base::Unretained(this));
  }
  /// The values as one text, or "nullopt" when the server did not tell.
  std::string Values() const {
    if (!efforts) return "nullopt";
    std::string out;
    for (const std::string& value : efforts->values) out += (out.empty() ? "" : ",") + value;
    return "[" + out + "]";
  }
};

constexpr const char* kProps =
    "{\"model_path\":\"m.gguf\",\"chat_template_caps\":{\"reasoning_effort_levels\":"
    "[\"low\",\"high\",\"xhigh\"]}}";

/// The levels of a server: what is sent, and every way the answer can be nullopt.
MINISWE_TEST(Client_FetchReasoningEfforts) {
  {  // 200
    MockServer server;
    server.set_handler([&](const MockServer::Request& r) {
      server.SendJson(r.connection, 200, kProps);
    });
    ClientConfig config = ConfigFor(server);
    config.extra_headers = {{"X-Title", "demo"}};
    ChatCompletionClient client(config);
    EffortsRecorder rec;
    client.FetchReasoningEfforts("test-model", rec.Callback());
    EXPECT_FALSE(rec.done());  // not inside the call
    EXPECT_EQ(client.active_requests(), size_t{0});  // a chat request is not meant
    ASSERT_TRUE(RunUntil([&] { return rec.done(); }));
    EXPECT_EQ(rec.Values(), std::string("[none,low,high,xhigh]"));
    ASSERT_TRUE(server.requests().size() == 1);
    const auto& sent = server.requests()[0];
    EXPECT_EQ(sent.method, std::string("GET"));
    EXPECT_EQ(sent.path, std::string("/props"));
    EXPECT_TRUE(sent.body.empty());
    EXPECT_EQ(sent.headers.at("authorization"), std::string("Bearer test-key"));
    EXPECT_EQ(sent.headers.at("user-agent"), std::string("miniswe-chat-client/0.1"));
    EXPECT_EQ(sent.headers.at("x-title"), std::string("demo"));
    Settle();
    EXPECT_EQ(rec.answers, 1);
    // A chat request after it still works on the same connection.
    server.set_handler([&](const MockServer::Request& r) {
      server.SendJson(r.connection, 200, kOkJson);
    });
    Recorder chat;
    chat.handle = client.CreateCompletion(SimpleRequest(), chat.Completion());
    ASSERT_TRUE(WaitDone(chat));
    EXPECT_TRUE(chat.result->ok());
  }
  {  // 404, a body that is not JSON, JSON that does not tell, JSON that is no object
    for (const auto& [status, body] :
         std::vector<std::pair<int, std::string>>{{404, "{\"error\":\"no\"}"},
                                                  {500, kProps},
                                                  {200, "<html>props</html>"},
                                                  {200, "{\"model_path\":\"m\"}"},
                                                  {200, "[1,2]"},
                                                  {200, ""}}) {
      MockServer server;
      server.set_handler([&](const MockServer::Request& r) {
        server.SendJson(r.connection, status, body);
      });
      ChatCompletionClient client(ConfigFor(server));
      EffortsRecorder rec;
      client.FetchReasoningEfforts("test-model", rec.Callback());
      ASSERT_TRUE(RunUntil([&] { return rec.done(); }));
      EXPECT_EQ(rec.Values(), std::string("nullopt"));
      Settle();
      EXPECT_EQ(rec.answers, 1);
    }
  }
  {  // a redirect is not followed, and the key does not go there
    MockServer target;
    MockServer origin;
    origin.set_handler([&](const MockServer::Request& r) {
      origin.Redirect(r.connection, target.origin() + "/props");
    });
    ChatCompletionClient client(ConfigFor(origin));
    EffortsRecorder rec;
    client.FetchReasoningEfforts("test-model", rec.Callback());
    ASSERT_TRUE(RunUntil([&] { return rec.done(); }));
    EXPECT_EQ(rec.Values(), std::string("nullopt"));
    Settle();
    EXPECT_EQ(rec.answers, 1);
    EXPECT_EQ(target.connections_accepted(), 0);
  }
  {  // a body over 1 MB is cut off, even if it would have told the levels at its end
    MockServer server;
    int sent_chunks = 0;
    std::function<void(int)> send_more = [&](int connection) {
      if (!server.IsOpen(connection)) return;
      if (sent_chunks == 0) {
        server.StartSse(connection);
        server.SendChunk(connection, "{\"pad\":\"");
      }
      if (++sent_chunks <= 20) {
        server.SendChunk(connection, std::string(64 << 10, 'x'));
        base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
            FROM_HERE, base::BindOnce([](std::function<void(int)>* f, int c) { (*f)(c); },
                                      &send_more, connection),
            base::Milliseconds(2));
        return;
      }
      server.SendChunk(connection, "\"," + std::string(kProps).substr(1));
      server.EndChunks(connection);
    };
    int connection = -1;
    server.set_handler([&](const MockServer::Request& r) {
      connection = r.connection;
      send_more(r.connection);
    });
    ChatCompletionClient client(ConfigFor(server));
    EffortsRecorder rec;
    client.FetchReasoningEfforts("test-model", rec.Callback());
    ASSERT_TRUE(RunUntil([&] { return rec.done(); }));
    EXPECT_EQ(rec.Values(), std::string("nullopt"));
    EXPECT_TRUE(sent_chunks < 20);  // the client hung up early
    // The sender is a local of this scope: let its last task run first.
    ASSERT_TRUE(RunUntil([&] { return !server.IsOpen(connection); }));
    Settle(base::Milliseconds(50));
  }
  {  // silence: the answer comes when the time is over, once
    MockServer server;  // never answers
    ClientConfig config = ConfigFor(server);
    config.reasoning_efforts_timeout = base::Milliseconds(300);
    ChatCompletionClient client(config);
    EffortsRecorder rec;
    const base::TimeTicks start = base::TimeTicks::Now();
    client.FetchReasoningEfforts("test-model", rec.Callback());
    Settle(base::Milliseconds(100));
    EXPECT_FALSE(rec.done());
    ASSERT_TRUE(RunUntil([&] { return rec.done(); }));
    EXPECT_TRUE(base::TimeTicks::Now() - start >= base::Milliseconds(290));
    EXPECT_EQ(rec.Values(), std::string("nullopt"));
    Settle();
    EXPECT_EQ(rec.answers, 1);
  }
  // The time that is waited by default.
  EXPECT_EQ(ClientConfig().reasoning_efforts_timeout, base::Seconds(3));
  {  // a client that cannot send anything
    MockServer server;
    ClientConfig config = ConfigFor(server);
    config.api_key.clear();
    ChatCompletionClient client(config);
    EffortsRecorder rec;
    client.FetchReasoningEfforts("test-model", rec.Callback());
    EXPECT_FALSE(rec.done());
    ASSERT_TRUE(RunUntil([&] { return rec.done(); }));
    EXPECT_EQ(rec.Values(), std::string("nullopt"));
    EXPECT_TRUE(server.requests().empty());
  }
  {  // the client goes while the server is silent: one answer, from the destructor
    MockServer server;
    auto client = std::make_unique<ChatCompletionClient>(ConfigFor(server));
    EffortsRecorder rec;
    client->FetchReasoningEfforts("test-model", rec.Callback());
    ASSERT_TRUE(RunUntil([&] { return !server.requests().empty(); }));
    EXPECT_FALSE(rec.done());
    client.reset();
    EXPECT_EQ(rec.answers, 1);
    EXPECT_EQ(rec.Values(), std::string("nullopt"));
    Settle();
    EXPECT_EQ(rec.answers, 1);
  }
  {  // and one that has not been sent yet
    MockServer server;
    auto client = std::make_unique<ChatCompletionClient>(ConfigFor(server));
    EffortsRecorder rec;
    client->FetchReasoningEfforts("test-model", rec.Callback());
    client.reset();
    EXPECT_EQ(rec.answers, 1);
    Settle();
    EXPECT_EQ(rec.answers, 1);
  }
  {  // many at once, each answered once
    MockServer server;
    server.set_handler([&](const MockServer::Request& r) {
      server.SendJson(r.connection, 200, kProps);
    });
    ChatCompletionClient client(ConfigFor(server));
    std::vector<std::unique_ptr<EffortsRecorder>> recs;
    for (int i = 0; i < 4; ++i) {
      recs.push_back(std::make_unique<EffortsRecorder>());
      client.FetchReasoningEfforts("test-model", recs.back()->Callback());
    }
    ASSERT_TRUE(RunUntil([&] {
      for (auto& r : recs) if (!r->done()) return false;
      return true;
    }));
    Settle();
    for (auto& r : recs) {
      EXPECT_EQ(r->answers, 1);
      EXPECT_EQ(r->Values(), std::string("[none,low,high,xhigh]"));
    }
  }
}

/// Sustained concurrent streaming: many requests, all complete once.
MINISWE_TEST(Integration_ManyConcurrentStreams) {
  MockServer server;
  server.set_handler([&](const MockServer::Request& r) {
    SendSse(server, r.connection, fixtures::Utf8StreamEvents());
  });
  ChatCompletionClient client(ConfigFor(server));
  constexpr int kCount = 12;
  std::vector<std::unique_ptr<Recorder>> recs;
  for (int i = 0; i < kCount; ++i) {
    recs.push_back(std::make_unique<Recorder>());
    recs.back()->handle = client.StreamCompletion(SimpleRequest(), recs.back()->Delta(),
                                                  recs.back()->Completion());
  }
  ASSERT_TRUE(RunUntil([&] {
    for (auto& r : recs) if (!r->done()) return false;
    return true;
  }));
  for (auto& r : recs) {
    EXPECT_TRUE(r->result->ok());
    EXPECT_EQ(r->completions, 1);
  }
  Settle();
  for (auto& r : recs) EXPECT_EQ(r->completions, 1);
  EXPECT_EQ(client.active_requests(), size_t{0});
}

}  // namespace miniswe::testing
