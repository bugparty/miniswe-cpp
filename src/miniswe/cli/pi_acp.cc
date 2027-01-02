// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/cli/pi_acp.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <tuple>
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
#include "base/time/time.h"
#include "base/uuid.h"
#include "miniswe/harness/pi/agent.h"
#include "miniswe/harness/pi/commands.h"
#include "miniswe/harness/pi/session_store.h"
#include "miniswe/harness/pi/skills.h"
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
/// How many sessions `session/list` gives.
constexpr size_t kListed = 50;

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

/// A `content` block with |text|.
base::DictValue ContentText(const std::string& text) {
  return base::DictValue().Set("type", "content").Set("content", TextBlock(text));
}

/// The directory that a request names: absolute, with no NUL; nullopt if |value| is missing
/// or is not one.
std::optional<base::FilePath> ParseCwd(const std::string* value) {
  if (!value || value->empty() || value->find('\0') != std::string::npos) return std::nullopt;
  base::FilePath path(*value);
  if (!path.IsAbsolute()) return std::nullopt;
  return path;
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

const char* KindOf(const std::string& tool) {
  if (tool == "bash") return "execute";
  if (tool == "read") return "read";
  if (tool == "grep" || tool == "find" || tool == "ls") return "search";
  if (tool == "edit" || tool == "write") return "edit";
  return "other";
}

std::string Hunk(const std::string& old_text, const std::string& new_text) {
  const std::vector<std::string> before = pi::SplitLines(old_text);
  const std::vector<std::string> after = pi::SplitLines(new_text);
  std::string out = "@@ -" + std::string(before.empty() ? "0,0" : "1," + std::to_string(before.size())) +
                    " +" + (after.empty() ? "0,0" : "1," + std::to_string(after.size())) + " @@\n";
  for (const std::string& line : before) out += "-" + line + "\n";
  for (const std::string& line : after) out += "+" + line + "\n";
  return out;
}

/// The `diff` content of an `edit` or `write` call, or nullopt for other calls and
/// arguments that are not usable. The file is not read here, so the line numbers of the
/// hunks stand for the position in the text shown, not in the file. For a `write`, |target|
/// says what the file holds: text that it replaces, or something that is not shown (see
/// OverwriteNote()); null or unknown is shown as a modification, as the history of a session gives no file.
std::optional<base::DictValue> DiffOf(const std::string& tool,
                                      const base::DictValue& arguments,
                                      const base::FilePath& cwd,
                                      const std::string& home,
                                      const pi::WriteTarget* target = nullptr) {
  if (tool != "edit" && tool != "write") return std::nullopt;
  const std::string* path = arguments.FindString("path");
  if (!path) return std::nullopt;
  const base::FilePath absolute = pi::ResolveToCwd(*path, cwd, home);
  if (!absolute.IsAbsolute()) return std::nullopt;
  const std::string name = absolute.value();
  const bool creates = tool == "write" && target && target->kind == pi::WriteTarget::Kind::kNew;
  std::string patch = "diff --git " + name + " " + name + "\n";
  patch += creates ? "new file mode 100644\n--- /dev/null\n" : "--- " + name + "\n";
  patch += "+++ " + name + "\n";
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
    patch += Hunk(target && target->kind == pi::WriteTarget::Kind::kText ? target->old_text : "",
                  *content);
  }
  return base::DictValue()
      .Set("type", "diff")
      .Set("changes", base::ListValue().Append(
                          base::DictValue().Set("operation", creates ? "add" : "modify")
                              .Set("path", ToValidUtf8(name))))
      .Set("patch", base::DictValue().Set("format", "git_patch").Set("text", ToValidUtf8(patch)));
}

/// For a `write` over a file whose old text the diff does not show: a line that says so, so
/// that the client does not take the call for a new file. Empty otherwise.
std::string OverwriteNote(const pi::WriteTarget& target) {
  if (target.kind == pi::WriteTarget::Kind::kDirectory)
    return "The path is a directory; the write will fail";
  if (target.kind != pi::WriteTarget::Kind::kOpaque) return "";
  return target.size >= 0
             ? "Overwrites an existing file (" + std::to_string(target.size) + " bytes)"
             : "Overwrites an existing file";
}

base::DictValue SelectOption(const std::string& value, const std::string& description) {
  return base::DictValue()
      .Set("value", value)
      .Set("name", value)
      .Set("description", description);
}

/// Whether |a| and |b| are the same directory, links followed (blocks).
bool SameDirectory(const base::FilePath& a, const base::FilePath& b) {
  const base::FilePath real_a = base::MakeAbsoluteFilePath(a);
  const base::FilePath real_b = base::MakeAbsoluteFilePath(b);
  return real_a.empty() || real_b.empty() ? a == b : real_a == real_b;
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
  if (pi::IsApprovalCommand(text)) return true;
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
  pi::Skills skills;
};

