// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/compaction.h"

#include <algorithm>
#include <set>
#include <utility>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/pattern.h"
#include "base/strings/string_util.h"
#include "miniswe/harness/common/chat_history.h"

namespace miniswe::pi {

// The texts of pi, unchanged.
const char kSummarySystemPrompt[] = R"PROMPT(You are a context summarization assistant. Your task is to read a conversation between a user and an AI assistant, then produce a structured summary following the exact format specified.

Do NOT continue the conversation. Do NOT respond to any questions in the conversation. ONLY output the structured summary.)PROMPT";

namespace {

const char kHistoryPrompt[] = R"PROMPT(The messages above are a conversation to summarize. Create a structured context checkpoint summary that another LLM will use to continue the work.

Use this EXACT format:

## Goal
[What is the user trying to accomplish? Can be multiple items if the session covers different tasks.]

## Constraints & Preferences
- [Any constraints, preferences, or requirements mentioned by user]
- [Or "(none)" if none were mentioned]

## Progress
### Done
- [x] [Completed tasks/changes]

### In Progress
- [ ] [Current work]

### Blocked
- [Issues preventing progress, if any]

## Key Decisions
- **[Decision]**: [Brief rationale]

## Next Steps
1. [Ordered list of what should happen next]

## Critical Context
- [Any data, examples, or references needed to continue]
- [Or "(none)" if not applicable]

Keep each section concise. Preserve exact file paths, function names, and error messages.)PROMPT";

const char kUpdatePrompt[] = R"PROMPT(The messages above are NEW conversation messages to incorporate into the existing summary provided in <previous-summary> tags.

Update the existing structured summary with new information. RULES:
- PRESERVE all existing information from the previous summary
- ADD new progress, decisions, and context from the new messages
- UPDATE the Progress section: move items from "In Progress" to "Done" when completed
- UPDATE "Next Steps" based on what was accomplished
- PRESERVE exact file paths, function names, and error messages
- If something is no longer relevant, you may remove it

Use this EXACT format:

## Goal
[Preserve existing goals, add new ones if the task expanded]

## Constraints & Preferences
- [Preserve existing, add new ones discovered]

## Progress
### Done
- [x] [Include previously done items AND newly completed items]

### In Progress
- [ ] [Current work - update based on progress]

### Blocked
- [Current blockers - remove if resolved]

## Key Decisions
- **[Decision]**: [Brief rationale] (preserve all previous, add new)

## Next Steps
1. [Update based on current state]

## Critical Context
- [Preserve important context, add new if needed]

Keep each section concise. Preserve exact file paths, function names, and error messages.)PROMPT";

const char kTurnPrefixPrompt[] = R"PROMPT(The messages above are earlier context from an ongoing conversation. Later messages are stored separately and do not need to be reconstructed.

Create a concise checkpoint of the user's request and the progress shown above. This checkpoint will be placed before the later messages so the conversation can continue with the necessary context.

## Original Request
[What did the user ask for?]

## Progress So Far
- [Key decisions and work completed in these messages]

## Context Needed to Continue
- [Information from these messages needed to understand the later work]

Only summarize information explicitly present above. Do not infer or recreate later messages.)PROMPT";

constexpr char kSummaryPrefix[] =
    "The conversation history before this point was compacted into the following summary:"
    "\n\n<summary>\n";
constexpr char kSummarySuffix[] = "\n</summary>";

constexpr size_t kToolResultChars = 2000;
constexpr size_t kOverflowTextChars = 10000;

// ---- Token estimate ----

enum class CharClass {
  kSpace,
  kWhitespace,
  kAsciiLetter,
  kLetter,
  kDigit,
  kWide,
  kUnderscore,
  kPunct,
};

