// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A scripted model that streams its replies, on a MockServer.

#ifndef MINISWE_TESTS_INTEGRATION_MOCK_MODEL_H_
#define MINISWE_TESTS_INTEGRATION_MOCK_MODEL_H_

#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "base/json/json_writer.h"
#include "tests/integration/mock_server.h"
#include "tests/loop_util.h"

namespace miniswe::testing {

struct Reply {
  int status = 200;
  std::string text;
  std::vector<std::pair<std::string, std::string>> calls;  ///< name and arguments
  std::string finish;
  bool hang = false;  ///< send the text and then nothing more
};

inline Reply Text(const std::string& text) {
  return {.text = text, .finish = "stop"};
}
inline Reply Calls(std::vector<std::pair<std::string, std::string>> calls,
                   const std::string& finish = "tool_calls") {
  return {.calls = std::move(calls), .finish = finish};
}

struct MockModel {
  MockModel() {
    server.set_handler([this](const MockServer::Request& request) {
      Reply reply = script.empty() ? Reply{.status = 401} : script.front();
      if (!script.empty()) script.pop_front();
      Send(request.connection, reply);
      Poke();
    });
  }

  void Send(int connection, const Reply& reply) {
    if (reply.status != 200) {
      server.SendJson(connection, reply.status, R"({"error":{"message":"scripted error"}})");
      return;
    }
    server.StartSse(connection);
    base::DictValue delta = base::DictValue().Set("role", "assistant");
    if (!reply.text.empty()) delta.Set("content", reply.text);
    Chunk(connection, std::move(delta), "");
    if (reply.hang) return;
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
};

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_INTEGRATION_MOCK_MODEL_H_
