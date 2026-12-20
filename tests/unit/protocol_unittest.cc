// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Request encoder, response decoder, stream accumulator and client configuration.

#include <string>
#include <vector>

#include "base/json/json_reader.h"
#include "base/values.h"
#include "miniswe/model/openai/chat_completion_client.h"
#include "miniswe/model/openai/chat_completion_decoder.h"
#include "miniswe/model/openai/chat_completion_encoder.h"
#include "miniswe/model/openai/model_info.h"
#include "miniswe/model/openai/stream_accumulator.h"
#include "tests/fixtures/stream_fixtures.h"
#include "tests/test_util.h"
#include "miniswe/transport/sse_decoder.h"

namespace miniswe::openai {
namespace {

base::DictValue Parse(const std::string& json) {
  auto value = base::JSONReader::Read(json, base::JSON_PARSE_RFC);
  CHECK(value && value->is_dict()) << json;
  return std::move(value->GetDict());
}

base::DictValue Encode(const ChatCompletionRequest& request) {
  auto json = EncodeRequest(request);
  CHECK(json.has_value()) << json.error().message;
  return Parse(*json);
}

ChatCompletionRequest BasicRequest() {
  ChatCompletionRequest request;
  request.model = "example-model";
  request.messages.push_back(ChatMessage::System("You are a helpful assistant."));
  request.messages.push_back(ChatMessage::User("Hello"));
  return request;
}

ToolDefinition BashTool() {
  ToolDefinition tool;
  tool.name = "bash";
  tool.description = "Execute a shell command.";
  tool.parameters = Parse(
      R"({"type":"object","properties":{"command":{"type":"string"}},"required":["command"]})");
  return tool;
}

}  // namespace

// ----------------------------------------------------------------- encoder

MINISWE_TEST(Encoder_Basic) {
  base::DictValue body = Encode(BasicRequest());
  EXPECT_EQ(*body.FindString("model"), std::string("example-model"));
  EXPECT_EQ(body.FindBool("stream").value_or(true), false);
  const base::ListValue* messages = body.FindList("messages");
  ASSERT_TRUE(messages && messages->size() == 2);
  EXPECT_EQ(*(*messages)[0].GetDict().FindString("role"), std::string("system"));
  EXPECT_EQ(*(*messages)[1].GetDict().FindString("content"), std::string("Hello"));
  EXPECT_FALSE(body.contains("temperature"));
  EXPECT_FALSE(body.contains("tools"));
}

MINISWE_TEST(Encoder_RolesAndOptionalFields) {
  ChatCompletionRequest request = BasicRequest();
  request.messages.insert(request.messages.begin(),
                          ChatMessage::Developer("be terse"));
  request.messages.push_back(ChatMessage::Assistant("Hi"));
  request.messages.push_back(ChatMessage::User("again"));
  request.temperature = 0.25;
  request.top_p = 0.9;
  request.max_completion_tokens = 100;
  request.max_tokens = 50;
  request.n = 2;
  request.stop = {"END"};
  base::DictValue body = Encode(request);
  EXPECT_EQ(*(*body.FindList("messages"))[0].GetDict().FindString("role"),
            std::string("developer"));
  EXPECT_TRUE(*body.FindDouble("temperature") == 0.25);
  EXPECT_EQ(*body.FindInt("max_completion_tokens"), 100);
  EXPECT_EQ(*body.FindInt("max_tokens"), 50);
  EXPECT_EQ(*body.FindInt("n"), 2);
  EXPECT_EQ(body.FindList("stop")->size(), size_t{1});
}

MINISWE_TEST(Encoder_ToolsToolChoiceAndToolConversation) {
  ChatCompletionRequest request = BasicRequest();
  request.tools.push_back(BashTool());
  request.tool_choice = ToolChoice{ToolChoice::Mode::kFunction, "bash"};
  request.parallel_tool_calls = false;
  ToolCall call;
  call.id = "call_1";
  call.name = "bash";
  call.arguments = "{\"command\":\"ls\"}";
  request.messages.push_back(ChatMessage::AssistantToolCalls({call}));
  request.messages.push_back(ChatMessage::Tool("call_1", "file.txt"));
  base::DictValue body = Encode(request);

  const base::DictValue& tool = (*body.FindList("tools"))[0].GetDict();
  EXPECT_EQ(*tool.FindString("type"), std::string("function"));
  EXPECT_EQ(*tool.FindDict("function")->FindString("name"), std::string("bash"));
  EXPECT_TRUE(tool.FindDict("function")->FindDict("parameters") != nullptr);
  EXPECT_EQ(*body.FindDict("tool_choice")->FindDict("function")->FindString("name"),
            std::string("bash"));
  EXPECT_EQ(body.FindBool("parallel_tool_calls").value_or(true), false);

  const base::ListValue& messages = *body.FindList("messages");
  const base::DictValue& assistant = messages[2].GetDict();
  EXPECT_TRUE(assistant.Find("content")->is_none());  // explicit null
  const base::DictValue& sent =
      (*assistant.FindList("tool_calls"))[0].GetDict();
  EXPECT_EQ(*sent.FindString("id"), std::string("call_1"));
  // Arguments stay the exact string.
  EXPECT_EQ(*sent.FindDict("function")->FindString("arguments"),
            std::string("{\"command\":\"ls\"}"));
  const base::DictValue& tool_message = messages[3].GetDict();
  EXPECT_EQ(*tool_message.FindString("role"), std::string("tool"));
  EXPECT_EQ(*tool_message.FindString("tool_call_id"), std::string("call_1"));
}

MINISWE_TEST(Encoder_ToolChoiceModes) {
  for (auto [mode, text] : {std::pair{ToolChoice::Mode::kAuto, "auto"},
                            std::pair{ToolChoice::Mode::kNone, "none"},
                            std::pair{ToolChoice::Mode::kRequired, "required"}}) {
    ChatCompletionRequest request = BasicRequest();
    request.tool_choice = ToolChoice{mode, ""};
    base::DictValue body = Encode(request);
    EXPECT_EQ(*body.FindString("tool_choice"), std::string(text));
  }
}

MINISWE_TEST(Encoder_StreamingAndUsageOption) {
  ChatCompletionRequest request = BasicRequest();
  request.stream = true;
  request.stream_include_usage = true;
  base::DictValue body = Encode(request);
  EXPECT_EQ(body.FindBool("stream").value_or(false), true);
  EXPECT_EQ(body.FindDict("stream_options")->FindBool("include_usage").value_or(false),
            true);
}

MINISWE_TEST(Encoder_ReasoningEffort) {
  // Absent unless set, so a request is as before.
  base::DictValue plain = Encode(BasicRequest());
  EXPECT_FALSE(plain.contains("reasoning_effort"));
  ChatCompletionRequest request = BasicRequest();
  request.reasoning_effort = "high";
  EXPECT_EQ(*Encode(request).FindString("reasoning_effort"), std::string("high"));
  EXPECT_NE(EncodeRequest(request)->find("\"reasoning_effort\":\"high\""), std::string::npos);
  request.reasoning_effort = "none";  // sent as given
  EXPECT_EQ(*Encode(request).FindString("reasoning_effort"), std::string("none"));
  // The same key in extra_body is a conflict, as for the other typed fields.
  request.extra_body.Set("reasoning_effort", "low");
  auto result = EncodeRequest(request);
  EXPECT_FALSE(result.has_value());
  if (!result.has_value()) {
    EXPECT_TRUE(result.error().category == ErrorCategory::kInvalidRequest);
  }
  // Without the typed field the extension is still allowed, and Clone() keeps the field.
  ChatCompletionRequest unset = BasicRequest();
  unset.extra_body.Set("reasoning_effort", "low");
  EXPECT_TRUE(EncodeRequest(unset).has_value());
  ChatCompletionRequest typed = BasicRequest();
  typed.reasoning_effort = "medium";
  EXPECT_EQ(typed.Clone().reasoning_effort, std::optional<std::string>("medium"));
}

MINISWE_TEST(ModelInfo_Urls) {
  const GURL openrouter("https://openrouter.ai/api/v1/chat/completions");
  EXPECT_EQ(ModelInfoUrl(openrouter, "anthropic/claude-opus").spec(),
            std::string("https://openrouter.ai/api/v1/model/anthropic/claude-opus"));
  EXPECT_EQ(ModelInfoUrl(GURL("https://eu.openrouter.ai/v1/chat/completions?a=1#b"),
                                "m")
                .spec(),
            std::string("https://eu.openrouter.ai/v1/model/m"));
  // What is not a path character is escaped, and cannot start a query.
  const GURL odd = ModelInfoUrl(openrouter, "a b?c#d");
  EXPECT_FALSE(odd.has_query());
  EXPECT_FALSE(odd.has_ref());
  EXPECT_EQ(odd.path(), std::string("/api/v1/model/a%20b%3Fc%23d"));
  // Any other server is asked at its root.
  EXPECT_EQ(ModelInfoUrl(GURL("http://127.0.0.1:8080/v1/chat/completions?x=1"), "m")
                .spec(),
            std::string("http://127.0.0.1:8080/props"));
  EXPECT_EQ(ModelInfoUrl(GURL("https://example.com/openrouter.ai/chat/completions"), "m")
                .spec(),
            std::string("https://example.com/props"));
  // Only openrouter.ai and its subdomains are OpenRouter.
  const GURL lookalike =
      ModelInfoUrl(GURL("https://notopenrouter.ai/v1/chat/completions"), "m");
  EXPECT_EQ(lookalike.path(), std::string("/props"));
  const GURL suffix =
      ModelInfoUrl(GURL("https://openrouter.ai.example.com/v1/chat/completions"), "m");
  EXPECT_EQ(suffix.path(), std::string("/props"));
}

std::string Joined(const std::optional<ModelInfo>& info) {
  if (!info) return "nullopt";
  std::string out;
  for (const std::string& value : info->values) out += (out.empty() ? "" : ",") + value;
  return "[" + out + "]";
}

std::string OpenRouter(const std::string& reasoning) {
  return R"({"data":{"id":"a/b")" + (reasoning.empty() ? "" : ",\"reasoning\":" + reasoning) +
         "}}";
}

MINISWE_TEST(ModelInfo_OpenRouter) {
  auto parse = [](const std::string& json) { return Joined(ParseModelInfo(Parse(json))); };
  // The list comes highest first and is turned around; off is there unless mandatory.
  EXPECT_EQ(parse(OpenRouter(R"({"supported_efforts":["xhigh","high","low","minimal"]})")),
            std::string("[none,minimal,low,high,xhigh]"));
  EXPECT_EQ(parse(OpenRouter(R"({"supported_efforts":["high","medium","low"],"mandatory":true})")),
            std::string("[low,medium,high]"));
  // null: any level; omitted: the default and off; none at all: the default.
  EXPECT_EQ(parse(OpenRouter(R"({"supported_efforts":null})")),
            std::string("[none,minimal,low,medium,high,xhigh,max]"));
  EXPECT_EQ(parse(OpenRouter(R"({"supported_efforts":null,"mandatory":true})")),
            std::string("[minimal,low,medium,high,xhigh,max]"));
  EXPECT_EQ(parse(OpenRouter("{}")), std::string("[none]"));
  EXPECT_EQ(parse(OpenRouter(R"({"mandatory":true})")), std::string("[]"));
  EXPECT_EQ(parse(OpenRouter("")), std::string("[]"));
  EXPECT_EQ(parse(OpenRouter("null")), std::string("[]"));
  // A known set without a level is an empty list; other words, repeats and "none" in
  // the list are dropped or counted once.
  EXPECT_EQ(parse(OpenRouter(R"({"supported_efforts":[],"mandatory":true})")),
            std::string("[]"));
  EXPECT_EQ(parse(OpenRouter(R"({"supported_efforts":["turbo","high","high","none",3]})")),
            std::string("[none,high]"));
  EXPECT_EQ(parse(OpenRouter(R"({"supported_efforts":"high"})")), std::string("nullopt"));
  // The shape of the reply is not OpenRouter's.
  EXPECT_EQ(parse(R"({"data":{"reasoning":{"supported_efforts":["low"]}}})"),
            std::string("nullopt"));
  EXPECT_EQ(parse(R"({"data":[]})"), std::string("nullopt"));
  EXPECT_EQ(parse("{}"), std::string("nullopt"));
}

MINISWE_TEST(ModelInfo_LlamaServer) {
  auto parse = [](const std::string& json) { return Joined(ParseModelInfo(Parse(json))); };
  EXPECT_EQ(parse(R"({"chat_template_caps":{"reasoning_effort_levels":["low","high","xhigh"]}})"),
            std::string("[none,low,high,xhigh]"));
  EXPECT_EQ(parse(R"({"chat_template_caps":{"reasoning_effort_levels":["xhigh","low","bogus"]},
                      "model_path":"x"})"),
            std::string("[none,low,xhigh]"));
  EXPECT_EQ(parse(R"({"chat_template_caps":{"reasoning_effort_levels":[]}})"),
            std::string("[none]"));
  // Caps without the key, or of another shape, do not tell.
  EXPECT_EQ(parse(R"({"chat_template_caps":{"supports_tools":true}})"), std::string("nullopt"));
  EXPECT_EQ(parse(R"({"chat_template_caps":{"reasoning_effort_levels":"low"}})"),
            std::string("nullopt"));
  EXPECT_EQ(parse(R"({"chat_template_caps":[]})"), std::string("nullopt"));
  EXPECT_EQ(parse(R"({"model_path":"x"})"), std::string("nullopt"));
}

