// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/model/openai/chat_completion_decoder.h"

#include <cmath>
#include <utility>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/strcat.h"

namespace miniswe::openai {

namespace {

base::unexpected<ChatError> JsonError(std::string message) {
  ChatError error;
  error.category = ErrorCategory::kJsonParse;
  error.message = std::move(message);
  return base::unexpected(std::move(error));
}

std::optional<int64_t> AsInt64(const base::Value* value) {
  if (!value) return std::nullopt;
  if (value->is_int()) return value->GetInt();
  if (value->is_double()) {
    double d = value->GetDouble();
    if (std::isfinite(d) && d >= -9e15 && d <= 9e15) {
      return static_cast<int64_t>(d);
    }
  }
  return std::nullopt;
}

/// `string` or null -> `optional<string>`.
std::optional<std::string> AsString(const base::Value* value) {
  if (value && value->is_string()) return value->GetString();
  return std::nullopt;
}

/// Content as text. Accepts a string, null, or an array of {type:"text", text}.
std::optional<std::vector<ContentPart>> ParseContent(const base::Value* value) {
  if (!value || value->is_none()) return std::nullopt;
  std::vector<ContentPart> parts;
  if (value->is_string()) {
    parts.push_back({ContentPart::Type::kText, value->GetString()});
  } else if (value->is_list()) {
    for (const base::Value& item : value->GetList()) {
      if (item.is_string()) {
        parts.push_back({ContentPart::Type::kText, item.GetString()});
      } else if (const base::DictValue* d = item.GetIfDict()) {
        if (const std::string* text = d->FindString("text")) {
          parts.push_back({ContentPart::Type::kText, *text});
        }
      }
    }
  } else {
    return std::nullopt;
  }
  return parts;
}

/// Arguments are a string in the API; some servers send a JSON object instead.
std::string ArgumentsToString(const base::Value* value) {
  if (!value) return std::string();
  if (value->is_string()) return value->GetString();
  if (value->is_none()) return std::string();
  return base::WriteJson(*value).value_or(std::string());
}

std::string ProviderCodeToString(const base::Value* value) {
  if (!value) return std::string();
  if (value->is_string()) return value->GetString();
  if (value->is_int()) return std::to_string(value->GetInt());
  return std::string();
}

}  // namespace

Usage ParseUsage(const base::DictValue& usage) {
  Usage out;
  out.prompt_tokens = AsInt64(usage.Find("prompt_tokens"));
  out.completion_tokens = AsInt64(usage.Find("completion_tokens"));
  out.total_tokens = AsInt64(usage.Find("total_tokens"));
  if (const base::DictValue* d = usage.FindDict("prompt_tokens_details")) {
    out.cached_tokens = AsInt64(d->Find("cached_tokens"));
  }
  if (const base::DictValue* d = usage.FindDict("completion_tokens_details")) {
    out.reasoning_tokens = AsInt64(d->Find("reasoning_tokens"));
  }
  if (const base::Value* cost = usage.Find("cost")) {
    if (cost->is_double() || cost->is_int()) out.cost = cost->GetDouble();
  }
  return out;
}

std::optional<ChatError> ExtractProviderError(const base::DictValue& root) {
  const base::Value* value = root.Find("error");
  if (!value || value->is_none()) return std::nullopt;
  ChatError error;
  error.category = ErrorCategory::kProviderApi;
  if (const base::DictValue* dict = value->GetIfDict()) {
    error.provider_message = AsString(dict->Find("message")).value_or("");
    error.provider_code = ProviderCodeToString(dict->Find("code"));
    error.provider_type = AsString(dict->Find("type")).value_or("");
  } else if (value->is_string()) {
    error.provider_message = value->GetString();
  } else {
    error.provider_message = "unrecognized error object";
  }
  error.message = base::StrCat(
      {"provider error", error.provider_code.empty() ? "" : " ",
       error.provider_code, error.provider_message.empty() ? "" : ": ",
       error.provider_message});
  return error;
}

void FillProviderErrorFromBody(std::string_view body, ChatError& error) {
  std::optional<base::Value> value = base::JSONReader::Read(body, base::JSON_PARSE_RFC);
  if (!value || !value->is_dict()) return;
  std::optional<ChatError> provider = ExtractProviderError(value->GetDict());
  if (!provider) return;
  error.provider_code = std::move(provider->provider_code);
  error.provider_message = std::move(provider->provider_message);
  error.provider_type = std::move(provider->provider_type);
}

namespace {

/// Removes recognized keys and keeps the rest as extra.
void MoveUnknown(base::DictValue& dict, std::initializer_list<const char*> known,
                 base::DictValue& extra) {
  for (const char* key : known) dict.Remove(key);
  extra = std::move(dict);
}

base::expected<ChatMessage, ChatError> ParseMessage(base::DictValue dict) {
  ChatMessage message;
  message.role = Role::kAssistant;
  if (const std::string* role = dict.FindString("role")) {
    if (auto parsed = RoleFromString(*role)) message.role = *parsed;
  }
  message.content = ParseContent(dict.Find("content"));
  message.refusal = AsString(dict.Find("refusal"));
  // Providers disagree on the reasoning field name.
  for (const char* key : {"reasoning_content", "reasoning"}) {
    if (auto text = AsString(dict.Find(key)); text && !text->empty()) {
      message.reasoning_content = std::move(text);
      break;
    }
  }
  if (const base::ListValue* calls = dict.FindList("tool_calls")) {
    for (const base::Value& item : *calls) {
      const base::DictValue* call = item.GetIfDict();
      if (!call) return JsonError("tool_calls entry is not an object");
      ToolCall out;
      out.id = AsString(call->Find("id")).value_or("");
      out.type = AsString(call->Find("type")).value_or("function");
      if (const base::DictValue* function = call->FindDict("function")) {
        out.name = AsString(function->Find("name")).value_or("");
        out.arguments = ArgumentsToString(function->Find("arguments"));
      }
      message.tool_calls.push_back(std::move(out));
    }
  }
  MoveUnknown(dict,
              {"role", "content", "refusal", "reasoning_content", "reasoning",
               "tool_calls"},
              message.extra);
  return message;
}

}  // namespace

base::expected<ChatCompletion, ChatError> DecodeCompletion(std::string_view body) {
  base::JSONReader::Result parsed = base::JSONReader::ReadAndReturnValueWithError(
      body, base::JSON_PARSE_RFC);
  if (!parsed.has_value()) {
    return JsonError("response is not valid JSON: " + parsed.error().message);
  }
  if (!parsed->is_dict()) return JsonError("response is not a JSON object");
  base::DictValue root = std::move(parsed->GetDict());

  if (!root.contains("choices")) {
    if (std::optional<ChatError> provider = ExtractProviderError(root)) {
      return base::unexpected(std::move(*provider));
    }
    return JsonError("response has no \"choices\" array");
  }
  base::ListValue* choices = root.FindList("choices");
  if (!choices) return JsonError("\"choices\" is not an array");

  ChatCompletion out;
  out.id = AsString(root.Find("id")).value_or("");
  out.model = AsString(root.Find("model")).value_or("");
  out.created = AsInt64(root.Find("created"));
  out.system_fingerprint = AsString(root.Find("system_fingerprint"));
  out.service_tier = AsString(root.Find("service_tier"));
  if (const base::DictValue* usage = root.FindDict("usage")) {
    out.usage = ParseUsage(*usage);
  }

  int position = 0;
  for (base::Value& item : *choices) {
    base::DictValue* choice_dict = item.GetIfDict();
    if (!choice_dict) return JsonError("\"choices\" entry is not an object");
    Choice choice;
    choice.index = static_cast<int>(
        AsInt64(choice_dict->Find("index")).value_or(position));
    ++position;
    if (const base::Value* finish = choice_dict->Find("finish_reason")) {
      choice.finish_reason_raw = AsString(finish).value_or("");
      choice.finish_reason = ParseFinishReason(choice.finish_reason_raw);
    }
    base::DictValue* message = choice_dict->FindDict("message");
    if (!message) return JsonError("choice has no \"message\" object");
    auto parsed_message = ParseMessage(std::move(*message));
    if (!parsed_message.has_value()) {
      return base::unexpected(std::move(parsed_message.error()));
    }
    choice.message = std::move(*parsed_message);
    MoveUnknown(*choice_dict, {"index", "finish_reason", "message"}, choice.extra);
    out.choices.push_back(std::move(choice));
  }

  MoveUnknown(root,
              {"id", "model", "created", "system_fingerprint", "service_tier",
               "usage", "choices", "object"},
              out.extra);
  return out;
}

base::expected<ChatCompletionChunk, ChatError> DecodeChunk(std::string_view json) {
  base::JSONReader::Result parsed = base::JSONReader::ReadAndReturnValueWithError(
      json, base::JSON_PARSE_RFC);
  if (!parsed.has_value()) {
    return JsonError("stream chunk is not valid JSON: " + parsed.error().message);
  }
  if (!parsed->is_dict()) return JsonError("stream chunk is not a JSON object");
  const base::DictValue& root = parsed->GetDict();

  ChatCompletionChunk chunk;
  chunk.error = ExtractProviderError(root);
  chunk.id = AsString(root.Find("id")).value_or("");
  chunk.model = AsString(root.Find("model")).value_or("");
  chunk.created = AsInt64(root.Find("created"));
  if (const base::DictValue* usage = root.FindDict("usage")) {
    chunk.usage = ParseUsage(*usage);
  }

  const base::Value* choices_value = root.Find("choices");
  if (choices_value && !choices_value->is_none()) {
    const base::ListValue* choices = choices_value->GetIfList();
    if (!choices) return JsonError("\"choices\" is not an array");
    int position = 0;
    for (const base::Value& item : *choices) {
      const base::DictValue* choice_dict = item.GetIfDict();
      if (!choice_dict) return JsonError("\"choices\" entry is not an object");
      ChunkChoice choice;
      choice.index = static_cast<int>(
          AsInt64(choice_dict->Find("index")).value_or(position));
      ++position;
      choice.finish_reason_raw =
          AsString(choice_dict->Find("finish_reason")).value_or("");
      if (const base::DictValue* delta = choice_dict->FindDict("delta")) {
        if (const std::string* role = delta->FindString("role")) {
          choice.role = RoleFromString(*role);
        }
        if (auto content = ParseContent(delta->Find("content"))) {
          for (const ContentPart& part : *content) choice.content += part.text;
        }
        choice.refusal = AsString(delta->Find("refusal")).value_or("");
        for (const char* key : {"reasoning_content", "reasoning"}) {
          if (auto text = AsString(delta->Find(key)); text && !text->empty()) {
            choice.reasoning_content = std::move(*text);
            break;
          }
        }
        if (const base::ListValue* calls = delta->FindList("tool_calls")) {
          for (const base::Value& call_value : *calls) {
            const base::DictValue* call = call_value.GetIfDict();
            if (!call) return JsonError("tool_calls entry is not an object");
            ChunkToolCall fragment;
            if (auto index = AsInt64(call->Find("index"))) {
              fragment.index = static_cast<int>(*index);
            }
            fragment.id = AsString(call->Find("id")).value_or("");
            if (const base::DictValue* function = call->FindDict("function")) {
              fragment.name = AsString(function->Find("name")).value_or("");
              fragment.arguments = ArgumentsToString(function->Find("arguments"));
            }
            choice.tool_calls.push_back(std::move(fragment));
          }
        }
      }
      chunk.choices.push_back(std::move(choice));
    }
  }
  return chunk;
}

}  // namespace miniswe::openai
