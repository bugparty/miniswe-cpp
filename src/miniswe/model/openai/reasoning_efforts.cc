// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/model/openai/reasoning_efforts.h"

#include <algorithm>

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

ReasoningEfforts WithNone(bool none, std::vector<std::string> levels) {
  ReasoningEfforts efforts;
  if (none) efforts.values.push_back("none");
  for (std::string& level : levels) efforts.values.push_back(std::move(level));
  return efforts;
}

std::optional<ReasoningEfforts> ParseOpenRouter(const base::DictValue& data) {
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

}  // namespace

GURL ReasoningEffortsUrl(const GURL& chat_endpoint, std::string_view model) {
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

std::optional<ReasoningEfforts> ParseReasoningEfforts(const base::DictValue& reply) {
  if (const base::DictValue* data = reply.FindDict("data")) {
    if (data->FindString("id")) return ParseOpenRouter(*data);
  }
  if (const base::DictValue* caps = reply.FindDict("chat_template_caps")) {
    const base::ListValue* levels = caps->FindList("reasoning_effort_levels");
    if (!levels) return std::nullopt;
    return WithNone(true, RisingLevels(*levels));
  }
  return std::nullopt;
}

}  // namespace miniswe::openai
