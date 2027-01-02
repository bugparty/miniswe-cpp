// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/text_view.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "miniswe/harness/common/sanitize.h"
#include "miniswe/harness/common/shell_command.h"
#include "miniswe/harness/pi/commands.h"
#include "miniswe/harness/pi/skills.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::pi {
namespace {

constexpr size_t kShownHead = 5;
constexpr size_t kShownTail = 10;
constexpr size_t kShownLineBytes = 1000;

constexpr char kApprovalPrompt[] =
    "Run it? Enter = yes, text = reject with a comment, /h = help\n> ";

using harness::SanitizeForTerminal;

/// A long output, shortened for the screen. The model gets all of it.
std::string Collapse(const std::string& text) {
  const std::vector<std::string> lines = SplitLines(text);
  auto shorten = [](const std::string& line) {
    if (line.size() <= kShownLineBytes) return line;
    return line.substr(0, NextCharacterStart(line, kShownLineBytes)) + " ...";
  };
  std::string out;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (lines.size() > kShownHead + kShownTail + 1 && i == kShownHead) {
      const size_t hidden = lines.size() - kShownHead - kShownTail;
      out += "... (" + base::NumberToString(hidden) + " lines not shown)\n";
      i = lines.size() - kShownTail;
    }
    out += shorten(lines[i]) + "\n";
  }
  return out;
}

/// Each line of |text| after |mark|.
std::string Marked(const std::string& text, const char* mark) {
  std::string out;
  for (const std::string& line :
       base::SplitString(text, "\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL))
    out += mark + SanitizeForTerminal(line) + "\n";
  return out;
}

/// |text| as a line of its own: sanitized, with a newline at the end.
std::string AsLines(const std::string& text) {
  std::string out = SanitizeForTerminal(text);
  if (out.empty() || out.back() != '\n') out += "\n";
  return out;
}

}  // namespace

std::string Subject(const std::string& tool, const std::string& arguments) {
  const auto dict = base::JSONReader::ReadDict(arguments, base::JSON_PARSE_RFC);
  return Subject(tool, dict ? &*dict : nullptr, arguments);
}

std::string Subject(const std::string& tool, const base::DictValue* dict, const std::string& raw) {
  if (dict) {
    if (const std::string* value = dict->FindString(tool == "bash" ? "command" : "path"))
      return *value;
  }
  return raw;
}

std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines =
      base::SplitString(text, "\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
  if (!lines.empty() && lines.back().empty()) lines.pop_back();
  return lines;
}

std::string NormalizeLine(std::string_view line) {
  return std::string(base::TrimWhitespaceASCII(harness::DecodeOutput(line), base::TRIM_ALL));
}

TextView::TextView(harness::UserIO io) : io_(std::move(io)) {}

TextView::~TextView() = default;

void TextView::Print(std::string text) {
  harness::Display display;
  display.text = std::move(text);
  io_.print.Run(display);
}

void TextView::EndLine() {
  reply_open_ = false;
  if (!line_open_) return;
  line_open_ = false;
  Print("\n");
}

void TextView::OnUserMessage(const std::string& text) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  EndLine();
  const std::string told = CollapseSkillBlock(text);
  std::string out = "\n";
  const char* mark = "> ";
  for (const std::string& line :
       base::SplitString(base::TrimString(told, "\n", base::TRIM_TRAILING), "\n",
                         base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL)) {
    out += mark + SanitizeForTerminal(line) + "\n";
    mark = "  ";
  }
  Print(std::move(out));
}

void TextView::OnReplyDelta(const std::string& text, bool thinking) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (thinking || text.empty()) return;  // the terminal does not show the reasoning
  if (!std::exchange(reply_open_, true)) Print("\n");
  line_open_ = text.back() != '\n';
  Print(SanitizeForTerminal(text));
}

void TextView::OnReplyEnd() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  EndLine();
}

void TextView::OnToolStart(const std::string& id,
                           const std::string& name,
                           const std::string& arguments) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  previewed_ = false;
  const std::string subject = Subject(name, arguments);
  const std::string shown_name = SanitizeForTerminal(name);
  call_labels_[id] =
      "[" + shown_name + "] " + SanitizeForTerminal(subject.substr(0, subject.find('\n')));
  EndLine();
  harness::Display display;
  display.kind = harness::Display::Kind::kMessage;
  display.title = "[" + shown_name + "]";
  display.text = SanitizeForTerminal(subject);
  io_.print.Run(display);
}

void TextView::OnToolEnd(const std::string& id, bool is_error, const std::string& output) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  EndLine();
  const auto label = call_labels_.find(id);
  Print((is_error ? "failed: " : "done: ") + (label == call_labels_.end() ? "" : label->second) +
        "\n" + Collapse(harness::SanitizeOutput(output)));
  if (label != call_labels_.end()) call_labels_.erase(label);
}