/// The window of the reply: a number, "none" if the reply tells nothing, "no window" if it
/// tells the values only.
std::string WindowOf(const std::string& json) {
  const std::optional<ModelInfo> info = ParseModelInfo(Parse(json));
  if (!info) return "none";
  return info->context_window ? std::to_string(*info->context_window) : "no window";
}

MINISWE_TEST(ModelInfo_ContextWindow) {
  // llama-server: what one slot has.
  EXPECT_EQ(WindowOf(R"({"default_generation_settings":{"n_ctx":262144}})"), std::string("262144"));
  // With the values in the same reply, which stay what they were.
  const std::string both =
      R"({"chat_template_caps":{"reasoning_effort_levels":["low"]},
          "default_generation_settings":{"n_ctx":8192}})";
  EXPECT_EQ(WindowOf(both), std::string("8192"));
  EXPECT_EQ(Joined(ParseModelInfo(Parse(both))), std::string("[none,low]"));
  // Only the window: the values are not known, which is not the same as none.
  const std::optional<ModelInfo> only =
      ParseModelInfo(Parse(R"({"default_generation_settings":{"n_ctx":4096}})"));
  ASSERT_TRUE(only.has_value());
  EXPECT_FALSE(only->values_known);
  // OpenRouter: context_length of the model, with or without the reasoning part.
  EXPECT_EQ(WindowOf(R"({"data":{"id":"a/b","context_length":128000}})"), std::string("128000"));
  EXPECT_EQ(WindowOf(OpenRouter(R"({"supported_efforts":["low"]})")), std::string("no window"));
  const std::optional<ModelInfo> router = ParseModelInfo(
      Parse(R"({"data":{"id":"a/b","context_length":1000000,"reasoning":{"mandatory":true}}})"));
  ASSERT_TRUE(router.has_value());
  EXPECT_TRUE(router->values_known);
  EXPECT_EQ(*router->context_window, 1000000);
  // What is not a positive whole number is no window; with nothing else the reply tells
  // nothing.
  for (const char* bad : {"0", "-1", "1.5", "\"8192\"", "null", "true", "1e300", "[]"}) {
    EXPECT_EQ(WindowOf(std::string(R"({"default_generation_settings":{"n_ctx":)") + bad + "}}"),
              std::string("none"));
  }
  EXPECT_EQ(WindowOf(R"({"default_generation_settings":[]})"), std::string("none"));
  // OpenRouter's reply without a reasoning part tells the values (none), but no window.
  EXPECT_EQ(WindowOf(R"({"data":{"id":"a/b","context_length":0}})"), std::string("no window"));
}

