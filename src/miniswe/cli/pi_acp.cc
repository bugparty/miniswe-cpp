// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/cli/pi_acp.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <map>
#include <tuple>
#include <optional>
#include <utility>
#include <vector>

#include "base/auto_reset.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/memory/raw_ptr.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/uuid.h"
#include "miniswe/harness/pi/agent.h"
#include "miniswe/harness/pi/commands.h"
#include "miniswe/harness/pi/text_view.h"
#include "miniswe/harness/pi/tools/path_utils.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::cli {
namespace {

constexpr int kInvalidParams = -32602;
constexpr int kInternalError = -32603;
constexpr int kMethodNotFound = -32601;
constexpr int kSessionNotFound = -32002;
constexpr int kRequestCancelled = -32800;

/// The longest title of a tool call, in bytes.
constexpr size_t kTitleBytes = 200;

using acp::ToValidUtf8;

base::unexpected<acp::Error> Fail(int code, std::string message) {
  return base::unexpected(acp::Error{code, std::move(message), std::nullopt});
}

std::string NewId() {
  return base::Uuid::GenerateRandomV4().AsLowercaseString();
}

/// A JSON integer; the numbers here (tokens) fit, and are not sent as doubles.
base::Value Integer(int64_t value) {
  return base::Value(static_cast<int>(std::clamp<int64_t>(value, 0, INT_MAX)));
}

base::DictValue TextBlock(const std::string& text) {
  return base::DictValue().Set("type", "text").Set("text", ToValidUtf8(text));
}

/// The first line of |text|, shortened; "..." tells that there is more, which the client
/// that decides on a call must not miss.
std::string FirstLine(const std::string& text, size_t limit) {
  const size_t end = text.find('\n');
  std::string line = text.substr(0, end);
  bool more = end != std::string::npos && end + 1 < text.size();
  if (line.size() > limit) {
    line.resize(pi::NextCharacterStart(line, limit));
    more = true;
  }
  return ToValidUtf8(line) + (more ? " ..." : "");
}

/// What a call is about: bash's command, or the path. The same rule as the terminal's.
std::string Subject(const std::string& tool, const std::string& arguments) {
  if (const auto dict = base::JSONReader::ReadDict(arguments, base::JSON_PARSE_RFC)) {
    if (const std::string* value = dict->FindString(tool == "bash" ? "command" : "path"))
      return *value;
  }
  return arguments;
}

const char* KindOf(const std::string& tool) {
  if (tool == "bash") return "execute";
  if (tool == "read") return "read";
  if (tool == "grep" || tool == "find" || tool == "ls") return "search";
  if (tool == "edit" || tool == "write") return "edit";
  return "other";
}

/// |text|'s lines, without the empty one that a final newline leaves.
std::vector<std::string> Lines(const std::string& text) {
  std::vector<std::string> lines =
      base::SplitString(text, "\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
  if (!lines.empty() && lines.back().empty()) lines.pop_back();
  return lines;
}

std::string Hunk(const std::string& old_text, const std::string& new_text) {
  const std::vector<std::string> before = Lines(old_text);
  const std::vector<std::string> after = Lines(new_text);
  std::string out = "@@ -" + std::string(before.empty() ? "0,0" : "1," + std::to_string(before.size())) +
                    " +" + (after.empty() ? "0,0" : "1," + std::to_string(after.size())) + " @@\n";
  for (const std::string& line : before) out += "-" + line + "\n";
  for (const std::string& line : after) out += "+" + line + "\n";
  return out;
}

/// The `diff` content of an `edit` or `write` call, or nullopt for other calls and
/// arguments that are not usable. The file is not read, so the line numbers of the hunks
/// stand for the position in the text shown, not in the file.
std::optional<base::DictValue> DiffOf(const std::string& tool,
                                      const base::DictValue& arguments,
                                      const base::FilePath& cwd,
                                      const std::string& home) {
  if (tool != "edit" && tool != "write") return std::nullopt;
  const std::string* path = arguments.FindString("path");
  if (!path) return std::nullopt;
  const base::FilePath absolute = pi::ResolveToCwd(*path, cwd, home);
  if (!absolute.IsAbsolute()) return std::nullopt;
  const std::string name = absolute.value();
  std::string patch = "diff --git " + name + " " + name + "\n--- " + name + "\n+++ " + name + "\n";
  if (tool == "edit") {
    const base::ListValue* edits = arguments.FindList("edits");
    if (!edits || edits->empty()) return std::nullopt;
    for (const base::Value& edit : *edits) {
      const base::DictValue* dict = edit.GetIfDict();
      const std::string* old_text = dict ? dict->FindString("oldText") : nullptr;
      const std::string* new_text = dict ? dict->FindString("newText") : nullptr;
      if (!old_text || !new_text) return std::nullopt;
      patch += Hunk(*old_text, *new_text);
    }
  } else {
    const std::string* content = arguments.FindString("content");
    if (!content) return std::nullopt;
    patch += Hunk("", *content);
  }
  return base::DictValue()
      .Set("type", "diff")
      .Set("changes", base::ListValue().Append(
                          base::DictValue().Set("operation", "modify").Set("path", ToValidUtf8(name))))
      .Set("patch", base::DictValue().Set("format", "git_patch").Set("text", ToValidUtf8(patch)));
}

base::DictValue SelectOption(const std::string& value, const std::string& description) {
  return base::DictValue()
      .Set("value", value)
      .Set("name", value)
      .Set("description", description);
}

/// The class of a text that is the first line of a notice and, after it, the details.
base::DictValue NoticeOf(const char* severity, const std::string& text) {
  const std::string trimmed = ToValidUtf8(std::string(base::TrimWhitespaceASCII(text, base::TRIM_ALL)));
  const size_t end = trimmed.find('\n');
  base::DictValue notice = base::DictValue().Set("sessionUpdate", "notice").Set("severity", severity);
  notice.Set("title", trimmed.substr(0, end));
  if (end != std::string::npos) {
    notice.Set("description",
               std::string(base::TrimWhitespaceASCII(trimmed.substr(end), base::TRIM_ALL)));
  }
  return notice;
}

/// Whether the session handles |text| itself, answering at once instead of taking it as a
/// message for the model.
bool IsSessionCommand(const std::string& text) {
  if (text == "/h" || text == "/y" || text == "/c") return true;
  const std::optional<pi::CommandLine> command = pi::ParseCommand(text);
  if (!command) return false;
  if (command->name == "compact" || command->name == "resume" || command->name == "thinking")
    return true;
  return (command->name == "new" || command->name == "session") && command->argument.empty();
}

}  // namespace

struct PiAcp::Created {
  std::string error;  ///< for the client; empty if the directory is fine
  std::unique_ptr<pi::SessionStore> store;
  pi::ContextFiles context;
};

/// What the session tells and asks, as ACP messages. Lives in the session; the PiAcp
/// reaches it by a raw pointer that stays valid until Detach().
class PiAcp::View : public pi::SessionView {
 public:
  View(PiAcp* acp, uint64_t generation, std::string session_id, base::FilePath cwd)
      : acp_(acp),
        generation_(generation),
        session_id_(std::move(session_id)),
        cwd_(std::move(cwd)),
        home_(std::getenv("HOME") ? std::getenv("HOME") : "") {}