/// The next code point of |text| at |*i|; a byte that is not UTF-8 counts as U+FFFD.
char32_t NextCodePoint(std::string_view text, size_t* i) {
  const auto byte = [&](size_t k) { return static_cast<unsigned char>(text[k]); };
  const unsigned char first = byte(*i);
  size_t length = 1;
  char32_t cp = first;
  if (first >= 0xF0 && first < 0xF8) {
    length = 4;
    cp = first & 0x07;
  } else if (first >= 0xE0) {
    length = first < 0xF0 ? 3 : 1;
    cp = first & 0x0F;
  } else if (first >= 0xC0) {
    length = 2;
    cp = first & 0x1F;
  }
  if (first >= 0x80 && (length == 1 || *i + length > text.size())) {
    ++*i;
    return 0xFFFD;
  }
  for (size_t k = 1; k < length; ++k) {
    if ((byte(*i + k) & 0xC0) != 0x80) {
      ++*i;
      return 0xFFFD;
    }
    cp = (cp << 6) | (byte(*i + k) & 0x3F);
  }
  *i += length;
  return cp;
}

CharClass Classify(char32_t cp) {
  if (cp == ' ') return CharClass::kSpace;
  if (cp == '\t' || cp == '\n' || cp == '\r' || cp == '\v' || cp == '\f' ||
      (cp >= 0x1C && cp <= 0x1F) || cp == 0x85 || cp == 0xA0 || cp == 0x1680 ||
      (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F ||
      cp == 0x205F || cp == 0x3000)
    return CharClass::kWhitespace;
  if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z')) return CharClass::kAsciiLetter;
  if (cp >= '0' && cp <= '9') return CharClass::kDigit;
  if (cp == '_') return CharClass::kUnderscore;
  if (cp >= 0x2E80) return CharClass::kWide;
  if (cp >= 0xC0 && cp != 0xD7 && cp != 0xF7 && !(cp >= 0x2000 && cp <= 0x2BFF))
    return CharClass::kLetter;
  return CharClass::kPunct;
}

int64_t CeilDiv(int64_t n, int64_t d) { return (n + d - 1) / d; }

int64_t EstimateMessageText(const base::DictValue& message) {
  int64_t tokens = 0;
  if (const std::string* content = message.FindString("content"))
    tokens += EstimateTokens(*content);
  if (const base::ListValue* calls = message.FindList("tool_calls")) {
    for (const base::Value& value : *calls) {
      const base::DictValue* function = value.GetDict().FindDict("function");
      if (!function) continue;
      if (const std::string* name = function->FindString("name")) tokens += EstimateTokens(*name);
      if (const std::string* arguments = function->FindString("arguments"))
        tokens += EstimateTokens(*arguments);
    }
  }
  const std::string* reasoning = message.FindString("reasoning_content");
  if (!reasoning) reasoning = message.FindString("reasoning");
  if (reasoning) tokens += EstimateTokens(*reasoning);
  return tokens;
}

// ---- Reading the history ----

const std::string& Role(const base::DictValue& message) {
  static const std::string kNone;
  const std::string* role = message.FindString("role");
  return role ? *role : kNone;
}

bool IsRecord(const base::DictValue& message) { return Role(message) == "compaction"; }

bool IsPartial(const base::DictValue& message) {
  const base::DictValue* extra = message.FindDict("extra");
  return extra && extra->FindBool("partial").value_or(false);
}

bool IsSystem(const base::DictValue& message) { return Role(message) == "system"; }

const base::DictValue& At(const base::ListValue& history, size_t i) { return history[i].GetDict(); }

/// The index of the last compaction record, or npos.
size_t LastRecord(const base::ListValue& history) {
  for (size_t i = history.size(); i > 0; --i) {
    if (IsRecord(At(history, i - 1))) return i - 1;
  }
  return std::string::npos;
}

/// Where the messages that a record keeps start.
size_t FirstKept(const base::DictValue& record, size_t record_index) {
  const base::DictValue* extra = record.FindDict("extra");
  const int first = extra ? extra->FindInt("first_kept").value_or(0) : 0;
  return std::min<size_t>(std::max(first, 0), record_index);
}

std::string Summary(const base::DictValue& record) {
  const std::string* content = record.FindString("content");
  return content ? *content : std::string();
}

std::string Wrapped(const std::string& summary) {
  return kSummaryPrefix + summary + kSummarySuffix;
}

/// The indices of the messages that are sent as they are (not the summary, not the system
/// message).
std::vector<size_t> SentIndices(const base::ListValue& history, size_t record) {
  std::vector<size_t> out;
  const size_t start = record == std::string::npos ? 0 : FirstKept(At(history, record), record);
  for (size_t i = start; i < history.size(); ++i) {
    const base::DictValue& message = At(history, i);
    if (IsRecord(message) || IsPartial(message) || IsSystem(message)) continue;
    out.push_back(i);
  }
  return out;
}

/// The tokens that the provider reported for |reply|, or 0.
int64_t ReportedTokens(const base::DictValue& reply) {
  const base::DictValue* usage = nullptr;
  if (const base::DictValue* extra = reply.FindDict("extra")) {
    if (const base::DictValue* response = extra->FindDict("response"))
      usage = response->FindDict("usage");
  }
  if (!usage) return 0;
  const int64_t total = static_cast<int64_t>(usage->FindDouble("total_tokens").value_or(0));
  if (total > 0) return total;
  return static_cast<int64_t>(usage->FindDouble("prompt_tokens").value_or(0) +
                              usage->FindDouble("completion_tokens").value_or(0));
}

// ---- Serialization ----

/// |json| with each `<` that the writer made of a `<` written as `<` again.
std::string UndoAngleEscapes(const std::string& json) {
  std::string out;
  for (size_t i = 0; i < json.size(); ++i) {
    if (json[i] == '\\' && i + 1 < json.size()) {
      if (json.compare(i, 6, "\\u003C") == 0) {
        out += '<';
        i += 5;
      } else {
        out += json[i];
        out += json[++i];  // an escaped backslash must not start an escape
      }
    } else {
      out += json[i];
    }
  }
  return out;
}

std::string JsonOf(const base::Value& value) {
  return UndoAngleEscapes(base::WriteJson(value).value_or(""));
}

std::string ToolCallText(const base::DictValue& call) {
  const base::DictValue* function = call.FindDict("function");
  if (!function) return "";
  const std::string* name = function->FindString("name");
  const std::string* arguments = function->FindString("arguments");
  std::string text = (name ? *name : "") + std::string("(");
  const std::optional<base::DictValue> parsed =
      arguments ? base::JSONReader::ReadDict(*arguments, base::JSON_PARSE_RFC) : std::nullopt;
  if (parsed) {
    bool first = true;
    for (const auto [key, value] : *parsed) {
      text += (first ? "" : ", ") + key + "=" + JsonOf(value);
      first = false;
    }
  } else if (arguments) {
    text += *arguments;
  }
  return text + ")";
}

/// |text| cut after |kToolResultChars| characters (code points).
std::string CutToolResult(const std::string& text) {
  size_t i = 0;
  size_t count = 0;
  while (i < text.size() && count < kToolResultChars) {
    NextCodePoint(text, &i);
    ++count;
  }
  if (i >= text.size()) return text;
  size_t rest = 0;
  for (size_t j = i; j < text.size(); ++rest) NextCodePoint(text, &j);
  return text.substr(0, i) + "\n\n[... " + std::to_string(rest) + " more characters truncated]";
}

std::string Serialize(const base::ListValue& history, const std::vector<size_t>& indices) {
  std::vector<std::string> parts;
  for (const size_t index : indices) {
    const base::DictValue& message = At(history, index);
    const std::string* content = message.FindString("content");
    const std::string& role = Role(message);
    if (role == "user") {
      if (content && !content->empty()) parts.push_back("[User]: " + *content);
    } else if (role == "assistant") {
      if (content && !content->empty()) parts.push_back("[Assistant]: " + *content);
      std::string calls;
      if (const base::ListValue* list = message.FindList("tool_calls")) {
        for (const base::Value& call : *list)
          calls += (calls.empty() ? "" : "; ") + ToolCallText(call.GetDict());
      }
      if (!calls.empty()) parts.push_back("[Assistant tool calls]: " + calls);
    } else if (role == "tool") {
      if (content && !content->empty())
        parts.push_back("[Tool result]: " + CutToolResult(*content));
    }
  }
  return base::JoinString(parts, "\n\n");
}

// ---- Files ----

void AddStrings(const base::DictValue* extra, const char* key, std::set<std::string>* into) {
  const base::ListValue* list = extra ? extra->FindList(key) : nullptr;
  if (!list) return;
  for (const base::Value& value : *list) {
    if (value.is_string()) into->insert(value.GetString());
  }
}

void CollectFiles(const base::DictValue& message, std::set<std::string>* read,
                  std::set<std::string>* modified) {
  const base::ListValue* calls = message.FindList("tool_calls");
  if (!calls || Role(message) != "assistant") return;
  for (const base::Value& value : *calls) {
    const base::DictValue* function = value.GetDict().FindDict("function");
    const std::string* name = function ? function->FindString("name") : nullptr;
    const std::string* arguments = function ? function->FindString("arguments") : nullptr;
    if (!name || !arguments) continue;
    const auto parsed = base::JSONReader::ReadDict(*arguments, base::JSON_PARSE_RFC);
    const std::string* path = parsed ? parsed->FindString("path") : nullptr;
    if (!path || path->empty()) continue;
    if (*name == "read") read->insert(*path);
    else if (*name == "edit" || *name == "write") modified->insert(*path);
  }
}

std::string FormatFileOperations(const std::vector<std::string>& read,
                                 const std::vector<std::string>& modified) {
  std::vector<std::string> sections;
  if (!read.empty())
    sections.push_back("<read-files>\n" + base::JoinString(read, "\n") + "\n</read-files>");
  if (!modified.empty()) {
    sections.push_back("<modified-files>\n" + base::JoinString(modified, "\n") +
                       "\n</modified-files>");
  }
  if (sections.empty()) return "";
  return "\n\n" + base::JoinString(sections, "\n\n");
}

// ---- Overflow ----

/// |text| lower case, without apostrophes, and with each number (digits and commas, from
/// a digit) as `#`.
std::string NormalizeOverflowText(const std::string& text) {
  std::string out;
  const std::string lower = base::ToLowerASCII(text.substr(0, kOverflowTextChars));
  for (size_t i = 0; i < lower.size(); ++i) {
    const char c = lower[i];
    if (c == '\'') continue;
    if (c >= '0' && c <= '9') {
      while (i + 1 < lower.size() && ((lower[i + 1] >= '0' && lower[i + 1] <= '9') ||
                                      lower[i + 1] == ','))
        ++i;
      out += '#';
    } else {
      out += c;
    }
  }
  return out;
}

bool IsIdentifierChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

/// "request_too_large" as a word of its own, not part of a longer identifier.
bool HasRequestTooLarge(const std::string& text) {
  static constexpr char kWord[] = "request_too_large";
  for (size_t at = text.find(kWord); at != std::string::npos; at = text.find(kWord, at + 1)) {
    const size_t end = at + sizeof(kWord) - 1;
    if ((at == 0 || !IsIdentifierChar(text[at - 1])) &&
        (end == text.size() || !IsIdentifierChar(text[end])))
      return true;
  }
  return false;
}

// Patterns for base::MatchPattern on the normalized text, one or more per expression of
// ai/src/utils/overflow.ts. Apostrophes are gone, so "model's" is "models".
constexpr const char* kOverflowPatterns[] = {
    "*prompt too long*",
    "*prompt is too long*",
    "*prompt exceeds max length*",
    "*decoded body exceeds # bytes*",
    "*input is too long for requested model*",
    "*exceeds the context window*",
    "*exceeds maximum context length of # token*",
    "*exceeds maximum context length (#)*",
    "*exceeds the maximum context length of # token*",
    "*exceeds the maximum context length (#)*",
    "*exceeds models maximum context length of # token*",
    "*exceeds models maximum context length (#)*",
    "*exceeds the models maximum context length of # token*",
    "*exceeds the models maximum context length (#)*",
    "*context window exceeded*",
    "*input token count*exceeds the maximum*",
    "*maximum prompt length is #*",
    "*reduce the length of the messages*",
    "*maximum context length is # token*",
    "*exceeds maximum allowed input length of # token*",
    "*exceeds the maximum allowed input length of # token*",
    "*input (# tokens) is longer than the models context length (# tokens)*",
    "*input (# tokens) is longer than the model context length (# tokens)*",
    "*exceeds the limit of #*",
    "*exceeds the available context size*",
    "*greater than the context length*",
    "*context window exceeds limit*",
    "*exceeded model token limit*",
    "*too large for model with # maximum context length*",
    "*prompt has # token*, but the configured context size is # token*",
    "*model_context_window_exceeded*",
    "*range of input length should be*",
    "*context length exceeded*",
    "*context_length exceeded*",
    "*context length_exceeded*",
    "*context_length_exceeded*",
    "*too many tokens*",
    "*token limit exceeded*",
    // Our own client, before the request was sent.
    "*request body exceeds*",
};

constexpr const char* kNotOverflow[] = {
    "*rate limit*",
    "*rate_limit*",
    "*too many requests*",
    "*throttling error:*",
    "*service unavailable:*",
};

}  // namespace