MINISWE_TEST(Encoder_ExtraBodyIsMergedButNeverOverwrites) {
  ChatCompletionRequest request = BasicRequest();
  request.extra_body = Parse(R"({"top_k":40,"provider":{"order":["a"]}})");
  base::DictValue body = Encode(request);
  EXPECT_EQ(*body.FindInt("top_k"), 40);
  EXPECT_TRUE(body.FindDict("provider") != nullptr);

  // A key the client writes is a conflict, even when the typed field is a default.
  for (const char* key : {"model", "messages", "stream"}) {
    ChatCompletionRequest conflicting = BasicRequest();
    conflicting.extra_body.Set(key, "x");
    auto result = EncodeRequest(conflicting);
    EXPECT_FALSE(result.has_value());
    if (!result.has_value()) {
      EXPECT_TRUE(result.error().category == ErrorCategory::kInvalidRequest);
    }
  }
  ChatCompletionRequest typed = BasicRequest();
  typed.temperature = 0.5;
  typed.extra_body.Set("temperature", 2.0);
  EXPECT_FALSE(EncodeRequest(typed).has_value());
  // ... but an extension for an unset typed field is allowed.
  ChatCompletionRequest unset = BasicRequest();
  unset.extra_body.Set("temperature", 2.0);
  EXPECT_TRUE(EncodeRequest(unset).has_value());
}

