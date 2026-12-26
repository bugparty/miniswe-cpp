// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/session.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <cstdio>
#include <utility>

#include "base/auto_reset.h"
#include "base/files/file.h"
#include "base/files/file_util.h"
#include "base/files/scoped_file.h"
#include "base/posix/eintr_wrapper.h"
#include "base/functional/bind.h"
#include "base/no_destructor.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "miniswe/harness/common/sanitize.h"
#include "miniswe/harness/pi/tools/path_utils.h"
#include "miniswe/harness/pi/text_view.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::pi {
namespace {

using harness::SanitizeForTerminal;

/// Whether |path| is inside |cwd| once links are followed. Blocks.
bool IsReadInside(base::FilePath path, base::FilePath cwd) {
  const base::FilePath real = base::MakeAbsoluteFilePath(path);
  const base::FilePath real_cwd = base::MakeAbsoluteFilePath(cwd);
  // A missing file cannot be resolved; reading it only reports that it is missing.
  if (real.empty()) return !base::IsLink(path) && IsWithin(path, cwd);
  return !real_cwd.empty() && IsWithin(real, real_cwd);
}

base::RepeatingClosure& LookHook() {
  static base::NoDestructor<base::RepeatingClosure> hook;
  return *hook;
}

/// What |path| holds, for the approval of a `write` over it. Blocks. The path is the
/// model's: only a regular file is opened, never a FIFO, device or descriptor of this
/// program, which could block or take input that is not meant for it.
WriteTarget ReadWriteTarget(base::FilePath path) {
  if (LookHook()) LookHook().Run();
  WriteTarget target;
  struct stat before;
  if (stat(path.value().c_str(), &before) != 0) {
    // Missing, as far as can be told: the write creates it. Another error is left to the
    // tool, which reports it.
    target.kind = errno == ENOENT || errno == ENOTDIR ? WriteTarget::Kind::kNew
                                                       : WriteTarget::Kind::kUnknown;
    return target;
  }
  if (S_ISDIR(before.st_mode)) {
    target.kind = WriteTarget::Kind::kDirectory;
    return target;
  }
  target.kind = WriteTarget::Kind::kOpaque;
  if (!S_ISREG(before.st_mode)) return target;
  // The file may have been replaced since the stat: look again at the open one.
  base::ScopedFD fd(HANDLE_EINTR(
      open(path.value().c_str(), O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC)));
  struct stat opened;
  if (!fd.is_valid() || fstat(fd.get(), &opened) != 0 || !S_ISREG(opened.st_mode)) return target;
  target.size = opened.st_size;
  if (opened.st_size > kMaxOverwriteBytes) return target;
  std::string text(static_cast<size_t>(opened.st_size), '\0');
  size_t have = 0;
  while (have < text.size()) {
    const ssize_t got = HANDLE_EINTR(read(fd.get(), text.data() + have, text.size() - have));
    if (got <= 0) break;
    have += static_cast<size_t>(got);
  }
  if (have != text.size()) {  // it changed or cannot be read
    target.size = -1;
    return target;
  }
  if (text.find('\0') != std::string::npos) return target;
  target.kind = WriteTarget::Kind::kText;
  target.old_text = std::move(text);
  return target;
}

/// Longest title of a conversation in the list, in bytes.
constexpr size_t kListedTitleBytes = 80;
/// What /resume lists.
constexpr size_t kListedSessions = 20;

std::string Join(const std::vector<std::string>& items, const char* separator) {
  std::string out;
  for (const std::string& item : items) out += (out.empty() ? "" : separator) + item;
  return out;
}

/// The levels as the user names them, before the server has been asked.
std::vector<std::string> AllLevels() {
  std::vector<std::string> levels;
  for (const std::string_view level : ThinkingLevelNames()) levels.emplace_back(level);
  return levels;
}

/// What is sent for a level; nullopt: nothing.
std::optional<std::string> EffortOf(const std::string& level) {
  if (level == "default") return std::nullopt;
  return level == "off" ? "none" : level;
}

bool SamePath(const base::FilePath& a, const base::FilePath& b) {
  if (a == b) return true;
  const base::FilePath real_a = base::MakeAbsoluteFilePath(a);
  return !real_a.empty() && real_a == base::MakeAbsoluteFilePath(b);
}

}  // namespace