/// What opening a saved session on the thread pool gave.
struct PiAcp::Opened {
  int code = 0;        ///< the error code; 0 if the session is open
  std::string error;   ///< for the client
  std::unique_ptr<pi::SessionStore> store;
  base::FilePath path;  ///< of the file
  base::FilePath cwd;   ///< the session's
  pi::ContextFiles context;
  pi::Skills skills;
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
    CancelPending();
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
  const std::string& session_id() const { return session_id_; }
  const base::FilePath& cwd() const { return cwd_; }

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
    const std::string current = session_->thinking();
    base::ListValue choices;
    for (const std::string& level : ThinkingLevels()) {
      choices.Append(SelectOption(level, std::string(pi::ThinkingLevelDescription(level))));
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

  base::ListValue AvailableCommands() const {
    base::ListValue commands =
        base::ListValue()
            .Append(base::DictValue()
                        .Set("type", "command")
                        .Set("name", "compact")
                        .Set("description", "Summarize the older messages")
                        .Set("input",
                             base::DictValue().Set("type", "text").Set("hint", "what to keep")))
            .Append(base::DictValue()
                        .Set("type", "command")
                        .Set("name", "session")
                        .Set("description",
                             "Show where this conversation is saved and how large it is"));
    if (session_) {
      for (const pi::Skill& skill : session_->skills()) {
        commands.Append(base::DictValue()
                            .Set("type", "command")
                            .Set("name", "skill:" + skill.name)
                            .Set("description", skill.description)
                            .Set("input", base::DictValue().Set("type", "text").Set("hint", "text")));
      }
    }
    return commands;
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
  void StartPrompt(const std::string& text, base::Value request_id, acp::Reply reply) {
    const std::string trimmed(base::TrimWhitespaceASCII(text, base::TRIM_ALL));
    pi::Input ask = std::move(ask_);
    ask_.Reset();
    if (IsSessionCommand(trimmed)) {
      AnswerAtOnce(std::move(reply), trimmed);
      SendState("running");
    } else {
      Pending pending;
      pending.text = pi::NormalizeLine(trimmed);
      pending.request_id = std::move(request_id);
      pending.reply = std::move(reply);
      pending_.push_back(std::move(pending));
    }
    std::move(ask).Run(trimmed);
  }

  /// A message of the client while the session works or waits for an approval: it goes to
  /// the session's queue, and the request is answered when the session takes it. The caller
  /// checked Refuses().
  void QueuePrompt(const std::string& text,
                   pi::Session::Delivery delivery,
                   base::Value request_id,
                   acp::Reply reply) {
    const std::string line = pi::NormalizeLine(text);
    std::string notice;
    bool taken = false;
    {
      // What the session tells about a message it will not take is the reason for the error.
      base::AutoReset<std::string*> capture(&capture_, &notice);
      taken = session_->Send(line, delivery);
    }
    notice = ToValidUtf8(base::TrimWhitespaceASCII(notice, base::TRIM_ALL));
    if (!taken) {
      std::move(reply).Run(
          Fail(kInvalidParams, notice.empty() ? "The message cannot be taken now" : notice));
      return;
    }
    if (!notice.empty()) Update(NoticeOf("info", notice));
    if (IsSessionCommand(line)) {
      AnswerAtOnce(std::move(reply), line);
      SyncConfig();
      return;
    }
    Pending pending;
    pending.text = line;
    pending.delivery = delivery;
    pending.queued = true;
    pending.request_id = std::move(request_id);
    pending.reply = std::move(reply);
    pending_.push_back(std::move(pending));
  }

  /// The client withdraws the request |id|.
  void Withdraw(const base::Value& id) {
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
      if (!it->queued || it->request_id != id) continue;
      // Taken by the session in the meantime: the answer comes with the message.
      if (!session_->Unqueue(it->delivery, it->text)) return;
      acp::Reply reply = std::move(it->reply);
      pending_.erase(it);
      std::move(reply).Run(Fail(kRequestCancelled, "Request cancelled"));
      return;
    }
  }

  /// The current history, as `session/resume` with `replayFrom` asks for it.
  void ReplayCurrent() {
    const pi::SessionStore* store = session_->store();
    Replay(session_->agent().messages(),
           store ? store->entry_ids() : std::vector<std::string>());
  }

  /// What a resumed session replays comes with its history (OnResumed()); this is for
  /// a history that has nothing to replay.
  void FinishReplay() {
    if (replay_ && !replayed_) Replay(base::ListValue(), {});
  }

  /// A session that was saved and is continued: it replays its history when asked to, with
  /// the ids of the entries of its file as the ids of the messages.
  void PrepareResume(std::vector<std::string> entry_ids, bool replay) {
    entry_ids_ = std::move(entry_ids);
    replay_ = replay;
  }

  /// The state as it is now, for a client that resumes the session that is open.
  void ReportState() {
    if (state_.empty() || state_ == "idle") {
      SendIdle(last_stop_.empty() ? "end_turn" : last_stop_, last_error_);
      return;
    }
    const std::string state = std::move(state_);
    state_.clear();
    SendState(state.c_str());
  }

  /// Whether |value| is one of the levels on offer.
  bool HasThinkingLevel(const std::string& value) const {
    return std::ranges::contains(ThinkingLevels(), value);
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
    ++cancel_epoch_;
    if (permission_id_.has_value()) {
      acp_->connection_->CancelRequest(*std::exchange(permission_id_, std::nullopt));
    }
    // No call that has not started will: one that waits for the client's answer, or for a
    // look at its file.
    for (auto& [id, call] : calls_) {
      if (!call.in_progress) call.rejected = true;
    }
    session_->Stop();
  }

  /// The session ended without asking again (it was cancelled or shut down).
  void OnFinished(pi::RunResult result) {
    ask_.Reset();
    CancelPending();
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
    const std::string id = LiveId();
    // The first prompt that was sent with this text, which is the one that the session
    // takes first.
    const auto found = std::ranges::find(pending_, text, &Pending::text);
    if (found != pending_.end()) {
      acp::Reply reply = std::move(found->reply);
      pending_.erase(found);
      AnswerPrompt(std::move(reply), id);
    }
    SendMessage("user_message", id, pi::CollapseSkillBlock(text));
    SendState("running");
  }

  void OnReplyDelta(const std::string& text, bool thinking) override {
    if (text.empty()) return;
    // The message gets the id that its entry in the file will have.
    if (reply_id_.empty()) {
      reply_id_ = LiveId();
      thought_id_ = reply_id_ + "-thought";
    }
    const std::string& id = thinking ? thought_id_ : reply_id_;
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
    // A write is shown as an addition or a replacement once the file was looked at, which the
    // session does before it asks or runs the call.
    Call& stored = calls_[id] = MakeCall(name, arguments, /*with_diff=*/name != "write");
    Update(CallUpdate(id, stored, "pending", /*with_input=*/true));
    // Nothing is asked in yolo mode.
    // A write says so once its file was looked at (OnWriteTarget()).
    if (session_->yolo() && name != "write") SendInProgress(id, stored);
  }

  void OnToolEnd(const std::string& id, bool is_error, const std::string& output) override {
    Call& call = CallFor(id, "");
    // A call that was not asked about (a read inside the directory) has run just now.
    if (!call.in_progress && !call.rejected) SendInProgress(id, call);
    base::ListValue content;
    content.Append(ContentText(output));
    if (!is_error) AppendNoteAndDiff(call, content);
    Update(base::DictValue()
               .Set("sessionUpdate", "tool_call_update")
               .Set("toolCallId", ToValidUtf8(id))
               .Set("status", is_error ? "failed" : "completed")
               .Set("content", std::move(content)));
    calls_.erase(id);
  }

  void OnNotice(const pi::Notice& notice) override {
    using Kind = pi::Notice::Kind;
    switch (notice.kind) {
      case Kind::kInfo:
        if (capture_) {
          *capture_ += notice.text + "\n";
        } else if (!suppress_info_) {
          Update(NoticeOf("info", notice.text));
        }
        break;
      case Kind::kRetry:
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
        using Compaction = pi::Notice::Compaction;
        if (compaction_id_.empty() && notice.compaction == Compaction::kNothing) {
          Update(NoticeOf("info", notice.text));  // no compaction began, so none ended
          break;
        }
        if (compaction_id_.empty()) compaction_id_ = NewId();
        base::DictValue update = base::DictValue()
                                     .Set("sessionUpdate", "compaction_update")
                                     .Set("compactionId", compaction_id_);
        if (notice.compaction == Compaction::kCancelled) {
          update.Set("status", "cancelled");
        } else if (notice.compaction == Compaction::kFailed) {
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

  void OnResumed(const std::string&, const base::FilePath&, const base::ListValue& messages) override {
    if (replay_) Replay(messages, entry_ids_);
  }

  void OnWriteTarget(const std::string& id, const pi::WriteTarget& target) override {
    const auto found = calls_.find(id);
    if (found == calls_.end() || !found->second.raw_input.is_dict()) return;
    ApplyTarget(found->second, found->second.raw_input.GetDict(), target);
    Update(CallUpdate(id, found->second, "pending", /*with_input=*/false));
    if (!found->second.rejected) SendInProgress(id, found->second);  // yolo: the call runs now
  }

  void RequestApproval(const pi::ApprovalRequest& request,
                       base::OnceCallback<void(pi::ApprovalAnswer)> answer) override {
    if (detached_) return;
    Call& call = CallFor(request.tool_call_id, request.tool_name);  // not announced: tell what is known
    if (request.tool_name == "write") {
      // The client has the call without a diff so far.
      ApplyTarget(call, request.arguments, request.target);
      Update(CallUpdate(request.tool_call_id, call, "pending", /*with_input=*/false));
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
    permission_id_ = acp_->connection_->Request(
        "session/request_permission", std::move(params),
        base::BindOnce(&View::OnPermissionReply, weak_factory_.GetWeakPtr(),
                       request.tool_call_id, cancel_epoch_, std::move(answer)));
  }

  void AskMessage(pi::Input answer) override {
    if (detached_) return;
    ask_ = std::move(answer);
    // The run ended before these messages were taken, as a cancel does; the ones that wait in
    // the session's queue are not sent later.
    if (CancelPending()) session_->TakeQueued();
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
    std::string note;  ///< shown with |diff|, if not empty
    bool in_progress = false;
    bool rejected = false;
  };

  /// A prompt of the client that the session has not taken yet.
  struct Pending {
    std::string text;           ///< as the session will tell it: see OnUserMessage()
    base::Value request_id;     ///< of the prompt request
    acp::Reply reply;
    pi::Session::Delivery delivery = pi::Session::Delivery::kFollowUp;
    bool queued = false;        ///< it waits in the session's queue, and may be taken out
  };

  /// Answers the prompts that were not taken with `-32800`. True if one of them was queued.
  bool CancelPending() {
    std::vector<Pending> pending = std::move(pending_);
    pending_.clear();
    bool queued = false;
    for (Pending& entry : pending) {
      queued = queued || entry.queued;
      std::move(entry.reply).Run(Fail(kRequestCancelled, "Request cancelled"));
    }
    return queued;
  }

  /// Answers a prompt with the id of its message.
  static void AnswerPrompt(acp::Reply reply, const std::string& id) {
    std::move(reply).Run(base::Value(base::DictValue().Set("messageId", id)));
  }

  /// A session command is answered at once: the session did it without a message of the user
  /// in its history, so the client is given one to show.
  void AnswerAtOnce(acp::Reply reply, const std::string& text) {
    const std::string id = NewId();
    AnswerPrompt(std::move(reply), id);
    SendMessage("user_message", id, text);
  }

  /// The levels of `thinking` on offer, and the current one if it is not among them.
  std::vector<std::string> ThinkingLevels() const {
    std::vector<std::string> levels = levels_.value_or(std::vector<std::string>{"default"});
    const std::string current = session_->thinking();
    if (!std::ranges::contains(levels, current)) levels.push_back(current);
    return levels;
  }

  /// What a call shows when it has ended well: the note and the diff, if it has them.
  static void AppendNoteAndDiff(const Call& call, base::ListValue& content) {
    if (!call.note.empty()) content.Append(ContentText(call.note));
    if (call.diff) content.Append(call.diff->Clone());
  }

  /// What the client has as |id|: the call that was announced, or else one that is made up
  /// from what is known of it, |name| being empty if nothing is.
  Call& CallFor(const std::string& id, const std::string& name) {
    Call& call = calls_[id];
    if (call.title.empty()) {
      call.name = name;
      call.title = name.empty() ? "tool call" : ToValidUtf8(name);
      call.kind = KindOf(name);
    }
    return call;
  }

  /// Gives a `write` its diff, for what the file holds now.
  void ApplyTarget(Call& call, const base::DictValue& arguments, const pi::WriteTarget& target) {
    call.diff = DiffOf("write", arguments, cwd_, home_, &target);
    call.note = OverwriteNote(target);
  }

  /// The call that a tool call of the model starts, as far as the arguments tell. |with_diff|
  /// is false where the diff is not wanted yet: a `write` gets it from the file (OnWriteTarget()).
  Call MakeCall(const std::string& name, const std::string& arguments, bool with_diff) const {
    Call call;
    call.name = name;
    call.kind = KindOf(name);
    if (std::optional<base::Value> raw = base::JSONReader::Read(arguments, base::JSON_PARSE_RFC)) {
      call.raw_input = std::move(*raw);
    } else {
      call.raw_input = base::Value(ToValidUtf8(arguments));
    }
    const base::DictValue* dict = call.raw_input.GetIfDict();
    call.title = ToValidUtf8(
        name + ": " + FirstLine(pi::Subject(name, dict, arguments), kTitleBytes));
    if (dict) {
      if (const std::string* path = dict->FindString("path");
          path && (name == "read" || name == "edit" || name == "write")) {
        const base::FilePath absolute = pi::ResolveToCwd(*path, cwd_, home_);
        if (absolute.IsAbsolute()) {
          call.location = ToValidUtf8(absolute.value());
        }
      }
      if (with_diff) call.diff = DiffOf(name, *dict, cwd_, home_);
    }
    return call;
  }

  /// Tells |messages|, the history with the system prompt first, to the client as the
  /// messages and calls of a conversation, and that the replay is complete. |ids| are the
  /// ids of the messages; where one is missing the message gets a new one.
  void Replay(const base::ListValue& messages, const std::vector<std::string>& ids) {
    replayed_ = true;
    const std::map<std::string, const base::DictValue*> results = ResultsOf(messages);
    for (size_t i = 1; i < messages.size(); ++i) {
      const base::DictValue* message = messages[i].GetIfDict();
      const std::string* role = message ? message->FindString("role") : nullptr;
      if (!role) continue;
      const std::string id = i < ids.size() && !ids[i].empty() ? ids[i] : NewId();
      const std::string* content = message->FindString("content");
      if (*role == "user" && content) {
        SendMessage("user_message", id, pi::CollapseSkillBlock(*content));
      } else if (*role == "assistant") {
        ReplayAssistant(id, *message, results);
      }
    }
    Update(base::DictValue().Set("sessionUpdate", "replay_complete"));
  }

  /// The tool results in |messages|, by the id of their call.
  static std::map<std::string, const base::DictValue*> ResultsOf(
      const base::ListValue& messages) {
    std::map<std::string, const base::DictValue*> results;
    for (size_t i = 1; i < messages.size(); ++i) {
      const base::DictValue* message = messages[i].GetIfDict();
      const std::string* role = message ? message->FindString("role") : nullptr;
      const std::string* call = message ? message->FindString("tool_call_id") : nullptr;
      if (role && *role == "tool" && call) results[*call] = message;
    }
    return results;
  }

  void ReplayAssistant(const std::string& id,
                       const base::DictValue& message,
                       const std::map<std::string, const base::DictValue*>& results) {
    const std::string* thought = message.FindString("reasoning_content");
    if (thought && !thought->empty()) SendMessage("agent_thought", id + "-thought", *thought);
    const std::string* content = message.FindString("content");
    if (content && !content->empty()) SendMessage("agent_message", id, *content);
    const base::ListValue* calls = message.FindList("tool_calls");
    if (!calls) return;
    for (const base::Value& value : *calls) {
      const base::DictValue* call = value.GetIfDict();
      const base::DictValue* function = call ? call->FindDict("function") : nullptr;
      const std::string* call_id = call ? call->FindString("id") : nullptr;
      const std::string* name = function ? function->FindString("name") : nullptr;
      if (!call_id || !name) continue;
      const std::string* arguments = function->FindString("arguments");
      const auto result = results.find(*call_id);
      ReplayCall(*call_id,
                 MakeCall(*name, arguments ? *arguments : std::string(), /*with_diff=*/true),
                 result != results.end() ? result->second : nullptr);
    }
  }

  void ReplayCall(const std::string& id, const Call& call, const base::DictValue* result) {
    const base::DictValue* extra = result ? result->FindDict("extra") : nullptr;
    const std::string* output = result ? result->FindString("content") : nullptr;
    const bool failed = !result || (extra && extra->FindBool("is_error").value_or(false));
    base::DictValue update = CallUpdate(id, call, failed ? "failed" : "completed", true);
    base::ListValue content;
    content.Append(ContentText(output ? *output : "The call did not finish."));
    if (!failed) AppendNoteAndDiff(call, content);
    update.Set("content", std::move(content));
    Update(std::move(update));
  }

  void SendMessage(const char* kind, const std::string& id, const std::string& text) {
    Update(base::DictValue()
               .Set("sessionUpdate", kind)
               .Set("messageId", id)
               .Set("content", base::ListValue().Append(TextBlock(text))));
  }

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
    if (call.diff) {
      base::ListValue content;
      AppendNoteAndDiff(call, content);
      update.Set("content", std::move(content));
    }
    return update;
  }

  void SendInProgress(const std::string& id, Call& call) {
    call.in_progress = true;
    Update(base::DictValue()
               .Set("sessionUpdate", "tool_call_update")
               .Set("toolCallId", ToValidUtf8(id))
               .Set("status", "in_progress"));
  }

  /// The id of the entry that the session writes next, which is the one of the message that
  /// is shown now: the same as the one that a replay of the file gives. A session that is not
  /// saved has no such id.
  std::string LiveId() const {
    const pi::SessionStore* store = session_->store();
    return store && store->error().empty() ? store->next_entry_id() : NewId();
  }

  void SendState(const char* state) {
    if (state_ == state) return;
    state_ = state;
    Update(base::DictValue().Set("sessionUpdate", "state_update").Set("state", state));
  }

  /// |error| is the message of a model error.
  void SendIdle(std::string reason, std::optional<std::string> error) {
    state_ = "idle";
    last_stop_ = reason;
    last_error_ = error;
    base::DictValue update = base::DictValue()
                                 .Set("sessionUpdate", "state_update")
                                 .Set("state", "idle")
                                 .Set("stopReason", std::move(reason));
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
                         uint64_t asked_epoch,
                         base::OnceCallback<void(pi::ApprovalAnswer)> answer,
                         base::expected<base::Value, acp::Error> result) {
    permission_id_.reset();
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
        FROM_HERE, base::BindOnce(&View::Answer, weak_factory_.GetWeakPtr(), call_id, asked_epoch,
                                  std::move(answer), std::move(given)));
  }

  /// The call was never started, so its end is not preceded by `in_progress`.
  void MarkNotRun(const std::string& call_id) {
    const auto found = calls_.find(call_id);
    if (found != calls_.end() && !found->second.in_progress) found->second.rejected = true;
  }

  void Answer(const std::string& call_id,
              uint64_t asked_epoch,
              base::OnceCallback<void(pi::ApprovalAnswer)> answer,
              pi::ApprovalAnswer given) {
    // A cancel or a close between the question and this answer withdrew the question: the
    // call does not run, so nothing may say that it does.
    if (acp_->closing_) return;
    if (asked_epoch != cancel_epoch_) {
      MarkNotRun(call_id);
      return;
    }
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
  pi::Input ask_;                ///< the session waits for a message: this answers it
  std::vector<Pending> pending_;  ///< prompts that the session has not taken, oldest first
  std::string* capture_ = nullptr;  ///< collects the notices of the session, if set
  std::vector<std::string> entry_ids_;  ///< of the history of a resumed session
  bool replay_ = false;          ///< the client asked for the history of a resumed session
  bool replayed_ = false;        ///< and it was told
  std::string state_;
  std::string last_stop_;                ///< of the last idle update
  std::optional<std::string> last_error_;  ///< and its error
  std::string reply_id_;
  std::string thought_id_;
  std::map<std::string, Call> calls_;
  /// The request of the question that is open with the client, if any.
  std::optional<int64_t> permission_id_;
  uint64_t cancel_epoch_ = 0;  ///< counts the cancels: a question asked before one is withdrawn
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
  std::unique_ptr<pi::Session> session;
  raw_ptr<View> view;       ///< owned by |session|; knows the id and the directory
  bool finished = false;    ///< the session's done callback ran
  /// Closes and the creation of a session that wait until the session is at its prompt: every
  /// one of them is answered.
  std::vector<base::OnceClosure> on_idle;
};

PiAcp::PiAcp(int in_fd,
             int out_fd,
             Factory factory,
             ContextLoader context_loader,
             SkillLoader skill_loader,
             base::FilePath sessions_root,
             std::string version)
    : in_fd_(in_fd),
      out_fd_(out_fd),
      factory_(std::move(factory)),
      context_loader_(std::move(context_loader)),
      skill_loader_(std::move(skill_loader)),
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
  handlers.cancel_request = base::BindRepeating(&PiAcp::OnCancelRequest, base::Unretained(this));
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
  } else if (method == "session/list") {
    ListSessions(std::move(params), std::move(reply));
  } else if (method == "session/resume") {
    ResumeSession(std::move(params), std::move(reply));
  } else if (method == "session/prompt") {
    Prompt(std::move(params), std::move(reply), connection_->request_id().Clone());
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

void PiAcp::OnCancelRequest(const base::Value& id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closing_ || !active_) return;
  active_->view->Withdraw(id);
}

PiAcp::Active* PiAcp::Find(const base::DictValue& params, acp::Reply* reply) {
  const std::string* id = params.FindString("sessionId");
  if (!id) {
    if (reply) std::move(*reply).Run(Fail(kInvalidParams, "sessionId is required"));
    return nullptr;
  }
  if (!active_ || active_->view->session_id() != *id) {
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
  std::optional<base::FilePath> path = ParseCwd(params.FindString("cwd"));
  if (!path) {
    std::move(reply).Run(Fail(kInvalidParams, "cwd must be an absolute path"));
    return;
  }
  creating_ = true;
  CloseActive(base::BindOnce(
      [](base::WeakPtr<PiAcp> self, base::FilePath cwd, acp::Reply reply) {
        if (!self) return;
        if (self->AbortCreatingIfClosing(reply)) return;
        base::ThreadPool::PostTaskAndReplyWithResult(
            FROM_HERE, {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
            base::BindOnce(
                [](base::FilePath root, ContextLoader loader, SkillLoader skills,
                   base::FilePath cwd) {
                  Created created;
                  if (!base::DirectoryExists(cwd)) {
                    created.error = "cwd is not an existing directory: " + cwd.value();
                  } else {
                    if (!root.empty()) created.store = pi::SessionStore::Create(root, cwd);
                    if (loader) created.context = loader.Run(cwd);
                    if (skills) created.skills = skills.Run(cwd);
                  }
                  return created;
                },
                self->sessions_root_, self->context_loader_, self->skill_loader_, cwd),
            base::BindOnce(&PiAcp::OnCreated, self, cwd, std::move(reply)));
      },
      weak_factory_.GetWeakPtr(), std::move(*path), std::move(reply)));
}

void PiAcp::OnCreated(base::FilePath cwd, acp::Reply reply, Created created) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (AbortCreatingIfClosing(reply)) return;
  if (!created.error.empty()) {
    AbortCreating(std::move(reply), kInvalidParams, created.error);
    return;
  }
  FinishCreating();
  const std::string id = created.store ? created.store->id() : NewId();
  View* view = StartSession(cwd, id, std::move(created.store), std::move(created.context.files),
                            std::move(created.skills.skills), /*replay=*/false);
  std::move(reply).Run(base::Value(base::DictValue()
                                       .Set("sessionId", id)
                                       .Set("configOptions", view->ConfigOptions())
                                       .Set("availableCommands", view->AvailableCommands())));
  view->Announce();
}

PiAcp::View* PiAcp::StartSession(const base::FilePath& cwd,
                                 std::string id,
                                 std::unique_ptr<pi::SessionStore> store,
                                 std::vector<pi::ContextFile> context_files,
                                 std::vector<pi::Skill> skills,
                                 bool replay) {
  const uint64_t generation = next_generation_++;
  auto view = std::make_unique<View>(this, generation, std::move(id), cwd);
  View* raw_view = view.get();
  if (store) raw_view->PrepareResume(store->entry_ids(), replay);
  std::unique_ptr<pi::Session> session = factory_.Run(
      cwd, std::move(store), std::move(context_files), std::move(skills), std::move(view));
  raw_view->Attach(session.get());
  active_ = std::make_unique<Active>();
  active_->generation = generation;
  active_->view = raw_view;
  active_->session = std::move(session);
  // A saved conversation tells its history first, as the session starts.
  active_->session->Run(
      "", base::BindOnce(&PiAcp::OnSessionDone, weak_factory_.GetWeakPtr(), generation));
  raw_view->FinishReplay();
  return raw_view;
}

void PiAcp::Prompt(base::DictValue params, acp::Reply reply, base::Value request_id) {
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
    std::string line;
    if (type && *type == "text" && dict->FindString("text")) {
      line = *dict->FindString("text");
    } else if (type && *type == "resource_link" && dict->FindString("name") &&
               dict->FindString("uri")) {
      line = "[" + *dict->FindString("name") + "](" + *dict->FindString("uri") + ")";
    } else {
      std::move(reply).Run(Fail(kInvalidParams, "Only text and resource_link content is supported"));
      return;
    }
    if (!text.empty()) text += "\n";
    text += line;
  }
  // `delivery` is not in the schema yet (RFD 1261): "steer" or "queue" for a prompt that
  // arrives while the agent works.
  pi::Session::Delivery delivery = pi::Session::Delivery::kFollowUp;
  if (const base::Value* value = params.Find("delivery"); value && !value->is_none()) {
    const std::string* name = value->GetIfString();
    if (!name || (*name != "steer" && *name != "queue")) {
      std::move(reply).Run(Fail(kInvalidParams, "delivery must be \"steer\" or \"queue\""));
      return;
    }
    if (*name == "steer") delivery = pi::Session::Delivery::kSteer;
  }
  // An empty line would end the conversation.
  if (base::TrimWhitespaceASCII(text, base::TRIM_ALL).empty()) {
    std::move(reply).Run(Fail(kInvalidParams, "The prompt is empty"));
    return;
  }
  if (active->finished) {
    std::move(reply).Run(Fail(kInternalError, "The session has ended: it was cancelled or shut down"));
    return;
  }
  if (const char* refused = View::Refuses(text)) {
    std::move(reply).Run(Fail(kInvalidParams, refused));
    return;
  }
  // The session tells the expanded text; the prompt is answered when that text is taken.
  if (active->session) text = pi::ExpandSkillCommand(text, active->session->skills());
  if (active->view->idle()) {
    active->view->StartPrompt(text, std::move(request_id), std::move(reply));
  } else {
    active->view->QueuePrompt(text, delivery, std::move(request_id), std::move(reply));
  }
}

base::SequencedTaskRunner* PiAcp::Files() {
  if (!files_) {
    files_ = base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN});
  }
  return files_.get();
}

void PiAcp::ListSessions(base::DictValue params, acp::Reply reply) {
  if (creating_) {
    // A file is about to be opened or is being: reading it now would let go of its lock.
    deferred_.push_back(base::BindOnce(&PiAcp::ListSessions, weak_factory_.GetWeakPtr(),
                                       std::move(params), std::move(reply)));
    return;
  }
  base::FilePath cwd;  // empty: no filter, every directory
  if (const base::Value* value = params.Find("cwd"); value && !value->is_none()) {
    const std::optional<base::FilePath> parsed = ParseCwd(value->GetIfString());
    if (!parsed) {
      std::move(reply).Run(Fail(kInvalidParams, "cwd must be an absolute path"));
      return;
    }
    cwd = *parsed;
  }
  // Reading a file closes it, which would let go of the lock that the open session has on its
  // own: that file is left out, and the session is listed from what is in memory.
  pi::SessionInfo open;
  base::FilePath except;
  if (active_) {
    const pi::SessionStore* store = active_->session->store();
    if (store) except = store->path();
    open.id = active_->view->session_id();
    open.cwd = active_->view->cwd();
    open.modified = base::Time::Now();
    const base::ListValue& messages = active_->session->agent().messages();
    for (size_t i = 1; i < messages.size(); ++i) {
      const base::DictValue& message = messages[i].GetDict();
      const std::string* role = message.FindString("role");
      const std::string* content = message.FindString("content");
      if (role && *role == "user" && content) {
        open.title = pi::SessionTitle(*content);
        break;
      }
    }
  }
  Files()->PostTaskAndReplyWithResult(
      FROM_HERE,
      base::BindOnce(
          [](base::FilePath root, base::FilePath cwd, base::FilePath except,
             pi::SessionInfo open) {
            std::vector<pi::SessionInfo> sessions;
            if (!root.empty()) {
              sessions = cwd.empty() ? pi::ListAllSessions(root, kListed, except)
                                     : pi::ListSessions(root, cwd, kListed, except);
            }
            if (!open.id.empty() && (cwd.empty() || SameDirectory(cwd, open.cwd))) {
              sessions.insert(sessions.begin(), std::move(open));
            }
            return sessions;
          },
          sessions_root_, std::move(cwd), std::move(except), std::move(open)),
      base::BindOnce(&PiAcp::OnListed, weak_factory_.GetWeakPtr(), std::move(reply)));
}

void PiAcp::OnListed(acp::Reply reply, std::vector<pi::SessionInfo> sessions) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  base::ListValue list;
  for (const pi::SessionInfo& info : sessions) {
    base::DictValue entry;
    entry.Set("sessionId", ToValidUtf8(info.id));
    entry.Set("cwd", ToValidUtf8(info.cwd.value()));
    if (!info.title.empty()) entry.Set("title", ToValidUtf8(FirstLine(info.title, kTitleBytes)));
    entry.Set("updatedAt", pi::Timestamp(info.modified));
    list.Append(std::move(entry));
  }
  std::move(reply).Run(base::Value(base::DictValue().Set("sessions", std::move(list))));
}