int64_t EstimateTokens(std::string_view text) {
  int64_t tokens = 0;
  size_t i = 0;
  const auto peek = [&](size_t at, char32_t* cp) {
    if (at >= text.size()) return false;
    size_t next = at;
    *cp = NextCodePoint(text, &next);
    return true;
  };
  while (i < text.size()) {
    const CharClass first = Classify(NextCodePoint(text, &i));
    int64_t count = 1;
    bool other_alphabet = false;
    char32_t cp;
    switch (first) {
      case CharClass::kAsciiLetter:
      case CharClass::kLetter:
        other_alphabet = first == CharClass::kLetter;
        for (size_t at = i; peek(at, &cp); ++count) {
          const CharClass c = Classify(cp);
          if (c != CharClass::kAsciiLetter && c != CharClass::kLetter) break;
          other_alphabet |= c == CharClass::kLetter;
          NextCodePoint(text, &at);
          i = at;
        }
        tokens += CeilDiv(count, other_alphabet ? 3 : 7);
        break;
      case CharClass::kDigit:
      case CharClass::kPunct: {
        for (size_t at = i; peek(at, &cp) && Classify(cp) == first; ++count) {
          NextCodePoint(text, &at);
          i = at;
        }
        tokens += CeilDiv(count, 3);
        break;
      }
      case CharClass::kSpace:
        while (i < text.size() && text[i] == ' ') {
          ++i;
          ++count;
        }
        tokens += count > 1 ? 1 : 0;
        break;
      case CharClass::kWhitespace:
        for (size_t at = i; peek(at, &cp); ) {
          const CharClass c = Classify(cp);
          if (c != CharClass::kSpace && c != CharClass::kWhitespace) break;
          NextCodePoint(text, &at);
          i = at;
        }
        ++tokens;
        break;
      case CharClass::kWide:
      case CharClass::kUnderscore:
        ++tokens;
        break;
    }
  }
  return tokens;
}