MINISWE_TEST(Encoder_RejectsInvalidRequests) {
  ChatCompletionRequest no_model = BasicRequest();
  no_model.model.clear();
  EXPECT_FALSE(EncodeRequest(no_model).has_value());

  ChatCompletionRequest no_messages = BasicRequest();
  no_messages.messages.clear();
  EXPECT_FALSE(EncodeRequest(no_messages).has_value());

  ChatCompletionRequest tool_without_id = BasicRequest();
  tool_without_id.messages.push_back(ChatMessage::Tool("", "x"));
  EXPECT_FALSE(EncodeRequest(tool_without_id).has_value());

  ChatCompletionRequest empty_assistant = BasicRequest();
  ChatMessage assistant;
  assistant.role = Role::kAssistant;
  empty_assistant.messages.push_back(std::move(assistant));
  EXPECT_FALSE(EncodeRequest(empty_assistant).has_value());

  ChatCompletionRequest usage_without_stream = BasicRequest();
  usage_without_stream.stream_include_usage = true;
  EXPECT_FALSE(EncodeRequest(usage_without_stream).has_value());

  ChatCompletionRequest nameless_tool = BasicRequest();
  nameless_tool.tools.push_back(ToolDefinition());
  EXPECT_FALSE(EncodeRequest(nameless_tool).has_value());
}

// ----------------------------------------------------------------- decoder