void PiAcp::FinishCreating() {
  creating_ = false;
  // The requests that waited for it run now, one by one, from the loop.
  for (base::OnceClosure& closure : deferred_) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, std::move(closure));
  }
  deferred_.clear();
}

void PiAcp::AbortCreating(acp::Reply reply, int code, std::string message) {
  FinishCreating();
  std::move(reply).Run(Fail(code, std::move(message)));
  MaybeExit();
}

bool PiAcp::AbortCreatingIfClosing(acp::Reply& reply) {
  if (!closing_) return false;
  AbortCreating(std::move(reply), kInternalError, "The agent is shutting down");
  return true;
}

void PiAcp::ResumeSession(base::DictValue params, acp::Reply reply) {
  const std::string* id = params.FindString("sessionId");
  if (!id || id->empty()) {
    std::move(reply).Run(Fail(kInvalidParams, "sessionId is required"));
    return;
  }
  const std::optional<base::FilePath> cwd = ParseCwd(params.FindString("cwd"));
  if (!cwd) {
    std::move(reply).Run(Fail(kInvalidParams, "cwd must be an absolute path"));
    return;
  }
  bool replay = false;
  if (const base::Value* from = params.Find("replayFrom"); from && !from->is_none()) {
    const base::DictValue* dict = from->GetIfDict();
    const std::string* type = dict ? dict->FindString("type") : nullptr;
    if (!type || *type != "start") {
      std::move(reply).Run(Fail(kInvalidParams, "replayFrom must be {\"type\":\"start\"}"));
      return;
    }
    replay = true;
  }
  if (creating_) {
    std::move(reply).Run(Fail(kInternalError, "Another session/new or session/resume is being served"));
    return;
  }
  if (active_ && active_->view->session_id() == *id) {
    // Already open: what it has is told, and its file is not opened again. The directory
    // is checked as for a file.
    Files()->PostTaskAndReplyWithResult(
        FROM_HERE,
        base::BindOnce([](base::FilePath given, base::FilePath open) { return SameDirectory(given, open); },
                       *cwd, active_->view->cwd()),
        base::BindOnce(&PiAcp::OnOpenChecked, weak_factory_.GetWeakPtr(), active_->generation,
                       replay, std::move(reply)));
    return;
  }
  // The session is looked for before the open one is closed: a wrong id leaves it alone.
  creating_ = true;
  Files()->PostTaskAndReplyWithResult(
      FROM_HERE,
      base::BindOnce(
          [](base::FilePath root, std::string id, base::FilePath cwd) {
            Opened found;
            const auto fail = [&](int code, std::string error) {
              found.code = code;
              found.error = std::move(error);
              return std::move(found);
            };
            if (root.empty()) return fail(kSessionNotFound, "Session not found");
            const base::expected<base::FilePath, std::string> path = pi::FindSession(root, id);
            // The whole id, not the start of one.
            if (!path.has_value() ||
                !path->BaseName().RemoveExtension().value().ends_with("_" + id)) {
              return fail(kSessionNotFound, "Session not found");
            }
            const std::optional<pi::SessionInfo> info = pi::ReadSessionInfo(*path);
            if (!info || info->id != id) return fail(kSessionNotFound, "Session not found");
            if (!SameDirectory(cwd, info->cwd)) {
              return fail(kInvalidParams,
                          "cwd is not the directory of the session: " + info->cwd.value());
            }
            if (!base::DirectoryExists(info->cwd)) {
              return fail(kInvalidParams,
                          "the directory of the session does not exist: " + info->cwd.value());
            }
            found.path = *path;
            return found;
          },
          sessions_root_, *id, *cwd),
      base::BindOnce(&PiAcp::OnLocated, weak_factory_.GetWeakPtr(), replay, std::move(reply)));
}