int64_t EstimateContext(const base::ListValue& history, int64_t tool_tokens) {
  const size_t record = LastRecord(history);
  const std::vector<size_t> sent = SentIndices(history, record);
  // The last complete reply after the last compaction that carries a report.
  for (size_t k = sent.size(); k > 0; --k) {
    const base::DictValue& message = At(history, sent[k - 1]);
    if (Role(message) != "assistant" || sent[k - 1] < (record == std::string::npos ? 0 : record))
      continue;
    const int64_t reported = ReportedTokens(message);
    if (reported <= 0) continue;
    int64_t tokens = reported;
    for (size_t j = k; j < sent.size(); ++j) tokens += EstimateMessageText(At(history, sent[j]));
    return tokens;
  }
  int64_t tokens = tool_tokens;
  if (record != std::string::npos) tokens += EstimateTokens(Wrapped(Summary(At(history, record))));
  if (!history.empty() && IsSystem(At(history, 0))) tokens += EstimateMessageText(At(history, 0));
  for (const size_t i : sent) tokens += EstimateMessageText(At(history, i));
  return tokens;
}

std::vector<openai::ChatMessage> MessagesToSend(const base::ListValue& history) {
  std::vector<openai::ChatMessage> out;
  const size_t record = LastRecord(history);
  if (record == std::string::npos) {
    for (const base::Value& value : history) {
      if (!IsPartial(value.GetDict())) out.push_back(harness::ToChatMessage(value.GetDict()));
    }
    return out;
  }
  if (!history.empty() && IsSystem(At(history, 0)))
    out.push_back(harness::ToChatMessage(At(history, 0)));
  out.push_back(openai::ChatMessage::User(Wrapped(Summary(At(history, record)))));
  for (const size_t i : SentIndices(history, record))
    out.push_back(harness::ToChatMessage(At(history, i)));
  return out;
}

