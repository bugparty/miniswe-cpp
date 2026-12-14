// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/session.h"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "base/auto_reset.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "miniswe/harness/common/sanitize.h"
#include "miniswe/harness/common/shell_command.h"
#include "miniswe/harness/pi/tools/path_utils.h"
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
  std::vector<std::string> lines =
      base::SplitString(text, "\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
  if (!lines.empty() && lines.back().empty()) lines.pop_back();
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

/// What a call is about: bash's command, or the path. Chosen by the tool: an extra
/// argument must not be able to stand in for what the call acts on.
std::string Subject(const std::string& tool, const std::string& arguments) {
  if (const auto dict = base::JSONReader::ReadDict(arguments, base::JSON_PARSE_RFC)) {
    if (const std::string* value = dict->FindString(tool == "bash" ? "command" : "path"))
      return *value;
  }
  return arguments;
}

/// Each line of |text| after |mark|.
std::string Marked(const std::string& text, const char* mark) {
  std::string out;
  for (const std::string& line :
       base::SplitString(text, "\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL))
    out += mark + SanitizeForTerminal(line) + "\n";
  return out;
}

/// Whether |path| is inside |cwd| once links are followed. Blocks.
bool IsReadInside(base::FilePath path, base::FilePath cwd) {
  const base::FilePath real = base::MakeAbsoluteFilePath(path);
  const base::FilePath real_cwd = base::MakeAbsoluteFilePath(cwd);
  // A missing file cannot be resolved; reading it only reports that it is missing.
  if (real.empty()) return !base::IsLink(path) && IsWithin(path, cwd);
  return !real_cwd.empty() && IsWithin(real, real_cwd);
}

/// The line as the answer to a question reads: valid text, "\n" line ends, trimmed.
std::string Normalized(std::string_view line) {
  return std::string(base::TrimWhitespaceASCII(harness::DecodeOutput(line), base::TRIM_ALL));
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
                 harness::UserIO io)
    : options_(options),
      client_(client),
      model_name_(model.model),
      io_(std::move(io)),
      cwd_(*command.working_directory),
      home_(home) {
  std::vector<std::unique_ptr<Tool>> tools = CreateCodingTools(environment, command, home);
  config.system_prompt = BuildSystemPrompt(tools, context_files, cwd_);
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
  if (resumed_) ShowResumed();
  if (task.empty()) AskMessage();
  else agent_->Prompt(std::move(task), RunDone());
}

void Session::OnEntry(const base::DictValue& entry) {
  if (!store_) return;
  store_->Append(entry);
  if (store_->error().empty() || std::exchange(write_told_, true)) return;
  EndLine();
  Print(SanitizeForTerminal(store_->error()) + "\n");
}

void Session::ShowResumed() {
  const base::ListValue& messages = agent_->messages();
  const auto text_of = [&](size_t i) {
    const std::string* content = messages[i].GetDict().FindString("content");
    return content ? *content : std::string();
  };
  const auto role_of = [&](size_t i) { return *messages[i].GetDict().FindString("role"); };
  std::string text = "Resumed " + store_->id().substr(0, 8) + " (" +
                     base::NumberToString(messages.empty() ? 0 : messages.size() - 1) +
                     " messages) in " +
                     SanitizeForTerminal(cwd_.value()) + "\n";
  size_t question = messages.size();
  while (question > 1 && role_of(question - 1) != "user") --question;
  if (question > 1) {
    text += "You: " + SanitizeForTerminal(Collapse(text_of(question - 1)));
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

void Session::StartNew() {
  agent_->SetHistory({});
  call_labels_.clear();
  store_ = options_.sessions.empty() ? nullptr
                                     : SessionStore::Create(options_.sessions, cwd_);
  write_told_ = false;
  Print("Started a new conversation.\n");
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
  text = Normalized(text);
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
      EndLine();
      Print(resume ? "/resume works only when the agent is idle.\n"
                   : "/compact and /new work only when the agent is idle.\n");
      return false;
    }
  }
  // The compaction rewrites the history; a follow-up would wait for no turn at all.
  if (delivery == Delivery::kSteer || compacting_) agent_->Steer(std::move(text));
  else agent_->FollowUp(std::move(text));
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
  EndLine();
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(std::move(done_), std::move(result)));
  Changed();
}

void Session::Print(std::string text) {
  harness::Display display;
  display.text = std::move(text);
  io_.print.Run(display);
}

void Session::EndLine() {
  reply_open_ = false;
  if (!line_open_) return;
  line_open_ = false;
  Print("\n");
}

void Session::Ask(const std::string& prompt, Waiting waiting, Input then) {
  EndLine();
  asking_ = true;
  waiting_ = waiting;
  io_.ask.Run(prompt, base::BindOnce(&Session::OnAnswer, ask_factory_.GetWeakPtr(),
                                     std::move(then)));
  Changed();  // after the question was handed out
}

void Session::OnAnswer(Input then, std::optional<std::string> line) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  asking_ = false;
  waiting_ = Waiting::kNothing;
  if (line) line = Normalized(*line);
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
  return text;
}

bool Session::Command(const std::string& line) {
  if (line == "/h") {
    EndLine();  // it may come in the middle of a reply
    Print(HelpText());
    return true;
  }
  if (line != "/y" && line != "/c") return false;
  EndLine();
  options_.yolo = line == "/y";
  Print(std::string("Switched to ") + (options_.yolo ? "yolo" : "confirm") + " mode.\n");
  return true;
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
  EndLine();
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
  std::string text = store_ ? "Session " + SanitizeForTerminal(store_->id()) + "\n" : "Session\n";
  text += "File: " +
          (!store_ ? "not saved" : !store_->saved() ? "not saved yet"
                                                    : SanitizeForTerminal(store_->path().value())) +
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
  text += "\nModel: " + SanitizeForTerminal(model_name_) + ", thinking " + thinking_ + "\n";
  Print(std::move(text));
}

void Session::SetThinking(const std::string& level) {
  EndLine();
  if (!IsThinkingLevel(level) || (levels_ && !std::ranges::contains(*levels_, level))) {
    Print("No level \"" + SanitizeForTerminal(level) + "\". Choose one of: " +
          Join(levels_ ? *levels_ : AllLevels(), ", ") + ".\n");
    return;
  }
  thinking_ = level;
  agent_->SetReasoningEffort(EffortOf(level));
  Print("Thinking: " + thinking_ + (level == "default" ? " (the server decides)" : "") + ".\n");
}

void Session::ShowThinking(bool then_ask) {
  EndLine();
  Print("Thinking: " + thinking_ + (thinking_ == "default" ? " (the server decides)" : "") +
        ".\n");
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
  EndLine();
  Print("Levels: " + Join(levels, ", ") + ".\n");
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
  client_->FetchReasoningEfforts(
      model_name_, base::BindOnce(&Session::OnEfforts, weak_factory_.GetWeakPtr()));
}

void Session::AnswerLevels(base::OnceCallback<void(std::vector<std::string>)> done) {
  std::move(done).Run(*levels_);
}

void Session::OnEfforts(std::optional<openai::ReasoningEfforts> efforts) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // A server that does not tell is taken to take them all; a wrong one is refused by the
  // server itself.
  std::vector<std::string> levels = {"default"};
  if (efforts) {
    for (const std::string& value : efforts->values) levels.push_back(value == "none" ? "off" : value);
  } else {
    levels = AllLevels();
  }
  levels_ = levels;
  std::vector<base::OnceCallback<void(std::vector<std::string>)>> waiting;
  waiting.swap(level_waiters_);
  for (auto& done : waiting) std::move(done).Run(levels);
}