MINISWE_TEST(Decoder_NormalCompletion) {
  auto result = DecodeCompletion(fixtures::kNonStreamingText);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->id, std::string("chatcmpl-1"));
  EXPECT_EQ(result->model, std::string("m"));
  EXPECT_TRUE(result->created && *result->created == 1700000000);
  EXPECT_TRUE(result->system_fingerprint && *result->system_fingerprint == "fp");
  ASSERT_TRUE(result->choices.size() == 1);
  EXPECT_EQ(result->choices[0].message.Text(), std::string("Hello!"));
  EXPECT_TRUE(result->choices[0].finish_reason == FinishReason::kStop);
  ASSERT_TRUE(result->usage.has_value());
  EXPECT_TRUE(result->usage->total_tokens && *result->usage->total_tokens == 11);
  EXPECT_FALSE(result->usage->cached_tokens.has_value());  // unknown, not zero
}

MINISWE_TEST(Decoder_MissingUsageStaysUnknown) {
  auto result = DecodeCompletion(
      R"({"choices":[{"message":{"role":"assistant","content":"x"},"finish_reason":"stop"}]})");
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(result->usage.has_value());
  EXPECT_EQ(result->choices[0].index, 0);
}

MINISWE_TEST(Decoder_UsageDetails) {
  auto result = DecodeCompletion(
      R"({"choices":[],"usage":{"prompt_tokens":10,"completion_tokens":4,"total_tokens":14,
      "prompt_tokens_details":{"cached_tokens":6},
      "completion_tokens_details":{"reasoning_tokens":3},"cost":0.5}})");
  ASSERT_TRUE(result.has_value() && result->usage);
  EXPECT_TRUE(*result->usage->cached_tokens == 6);
  EXPECT_TRUE(*result->usage->reasoning_tokens == 3);
  EXPECT_TRUE(*result->usage->cost == 0.5);
}

MINISWE_TEST(Decoder_ToolCallsAndNullContent) {
  auto result = DecodeCompletion(fixtures::kNonStreamingToolCall);
  ASSERT_TRUE(result.has_value());
  const ChatMessage& message = result->choices[0].message;
  EXPECT_FALSE(message.content.has_value());
  ASSERT_TRUE(message.tool_calls.size() == 1);
  EXPECT_EQ(message.tool_calls[0].id, std::string("call_1"));
  EXPECT_EQ(message.tool_calls[0].arguments, std::string("{\"command\":\"echo hi\"}"));
  EXPECT_TRUE(result->choices[0].finish_reason == FinishReason::kToolCalls);
}

MINISWE_TEST(Decoder_ArgumentsGivenAsObjectBecomeAString) {
  auto result = DecodeCompletion(
      R"({"choices":[{"message":{"role":"assistant","content":null,"tool_calls":[
      {"id":"1","function":{"name":"f","arguments":{"a":1}}}]},"finish_reason":"tool_calls"}]})");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->choices[0].message.tool_calls[0].arguments, std::string("{\"a\":1}"));
}

MINISWE_TEST(Decoder_MultipleChoicesAndUnknownFields) {
  auto result = DecodeCompletion(
      R"({"id":"i","choices":[
        {"index":0,"message":{"role":"assistant","content":"a","annotations":[1]},"finish_reason":"length","logprobs":null},
        {"index":1,"message":{"role":"assistant","content":"b"},"finish_reason":"made_up"}],
        "provider":"x","service_tier":"auto"})");
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->choices.size() == 2);
  EXPECT_TRUE(result->choices[0].finish_reason == FinishReason::kLength);
  EXPECT_TRUE(result->choices[1].finish_reason == FinishReason::kUnknown);
  EXPECT_EQ(result->choices[1].finish_reason_raw, std::string("made_up"));
  EXPECT_TRUE(result->extra.contains("provider"));
  EXPECT_TRUE(result->choices[0].extra.contains("logprobs"));
  EXPECT_TRUE(result->choices[0].message.extra.contains("annotations"));
  EXPECT_TRUE(result->service_tier && *result->service_tier == "auto");
}

MINISWE_TEST(Decoder_ReasoningIsSeparateFromContent) {
  for (const char* key : {"reasoning_content", "reasoning"}) {
    auto result = DecodeCompletion(std::string(
        R"({"choices":[{"message":{"role":"assistant","content":"answer",")") + key +
        R"(":"because"},"finish_reason":"stop"}]})");
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->choices[0].message.Text(), std::string("answer"));
    EXPECT_TRUE(result->choices[0].message.reasoning_content == "because");
  }
}