  ~View() override = default;

  void Attach(pi::Session* session) {
    session_ = session;
    sent_yolo_ = session->yolo();
    sent_thinking_ = session->thinking();
  }

  /// The session goes away: nothing more is told, and a prompt that was not taken is
  /// withdrawn.
  void Detach() {
    detached_ = true;
    weak_factory_.InvalidateWeakPtrs();
    if (prompt_reply_) {
      std::move(prompt_reply_).Run(Fail(kRequestCancelled, "Request cancelled"));
    }
    ask_.Reset();
  }

  /// The session/new response is on its way: from here on the client hears of the state.
  void Announce() {
    announced_ = true;
    SendIdle("end_turn", std::nullopt);
    session_->ThinkingLevels(
        base::BindOnce(&View::OnLevels, weak_factory_.GetWeakPtr()));
  }

  bool idle() const { return !ask_.is_null(); }
  bool finished() const { return finished_; }

  base::ListValue ConfigOptions() const {
    const bool yolo = session_->yolo();
    base::ListValue options;
    options.Append(
        base::DictValue()
            .Set("type", "select")
            .Set("configId", "mode")
            .Set("name", "Mode")
            .Set("category", "mode")
            .Set("description", "Whether tool calls wait for your decision")
            .Set("currentValue", yolo ? "yolo" : "confirm")
            .Set("options",
                 base::ListValue()
                     .Append(SelectOption("confirm", "Ask before each tool call"))
                     .Append(SelectOption("yolo", "Run tool calls without asking"))));
    std::vector<std::string> levels = levels_.value_or(std::vector<std::string>{"default"});
    const std::string current = session_->thinking();
    if (!std::ranges::contains(levels, current)) levels.push_back(current);
    base::ListValue choices;
    for (const std::string& level : levels) {
      choices.Append(SelectOption(
          level, level == "default" ? "The server decides" : "How much the model thinks"));
    }
    options.Append(base::DictValue()
                       .Set("type", "select")
                       .Set("configId", "thinking")
                       .Set("name", "Thinking")
                       .Set("category", "thought_level")
                       .Set("description", "How much the model thinks before it answers")
                       .Set("currentValue", current)
                       .Set("options", std::move(choices)));
    return options;
  }

  static base::ListValue AvailableCommands() {
    return base::ListValue()
        .Append(base::DictValue()
                    .Set("type", "command")
                    .Set("name", "compact")
                    .Set("description", "Summarize the older messages")
                    .Set("input", base::DictValue().Set("type", "text").Set("hint", "what to keep")))
        .Append(base::DictValue()
                    .Set("type", "command")
                    .Set("name", "session")
                    .Set("description", "Show where this conversation is saved and how large it is"));
  }