Session::Session(openai::ChatCompletionClient* client,
                 environment::Environment* environment,
                 openai::ChatCompletionRequest model,
                 environment::CommandRequest command,
                 AgentConfig config,
                 SessionOptions options,
                 const std::vector<ContextFile>& context_files,
                 const std::string& home,
                 std::unique_ptr<SessionView> view,
                 std::vector<Skill> skills)
    : options_(options),
      client_(client),
      model_name_(model.model),
      view_(std::move(view)),
      cwd_(*command.working_directory),
      home_(home),
      skills_(std::move(skills)) {
  std::vector<std::unique_ptr<Tool>> tools = CreateCodingTools(environment, command, home);
  config.system_prompt = BuildSystemPrompt(tools, context_files, cwd_, skills_);
  agent_ = std::make_unique<Agent>(
      client, std::move(model), std::move(tools), std::move(config),
      base::BindRepeating(&Session::Approve, base::Unretained(this)),
      base::BindRepeating(&Session::OnEvent, base::Unretained(this)));
  agent_->SetEntryCallback(base::BindRepeating(&Session::OnEntry, base::Unretained(this)));
  if (options_.thinking && IsThinkingLevel(*options_.thinking)) {
    thinking_ = *options_.thinking;
    agent_->SetReasoningEffort(EffortOf(thinking_));
  }
}

Session::Session(openai::ChatCompletionClient* client,
                 environment::Environment* environment,
                 openai::ChatCompletionRequest model,
                 environment::CommandRequest command,
                 AgentConfig config,
                 SessionOptions options,
                 const std::vector<ContextFile>& context_files,
                 const std::string& home,
                 harness::UserIO io,
                 std::vector<Skill> skills)
    : Session(client,
              environment,
              std::move(model),
              std::move(command),
              std::move(config),
              options,
              context_files,
              home,
              std::make_unique<TextView>(std::move(io)),
              std::move(skills)) {}

Session::~Session() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  weak_factory_.InvalidateWeakPtrs();
  ask_factory_.InvalidateWeakPtrs();
  change_.Reset();  // it would look at the agent, which still tells events as it stops
  agent_.reset();
  if (done_) std::move(done_).Run({RunResult::Status::kAborted, ""});
}

void Session::SetStore(std::unique_ptr<SessionStore> store) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(store && !done_);
  store_ = std::move(store);
  agent_->SetHistory(store_->TakeHistory());
  resumed_ = agent_->messages().size() > 1;
}

void Session::Run(std::string task, DoneCallback done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  done_ = std::move(done);
  if (resumed_) view_->OnResumed(store_->id(), cwd_, agent_->messages());
  if (task.empty()) AskMessage();
  else agent_->Prompt(ExpandSkillCommand(task, skills_), RunDone());
}

void Session::OnEntry(const base::DictValue& entry) {
  if (!store_) return;
  store_->Append(entry);
  if (store_->error().empty() || std::exchange(write_told_, true)) return;
  Notify(Notice::Kind::kSaveError, store_->error());
}

void Session::StartNew() {
  agent_->SetHistory({});
  store_ = options_.sessions.empty() ? nullptr
                                     : SessionStore::Create(options_.sessions, cwd_);
  write_told_ = false;
  Info("Started a new conversation.");
}

void Session::Interrupt() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // At a prompt the reader is still waiting for a line, so there is no way back to it.
  if (asking_ || !agent_->running()) {
    Cancel();
    return;
  }
  if (compacting_) compact_interrupted_ = true;
  agent_->Abort();
}

void Session::Cancel() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!done_ || cancelled_) return;
  cancelled_ = true;
  Withdraw();
  if (agent_->running()) {
    agent_->Abort();  // RunDone() finishes
  } else {
    Finish({RunResult::Status::kAborted, ""});
  }
  Changed();
}

void Session::Withdraw() {
  asking_ = false;
  waiting_ = Waiting::kNothing;
  ask_factory_.InvalidateWeakPtrs();
}

void Session::SetChangeCallback(base::RepeatingClosure changed) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  change_ = std::move(changed);
}

void Session::Changed() {
  if (!change_) return;
  base::AutoReset<bool> notifying(&notifying_, true);
  change_.Run();
}

bool Session::HasQueued() const {
  return !agent_->steering().empty() || !agent_->follow_up().empty();
}