MINISWE_TEST(Decoder_ErrorsDoNotCrash) {
  EXPECT_TRUE(DecodeCompletion("not json").error().category == ErrorCategory::kJsonParse);
  EXPECT_TRUE(DecodeCompletion("[1]").error().category == ErrorCategory::kJsonParse);
  EXPECT_TRUE(DecodeCompletion("{}").error().category == ErrorCategory::kJsonParse);
  EXPECT_TRUE(DecodeCompletion(R"({"choices":{}})").error().category ==
              ErrorCategory::kJsonParse);
  EXPECT_TRUE(DecodeCompletion(R"({"choices":[{"index":0}]})").error().category ==
              ErrorCategory::kJsonParse);
  EXPECT_TRUE(DecodeCompletion("").error().category == ErrorCategory::kJsonParse);

  auto provider = DecodeCompletion(
      R"({"error":{"message":"bad key","type":"invalid_request_error","code":"invalid_api_key"}})");
  ASSERT_TRUE(!provider.has_value());
  EXPECT_TRUE(provider.error().category == ErrorCategory::kProviderApi);
  EXPECT_EQ(provider.error().provider_code, std::string("invalid_api_key"));
  EXPECT_EQ(provider.error().provider_message, std::string("bad key"));
  auto numeric = DecodeCompletion(R"({"error":{"message":"x","code":429}})");
  EXPECT_EQ(numeric.error().provider_code, std::string("429"));
}

MINISWE_TEST(Decoder_Chunk) {
  auto chunk = DecodeChunk(
      R"({"id":"c","model":"m","choices":[{"index":0,"delta":{"role":"assistant","content":"x",
      "tool_calls":[{"index":2,"id":"i","function":{"name":"n","arguments":"{"}}]},"finish_reason":null}]})");
  ASSERT_TRUE(chunk.has_value());
  ASSERT_TRUE(chunk->choices.size() == 1);
  EXPECT_EQ(chunk->choices[0].content, std::string("x"));
  EXPECT_TRUE(chunk->choices[0].role == Role::kAssistant);
  ASSERT_TRUE(chunk->choices[0].tool_calls.size() == 1);
  EXPECT_TRUE(*chunk->choices[0].tool_calls[0].index == 2);
  EXPECT_TRUE(chunk->choices[0].finish_reason_raw.empty());

  auto in_band = DecodeChunk(R"({"error":{"message":"overloaded","code":"server_error"}})");
  ASSERT_TRUE(in_band.has_value());
  EXPECT_TRUE(in_band->error.has_value());
  EXPECT_FALSE(DecodeChunk("{").has_value());
}

// ------------------------------------------------------------- accumulator

namespace {

struct StreamRun {
  ChatCompletion completion;
  std::vector<ChatCompletionDelta> deltas;
  bool done = false;
  std::optional<ChatError> error;
  bool finished = false;
};

/// Feeds |sse| to the decoder and accumulator in pieces of |chunk| bytes.
StreamRun RunStream(const std::string& sse, size_t chunk) {
  StreamRun run;
  SseDecoder decoder;
  StreamAccumulator accumulator;
  for (size_t i = 0; i < sse.size(); i += chunk) {
    decoder.Feed(base::as_byte_span(sse.substr(i, chunk)));
    for (SseEvent& event : decoder.TakeEvents()) {
      if (event.data == "[DONE]") {
        run.done = true;
        continue;
      }
      auto parsed = DecodeChunk(event.data);
      CHECK(parsed.has_value()) << event.data;
      auto deltas = accumulator.AddChunk(std::move(*parsed));
      if (!deltas.has_value()) {
        run.error = deltas.error();
        break;
      }
      for (auto& d : *deltas) run.deltas.push_back(std::move(d));
    }
  }
  decoder.Finish();
  run.completion = accumulator.Snapshot();
  run.finished = accumulator.all_choices_finished();
  return run;
}

}  // namespace

MINISWE_TEST(Accumulator_TextReasoningUsageAndFinish) {
  StreamRun run = RunStream(fixtures::Join(fixtures::TextStreamEvents()), 1000);
  EXPECT_TRUE(run.done);
  ASSERT_TRUE(run.completion.choices.size() == 1);
  const Choice& choice = run.completion.choices[0];
  EXPECT_EQ(choice.message.Text(), std::string("Hello \xC3\xA9\xE4\xB8\x96\xF0\x9F\x98\x80"));
  EXPECT_TRUE(choice.message.reasoning_content == "think");
  EXPECT_TRUE(choice.finish_reason == FinishReason::kStop);
  EXPECT_TRUE(run.completion.usage && *run.completion.usage->prompt_tokens == 5);
  EXPECT_TRUE(*run.completion.usage->cached_tokens == 2);
  EXPECT_EQ(run.completion.id, std::string("c1"));
  // The usage-only chunk yields a delta with no choice.
  ASSERT_TRUE(!run.deltas.empty());
  EXPECT_EQ(run.deltas.back().choice_index, -1);
  EXPECT_TRUE(run.deltas.back().usage.has_value());
  // Reasoning never leaks into content deltas.
  for (const auto& d : run.deltas) {
    EXPECT_TRUE(d.reasoning_content.empty() || d.content.empty());
  }
}