  /// Why |text| cannot be a message: the commands that would replace the conversation under
  /// the id that the client knows. Null if it can.
  static const char* Refuses(const std::string& text) {
    const std::optional<pi::CommandLine> command =
        pi::ParseCommand(base::TrimWhitespaceASCII(text, base::TRIM_ALL));
    if (command && (command->name == "new" || command->name == "resume"))
      return "/new and /resume are done with session/new and session/resume";
    return nullptr;
  }

  /// A message of the client while the session waits for one. The caller checked idle() and
  /// Refuses().
  void StartPrompt(const std::string& text, acp::Reply reply) {
    const std::string trimmed(base::TrimWhitespaceASCII(text, base::TRIM_ALL));
    pi::Input ask = std::move(ask_);
    ask_.Reset();
    if (IsSessionCommand(trimmed)) {
      // The session answers it without a message of the user in its history.
      const std::string id = NewId();
      std::move(reply).Run(base::Value(base::DictValue().Set("messageId", id)));
      SendUserMessage(id, trimmed);
      SendState("running");
    } else {
      prompt_reply_ = std::move(reply);
    }
    std::move(ask).Run(trimmed);
  }

  /// Whether |value| is one of the levels on offer.
  bool HasThinkingLevel(const std::string& value) const {
    const base::ListValue options = ConfigOptions();
    for (const base::Value& choice : *options[1].GetDict().FindList("options")) {
      const std::string* name = choice.GetDict().FindString("value");
      if (name && *name == value) return true;
    }
    return false;
  }

  void SetMode(bool yolo) {
    base::AutoReset<bool> quiet(&suppress_info_, true);
    session_->SetYolo(yolo);
    sent_yolo_ = session_->yolo();
  }

  void SetThinking(const std::string& level) {
    base::AutoReset<bool> quiet(&suppress_info_, true);
    session_->SetThinking(level);
    sent_thinking_ = session_->thinking();
  }

  /// `session/cancel` or the start of `session/close`: the run is stopped, and the question
  /// that is open with the client is withdrawn.
  void Cancel() {
    if (has_permission_) {
      has_permission_ = false;
      acp_->connection_->CancelRequest(permission_id_);
    }
    session_->Stop();
  }

  /// The session ended without asking again (a limit was reached).
  void OnFinished(pi::RunResult result) {
    finished_ = true;
    ask_.Reset();
    if (prompt_reply_) std::move(prompt_reply_).Run(Fail(kRequestCancelled, "Request cancelled"));
    using Status = pi::RunResult::Status;
    switch (result.status) {
      case Status::kStopped:
        SendIdle("end_turn", std::nullopt);
        break;
      case Status::kAborted:
        SendIdle("cancelled", std::nullopt);
        break;
      case Status::kModelError:
        SendIdle("error", result.error);
        break;
      case Status::kLimitsExceeded:
      case Status::kTimeExceeded:
        SendIdle("max_turn_requests", std::nullopt);
        break;
    }
  }

  // pi::SessionView:
  void OnUserMessage(const std::string& text) override {
    std::string id;
    if (prompt_reply_) {
      id = NewId();
      std::move(prompt_reply_).Run(base::Value(base::DictValue().Set("messageId", id)));
    } else {
      id = NewId();
    }
    SendUserMessage(id, text);
    SendState("running");
  }

  void OnReplyDelta(const std::string& text, bool thinking) override {
    if (text.empty()) return;
    std::string& id = thinking ? thought_id_ : reply_id_;
    if (id.empty()) id = NewId();
    Update(base::DictValue()
               .Set("sessionUpdate", thinking ? "agent_thought_chunk" : "agent_message_chunk")
               .Set("messageId", id)
               .Set("content", TextBlock(text)));
  }

