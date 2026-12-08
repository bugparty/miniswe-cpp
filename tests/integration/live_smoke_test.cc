// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Opt-in smoke tests against a real provider. They do nothing unless
/// MINISWE_LIVE_TESTS=1, and they may consume paid API credits depending on the model.
///
///   MINISWE_LIVE_TESTS=1
///   MINISWE_LIVE_BASE_URL   e.g. https://openrouter.ai/api/v1
///   MINISWE_LIVE_MODEL      e.g. baidu/ernie-5.5-flash-preview:free
///   MINISWE_LIVE_API_KEY_ENV  name of the variable holding the key (default
///                             OPENROUTER_API_KEY); empty/unset key = unauthenticated
///
/// A passing run only shows that this one endpoint and model worked once; it is not a
/// compatibility claim for the provider in general.

#include <string>

#include "base/environment.h"
#include "base/json/json_reader.h"
#include "tests/integration/integration_util.h"

namespace miniswe::testing {
namespace {

struct LiveEnv {
  bool enabled = false;
  std::string base_url, model, key;
};

LiveEnv ReadLiveEnv() {
  auto env = base::Environment::Create();
  LiveEnv live;
  live.enabled = env->GetVar("MINISWE_LIVE_TESTS").value_or("") == "1";
  live.base_url = env->GetVar("MINISWE_LIVE_BASE_URL").value_or("");
  live.model = env->GetVar("MINISWE_LIVE_MODEL").value_or("");
  std::string key_env = env->GetVar("MINISWE_LIVE_API_KEY_ENV").value_or("OPENROUTER_API_KEY");
  live.key = env->GetVar(key_env).value_or("");
  return live;
}

bool Skip(const LiveEnv& live) {
  if (!live.enabled) {
    std::fprintf(stderr, "  skipped (set MINISWE_LIVE_TESTS=1 to run live tests)\n");
    return true;
  }
  if (live.base_url.empty() || live.model.empty()) {
    Fail(__FILE__, __LINE__, "MINISWE_LIVE_BASE_URL and MINISWE_LIVE_MODEL are required");
    return true;
  }
  return false;
}

ClientConfig LiveConfig(const LiveEnv& live) {
  ClientConfig config;
  config.base_url = live.base_url;
  config.api_key = live.key;
  config.allow_unauthenticated = live.key.empty();
  config.request_timeout = base::Seconds(120);
  config.header_timeout = base::Seconds(120);
  return config;
}

}  // namespace

MINISWE_TEST(Live_Completion) {
  LiveEnv live = ReadLiveEnv();
  if (Skip(live)) return;
  ChatCompletionClient client(LiveConfig(live));
  for (bool stream : {false, true}) {
    Recorder rec;
    ChatCompletionRequest request;
    request.model = live.model;
    request.messages.push_back(ChatMessage::User("Reply with the single word: pong"));
    request.max_completion_tokens = 400;
    rec.handle = stream ? client.StreamCompletion(std::move(request), rec.Delta(),
                                                  rec.Completion())
                        : client.CreateCompletion(std::move(request), rec.Completion());
    ASSERT_TRUE(RunUntil([&] { return rec.done(); }, base::Seconds(150)));
    if (!rec.result->ok()) {
      Fail(__FILE__, __LINE__, "live request failed: " + rec.result->error->message);
      return;
    }
    const std::string text = rec.result->completion->choices[0].message.Text();
    std::fprintf(stderr, "  %s reply: %s\n", stream ? "streaming" : "non-streaming",
                 text.c_str());
    EXPECT_TRUE(!text.empty());
    if (stream) EXPECT_TRUE(!rec.deltas.empty());
  }
}

MINISWE_TEST(Live_ToolCallRoundTrip) {
  LiveEnv live = ReadLiveEnv();
  if (Skip(live)) return;
  ChatCompletionClient client(LiveConfig(live));
  ChatCompletionRequest request;
  request.model = live.model;
  request.messages.push_back(ChatMessage::User(
      "Use the bash tool to run `echo hello`, then tell me what it printed."));
  ToolDefinition bash;
  bash.name = "bash";
  bash.description = "Execute a shell command.";
  bash.parameters = std::move(base::JSONReader::Read(
      R"({"type":"object","properties":{"command":{"type":"string"}},"required":["command"]})",
      base::JSON_PARSE_RFC)->GetDict());
  request.tools.push_back(std::move(bash));
  request.max_completion_tokens = 800;

  Recorder first;
  first.handle = client.StreamCompletion(request.Clone(), first.Delta(), first.Completion());
  ASSERT_TRUE(RunUntil([&] { return first.done(); }, base::Seconds(150)));
  if (!first.result->ok()) {
    Fail(__FILE__, __LINE__, "live request failed: " + first.result->error->message);
    return;
  }
  ChatMessage assistant = first.result->completion->choices[0].message.Clone();
  if (assistant.tool_calls.empty()) {
    std::fprintf(stderr, "  the model answered without calling the tool (allowed): %s\n",
                 assistant.Text().c_str());
    return;
  }
  const ToolCall& call = assistant.tool_calls[0];
  auto args = base::JSONReader::Read(call.arguments, base::JSON_PARSE_RFC);
  std::fprintf(stderr, "  tool call: %s %s\n", call.name.c_str(), call.arguments.c_str());
  EXPECT_EQ(call.name, std::string("bash"));
  EXPECT_TRUE(args && args->is_dict() && args->GetDict().FindString("command"));

  request.messages.push_back(assistant.Clone());
  request.messages.push_back(ChatMessage::Tool(call.id, "hello"));  // mock tool result
  Recorder second;
  second.handle = client.CreateCompletion(std::move(request), second.Completion());
  ASSERT_TRUE(RunUntil([&] { return second.done(); }, base::Seconds(150)));
  if (!second.result->ok()) {
    Fail(__FILE__, __LINE__, "live follow-up failed: " + second.result->error->message);
    return;
  }
  std::fprintf(stderr, "  final: %s\n", second.result->completion->choices[0].message.Text().c_str());
  EXPECT_TRUE(!second.result->completion->choices[0].message.Text().empty());
}

}  // namespace miniswe::testing