void Session::Approve(const Tool& tool, const base::DictValue& arguments,
                      base::OnceCallback<void(Approval)> reply) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (options_.yolo) {
    std::move(reply).Run({true, ""});
    return;
  }
  if (tool.name() == "read") {
    const std::string& path = *arguments.FindString("path");
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE, {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&IsReadInside, ResolveToCwd(path, cwd_, home_), cwd_),
        base::BindOnce(&Session::OnReadChecked, weak_factory_.GetWeakPtr(), path,
                       std::move(reply)));
    return;
  }
  // The call was shown when it started. For a file, repeat the path as it will be used
  // and show what goes into it.
  const std::string* path = arguments.FindString("path");
  if (path && tool.name() != "bash") {
    EndLine();
    Print("path: " + SanitizeForTerminal(*path) + "\n");
  }
  if (const base::ListValue* edits = arguments.FindList("edits");
      edits && tool.name() == "edit") {
    std::string text;
    for (const base::Value& edit : *edits) {
      text += Marked(*edit.GetDict().FindString("oldText"), "- ") +
              Marked(*edit.GetDict().FindString("newText"), "+ ");
    }
    EndLine();
    Print(std::move(text));
  } else if (const std::string* content = arguments.FindString("content");
             content && tool.name() == "write") {
    EndLine();
    Print(Marked(*content, "+ "));
  }
  AskApproval(std::move(reply));
}