  void OnReplyEnd() override {
    reply_id_.clear();
    thought_id_.clear();
    if (usage_posted_ || detached_) return;
    // The message joins the history just after this event.
    usage_posted_ = true;
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&View::ReportUsageLater, weak_factory_.GetWeakPtr()));
  }

  void OnToolStart(const std::string& id,
                   const std::string& name,
                   const std::string& arguments) override {
    Call call;
    call.name = name;
    call.title = ToValidUtf8(name + ": " + FirstLine(Subject(name, arguments), kTitleBytes));
    call.kind = KindOf(name);
    if (std::optional<base::Value> raw = base::JSONReader::Read(arguments, base::JSON_PARSE_RFC)) {
      call.raw_input = std::move(*raw);
    } else {
      call.raw_input = base::Value(ToValidUtf8(arguments));
    }
    if (const base::DictValue* dict = call.raw_input.GetIfDict()) {
      if (const std::string* path = dict->FindString("path");
          path && (name == "read" || name == "edit" || name == "write")) {
        const base::FilePath absolute = pi::ResolveToCwd(*path, cwd_, home_);
        if (absolute.IsAbsolute()) {
          call.location = ToValidUtf8(absolute.value());
        }
      }
      call.diff = DiffOf(name, *dict, cwd_, home_);
    }
    Call& stored = calls_[id] = std::move(call);
    Update(CallUpdate(id, stored, "pending", /*with_input=*/true));
    // Nothing is asked in yolo mode.
    if (session_->yolo()) SendInProgress(id, stored);
  }

  void OnToolEnd(const std::string& id, bool is_error, const std::string& output) override {
    auto found = calls_.find(id);
    if (found == calls_.end()) {
      Call call;
      call.title = "tool call";
      call.kind = "other";
      found = calls_.emplace(id, std::move(call)).first;
    }
    Call& call = found->second;
    // A call that was not asked about (a read inside the directory) has run just now.
    if (!call.in_progress && !call.rejected) SendInProgress(id, call);
    base::ListValue content;
    content.Append(base::DictValue().Set("type", "content").Set("content", TextBlock(output)));
    if (call.diff && !is_error) content.Append(call.diff->Clone());
    Update(base::DictValue()
               .Set("sessionUpdate", "tool_call_update")
               .Set("toolCallId", ToValidUtf8(id))
               .Set("status", is_error ? "failed" : "completed")
               .Set("content", std::move(content)));
    calls_.erase(found);
  }

  void OnNotice(const pi::Notice& notice) override {
    using Kind = pi::Notice::Kind;
    switch (notice.kind) {
      case Kind::kInfo:
        if (!suppress_info_) Update(NoticeOf("info", notice.text));
        break;
      case Kind::kRetry:
        Update(NoticeOf("warning", notice.text));
        break;
      case Kind::kSaveError:
        Update(NoticeOf("warning", notice.text));
        break;
      case Kind::kModelError:
        model_error_ = ToValidUtf8(notice.text);
        Update(NoticeOf("error", notice.text.empty() ? "Model error" : notice.text));
        break;
      case Kind::kInterrupted:
        interrupted_ = true;
        break;
      case Kind::kLimitsExceeded:
        limits_reached_ = true;
        Update(NoticeOf("warning", notice.text));
        break;
      case Kind::kCompactionStart:
        compaction_id_ = NewId();
        Update(base::DictValue()
                   .Set("sessionUpdate", "compaction_update")
                   .Set("compactionId", compaction_id_)
                   .Set("status", "in_progress"));
        break;
      case Kind::kCompactionEnd: {
        if (compaction_id_.empty()) compaction_id_ = NewId();
        base::DictValue update = base::DictValue()
                                     .Set("sessionUpdate", "compaction_update")
                                     .Set("compactionId", compaction_id_);
        if (notice.text.empty()) {
          update.Set("status", "cancelled");
        } else if (notice.text.starts_with("Compaction failed")) {
          update.Set("status", "failed");
          update.Set("error", ToValidUtf8(notice.text));
        } else {
          update.Set("status", "completed");
          update.Set("summary", base::ListValue().Append(TextBlock(notice.text)));
        }
        compaction_id_.clear();
        Update(std::move(update));
        break;
      }
    }
  }

  void OnResumed(const std::string&, const base::FilePath&, const base::ListValue&) override {}

  void RequestApproval(pi::ApprovalRequest request,
                       base::OnceCallback<void(pi::ApprovalAnswer)> answer) override {
    if (detached_) return;
    Call& call = calls_[request.tool_call_id];
    if (call.title.empty()) {  // not announced: tell what is known
      call.name = request.tool_name;
      call.title = ToValidUtf8(request.tool_name);
      call.kind = KindOf(request.tool_name);
    }
    base::DictValue tool_call = CallUpdate(request.tool_call_id, call, "pending", /*with_input=*/true);
    tool_call.Remove("sessionUpdate");
    base::DictValue params;
    params.Set("sessionId", session_id_);
    params.Set("title", "Allow " + call.title + "?");
    if (request.outside_cwd) {
      params.Set("description",
                 "This file is outside the working directory. Reading it sends it to the "
                 "model provider.");
    }
    params.Set("subject",
               base::DictValue().Set("type", "tool_call").Set("toolCall", std::move(tool_call)));
    params.Set("options",
               base::ListValue()
                   .Append(Option("allow_once", "Allow", "allow_once"))
                   .Append(Option("allow_always", "Always allow", "allow_always"))
                   .Append(Option("reject_once", "Reject", "reject_once")));
    SendState("requires_action");
    has_permission_ = true;
    permission_id_ = acp_->connection_->Request(
        "session/request_permission", std::move(params),
        base::BindOnce(&View::OnPermissionReply, weak_factory_.GetWeakPtr(),
                       request.tool_call_id, std::move(answer)));
  }

  void AskMessage(pi::Input answer) override {
    if (detached_) return;
    ask_ = std::move(answer);
    if (prompt_reply_) {
      // The run ended before its message was taken, as a cancel does.
      std::move(prompt_reply_).Run(Fail(kRequestCancelled, "Request cancelled"));
    }
    if (!announced_) return;  // the response to session/new comes first
    ReportUsage();
    SyncConfig();
    if (interrupted_) {
      SendIdle("cancelled", std::nullopt);
    } else if (limits_reached_) {
      SendIdle("max_turn_requests", std::nullopt);
    } else if (!model_error_.empty()) {
      SendIdle("error", model_error_);
    } else {
      SendIdle("end_turn", std::nullopt);
    }
    interrupted_ = false;
    limits_reached_ = false;
    model_error_.clear();
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&PiAcp::OnActiveIdle, acp_->weak_factory_.GetWeakPtr(),
                                  generation_));
  }

  void AskLine(const std::string&, pi::Input answer) override {
    // New limits are never asked of the client: the session ends.
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(std::move(answer), std::nullopt));
  }

 private:
  struct Call {
    std::string name;
    std::string title;
    std::string kind;
    base::Value raw_input;
    std::string location;  ///< absolute path of the file, if the call names one
    std::optional<base::DictValue> diff;
    bool in_progress = false;
    bool rejected = false;
  };

  static base::DictValue Option(const char* id, const char* name, const char* kind) {
    return base::DictValue().Set("optionId", id).Set("name", name).Set("kind", kind);
  }

  void Update(base::DictValue update) {
    if (detached_) return;
    acp_->connection_->Notify(
        "session/update",
        base::DictValue().Set("sessionId", session_id_).Set("update", std::move(update)));
  }

  base::DictValue CallUpdate(const std::string& id,
                             const Call& call,
                             const char* status,
                             bool with_input) {
    base::DictValue update;
    update.Set("sessionUpdate", "tool_call_update");
    update.Set("toolCallId", ToValidUtf8(id));
    if (!call.name.empty()) update.Set("name", ToValidUtf8(call.name));
    update.Set("title", call.title);
    update.Set("kind", call.kind);
    update.Set("status", status);
    if (with_input && !call.raw_input.is_none()) update.Set("rawInput", call.raw_input.Clone());
    if (!call.location.empty()) {
      update.Set("locations",
                 base::ListValue().Append(base::DictValue().Set("path", call.location)));
    }
    if (call.diff) update.Set("content", base::ListValue().Append(call.diff->Clone()));
    return update;
  }

  void SendInProgress(const std::string& id, Call& call) {
    call.in_progress = true;
    Update(base::DictValue()
               .Set("sessionUpdate", "tool_call_update")
               .Set("toolCallId", ToValidUtf8(id))
               .Set("status", "in_progress"));
  }

  void SendUserMessage(const std::string& id, const std::string& text) {
    Update(base::DictValue()
               .Set("sessionUpdate", "user_message")
               .Set("messageId", id)
               .Set("content", base::ListValue().Append(TextBlock(text))));
  }

  void SendState(const char* state) {
    if (state_ == state) return;
    state_ = state;
    Update(base::DictValue().Set("sessionUpdate", "state_update").Set("state", state));
  }

  /// |error| is the message of a model error.
  void SendIdle(const char* reason, std::optional<std::string> error) {
    state_ = "idle";
    base::DictValue update = base::DictValue()
                                 .Set("sessionUpdate", "state_update")
                                 .Set("state", "idle")
                                 .Set("stopReason", reason);
    if (error) {
      update.Set("error", base::DictValue()
                              .Set("code", kInternalError)
                              .Set("message", ToValidUtf8(*error)));
    }
    Update(std::move(update));
  }

  /// A change of mode or of thinking that the client did not ask for (a slash command).
  void SyncConfig() {
    if (session_->yolo() == sent_yolo_ && session_->thinking() == sent_thinking_) return;
    sent_yolo_ = session_->yolo();
    sent_thinking_ = session_->thinking();
    SendConfig();
  }

  void SendConfig() {
    Update(base::DictValue()
               .Set("sessionUpdate", "config_option_update")
               .Set("configOptions", ConfigOptions()));
  }

  void OnLevels(std::vector<std::string> levels) {
    levels_ = std::move(levels);
    sent_thinking_ = session_->thinking();
    SendConfig();
  }

  void ReportUsageLater() {
    usage_posted_ = false;
    ReportUsage();
  }

  /// `usage_update` when the history or the cost changed since the last one.
  void ReportUsage() {
    if (detached_) return;
    const pi::Agent& agent = session_->agent();
    const std::tuple<size_t, int, double> key = {agent.messages().size(), agent.n_calls(),
                                                 agent.cost()};
    if (key == usage_key_) return;
    usage_key_ = key;
    base::DictValue update = base::DictValue()
                                 .Set("sessionUpdate", "usage_update")
                                 .Set("used", Integer(session_->ContextTokens()))
                                 .Set("size", Integer(agent.config().compaction.context_window));
    if (agent.cost_reported()) {
      update.Set("cost", base::DictValue().Set("amount", agent.cost()).Set("currency", "USD"));
    }
    Update(std::move(update));
  }

  /// The client's decision. Whatever is not a clear yes is a no.
  void OnPermissionReply(const std::string& call_id,
                         base::OnceCallback<void(pi::ApprovalAnswer)> answer,
                         base::expected<base::Value, acp::Error> result) {
    has_permission_ = false;
    pi::ApprovalAnswer given;
    given.kind = pi::ApprovalAnswer::Kind::kReject;
    if (result.has_value() && result->is_dict()) {
      const base::DictValue* outcome = result->GetDict().FindDict("outcome");
      const std::string* kind = outcome ? outcome->FindString("outcome") : nullptr;
      const std::string* option = outcome ? outcome->FindString("optionId") : nullptr;
      if (kind && *kind == "selected" && option) {
        if (*option == "allow_once") {
          given.kind = pi::ApprovalAnswer::Kind::kAllow;
        } else if (*option == "allow_always") {
          given.kind = pi::ApprovalAnswer::Kind::kCommand;
          given.text = "/y";
        }
      }
    }
    // Through the task queue: when the connection has just ended, the closing comes first
    // and withdraws this question, so that a broken pipe is never taken for a no that lets
    // the run go on.
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&View::Answer, weak_factory_.GetWeakPtr(), call_id,
                                  std::move(answer), std::move(given)));
  }

  void Answer(const std::string& call_id,
              base::OnceCallback<void(pi::ApprovalAnswer)> answer,
              pi::ApprovalAnswer given) {
    if (acp_->closing_) return;
    const auto found = calls_.find(call_id);
    const bool allowed = given.kind != pi::ApprovalAnswer::Kind::kReject;
    if (found != calls_.end()) {
      if (allowed) SendInProgress(call_id, found->second);
      else found->second.rejected = true;
    }
    SendState("running");
    // The client chose the mode: it needs no notice of it, only the option's new value.
    const bool always = given.kind == pi::ApprovalAnswer::Kind::kCommand;
    base::AutoReset<bool> quiet(&suppress_info_, suppress_info_ || always);
    std::move(answer).Run(std::move(given));
    if (always) SyncConfig();
  }

  const raw_ptr<PiAcp> acp_;
  const uint64_t generation_;
  const std::string session_id_;
  const base::FilePath cwd_;
  const std::string home_;
  raw_ptr<pi::Session> session_ = nullptr;
  bool detached_ = false;
  bool announced_ = false;
  bool finished_ = false;
  pi::Input ask_;                ///< the session waits for a message: this answers it
  acp::Reply prompt_reply_;      ///< a prompt that was given to the session, not yet inserted
  std::string state_;
  std::string reply_id_;
  std::string thought_id_;
  std::map<std::string, Call> calls_;
  bool has_permission_ = false;
  int64_t permission_id_ = 0;
  bool suppress_info_ = false;   ///< the client changed a setting itself: no need to tell
  bool interrupted_ = false;
  bool limits_reached_ = false;
  std::string model_error_;
  std::string compaction_id_;
  bool sent_yolo_ = false;
  std::string sent_thinking_;
  std::optional<std::vector<std::string>> levels_;
  bool usage_posted_ = false;
  std::tuple<size_t, int, double> usage_key_ = {0, 0, 0};

  base::WeakPtrFactory<View> weak_factory_{this};
};