MINISWE_TEST(Accumulator_FragmentedInterleavedToolCallsAndChoices) {
  StreamRun run = RunStream(fixtures::Join(fixtures::ToolStreamEvents()), 1000);
  ASSERT_TRUE(run.completion.choices.size() == 2);
  const Choice& first = run.completion.choices[0];
  ASSERT_TRUE(first.message.tool_calls.size() == 2);
  EXPECT_EQ(first.message.tool_calls[0].id, std::string("call_a"));
  EXPECT_EQ(first.message.tool_calls[0].name, std::string("bash"));  // "ba"+"sh"
  EXPECT_EQ(first.message.tool_calls[0].arguments,
            std::string("{\"command\": \"ls -l\"}"));
  EXPECT_EQ(first.message.tool_calls[1].id, std::string("call_b"));
  EXPECT_EQ(first.message.tool_calls[1].arguments, std::string("{\"command\": \"pwd\"}"));
  EXPECT_FALSE(first.message.content.has_value());
  EXPECT_TRUE(first.finish_reason == FinishReason::kToolCalls);
  EXPECT_EQ(run.completion.choices[1].message.Text(), std::string("second"));
  EXPECT_TRUE(run.finished);
}

MINISWE_TEST(Accumulator_SameResultForEverySplitPosition) {
  for (auto events : {fixtures::TextStreamEvents(), fixtures::ToolStreamEvents(),
                      fixtures::Utf8StreamEvents()}) {
    const std::string sse = fixtures::Join(events);
    StreamRun whole = RunStream(sse, sse.size());
    for (size_t chunk : {size_t{1}, size_t{2}, size_t{5}, size_t{13}, size_t{64}}) {
      StreamRun pieces = RunStream(sse, chunk);
      ASSERT_TRUE(pieces.completion.choices.size() == whole.completion.choices.size());
      for (size_t i = 0; i < whole.completion.choices.size(); ++i) {
        const ChatMessage& a = whole.completion.choices[i].message;
        const ChatMessage& b = pieces.completion.choices[i].message;
        EXPECT_EQ(a.Text(), b.Text());
        ASSERT_TRUE(a.tool_calls.size() == b.tool_calls.size());
        for (size_t j = 0; j < a.tool_calls.size(); ++j) {
          EXPECT_EQ(a.tool_calls[j].arguments, b.tool_calls[j].arguments);
          EXPECT_EQ(a.tool_calls[j].name, b.tool_calls[j].name);
        }
      }
      EXPECT_EQ(whole.deltas.size(), pieces.deltas.size());
    }
    // Every two-way split too.
    for (size_t split = 1; split < sse.size(); split += 7) {
      SseDecoder decoder;
      StreamAccumulator accumulator;
      std::string text;
      for (const std::string& part : {sse.substr(0, split), sse.substr(split)}) {
        decoder.Feed(base::as_byte_span(part));
        for (auto& event : decoder.TakeEvents()) {
          if (event.data == "[DONE]") continue;
          auto deltas = accumulator.AddChunk(std::move(*DecodeChunk(event.data)));
          ASSERT_TRUE(deltas.has_value());
        }
      }
      EXPECT_EQ(accumulator.Snapshot().choices.size(), whole.completion.choices.size());
    }
  }
}

MINISWE_TEST(Accumulator_ToolCallsWithoutIndices) {
  StreamAccumulator accumulator;
  for (const char* json : {
           R"({"choices":[{"index":0,"delta":{"tool_calls":[{"id":"a","function":{"name":"f","arguments":"{\"x\":"}}]}}]})",
           R"({"choices":[{"index":0,"delta":{"tool_calls":[{"function":{"arguments":"1}"}}]}}]})",
           R"({"choices":[{"index":0,"delta":{"tool_calls":[{"id":"b","function":{"name":"g","arguments":"{}"}}]}}]})"}) {
    ASSERT_TRUE(accumulator.AddChunk(std::move(*DecodeChunk(json))).has_value());
  }
  ChatCompletion completion = accumulator.Snapshot();
  const auto& calls = completion.choices[0].message.tool_calls;
  ASSERT_TRUE(calls.size() == 2);
  EXPECT_EQ(calls[0].arguments, std::string("{\"x\":1}"));
  EXPECT_EQ(calls[1].name, std::string("g"));
}

MINISWE_TEST(Accumulator_UnknownFinishReasonAndNoFinish) {
  StreamAccumulator accumulator;
  ASSERT_TRUE(accumulator.AddChunk(std::move(*DecodeChunk(
      R"({"choices":[{"index":0,"delta":{"content":"a"}}]})"))).has_value());
  EXPECT_FALSE(accumulator.has_finish_reason());
  EXPECT_FALSE(accumulator.all_choices_finished());
  ASSERT_TRUE(accumulator.AddChunk(std::move(*DecodeChunk(
      R"({"choices":[{"index":0,"delta":{},"finish_reason":"novel_reason"}]})"))).has_value());
  EXPECT_TRUE(accumulator.all_choices_finished());
  EXPECT_TRUE(accumulator.Snapshot().choices[0].finish_reason == FinishReason::kUnknown);
}