void PiAcp::OnOpenChecked(uint64_t generation, bool replay, acp::Reply reply, bool same) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closing_ || !active_ || active_->generation != generation) {
    std::move(reply).Run(Fail(kSessionNotFound, "Session not found"));
    return;
  }
  if (!same) {
    std::move(reply).Run(Fail(kInvalidParams, "cwd is not the directory of the session"));
    return;
  }
  View* view = active_->view;
  if (replay) view->ReplayCurrent();
  view->ReportState();
  std::move(reply).Run(base::Value(base::DictValue()
                                       .Set("configOptions", view->ConfigOptions())
                                       .Set("availableCommands", view->AvailableCommands())));
}

void PiAcp::OnLocated(bool replay, acp::Reply reply, Opened located) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (AbortCreatingIfClosing(reply)) return;
  if (located.code != 0) {
    AbortCreating(std::move(reply), located.code, located.error);
    return;
  }
  CloseActive(base::BindOnce(
      [](base::WeakPtr<PiAcp> self, base::FilePath path, bool replay, acp::Reply reply) {
        if (!self) return;
        if (self->AbortCreatingIfClosing(reply)) return;
        self->Files()->PostTaskAndReplyWithResult(
            FROM_HERE,
            base::BindOnce(
                [](ContextLoader loader, SkillLoader skills, base::FilePath path) {
                  Opened opened;
                  base::expected<std::unique_ptr<pi::SessionStore>, std::string> store =
                      pi::SessionStore::Open(path);
                  if (!store.has_value()) {
                    opened.code = kInternalError;
                    opened.error = store.error();
                    return opened;
                  }
                  opened.cwd = (*store)->cwd();
                  opened.store = std::move(*store);
                  if (loader) opened.context = loader.Run(opened.cwd);
                  if (skills) opened.skills = skills.Run(opened.cwd);
                  return opened;
                },
                self->context_loader_, self->skill_loader_, std::move(path)),
            base::BindOnce(&PiAcp::OnOpened, self, replay, std::move(reply)));
      },
      weak_factory_.GetWeakPtr(), std::move(located.path), replay, std::move(reply)));
}