struct PiAcp::Active {
  uint64_t generation = 0;
  std::string id;
  base::FilePath cwd;
  std::unique_ptr<pi::Session> session;
  raw_ptr<View> view;       ///< owned by |session|
  bool finished = false;    ///< the session's done callback ran
  /// Closes and the creation of a session that wait until the session is at its prompt: every
  /// one of them is answered.
  std::vector<base::OnceClosure> on_idle;
};

PiAcp::PiAcp(int in_fd,
             int out_fd,
             Factory factory,
             ContextLoader context_loader,
             base::FilePath sessions_root,
             std::string version)
    : in_fd_(in_fd),
      out_fd_(out_fd),
      factory_(std::move(factory)),
      context_loader_(std::move(context_loader)),
      sessions_root_(std::move(sessions_root)),
      version_(std::move(version)) {}

PiAcp::~PiAcp() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (active_) {
    active_->view->Detach();
    active_.reset();
  }
}

void PiAcp::Run(base::OnceCallback<void(int)> done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  done_ = std::move(done);
  acp::Connection::Handlers handlers;
  handlers.initialize = base::BindRepeating(&PiAcp::Initialize, base::Unretained(this));
  handlers.request = base::BindRepeating(&PiAcp::OnRequest, base::Unretained(this));
  handlers.notification = base::BindRepeating(&PiAcp::OnNotification, base::Unretained(this));
  handlers.closed = base::BindOnce(&PiAcp::Shutdown, base::Unretained(this));
  connection_ = std::make_unique<acp::Connection>(in_fd_, out_fd_, std::move(handlers));
  connection_->Start();
}