void Session::OnReadChecked(std::string path, base::OnceCallback<void(Approval)> reply,
                            bool inside) {
  if (reply.IsCancelled()) return;  // the run was interrupted meanwhile
  if (inside || options_.yolo) {
    std::move(reply).Run({true, ""});
    return;
  }
  EndLine();
  Print(SanitizeForTerminal(path) +
        " is outside the working directory; reading it sends it to the model provider.\n");
  AskApproval(std::move(reply));
}

void Session::AskApproval(base::OnceCallback<void(Approval)> reply) {
  Ask(kApprovalPrompt, Waiting::kApproval,
      base::BindOnce(&Session::OnApprovalAnswer, base::Unretained(this), std::move(reply)));
}

void Session::OnApprovalAnswer(base::OnceCallback<void(Approval)> reply,
                               std::optional<std::string> line) {
  if (!line) {
    Cancel();  // nobody to answer: never assume consent
    return;
  }
  if (Command(*line)) {
    if (options_.yolo) std::move(reply).Run({true, ""});
    else AskApproval(std::move(reply));
    return;
  }
  if (line->empty()) {
    std::move(reply).Run({true, ""});
    return;
  }
  std::move(reply).Run(
      {false, "The user rejected this call with the following message: " + *line});
}

void Session::ShowUserMessage(const std::string& text) {
  EndLine();
  std::string out = "\n";
  const char* mark = "> ";
  for (const std::string& line :
       base::SplitString(base::TrimString(text, "\n", base::TRIM_TRAILING), "\n",
                         base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL)) {
    out += mark + SanitizeForTerminal(line) + "\n";
    mark = "  ";
  }
  Print(std::move(out));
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
        if (role && *role == "user" && content) ShowUserMessage(*content);
      }
      break;
    case Event::Type::kMessageUpdate:
      if (!event.delta->content.empty()) {
        if (!std::exchange(reply_open_, true)) Print("\n");
        line_open_ = event.delta->content.back() != '\n';
        Print(SanitizeForTerminal(event.delta->content));
      }
      break;
    case Event::Type::kMessageEnd:
      EndLine();
      break;
    case Event::Type::kToolExecutionStart: {
      const std::string subject = Subject(event.tool_name, event.arguments);
      const std::string name = SanitizeForTerminal(event.tool_name);
      call_labels_[event.tool_call_id] =
          "[" + name + "] " + SanitizeForTerminal(subject.substr(0, subject.find('\n')));
      EndLine();
      harness::Display display;
      display.kind = harness::Display::Kind::kMessage;
      display.title = "[" + name + "]";
      display.text = SanitizeForTerminal(subject);
      io_.print.Run(display);
      break;
    }
    case Event::Type::kToolExecutionEnd:
      EndLine();
      Print((event.is_error ? "failed: " : "done: ") + call_labels_[event.tool_call_id] + "\n" +
            Collapse(harness::SanitizeOutput(event.text)));
      break;
    case Event::Type::kCompactionStart:
      compaction_active_ = true;
      EndLine();
      Print("Compacting the conversation...\n");
      break;
    case Event::Type::kCompactionEnd:
      compaction_active_ = false;
      EndLine();
      if (!event.is_error) {
        Print("Compacted: about " + base::NumberToString(event.tokens_before) + " -> " +
              base::NumberToString(event.tokens_after) + " tokens.\n");
      } else if (event.text == "Nothing to compact") {
        Print("Nothing to compact.\n");
      } else if (!event.aborted) {  // "Interrupted." tells that
        Print("Compaction failed: " + SanitizeForTerminal(event.text) + "\n");
      }
      break;
    case Event::Type::kRetry: {
      EndLine();
      char when[64];
      std::snprintf(when, sizeof(when), "; retry %d in %g s\n", event.attempt,
                    event.delay.InSecondsF());
      Print("The request failed: " + SanitizeForTerminal(event.text) + when);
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
  if (!agent_->save_error().empty()) Print(agent_->save_error() + "\n");
  if (cancelled_) {
    Finish(std::move(result));
    return;
  }
  using Status = RunResult::Status;
  EndLine();
  if (result.status == Status::kModelError)
    Print("Model error: " + SanitizeForTerminal(result.error) + "\n");
  if (result.status == Status::kAborted) Print("\nInterrupted.\n");
  if (result.status == Status::kLimitsExceeded && options_.prompt_for_new_limits) {
    AskLimits();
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
  Ask("\n> ", Waiting::kMessage,
      base::BindOnce(&Session::OnMessage, base::Unretained(this)));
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
  agent_->Prompt(std::move(*line), RunDone());
}

void Session::OnCompactDone() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  compacting_ = false;
  compaction_active_ = false;
  const bool stopped = std::exchange(stop_requested_, false);
  if (!agent_->save_error().empty()) Print(agent_->save_error() + "\n");
  if (cancelled_) {
    Finish({RunResult::Status::kAborted, ""});
    return;
  }
  EndLine();
  const bool interrupted = std::exchange(compact_interrupted_, false);
  if (interrupted) Print("\nInterrupted.\n");
  // What was sent during the compaction goes out unless the user stopped it.
  if (options_.live_input && !interrupted && !stopped && HasQueued()) {
    agent_->Continue(RunDone());
    Changed();
    return;
  }
  AskMessage();
}