bool Session::Send(std::string text, Delivery delivery) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!notifying_);
  text = NormalizeLine(text);
  if (text.empty() || !done_ || cancelled_ || waiting_ == Waiting::kMessage) return false;
  if (Command(text)) {
    Changed();
    return true;
  }
  if (const std::optional<CommandLine> command = ParseCommand(text)) {
    if (Inform(*command, /*then_ask=*/false)) {
      Changed();
      return true;
    }
    const bool resume = command->name == "resume";
    if (resume || command->name == "compact" ||
        (command->name == "new" && command->argument.empty())) {
      Info(resume ? "/resume works only when the agent is idle."
                  : "/compact and /new work only when the agent is idle.");
      return false;
    }
  }
  text = ExpandSkillCommand(text, skills_);
  // The compaction rewrites the history; a follow-up would wait for no turn at all.
  if (delivery == Delivery::kSteer || compacting_) agent_->Steer(std::move(text));
  else agent_->FollowUp(std::move(text));
  Changed();
  return true;
}

bool Session::Unqueue(Delivery delivery, const std::string& text) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!notifying_);
  std::deque<std::string> steering = agent_->steering();
  std::deque<std::string> follow_up = agent_->follow_up();
  // A follow-up that was sent during a compaction is in the steering queue: Send() put it
  // there.
  const auto in = [&](std::deque<std::string>& queue) {
    const auto found = std::ranges::find(queue, text);
    if (found == queue.end()) return false;
    queue.erase(found);
    return true;
  };
  if (!(delivery == Delivery::kSteer ? in(steering) : in(follow_up) || in(steering)))
    return false;
  // The agent can only take all of them out, or add one.
  agent_->TakeQueued();
  for (std::string& message : steering) agent_->Steer(std::move(message));
  for (std::string& message : follow_up) agent_->FollowUp(std::move(message));
  Changed();
  return true;
}

std::vector<std::string> Session::TakeQueued() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!notifying_);
  std::vector<std::string> taken = agent_->TakeQueued();
  if (!taken.empty()) Changed();
  return taken;
}

void Session::Stop() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!notifying_);
  if (!done_ || cancelled_ || waiting_ == Waiting::kMessage) return;
  // Nothing runs that could be stopped, and the state it would leave behind would be taken
  // for the next run's.
  if (resuming_ || fetching_) return;
  if (waiting_ == Waiting::kLimit) {
    // The agent is idle: nothing to abort. The questions about limits end here.
    Withdraw();
    AskMessage();
    return;
  }
  // At an approval the agent invalidates the pending reply itself when it aborts; the
  // question's answer must be given up here, or a late "" would reach the next question.
  Withdraw();
  if (!agent_->running()) {
    // The run ended and OnRunDone() has not run: it must not send the queue on.
    stop_requested_ = true;
  } else {
    if (compacting_) compact_interrupted_ = true;
    agent_->Abort();
  }
  Changed();
}

Agent::DoneCallback Session::RunDone() {
  return base::BindOnce(&Session::OnRunDone, weak_factory_.GetWeakPtr());
}

void Session::Finish(RunResult result) {
  if (!done_) return;
  view_->OnReplyEnd();
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(std::move(done_), std::move(result)));
  Changed();
}

void Session::Notify(Notice::Kind kind, std::string text, Notice::Compaction compaction) {
  Notice notice;
  notice.kind = kind;
  notice.compaction = compaction;
  notice.text = std::move(text);
  view_->OnNotice(notice);
}

void Session::Info(std::string text) {
  Notify(Notice::Kind::kInfo, std::move(text));
}

Input Session::Answering(Waiting waiting, Input then) {
  asking_ = true;
  waiting_ = waiting;
  return base::BindOnce(&Session::OnAnswer, ask_factory_.GetWeakPtr(), std::move(then));
}

void Session::AskLine(const std::string& prompt, Input then) {
  view_->AskLine(prompt, Answering(Waiting::kLimit, std::move(then)));
  Changed();  // after the question was handed out
}

void Session::OnAnswer(Input then, std::optional<std::string> line) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  asking_ = false;
  waiting_ = Waiting::kNothing;
  if (line) line = NormalizeLine(*line);
  Changed();
  std::move(then).Run(std::move(line));
}