base::DictValue PiAcp::Initialize(const base::DictValue&) {
  return base::DictValue()
      .Set("info", base::DictValue().Set("name", "miniswe").Set("version", version_))
      .Set("capabilities",
           base::DictValue().Set(
               "session",
               base::DictValue()
                   .Set("list", base::DictValue())
                   .Set("resume", base::DictValue())
                   .Set("close", base::DictValue())
                   .Set("prompt",
                        base::DictValue().Set(
                            "delivery", base::DictValue()
                                            .Set("steer", base::DictValue())
                                            .Set("queue", base::DictValue())))));
}

void PiAcp::OnRequest(const std::string& method, base::DictValue params, acp::Reply reply) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closing_) {
    std::move(reply).Run(Fail(kInternalError, "The agent is shutting down"));
    return;
  }
  if (method == "session/new") {
    NewSession(std::move(params), std::move(reply));
  } else if (method == "session/prompt") {
    Prompt(std::move(params), std::move(reply));
  } else if (method == "session/close") {
    CloseSession(std::move(params), std::move(reply));
  } else if (method == "session/set_config_option") {
    SetConfigOption(std::move(params), std::move(reply));
  } else {
    std::move(reply).Run(Fail(kMethodNotFound, "Method not found: " + method));
  }
}

void PiAcp::OnNotification(const std::string& method, base::DictValue params) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closing_) return;
  if (method == "session/cancel") Cancel(params);
}

