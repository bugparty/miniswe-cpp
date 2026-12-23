// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A scripted model that streams its replies, on a MockServer.

#ifndef MINISWE_TESTS_INTEGRATION_MOCK_MODEL_H_
#define MINISWE_TESTS_INTEGRATION_MOCK_MODEL_H_

#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/json/json_writer.h"
#include "base/values.h"
#include "tests/integration/mock_server.h"
#include "tests/loop_util.h"

namespace miniswe::testing {

struct Reply {
  int status = 200;
  std::string text;
  std::vector<std::pair<std::string, std::string>> calls;  ///< name and arguments
  std::string finish;
  bool hang = false;  ///< send the text and then nothing more
  /// Reported in a last chunk without choices, when set.
  std::optional<int64_t> prompt_tokens;
  std::optional<int64_t> completion_tokens;
  std::optional<double> cost;
  std::string error;         ///< the message of an error status; default "scripted error"
  std::string stream_error;  ///< an error object after the text, inside the stream
  std::vector<std::string> more_text;  ///< sent after |text|, each in its own chunk
  std::vector<std::string> thinking;   ///< `reasoning_content` chunks, sent before |text|
};

inline Reply Text(const std::string& text) {
  return {.text = text, .finish = "stop"};
}
inline Reply Calls(std::vector<std::pair<std::string, std::string>> calls,
                   const std::string& finish = "tool_calls") {
  return {.calls = std::move(calls), .finish = finish};
}

/// A call of the `bash` tool: its name and arguments.
inline std::pair<std::string, std::string> Bash(const std::string& command) {
  return {"bash", *base::WriteJson(base::DictValue().Set("command", command))};
}

/// A reply that streams its text and then waits; the test ends it with End().
inline Reply Hang(const std::string& text) {
  Reply reply = Text(text);
  reply.hang = true;
  return reply;
}

struct MockModel {
  std::optional<int> hung;  ///< the connection of a reply that hangs

  MockModel() {
    server.set_handler([this](const MockServer::Request& request) {
      if (request.method == "GET") {  // a server that has nothing to say of its model
        server.SendJson(request.connection, 404, "{}");
        Poke();
        return;
      }
      Reply reply = script.empty() ? Reply{.status = 401} : script.front();
      if (!script.empty()) script.pop_front();
      Send(request.connection, reply);
      Poke();
    });
  }

  /// Answers GET requests with |body| and counts them in |gets|; the chat requests go to
  /// the script as before.
  void ServeProps(const std::string& body, int status = 200) {
    server.set_handler([this, body, status](const MockServer::Request& request) {
      if (request.method == "GET") {
        ++gets;
        server.SendJson(request.connection, status, body);
        Poke();
        return;
      }
      Reply reply = script.empty() ? Reply{.status = 401} : script.front();
      if (!script.empty()) script.pop_front();
      Send(request.connection, reply);
      Poke();
    });
  }

  void Send(int connection, const Reply& reply) {
    if (reply.status != 200) {
      server.SendJson(connection, reply.status,
                      *base::WriteJson(base::DictValue().Set(
                          "error", base::DictValue().Set(
                                       "message", reply.error.empty() ? "scripted error"
                                                                      : reply.error))));
      return;
    }
    server.StartSse(connection);
    base::DictValue delta = base::DictValue().Set("role", "assistant");
    if (!reply.thinking.empty()) {
      Chunk(connection, std::move(delta), "");
      for (const std::string& text : reply.thinking)
        Chunk(connection, base::DictValue().Set("reasoning_content", text), "");
      delta = base::DictValue();
    }
    if (!reply.text.empty()) delta.Set("content", reply.text);
    Chunk(connection, std::move(delta), "");
    for (const std::string& text : reply.more_text)
      Chunk(connection, base::DictValue().Set("content", text), "");
    if (reply.hang) {
      hung = connection;
      return;
    }
    Finish(connection, reply);
  }

  /// Ends the reply that is hanging: its calls, finish reason and usage (not its text, which
  /// was sent). The hanging reply must have been taken from the script by a request.
  void FinishHung(const Reply& reply) {
    CHECK(hung.has_value());
    const int connection = *hung;
    hung.reset();
    Finish(connection, reply);
    Poke();
  }

  void Finish(int connection, const Reply& reply) {
    if (!reply.stream_error.empty()) {
      server.SendChunk(connection,
                       "data: " +
                           *base::WriteJson(base::DictValue().Set(
                               "error", base::DictValue().Set("message", reply.stream_error))) +
                           "\n\n");
      server.EndChunks(connection);
      return;
    }
    for (size_t i = 0; i < reply.calls.size(); ++i) {
      Chunk(connection,
            base::DictValue().Set(
                "tool_calls",
                base::ListValue().Append(
                    base::DictValue()
                        .Set("index", static_cast<int>(i))
                        .Set("id", "call_" + std::to_string(++next_id))
                        .Set("type", "function")
                        .Set("function", base::DictValue()
                                             .Set("name", reply.calls[i].first)
                                             .Set("arguments", reply.calls[i].second)))),
            "");
    }
    Chunk(connection, base::DictValue(), reply.finish);
    if (reply.prompt_tokens || reply.completion_tokens || reply.cost) {
      base::DictValue usage;
      const int64_t prompt = reply.prompt_tokens.value_or(0);
      const int64_t completion = reply.completion_tokens.value_or(0);
      usage.Set("prompt_tokens", static_cast<double>(prompt));
      usage.Set("completion_tokens", static_cast<double>(completion));
      usage.Set("total_tokens", static_cast<double>(prompt + completion));
      if (reply.cost) usage.Set("cost", *reply.cost);
      server.SendChunk(connection,
                       "data: " +
                           *base::WriteJson(base::DictValue()
                                                .Set("id", "r")
                                                .Set("model", "mock")
                                                .Set("choices", base::ListValue())
                                                .Set("usage", std::move(usage))) +
                           "\n\n");
    }
    server.SendChunk(connection, "data: [DONE]\n\n");
    server.EndChunks(connection);
  }

  void Chunk(int connection, base::DictValue delta, const std::string& finish) {
    base::DictValue choice = base::DictValue().Set("index", 0).Set("delta", std::move(delta));
    if (!finish.empty()) choice.Set("finish_reason", finish);
    const base::DictValue chunk =
        base::DictValue().Set("id", "r").Set("model", "mock").Set(
            "choices", base::ListValue().Append(std::move(choice)));
    server.SendChunk(connection, "data: " + *base::WriteJson(chunk) + "\n\n");
  }

  MockServer server;
  std::deque<Reply> script;
  int next_id = 0;
  int gets = 0;  ///< what ServeProps() answered
};

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_INTEGRATION_MOCK_MODEL_H_