std::string Session::HelpText() const {
  std::string text =
      std::string("Current mode: ") + (options_.yolo ? "yolo" : "confirm") +
      "\n/y to switch to yolo mode (run tool calls without asking)"
      "\n/c to switch to confirm mode (ask before a tool call)\n";
  if (options_.live_input) {
    text +=
        "Enter sends a message; while the agent works it steers the agent after the running"
        " tools.\nAlt+Enter sends a follow-up, for when the agent would stop.\nEsc stops the"
        " agent.\n";
  } else {
    text += "At the > prompt an empty line quits.\n";
  }
  size_t width = 0;
  const auto usage = [](const CommandInfo& command) {
    return std::string("/") + command.name + (*command.hint ? " " : "") + command.hint;
  };
  for (const CommandInfo& command : Commands()) {
    if (!command.live_only || options_.live_input) width = std::max(width, usage(command).size());
  }
  for (const CommandInfo& command : Commands()) {
    if (command.live_only && !options_.live_input) continue;
    std::string line = usage(command);
    line.resize(width, ' ');
    text += "  " + line + "  " + command.description +
            (command.idle_only ? " (only when the agent is idle)" : "") + "\n";
  }
  for (const Skill& skill : skills_) {
    text += "  /skill:" + skill.name + "  " + skill.description + "\n";
  }
  return text;
}

bool Session::Command(const std::string& line) {
  if (line == "/h") {
    Info(HelpText());
    return true;
  }
  if (line != "/y" && line != "/c") return false;
  SetYolo(line == "/y");
  return true;
}

void Session::SetYolo(bool yolo) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  options_.yolo = yolo;
  Info(std::string("Switched to ") + (yolo ? "yolo" : "confirm") + " mode.");
}

bool Session::Inform(const CommandLine& command, bool then_ask) {
  if (command.name == "session" && command.argument.empty()) {
    ShowSession();
  } else if (command.name == "thinking") {
    if (command.argument.empty()) {
      ShowThinking(then_ask);
      return true;  // asks for the next message when the levels are there
    }
    SetThinking(command.argument);
  } else {
    return false;
  }
  if (then_ask) AskMessage();
  return true;
}

void Session::ShowSession() {
  const base::ListValue& messages = agent_->messages();
  int users = 0;
  int replies = 0;
  int results = 0;
  for (size_t i = 1; i < messages.size(); ++i) {
    const std::string* role = messages[i].GetDict().FindString("role");
    if (!role) continue;
    users += *role == "user";
    replies += *role == "assistant";
    results += *role == "tool";
  }
  std::string text = store_ ? "Session " + store_->id() + "\n" : "Session\n";
  text += "File: " +
          (!store_ ? "not saved" : !store_->saved() ? "not saved yet" : store_->path().value()) +
          "\n";
  text += base::StringPrintf("Messages: %d (%d of yours, %d replies, %d tool results)\n",
                             users + replies + results, users, replies, results);
  if (const int64_t window = agent_->config().compaction.context_window; window > 0) {
    const double share =
        100.0 * static_cast<double>(agent_->ContextTokens()) / static_cast<double>(window);
    text += base::StringPrintf("Context: %.1f%% of %s\n", share, FormatTokens(window).c_str());
  }
  text += base::StringPrintf("Since the program started: %d requests, in %s, out %s",
                             agent_->n_calls(), FormatTokens(agent_->prompt_tokens()).c_str(),
                             FormatTokens(agent_->completion_tokens()).c_str());
  if (agent_->cost_reported()) text += base::StringPrintf(", $%.3f", agent_->cost());
  text += "\nModel: " + model_name_ + ", thinking " + thinking_ + "\n";
  Info(std::move(text));
}

void Session::SetThinking(const std::string& level) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!IsThinkingLevel(level) || (levels_ && !std::ranges::contains(*levels_, level))) {
    Info("No level \"" + level + "\". Choose one of: " +
         Join(levels_ ? *levels_ : AllLevels(), ", ") + ".");
    return;
  }
  thinking_ = level;
  agent_->SetReasoningEffort(EffortOf(level));
  Info("Thinking: " + thinking_ + (level == "default" ? " (the server decides)" : "") + ".");
}

void Session::ShowThinking(bool then_ask) {
  Info("Thinking: " + thinking_ + (thinking_ == "default" ? " (the server decides)" : "") + ".");
  if (then_ask) {
    fetching_ = true;
    Changed();
  }
  ThinkingLevels(base::BindOnce(&Session::OnLevelsShown, weak_factory_.GetWeakPtr(), then_ask));
}