PiAcp::Active* PiAcp::Find(const base::DictValue& params, acp::Reply* reply) {
  const std::string* id = params.FindString("sessionId");
  if (!id) {
    if (reply) std::move(*reply).Run(Fail(kInvalidParams, "sessionId is required"));
    return nullptr;
  }
  if (!active_ || active_->id != *id) {
    if (reply) {
      std::move(*reply).Run(base::unexpected(acp::Error{
          kSessionNotFound, "Session not found",
          base::Value(base::DictValue().Set("sessionId", acp::ToValidUtf8(*id)))}));
    }
    return nullptr;
  }
  return active_.get();
}

void PiAcp::NewSession(base::DictValue params, acp::Reply reply) {
  if (creating_) {
    std::move(reply).Run(Fail(kInternalError, "Another session/new is being served"));
    return;
  }
  const std::string* cwd = params.FindString("cwd");
  if (!cwd || cwd->empty() || cwd->find('\0') != std::string::npos ||
      !base::FilePath(*cwd).IsAbsolute()) {
    std::move(reply).Run(Fail(kInvalidParams, "cwd must be an absolute path"));
    return;
  }
  creating_ = true;
  base::FilePath path(*cwd);
  CloseActive(base::BindOnce(
      [](base::WeakPtr<PiAcp> self, base::FilePath cwd, acp::Reply reply) {
        if (!self) return;
        if (self->closing_) {
          self->creating_ = false;
          std::move(reply).Run(Fail(kInternalError, "The agent is shutting down"));
          self->MaybeExit();
          return;
        }
        base::ThreadPool::PostTaskAndReplyWithResult(
            FROM_HERE, {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
            base::BindOnce(
                [](base::FilePath root, ContextLoader loader, base::FilePath cwd) {
                  Created created;
                  if (!base::DirectoryExists(cwd)) {
                    created.error = "cwd is not an existing directory: " + cwd.value();
                  } else {
                    if (!root.empty()) created.store = pi::SessionStore::Create(root, cwd);
                    if (loader) created.context = loader.Run(cwd);
                  }
                  return created;
                },
                self->sessions_root_, self->context_loader_, cwd),
            base::BindOnce(&PiAcp::OnCreated, self, cwd, std::move(reply)));
      },
      weak_factory_.GetWeakPtr(), std::move(path), std::move(reply)));
}

void PiAcp::OnCreated(base::FilePath cwd, acp::Reply reply, Created created) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  creating_ = false;
  if (closing_) {
    std::move(reply).Run(Fail(kInternalError, "The agent is shutting down"));
    MaybeExit();
    return;
  }
  if (!created.error.empty()) {
    std::move(reply).Run(Fail(kInvalidParams, created.error));
    return;
  }
  const uint64_t generation = next_generation_++;
  const std::string id = created.store ? created.store->id() : NewId();
  auto view = std::make_unique<View>(this, generation, id, cwd);
  View* raw_view = view.get();
  std::unique_ptr<pi::Session> session =
      factory_.Run(cwd, std::move(created.store), std::move(created.context.files),
                   std::move(view));
  raw_view->Attach(session.get());
  active_ = std::make_unique<Active>();
  active_->generation = generation;
  active_->id = id;
  active_->cwd = cwd;
  active_->view = raw_view;
  active_->session = std::move(session);
  active_->session->Run(
      "", base::BindOnce(&PiAcp::OnSessionDone, weak_factory_.GetWeakPtr(), generation));
  std::move(reply).Run(base::Value(base::DictValue()
                                       .Set("sessionId", id)
                                       .Set("configOptions", raw_view->ConfigOptions())
                                       .Set("availableCommands", View::AvailableCommands())));
  raw_view->Announce();
}

