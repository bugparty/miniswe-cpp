// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/common/chat_history.h"

#include <optional>
#include <string_view>
#include <utility>

#include "base/files/file_util.h"
#include "base/json/json_writer.h"

namespace miniswe::harness {
namespace {

/// |value| pretty-printed, continuation lines starting with |indent|. Newlines inside JSON
/// strings are escaped, so every newline in the text is layout.
std::optional<std::string> PrettyJson(base::ValueView value, std::string_view indent) {
  std::optional<std::string> json =
      base::WriteJsonWithOptions(value, base::JSONWriter::OPTIONS_PRETTY_PRINT);
  if (!json) return std::nullopt;
  if (json->ends_with('\n')) json->pop_back();
  std::string out;
  out.reserve(json->size() + json->size() / 4);
  for (char c : *json) {
    out += c;
    if (c == '\n') out += indent;
  }
  return out;
}

/// A short synchronous write on the agent's sequence. The rename keeps the previous file
/// whole if the process dies; there is deliberately no fsync (milliseconds per step, and
/// a run log need not survive a power cut). The temporary file is created with mode 0600.
bool WriteTrajectory(const base::FilePath& path, const std::string& json) {
  base::FilePath temporary;
  if (!base::CreateDirectory(path.DirName()) ||
      !base::CreateTemporaryFileInDir(path.DirName(), &temporary))
    return false;
  if (base::WriteFile(temporary, json) && base::ReplaceFile(temporary, path, nullptr)) return true;
  base::DeleteFile(temporary);
  return false;
}

}  // namespace

openai::ChatMessage ToChatMessage(const base::DictValue& m) {
  openai::ChatMessage out;
  const std::string* role = m.FindString("role");
  const std::string* content = m.FindString("content");
  const std::string text = content ? *content : std::string();
  if (role && *role == "system") {
    out = openai::ChatMessage::System(text);
  } else if (role && *role == "assistant") {
    out = openai::ChatMessage::Assistant(text);
    if (!content) out.content.reset();
  } else if (role && *role == "tool") {
    const std::string* id = m.FindString("tool_call_id");
    out = openai::ChatMessage::Tool(id ? *id : "", text);
  } else {
    out = openai::ChatMessage::User(text);
  }
  if (const base::ListValue* calls = m.FindList("tool_calls")) {
    for (const base::Value& v : *calls) {
      const base::DictValue& c = v.GetDict();
      openai::ToolCall call;
      if (const std::string* id = c.FindString("id")) call.id = *id;
      if (const base::DictValue* f = c.FindDict("function")) {
        if (const std::string* name = f->FindString("name")) call.name = *name;
        if (const std::string* args = f->FindString("arguments")) call.arguments = *args;
      }
      out.tool_calls.push_back(std::move(call));
    }
  }
  // Provider fields of an assistant turn go back as received, like upstream's model_dump.
  if (role && *role == "assistant") {
    for (const auto [key, value] : m) {
      if (key != "role" && key != "content" && key != "tool_calls" && key != "extra" &&
          !value.is_none())
        out.extra.Set(key, value.Clone());
    }
  }
  return out;
}

base::DictValue ResponseToDict(const openai::ChatCompletion& c) {
  base::DictValue usage;
  if (c.usage) {
    if (c.usage->prompt_tokens)
      usage.Set("prompt_tokens", static_cast<double>(*c.usage->prompt_tokens));
    if (c.usage->completion_tokens)
      usage.Set("completion_tokens", static_cast<double>(*c.usage->completion_tokens));
    if (c.usage->total_tokens)
      usage.Set("total_tokens", static_cast<double>(*c.usage->total_tokens));
    if (c.usage->cost) usage.Set("cost", *c.usage->cost);
  }
  base::ListValue choices;
  for (const auto& choice : c.choices) {
    base::ListValue calls;
    for (const auto& call : choice.message.tool_calls) {
      calls.Append(base::DictValue()
                       .Set("id", call.id)
                       .Set("type", "function")
                       .Set("function", base::DictValue()
                                            .Set("name", call.name)
                                            .Set("arguments", call.arguments)));
    }
    base::DictValue message = choice.message.extra.Clone();
    message.Set("role", "assistant");
    if (choice.message.content) message.Set("content", choice.message.Text());
    else message.Set("content", base::Value());
    if (choice.message.reasoning_content)
      message.Set("reasoning_content", *choice.message.reasoning_content);
    if (!calls.empty()) message.Set("tool_calls", std::move(calls));
    choices.Append(base::DictValue()
                       .Set("index", choice.index)
                       .Set("finish_reason", choice.finish_reason_raw)
                       .Set("message", std::move(message)));
  }
  return base::DictValue()
      .Set("id", c.id)
      .Set("model", c.model)
      .Set("choices", std::move(choices))
      .Set("usage", std::move(usage));
}

bool IsRetryable(const openai::ChatError& error) {
  using openai::ErrorCategory;
  const int status = error.http_status.value_or(0);
  switch (error.category) {
    case ErrorCategory::kNetwork:
    case ErrorCategory::kDns:
    case ErrorCategory::kRateLimited:
    case ErrorCategory::kTimeout:
    case ErrorCategory::kIncomplete:
    case ErrorCategory::kJsonParse:
    case ErrorCategory::kSseParse:
      return true;
    case ErrorCategory::kHttp:
      return status >= 500 || status == 408 || status == 409 || status == 425;
    case ErrorCategory::kProviderApi:
      return status < 400 || status >= 500;
    default:
      return false;  // configuration, authentication, bad request, cancelled...
  }
}

bool SaveTrajectory(const base::FilePath& path, const base::DictValue& info,
                    const base::ListValue& messages, const std::string& format,
                    std::vector<std::string>& message_json) {
  while (message_json.size() < messages.size()) {
    std::optional<std::string> message = PrettyJson(messages[message_json.size()], "      ");
    if (!message) return false;
    message_json.push_back(std::move(*message));
  }
  const std::optional<std::string> info_json = PrettyJson(info, "   ");
  if (!info_json) return false;
  std::string json = "{\n   \"info\": " + *info_json + ",\n   \"messages\": [";
  for (size_t i = 0; i < message_json.size(); ++i) {
    json += i == 0 ? "\n      " : ",\n      ";
    json += message_json[i];
  }
  json += "\n   ],\n   \"trajectory_format\": \"" + format + "\"\n}\n";
  return WriteTrajectory(path, json);
}

}  // namespace miniswe::harness