void Session::OnLevelsShown(bool then_ask, std::vector<std::string> levels) {
  if (then_ask) {
    fetching_ = false;
    if (cancelled_ || !done_) return;
  }
  Info("Levels: " + Join(levels, ", ") + ".");
  if (then_ask) AskMessage();
  else Changed();
}

void Session::ThinkingLevels(base::OnceCallback<void(std::vector<std::string>)> done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (levels_) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE,
        base::BindOnce(&Session::AnswerLevels, weak_factory_.GetWeakPtr(), std::move(done)));
    return;
  }
  level_waiters_.push_back(std::move(done));
  if (std::exchange(levels_asked_, true)) return;
  client_->FetchModelInfo(
      model_name_, base::BindOnce(&Session::OnModelInfo, weak_factory_.GetWeakPtr()));
}

void Session::AnswerLevels(base::OnceCallback<void(std::vector<std::string>)> done) {
  std::move(done).Run(*levels_);
}

void Session::OnModelInfo(std::optional<openai::ModelInfo> info) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // A server that does not tell is taken to take them all; a wrong one is refused by the
  // server itself.
  std::vector<std::string> levels = {"default"};
  if (info && info->values_known) {
    for (const std::string& value : info->values) levels.push_back(value == "none" ? "off" : value);
  } else {
    levels = AllLevels();
  }
  levels_ = levels;
  std::vector<base::OnceCallback<void(std::vector<std::string>)>> waiting;
  waiting.swap(level_waiters_);
  for (auto& done : waiting) std::move(done).Run(levels);
}

void Session::SetWriteLookHookForTesting(base::RepeatingClosure hook) {
  LookHook() = std::move(hook);
}

void Session::Approve(const Tool& tool, const base::DictValue& arguments,
                      base::OnceCallback<void(Approval)> reply) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // A write is looked at first, in yolo mode too: the view tells what it overwrites.
  const std::string* write_path =
      tool.name() == "write" ? arguments.FindString("path") : nullptr;
  if (options_.yolo && !write_path) {
    std::move(reply).Run({true, ""});
    return;
  }
  ApprovalRequest request;
  // The agent announces a call (OnEventInner()) just before it asks about it.
  request.tool_call_id = current_call_id_;
  request.tool_name = tool.name();
  request.arguments = arguments.Clone();
  if (tool.name() == "read") {
    request.outside_cwd = true;  // unless the check says otherwise
    const std::string& path = *arguments.FindString("path");
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE, {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&IsReadInside, ResolveToCwd(path, cwd_, home_), cwd_),
        base::BindOnce(&Session::OnReadChecked, weak_factory_.GetWeakPtr(), std::move(request),
                       std::move(reply)));
    return;
  }
  if (write_path) {
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE, {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&ReadWriteTarget, ResolveToCwd(*write_path, cwd_, home_)),
        base::BindOnce(&Session::OnWriteChecked, weak_factory_.GetWeakPtr(), std::move(request),
                       std::move(reply)));
    return;
  }
  AskApproval(std::move(request), std::move(reply));
}

void Session::OnWriteChecked(ApprovalRequest request,
                             base::OnceCallback<void(Approval)> reply,
                             WriteTarget target) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (reply.IsCancelled()) return;  // the run was interrupted meanwhile: nothing is asked
  if (options_.yolo) {
    view_->OnWriteTarget(request.tool_call_id, target);
    std::move(reply).Run({true, ""});
    return;
  }
  request.target = std::move(target);
  AskApproval(std::move(request), std::move(reply));
}

void Session::OnReadChecked(ApprovalRequest request,
                            base::OnceCallback<void(Approval)> reply,
                            bool inside) {
  if (reply.IsCancelled()) return;  // the run was interrupted meanwhile
  if (inside || options_.yolo) {
    std::move(reply).Run({true, ""});
    return;
  }
  AskApproval(std::move(request), std::move(reply));
}

void Session::AskApproval(ApprovalRequest request, base::OnceCallback<void(Approval)> reply) {
  asking_ = true;
  waiting_ = Waiting::kApproval;
  // The answer keeps the request, for a kCommand answer asks again.
  auto kept = std::make_unique<ApprovalRequest>(std::move(request));
  const ApprovalRequest& asked = *kept;
  view_->RequestApproval(asked,
                         base::BindOnce(&Session::OnApprovalAnswer, ask_factory_.GetWeakPtr(),
                                        std::move(kept), std::move(reply)));
  Changed();  // after the question was handed out
}