void TextView::OnNotice(const Notice& notice) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  EndLine();
  switch (notice.kind) {
    case Notice::Kind::kCompactionStart:
      Print("Compacting the conversation...\n");
      break;
    case Notice::Kind::kModelError:
      Print("Model error: " + SanitizeForTerminal(notice.text) + "\n");
      break;
    case Notice::Kind::kInterrupted:
      Print("\nInterrupted.\n");
      break;
    case Notice::Kind::kCompactionEnd:
      if (!notice.text.empty()) Print(AsLines(notice.text));
      break;
    case Notice::Kind::kInfo:
    case Notice::Kind::kRetry:
    case Notice::Kind::kSaveError:
    case Notice::Kind::kLimitsExceeded:
      Print(AsLines(notice.text));
      break;
  }
}

void TextView::OnResumed(const std::string& session_id,
                         const base::FilePath& cwd,
                         const base::ListValue& messages) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  EndLine();
  call_labels_.clear();
  const auto text_of = [&](size_t i) {
    const std::string* content = messages[i].GetDict().FindString("content");
    return content ? *content : std::string();
  };
  const auto role_of = [&](size_t i) { return *messages[i].GetDict().FindString("role"); };
  std::string text = "Resumed " + session_id.substr(0, 8) + " (" +
                     base::NumberToString(messages.empty() ? 0 : messages.size() - 1) +
                     " messages) in " + SanitizeForTerminal(cwd.value()) + "\n";
  size_t question = messages.size();
  while (question > 1 && role_of(question - 1) != "user") --question;
  if (question > 1) {
    text += "You: " + SanitizeForTerminal(Collapse(CollapseSkillBlock(text_of(question - 1))));
    for (size_t i = messages.size(); i > question; --i) {
      const base::DictValue& message = messages[i - 1].GetDict();
      const base::DictValue* extra = message.FindDict("extra");
      if (role_of(i - 1) == "assistant" && !text_of(i - 1).empty() &&
          !(extra && extra->FindBool("partial").value_or(false))) {
        text += SanitizeForTerminal(Collapse(text_of(i - 1)));
        break;
      }
    }
  }
  Print(text);
}

namespace {

/// The line that tells whether a `write` creates its file or replaces one; empty if that was
/// not looked at.
std::string WriteNote(const WriteTarget& target) {
  switch (target.kind) {
    case WriteTarget::Kind::kUnknown:
      return "";
    case WriteTarget::Kind::kNew:
      return "new file\n";
    case WriteTarget::Kind::kText: {
      const size_t lines = CountLines(target.old_text);
      return "overwrites an existing file (" + base::NumberToString(lines) +
             (lines == 1 ? " line)\n" : " lines)\n");
    }
    case WriteTarget::Kind::kOpaque:
      return "overwrites an existing file\n";
    case WriteTarget::Kind::kDirectory:
      return "is a directory (the write will fail)\n";
  }
  return "";
}

}  // namespace

void TextView::ShowPreview(const ApprovalRequest& request) {
  const std::string* path = request.arguments.FindString("path");
  if (request.outside_cwd) {
    EndLine();
    Print(SanitizeForTerminal(path ? *path : "") +
          " is outside the working directory; reading it sends it to the model provider.\n");
    return;
  }
  // The call was shown when it started. For a file, repeat the path as it will be used
  // and show what goes into it.
  if (path && request.tool_name != "bash") {
    EndLine();
    Print("path: " + SanitizeForTerminal(*path) + "\n");
  }
  if (const base::ListValue* edits = request.arguments.FindList("edits");
      edits && request.tool_name == "edit") {
    std::string text;
    for (const base::Value& edit : *edits) {
      text += Marked(*edit.GetDict().FindString("oldText"), "- ") +
              Marked(*edit.GetDict().FindString("newText"), "+ ");
    }
    EndLine();
    Print(std::move(text));
  } else if (const std::string* content = request.arguments.FindString("content");
             content && request.tool_name == "write") {
    EndLine();
    Print(WriteNote(request.target) + Marked(*content, "+ "));
  }
}

void TextView::RequestApproval(const ApprovalRequest& request,
                               base::OnceCallback<void(ApprovalAnswer)> answer) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!std::exchange(previewed_, true)) ShowPreview(request);
  EndLine();
  io_.ask.Run(kApprovalPrompt, base::BindOnce(&TextView::OnApprovalLine,
                                              weak_factory_.GetWeakPtr(), std::move(answer)));
}

void TextView::OnApprovalLine(base::OnceCallback<void(ApprovalAnswer)> answer,
                              std::optional<std::string> line) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  ApprovalAnswer given;  // nobody to answer: never assume consent
  if (line) {
    given.text = NormalizeLine(*line);
    if (IsApprovalCommand(given.text)) {
      given.kind = ApprovalAnswer::Kind::kCommand;
    } else if (given.text.empty()) {
      given.kind = ApprovalAnswer::Kind::kAllow;
    } else {
      given.kind = ApprovalAnswer::Kind::kReject;
    }
  }
  std::move(answer).Run(std::move(given));
}

void TextView::AskMessage(Input answer) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  EndLine();
  io_.ask.Run("\n> ", std::move(answer));
}

void TextView::AskLine(const std::string& prompt, Input answer) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  EndLine();
  io_.ask.Run(prompt, std::move(answer));
}

}  // namespace miniswe::pi