void Session::AskLimits() {
  char text[200];
  std::snprintf(text, sizeof(text),
                "Limits exceeded. Limits: %d steps, $%g.\nCurrent spend: %d steps, $%.2f.\n",
                agent_->config().step_limit, agent_->config().cost_limit, agent_->n_calls(),
                agent_->cost());
  Print(text);
  Ask("New step limit: ", Waiting::kLimit, base::BindOnce(
      [](Session* self, std::optional<std::string> steps) {
        int step_limit = 0;
        if (!steps || !base::StringToInt(*steps, &step_limit)) {
          self->Finish(self->last_);
          return;
        }
        self->Ask("New cost limit: ", Waiting::kLimit, base::BindOnce(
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
  EndLine();
  if (options_.sessions.empty()) {
    Print("Conversations are not saved here, so there is none to resume.\n");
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
  EndLine();
  if (sessions.empty()) {
    Print("No other conversation here.\n");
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
  Print(text + "/resume ID continues one; the first characters of the id are enough.\n");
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
  EndLine();
  if (!opened.store) {
    Print(SanitizeForTerminal(opened.error) + "\n");
    AskMessage();
    return;
  }
  // The history that replaces the old one drops what is queued; the user gets it back.
  std::vector<std::string> queued = agent_->TakeQueued();
  store_ = std::move(opened.store);
  agent_->SetHistory(store_->TakeHistory());
  call_labels_.clear();
  write_told_ = false;
  ShowResumed();
  for (std::string& text : queued) agent_->FollowUp(std::move(text));
  AskMessage();
}

}  // namespace miniswe::pi