void Session::OnApprovalAnswer(std::unique_ptr<ApprovalRequest> request,
                               base::OnceCallback<void(Approval)> reply,
                               ApprovalAnswer answer) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  asking_ = false;
  waiting_ = Waiting::kNothing;
  Changed();
  switch (answer.kind) {
    case ApprovalAnswer::Kind::kCancel:
      Cancel();  // nobody to answer: never assume consent
      return;
    case ApprovalAnswer::Kind::kCommand:
      Command(answer.text);
      if (options_.yolo) std::move(reply).Run({true, ""});
      else AskApproval(std::move(*request), std::move(reply));
      return;
    case ApprovalAnswer::Kind::kAllow:
      std::move(reply).Run({true, ""});
      return;
    case ApprovalAnswer::Kind::kReject:
      // An ACP client rejects without a message.
      std::move(reply).Run(
          {false, answer.text.empty()
                      ? std::string("The user rejected this call.")
                      : "The user rejected this call with the following message: " + answer.text});
      return;
  }
}

void Session::OnEvent(const Event& event) {
  OnEventInner(event);
  Changed();
}

void Session::OnEventInner(const Event& event) {
  switch (event.type) {
    case Event::Type::kMessageStart:
      if (options_.live_input && event.message) {
        const std::string* role = event.message->FindString("role");
        const std::string* content = event.message->FindString("content");
        if (role && *role == "user" && content) view_->OnUserMessage(*content);
      }
      break;
    case Event::Type::kMessageUpdate:
      if (!event.delta->content.empty()) view_->OnReplyDelta(event.delta->content, false);
      if (!event.delta->reasoning_content.empty())
        view_->OnReplyDelta(event.delta->reasoning_content, true);
      break;
    case Event::Type::kMessageEnd:
      view_->OnReplyEnd();
      break;
    case Event::Type::kToolExecutionStart:
      current_call_id_ = event.tool_call_id;
      view_->OnToolStart(event.tool_call_id, event.tool_name, event.arguments);
      break;
    case Event::Type::kToolExecutionEnd:
      view_->OnToolEnd(event.tool_call_id, event.is_error, event.text);
      break;
    case Event::Type::kCompactionStart:
      compaction_active_ = true;
      Notify(Notice::Kind::kCompactionStart, "");
      break;
    case Event::Type::kCompactionEnd:
      compaction_active_ = false;
      using Compaction = Notice::Compaction;
      if (!event.is_error) {
        Notify(Notice::Kind::kCompactionEnd,
               "Compacted: about " + base::NumberToString(event.tokens_before) + " -> " +
                   base::NumberToString(event.tokens_after) + " tokens.",
               Compaction::kDone);
      } else if (event.text == "Nothing to compact") {
        Notify(Notice::Kind::kCompactionEnd, "Nothing to compact.", Compaction::kNothing);
      } else if (!event.aborted) {  // "Interrupted." tells that
        Notify(Notice::Kind::kCompactionEnd, "Compaction failed: " + event.text,
               Compaction::kFailed);
      } else {
        Notify(Notice::Kind::kCompactionEnd, "", Compaction::kCancelled);
      }
      break;
    case Event::Type::kRetry: {
      char when[64];
      std::snprintf(when, sizeof(when), "; retry %d in %g s", event.attempt,
                    event.delay.InSecondsF());
      Notify(Notice::Kind::kRetry, "The request failed: " + event.text + when);
      break;
    }
    default:
      break;
  }
}