std::optional<CompactionPlan> PlanCompaction(const base::ListValue& history,
                                             int64_t keep_recent,
                                             int64_t tool_tokens,
                                             bool reply_failed) {
  if (history.empty() || IsRecord(history[history.size() - 1].GetDict())) return std::nullopt;
  const size_t previous = LastRecord(history);
  size_t start = 0;
  if (previous != std::string::npos) start = FirstKept(At(history, previous), previous);

  std::vector<size_t> candidates;
  for (size_t i = start; i < history.size(); ++i) {
    const base::DictValue& message = At(history, i);
    if (!IsSystem(message) && !IsRecord(message) && !IsPartial(message)) candidates.push_back(i);
  }
  const auto is_cut_point = [&](size_t index) {
    const std::string& role = Role(At(history, index));
    return role == "user" || role == "assistant";
  };
  std::vector<size_t> cut_points;  // positions in |candidates|
  for (size_t k = 0; k < candidates.size(); ++k) {
    if (is_cut_point(candidates[k])) cut_points.push_back(k);
  }
  if (cut_points.empty()) return std::nullopt;

  // Walk back from the newest message until enough is kept.
  size_t cut = cut_points.front();  // position in |candidates|
  bool reached = false;
  int64_t accumulated = 0;
  for (size_t k = candidates.size(); k > 0; --k) {
    const int64_t tokens = EstimateMessageText(At(history, candidates[k - 1]));
    if (tokens == 0) continue;
    accumulated += tokens;
    if (accumulated >= keep_recent) {
      reached = true;
      cut = cut_points.back();
      for (const size_t point : cut_points) {
        if (point >= k - 1) {
          cut = point;
          break;
        }
      }
      break;
    }
  }

  // The reply that failed was a reply to the last message: keep nothing, so that the
  // request that asks again is not the one that failed.
  size_t first_kept = candidates[cut];
  size_t summarized_end = cut;  // positions before this are summarized
  if (reached && cut + 1 == candidates.size()) {
    bool partial_follows = false;
    for (size_t i = candidates[cut] + 1; i < history.size(); ++i) {
      if (IsRecord(At(history, i))) break;
      if (IsPartial(At(history, i))) partial_follows = true;
    }
    if (reply_failed || partial_follows) {
      first_kept = history.size();
      summarized_end = candidates.size();
    }
  }

  // A cut that is not at a user message splits the turn that the user message began.
  std::vector<size_t> history_part;
  std::vector<size_t> turn_part;
  const bool cut_at_user =
      summarized_end < candidates.size() && Role(At(history, candidates[summarized_end])) == "user";
  size_t turn_start = candidates.size();
  if (!cut_at_user) {
    for (size_t k = summarized_end; k > 0; --k) {
      if (Role(At(history, candidates[k - 1])) == "user") {
        turn_start = k - 1;
        break;
      }
    }
  }
  const size_t history_end = turn_start < candidates.size() ? turn_start : summarized_end;
  for (size_t k = 0; k < history_end; ++k) history_part.push_back(candidates[k]);
  for (size_t k = history_end; k < summarized_end; ++k) turn_part.push_back(candidates[k]);
  if (history_part.empty() && turn_part.empty()) return std::nullopt;

  CompactionPlan plan;
  std::set<std::string> read;
  std::set<std::string> modified;
  if (previous != std::string::npos) {
    plan.previous_summary = Summary(At(history, previous));
    const base::DictValue* extra = At(history, previous).FindDict("extra");
    AddStrings(extra, "read_files", &read);
    AddStrings(extra, "modified_files", &modified);
  }
  for (const size_t i : history_part) CollectFiles(At(history, i), &read, &modified);
  for (const size_t i : turn_part) CollectFiles(At(history, i), &read, &modified);
  for (const std::string& path : read) {
    if (!modified.contains(path)) plan.read_files.push_back(path);
  }
  plan.modified_files.assign(modified.begin(), modified.end());
  if (!history_part.empty()) plan.history = Serialize(history, history_part);
  if (!turn_part.empty()) plan.turn_prefix = Serialize(history, turn_part);
  plan.first_kept = first_kept;
  plan.tokens_before = EstimateContext(history, tool_tokens);
  return plan;
}

