// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/model/openai/model_info.h"

#include <algorithm>
#include <cmath>

#include "base/strings/escape.h"
#include "base/strings/string_util.h"

namespace miniswe::openai {
namespace {

/// In rising order.
constexpr const char* kLevels[] = {"none", "minimal", "low", "medium", "high", "xhigh", "max"};

int LevelIndex(const std::string& value) {
  for (int i = 0; i < 7; ++i) {
    if (value == kLevels[i]) return i;
  }
  return -1;
}

bool IsOpenRouter(const GURL& url) {
  const std::string_view host = url.host();
  return host == "openrouter.ai" || base::EndsWith(host, ".openrouter.ai");
}

/// The known levels of |list|, once each and rising. Without |none|, whatever |list| says.
std::vector<std::string> RisingLevels(const base::ListValue& list) {
  bool present[7] = {};
  for (const base::Value& item : list) {
    const std::string* text = item.GetIfString();
    const int index = text ? LevelIndex(*text) : -1;
    if (index > 0) present[index] = true;
  }
  std::vector<std::string> out;
  for (int i = 1; i < 7; ++i) {
    if (present[i]) out.push_back(kLevels[i]);
  }
  return out;
}

ModelInfo WithNone(bool none, std::vector<std::string> levels) {
  ModelInfo efforts;
  efforts.values_known = true;
  if (none) efforts.values.push_back("none");
  for (std::string& level : levels) efforts.values.push_back(std::move(level));
  return efforts;
}

/// |value| as a window: a positive whole number that fits in 53 bits (JSON numbers are
/// doubles).
std::optional<int64_t> AsWindow(const base::Value* value) {
  if (!value || !(value->is_int() || value->is_double())) return std::nullopt;
  const double number = value->GetDouble();
  if (!(number >= 1) || number > 9007199254740992.0 || number != std::floor(number))
    return std::nullopt;
  return static_cast<int64_t>(number);
}

/// The values: nullopt if |data| does not tell.
std::optional<ModelInfo> OpenRouterValues(const base::DictValue& data) {
  const base::DictValue* reasoning = data.FindDict("reasoning");
  if (!reasoning) return WithNone(false, {});  // the model does not think
  const bool mandatory = reasoning->FindBool("mandatory").value_or(false);
  const base::Value* supported = reasoning->Find("supported_efforts");
  if (!supported) return WithNone(!mandatory, {});
  if (supported->is_none()) {  // null: any
    return WithNone(!mandatory, {"minimal", "low", "medium", "high", "xhigh", "max"});
  }
  if (!supported->is_list()) return std::nullopt;
  return WithNone(!mandatory, RisingLevels(supported->GetList()));
}

std::optional<ModelInfo> ParseOpenRouter(const base::DictValue& data) {
  std::optional<ModelInfo> info = OpenRouterValues(data);
  const std::optional<int64_t> window = AsWindow(data.Find("context_length"));
  if (!window) return info;
  if (!info) info.emplace();
  info->context_window = window;
  return info;
}

std::optional<ModelInfo> ParseLlamaServer(const base::DictValue& reply) {
  std::optional<ModelInfo> info;
  if (const base::DictValue* caps = reply.FindDict("chat_template_caps")) {
    if (const base::ListValue* levels = caps->FindList("reasoning_effort_levels"))
      info = WithNone(true, RisingLevels(*levels));
  }
  if (const base::DictValue* settings = reply.FindDict("default_generation_settings")) {
    if (const std::optional<int64_t> window = AsWindow(settings->Find("n_ctx"))) {
      if (!info) info.emplace();
      info->context_window = window;
    }
  }
  return info;
}

}  // namespace

GURL ModelInfoUrl(const GURL& chat_endpoint, std::string_view model) {
  std::string path = "/props";
  if (IsOpenRouter(chat_endpoint)) {
    constexpr std::string_view kSuffix = "/chat/completions";
    path = std::string(chat_endpoint.path());
    if (base::EndsWith(path, kSuffix)) path.resize(path.size() - kSuffix.size());
    path += "/model/" + base::EscapePath(model);
  }
  GURL::Replacements replacements;
  replacements.SetPathStr(path);
  replacements.ClearQuery();
  replacements.ClearRef();
  return chat_endpoint.ReplaceComponents(replacements);
}

std::optional<ModelInfo> ParseModelInfo(const base::DictValue& reply) {
  if (const base::DictValue* data = reply.FindDict("data")) {
    if (data->FindString("id")) return ParseOpenRouter(*data);
  }
  return ParseLlamaServer(reply);
}

}  // namespace miniswe::openai