void Session::OnRunDone(RunResult result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  last_ = result;
  compaction_active_ = false;
  const bool stopped = std::exchange(stop_requested_, false);
  if (!agent_->save_error().empty()) Notify(Notice::Kind::kSaveError, agent_->save_error());
  if (cancelled_) {
    Finish(std::move(result));
    return;
  }
  using Status = RunResult::Status;
  view_->OnReplyEnd();
  if (result.status == Status::kModelError) Notify(Notice::Kind::kModelError, result.error);
  if (result.status == Status::kAborted) Notify(Notice::Kind::kInterrupted, "");
  if (result.status == Status::kLimitsExceeded && options_.prompt_for_new_limits) {
    AskLimits();
  } else if (options_.stay_after_limits && options_.follow_up &&
             (result.status == Status::kLimitsExceeded ||
              result.status == Status::kTimeExceeded)) {
    Notify(Notice::Kind::kLimitsExceeded, LimitsText(result.status));
    AskMessage();
  } else if (options_.follow_up && result.status != Status::kLimitsExceeded &&
             result.status != Status::kTimeExceeded) {
    // Messages sent as the run ended go out now. After a stop or an error they stay for
    // the user to take back.
    if (options_.live_input && result.status == Status::kStopped && !stopped && HasQueued()) {
      agent_->Continue(RunDone());
      Changed();
    } else {
      AskMessage();
    }
  } else {
    Finish(std::move(result));
  }
}

void Session::AskMessage() {
  view_->AskMessage(Answering(Waiting::kMessage,
                              base::BindOnce(&Session::OnMessage, base::Unretained(this))));
  Changed();  // after the question was handed out
}

void Session::OnMessage(std::optional<std::string> line) {
  if (!line || line->empty()) {
    Finish(last_);
    return;
  }
  if (Command(*line)) {
    AskMessage();
    return;
  }
  if (const std::optional<CommandLine> command = ParseCommand(*line)) {
    if (command->name == "new" && command->argument.empty()) {
      StartNew();
      AskMessage();
      return;
    }
    if (command->name == "compact") {
      compacting_ = true;
      compact_interrupted_ = false;
      agent_->Compact(command->argument,
                      base::BindOnce(&Session::OnCompactDone, weak_factory_.GetWeakPtr()));
      Changed();
      return;
    }
    if (command->name == "resume") {
      Resume(command->argument);
      return;
    }
    if (Inform(*command, /*then_ask=*/true)) return;
  }
  agent_->Prompt(ExpandSkillCommand(*line, skills_), RunDone());
}

void Session::OnCompactDone() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  compacting_ = false;
  compaction_active_ = false;
  const bool stopped = std::exchange(stop_requested_, false);
  if (!agent_->save_error().empty()) Notify(Notice::Kind::kSaveError, agent_->save_error());
  if (cancelled_) {
    Finish({RunResult::Status::kAborted, ""});
    return;
  }
  view_->OnReplyEnd();
  const bool interrupted = std::exchange(compact_interrupted_, false);
  if (interrupted) Notify(Notice::Kind::kInterrupted, "");
  // What was sent during the compaction goes out unless the user stopped it.
  if (options_.live_input && !interrupted && !stopped && HasQueued()) {
    agent_->Continue(RunDone());
    Changed();
    return;
  }
  AskMessage();
}

std::string Session::LimitsText(RunResult::Status status) const {
  char text[300];
  if (status == RunResult::Status::kTimeExceeded) {
    std::snprintf(text, sizeof(text), "Time limit exceeded: %g s since the start. Spent: %d steps, $%.2f.",
                  agent_->config().wall_time_limit.InSecondsF(), agent_->n_calls(), agent_->cost());
  } else {
    std::snprintf(text, sizeof(text),
                  "Limits exceeded. Limits: %d steps, $%g.\nCurrent spend: %d steps, $%.2f.\n",
                  agent_->config().step_limit, agent_->config().cost_limit, agent_->n_calls(),
                  agent_->cost());
  }
  return text;
}

void Session::AskLimits() {
  Info(LimitsText(RunResult::Status::kLimitsExceeded));
  AskLine("New step limit: ", base::BindOnce(
      [](Session* self, std::optional<std::string> steps) {
        int step_limit = 0;
        if (!steps || !base::StringToInt(*steps, &step_limit)) {
          self->Finish(self->last_);
          return;
        }
        self->AskLine("New cost limit: ", base::BindOnce(
            [](Session* self, int step_limit, std::optional<std::string> cost) {
              double cost_limit = 0;
              if (!cost || !base::StringToDouble(*cost, &cost_limit)) {
                self->Finish(self->last_);
                return;
              }
              self->agent_->SetLimits(step_limit, cost_limit);
              self->agent_->Continue(self->RunDone());
            },
            base::Unretained(self), step_limit));  // only run while |self| lives
      },
      base::Unretained(this)));
}

base::SequencedTaskRunner* Session::Files() {
  if (!files_) {
    files_ = base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN});
  }
  return files_.get();
}