void PiAcp::Prompt(base::DictValue params, acp::Reply reply) {
  Active* active = Find(params, &reply);
  if (!active) return;
  const base::ListValue* blocks = params.FindList("prompt");
  if (!blocks || blocks->empty()) {
    std::move(reply).Run(Fail(kInvalidParams, "prompt must be a list of content blocks"));
    return;
  }
  std::string text;
  for (const base::Value& block : *blocks) {
    const base::DictValue* dict = block.GetIfDict();
    const std::string* type = dict ? dict->FindString("type") : nullptr;
    const std::string* block_text = dict ? dict->FindString("text") : nullptr;
    if (!type || *type != "text" || !block_text) {
      std::move(reply).Run(Fail(kInvalidParams, "Only text content is supported"));
      return;
    }
    if (!text.empty()) text += "\n";
    text += *block_text;
  }
  // An empty line would end the conversation.
  if (base::TrimWhitespaceASCII(text, base::TRIM_ALL).empty()) {
    std::move(reply).Run(Fail(kInvalidParams, "The prompt is empty"));
    return;
  }
  if (active->view->finished()) {
    std::move(reply).Run(Fail(kInternalError, "The session has ended: a limit was reached"));
    return;
  }
  if (!active->view->idle()) {
    std::move(reply).Run(
        Fail(kInternalError, "The agent is working; a prompt now is not supported"));
    return;
  }
  if (const char* refused = View::Refuses(text)) {
    std::move(reply).Run(Fail(kInvalidParams, refused));
    return;
  }
  active->view->StartPrompt(text, std::move(reply));
}

void PiAcp::Cancel(const base::DictValue& params) {
  Active* active = Find(params, nullptr);
  if (!active) return;
  active->view->Cancel();
}

void PiAcp::CloseSession(base::DictValue params, acp::Reply reply) {
  if (!Find(params, &reply)) return;
  CloseActive(base::BindOnce(
      [](acp::Reply reply) { std::move(reply).Run(base::Value(base::DictValue())); },
      std::move(reply)));
}

void PiAcp::CloseActive(base::OnceClosure then) {
  if (!active_) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, std::move(then));
    return;
  }
  active_->view->Cancel();
  if (active_->finished || active_->view->idle()) {
    RunAll(DestroyActive());
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, std::move(then));
    return;
  }
  // The run is stopping; the idle update that tells so comes before the response.
  active_->on_idle.push_back(std::move(then));
}

void PiAcp::OnActiveIdle(uint64_t generation) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!active_ || active_->generation != generation || active_->on_idle.empty()) return;
  RunAll(DestroyActive());
}

std::vector<base::OnceClosure> PiAcp::DestroyActive() {
  std::unique_ptr<Active> active = std::move(active_);
  if (!active) return {};
  active->view->Detach();
  std::vector<base::OnceClosure> waiting = std::move(active->on_idle);
  active.reset();  // its done callback finds no active session
  return waiting;
}

void PiAcp::RunAll(std::vector<base::OnceClosure> closures) {
  for (base::OnceClosure& closure : closures) std::move(closure).Run();
}

void PiAcp::OnSessionDone(uint64_t generation, pi::RunResult result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!active_ || active_->generation != generation) return;
  active_->finished = true;
  if (closing_) {
    RunAll(DestroyActive());  // they find the process closing
    MaybeExit();
    return;
  }
  active_->view->OnFinished(std::move(result));
  if (!active_->on_idle.empty()) RunAll(DestroyActive());
}

void PiAcp::SetConfigOption(base::DictValue params, acp::Reply reply) {
  Active* active = Find(params, &reply);
  if (!active) return;
  const std::string* id = params.FindString("configId");
  const std::string* value = params.FindString("value");
  if (!id || !value) {
    std::move(reply).Run(Fail(kInvalidParams, "configId and a value of type id are required"));
    return;
  }
  View* view = active->view;
  if (*id == "mode") {
    if (*value != "confirm" && *value != "yolo") {
      std::move(reply).Run(Fail(kInvalidParams, "Unknown value for mode"));
      return;
    }
    view->SetMode(*value == "yolo");
  } else if (*id == "thinking") {
    if (!view->HasThinkingLevel(*value)) {
      std::move(reply).Run(Fail(kInvalidParams, "Unknown value for thinking"));
      return;
    }
    view->SetThinking(*value);
  } else {
    std::move(reply).Run(Fail(kInvalidParams, "Unknown configId"));
    return;
  }
  std::move(reply).Run(
      base::Value(base::DictValue().Set("configOptions", view->ConfigOptions())));
}

void PiAcp::Shutdown() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (std::exchange(closing_, true)) return;
  if (active_) {
    if (active_->finished) {
      RunAll(DestroyActive());
    } else {
      active_->session->Cancel();  // its done callback follows
    }
  }
  MaybeExit();
}

void PiAcp::MaybeExit() {
  if (!closing_ || creating_ || active_ || exited_ || !done_) return;
  exited_ = true;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(std::move(done_), 0));
}

}  // namespace miniswe::cli