std::vector<std::string> SummaryPrompts(const CompactionPlan& plan, const std::string& focus) {
  const std::string additional = focus.empty() ? "" : "\n\nAdditional focus: " + focus;
  std::vector<std::string> prompts;
  if (plan.history) {
    std::string text = "<conversation>\n" + *plan.history + "\n</conversation>\n\n";
    if (!plan.previous_summary.empty())
      text += "<previous-summary>\n" + plan.previous_summary + "\n</previous-summary>\n\n";
    text += plan.previous_summary.empty() ? kHistoryPrompt : kUpdatePrompt;
    prompts.push_back(text + additional);
  }
  if (plan.turn_prefix) {
    prompts.push_back("# Conversation\n" + *plan.turn_prefix + "\n\n# Instructions\n" +
                      kTurnPrefixPrompt + additional);
  }
  return prompts;
}

std::string JoinSummaries(const CompactionPlan& plan, const std::vector<std::string>& replies) {
  std::string summary;
  if (plan.turn_prefix) {
    const std::string history_text =
        plan.history && replies.size() > 1
            ? replies.front()
            : (plan.previous_summary.empty() ? "No prior history." : plan.previous_summary);
    summary = history_text + "\n\n---\n\n**Turn Context (split turn):**\n\n" +
              (replies.empty() ? "" : replies.back());
  } else {
    summary = replies.empty() ? "" : replies.front();
  }
  return summary + FormatFileOperations(plan.read_files, plan.modified_files);
}

bool IsContextOverflow(const openai::ChatError& error) {
  using openai::ErrorCategory;
  if (error.category == ErrorCategory::kRateLimited || error.category == ErrorCategory::kCancelled)
    return false;
  const std::string text = NormalizeOverflowText(error.message + "\n" + error.provider_message +
                                                 "\n" + error.provider_code + "\n" +
                                                 error.provider_type);
  for (const char* pattern : kNotOverflow) {
    if (base::MatchPattern(text, pattern)) return false;
  }
  if (error.http_status == 413) return true;
  if (HasRequestTooLarge(text)) return true;
  for (const char* pattern : kOverflowPatterns) {
    if (base::MatchPattern(text, pattern)) return true;
  }
  return false;
}

}  // namespace miniswe::pi