MINISWE_TEST(Accumulator_LimitsAndInBandErrors) {
  StreamAccumulator::Limits limits;
  limits.max_content_bytes = 10;
  StreamAccumulator small(limits);
  auto result = small.AddChunk(std::move(*DecodeChunk(
      R"({"choices":[{"index":0,"delta":{"content":"0123456789ABC"}}]})")));
  ASSERT_TRUE(!result.has_value());
  EXPECT_TRUE(result.error().category == ErrorCategory::kResponseTooLarge);

  limits = {};
  limits.max_tool_arguments_bytes = 4;
  StreamAccumulator tools(limits);
  auto too_long = tools.AddChunk(std::move(*DecodeChunk(
      R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"a","function":{"name":"f","arguments":"123456"}}]}}]})")));
  ASSERT_TRUE(!too_long.has_value());
  EXPECT_TRUE(too_long.error().category == ErrorCategory::kResponseTooLarge);

  StreamAccumulator errors;
  ASSERT_TRUE(errors.AddChunk(std::move(*DecodeChunk(
      R"({"choices":[{"index":0,"delta":{"content":"partial"}}]})"))).has_value());
  auto in_band = errors.AddChunk(std::move(*DecodeChunk(
      R"({"error":{"message":"upstream failed","code":"502"}})")));
  ASSERT_TRUE(!in_band.has_value());
  EXPECT_TRUE(in_band.error().category == ErrorCategory::kProviderApi);
  EXPECT_TRUE(in_band.error().incomplete);
  // Partial output is still available.
  EXPECT_EQ(errors.Snapshot().choices[0].message.Text(), std::string("partial"));
}

// ----------------------------------------------------------- configuration

MINISWE_TEST(Config_EndpointResolution) {
  struct Case {
    const char* base;
    const char* expected;
  } cases[] = {
      {"https://api.openai.com/v1", "https://api.openai.com/v1/chat/completions"},
      {"https://api.openai.com/v1/", "https://api.openai.com/v1/chat/completions"},
      {"https://openrouter.ai/api/v1", "https://openrouter.ai/api/v1/chat/completions"},
      {"http://localhost:8080/v1", "http://localhost:8080/v1/chat/completions"},
      {"http://localhost:8000/v1//", "http://localhost:8000/v1/chat/completions"},
      {"http://localhost:8080", "http://localhost:8080/chat/completions"},
      {"http://localhost:8080/", "http://localhost:8080/chat/completions"},
      {"https://h/v1/chat/completions", "https://h/v1/chat/completions"},
      {"https://h/openai/deployments/x?api-version=1",
       "https://h/openai/deployments/x/chat/completions?api-version=1"},
  };
  for (const Case& c : cases) {
    auto url = ResolveChatCompletionsUrl(c.base);
    ASSERT_TRUE(url.has_value());
    EXPECT_EQ(url->spec(), std::string(c.expected));
  }
  for (const char* bad : {"", "not a url", "ftp://h/v1", "file:///x", "https://u:p@h/v1",
                          "https://h/v1#frag"}) {
    EXPECT_FALSE(ResolveChatCompletionsUrl(bad).has_value());
  }
}

MINISWE_TEST(Config_CredentialRules) {
  ClientConfig config;
  config.base_url = "https://api.openai.com/v1";
  EXPECT_TRUE(ValidateClientConfig(config).has_value());  // no key
  config.api_key = "k";
  EXPECT_FALSE(ValidateClientConfig(config).has_value());

  config.base_url = "http://example.com/v1";
  EXPECT_TRUE(ValidateClientConfig(config).has_value());  // key over plain http
  config.allow_insecure_http_credentials = true;
  EXPECT_FALSE(ValidateClientConfig(config).has_value());

  config = ClientConfig();
  config.base_url = "http://localhost:8080/v1";
  config.api_key = "k";
  EXPECT_FALSE(ValidateClientConfig(config).has_value());  // loopback is fine
  config.api_key.clear();
  EXPECT_TRUE(ValidateClientConfig(config).has_value());
  config.allow_unauthenticated = true;
  EXPECT_FALSE(ValidateClientConfig(config).has_value());

  config.extra_headers = {{"Authorization", "x"}};
  EXPECT_TRUE(ValidateClientConfig(config).has_value());  // reserved
  config.extra_headers = {{"X-Title", "a\r\nInjected: 1"}};
  EXPECT_TRUE(ValidateClientConfig(config).has_value());  // header injection
  config.extra_headers = {{"X-Title", "ok"}};
  EXPECT_FALSE(ValidateClientConfig(config).has_value());
  config.api_key = "line\nbreak";
  EXPECT_TRUE(ValidateClientConfig(config).has_value());
}

}  // namespace miniswe::openai