void Session::AnswerList(base::OnceCallback<void(std::vector<SessionInfo>)> done,
                         std::vector<SessionInfo> sessions) {
  std::move(done).Run(std::move(sessions));
}

void Session::ListOthers(base::OnceCallback<void(std::vector<SessionInfo>)> done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (resuming_ || options_.sessions.empty()) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&Session::AnswerList, weak_factory_.GetWeakPtr(),
                                  std::move(done), std::vector<SessionInfo>()));
    return;
  }
  // The file of the present conversation is not read: that would close it.
  Files()->PostTaskAndReplyWithResult(
      FROM_HERE,
      base::BindOnce(&ListSessions, options_.sessions, cwd_, kListedSessions,
                     store_ ? store_->path() : base::FilePath()),
      base::BindOnce(&Session::AnswerList, weak_factory_.GetWeakPtr(), std::move(done)));
}

void Session::Resume(const std::string& id) {
  view_->OnReplyEnd();
  if (options_.sessions.empty()) {
    Info("Conversations are not saved here, so there is none to resume.");
    AskMessage();
    return;
  }
  if (id.empty()) {
    fetching_ = true;
    Changed();
    ListOthers(base::BindOnce(&Session::OnListed, weak_factory_.GetWeakPtr()));
    return;
  }
  resuming_ = true;
  Changed();
  Files()->PostTaskAndReplyWithResult(
      FROM_HERE,
      base::BindOnce(&Session::OpenForResume, options_.sessions, id,
                     store_ ? store_->path() : base::FilePath(), cwd_),
      base::BindOnce(&Session::OnResumed, weak_factory_.GetWeakPtr()));
}

void Session::OnListed(std::vector<SessionInfo> sessions) {
  fetching_ = false;
  if (cancelled_ || !done_) return;
  if (sessions.empty()) {
    Info("No other conversation here.");
    AskMessage();
    return;
  }
  std::string text = "Other conversations here, newest first:\n";
  for (const SessionInfo& info : sessions) {
    base::Time::Exploded time;
    info.modified.LocalExplode(&time);
    std::string title = SanitizeForTerminal(info.title);
    if (title.size() > kListedTitleBytes) {
      title.resize(NextCharacterStart(title, kListedTitleBytes));
      title += "...";
    }
    text += base::StringPrintf("  %s  %04d-%02d-%02d %02d:%02d  %s\n",
                               SanitizeForTerminal(info.id.substr(0, 8)).c_str(), time.year,
                               time.month, time.day_of_month, time.hour, time.minute,
                               title.c_str());
  }
  Info(text + "/resume ID continues one; the first characters of the id are enough.");
  AskMessage();
}

Session::Opened Session::OpenForResume(base::FilePath root,
                                       std::string id,
                                       base::FilePath present,
                                       base::FilePath cwd) {
  Opened out;
  const auto found = FindSession(root, id);
  if (!found.has_value()) {
    out.error = found.error();
    return out;
  }
  if (!present.empty() && SamePath(*found, present)) {
    out.error = "That is the present conversation.";
    return out;
  }
  // Before Open(), which repairs the file: a conversation of another directory is left as
  // it is.
  if (const std::optional<SessionInfo> info = ReadSessionInfo(*found);
      info && !SamePath(info->cwd, cwd)) {
    out.error = "That conversation belongs to another directory, " + info->cwd.value() +
                ". Continue it with: miniswe --harness=pi --session=" + info->id;
    return out;
  }
  auto opened = SessionStore::Open(*found);
  if (!opened.has_value()) {
    out.error = opened.error();
    return out;
  }
  out.store = std::move(*opened);
  return out;
}

void Session::OnResumed(Opened opened) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  resuming_ = false;
  // The conversation ended meanwhile: the file that was opened is let go of.
  if (cancelled_ || !done_) return;
  if (!opened.store) {
    Info(opened.error);
    AskMessage();
    return;
  }
  // The history that replaces the old one drops what is queued; the user gets it back.
  std::vector<std::string> queued = agent_->TakeQueued();
  store_ = std::move(opened.store);
  agent_->SetHistory(store_->TakeHistory());
  write_told_ = false;
  view_->OnResumed(store_->id(), cwd_, agent_->messages());
  for (std::string& text : queued) agent_->FollowUp(std::move(text));
  AskMessage();
}

}  // namespace miniswe::pi