void PiAcp::OnOpened(bool replay, acp::Reply reply, Opened opened) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (AbortCreatingIfClosing(reply)) return;
  if (opened.code != 0) {
    AbortCreating(std::move(reply), opened.code, opened.error);
    return;
  }
  const std::string id = opened.store->id();
  View* view = StartSession(opened.cwd, id, std::move(opened.store),
                            std::move(opened.context.files), std::move(opened.skills.skills),
                            replay);
  FinishCreating();
  // The state comes before the response, after what was replayed.
  view->Announce();
  std::move(reply).Run(base::Value(base::DictValue()
                                       .Set("configOptions", view->ConfigOptions())
                                       .Set("availableCommands", view->AvailableCommands())));
}

void PiAcp::Cancel(const base::DictValue& params) {
  Active* active = Find(params, nullptr);
  if (!active) return;
  active->view->Cancel();
}

void PiAcp::CloseSession(base::DictValue params, acp::Reply reply) {
  // What is not open is closed already: that is a success, not an error.
  const std::string* id = params.FindString("sessionId");
  if (!id) {
    std::move(reply).Run(Fail(kInvalidParams, "sessionId is required"));
    return;
  }
  if (!active_ || active_->view->session_id() != *id) {
    std::move(reply).Run(base::Value(base::DictValue()));
    return;
  }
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
