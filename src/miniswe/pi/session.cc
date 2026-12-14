// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/pi/session.h"

#include <cstdio>
#include <utility>

#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "miniswe/agent/toolcall.h"
#include "miniswe/pi/tools/path_utils.h"
#include "miniswe/pi/tools/truncate.h"

namespace miniswe::pi {
namespace {

constexpr size_t kShownHead = 5;
constexpr size_t kShownTail = 10;
constexpr size_t kShownLineBytes = 1000;

constexpr char kApprovalPrompt[] =
    "Run it? Enter = yes, text = reject with a comment, /h = help\n> ";

using agent::SanitizeForTerminal;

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

}  // namespace

Session::Session(openai::ChatCompletionClient* client,
                 environment::Environment* environment,
                 openai::ChatCompletionRequest model,
                 environment::CommandRequest command,
                 AgentConfig config,
                 SessionOptions options,
                 const std::vector<ContextFile>& context_files,
                 const std::string& home,
                 agent::UserIO io)
    : options_(options), io_(std::move(io)), cwd_(*command.working_directory), home_(home) {
  std::vector<std::unique_ptr<Tool>> tools = CreateCodingTools(environment, command, home);
  config.system_prompt = BuildSystemPrompt(tools, context_files, cwd_);
  agent_ = std::make_unique<Agent>(
      client, std::move(model), std::move(tools), std::move(config),
      base::BindRepeating(&Session::Approve, base::Unretained(this)),
      base::BindRepeating(&Session::OnEvent, base::Unretained(this)));
  agent_->SetEntryCallback(base::BindRepeating(&Session::OnEntry, base::Unretained(this)));
}

Session::~Session() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  weak_factory_.InvalidateWeakPtrs();
  ask_factory_.InvalidateWeakPtrs();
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
                     base::NumberToString(messages.size() - 1) + " messages) in " +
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
  asking_ = false;
  ask_factory_.InvalidateWeakPtrs();
  if (agent_->running()) {
    agent_->Abort();  // RunDone() finishes
  } else {
    Finish({RunResult::Status::kAborted, ""});
  }
}

Agent::DoneCallback Session::RunDone() {
  return base::BindOnce(&Session::OnRunDone, weak_factory_.GetWeakPtr());
}

void Session::Finish(RunResult result) {
  if (!done_) return;
  EndLine();
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(std::move(done_), std::move(result)));
}

void Session::Print(std::string text) {
  agent::Display display;
  display.text = std::move(text);
  io_.print.Run(display);
}

void Session::EndLine() {
  reply_open_ = false;
  if (!line_open_) return;
  line_open_ = false;
  Print("\n");
}

void Session::Ask(const std::string& prompt, Input then) {
  EndLine();
  asking_ = true;
  io_.ask.Run(prompt, base::BindOnce(&Session::OnAnswer, ask_factory_.GetWeakPtr(),
                                     std::move(then)));
}

void Session::OnAnswer(Input then, std::optional<std::string> line) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  asking_ = false;
  if (line) {
    line = std::string(
        base::TrimWhitespaceASCII(agent::DecodeOutput(*line), base::TRIM_ALL));
  }
  std::move(then).Run(std::move(line));
}

bool Session::Command(const std::string& line) {
  if (line == "/h") {
    Print(std::string("Current mode: ") + (options_.yolo ? "yolo" : "confirm") +
          "\n/y to switch to yolo mode (run tool calls without asking)"
          "\n/c to switch to confirm mode (ask before a tool call)"
          "\nAt the > prompt, /compact [focus] summarizes the older messages."
          "\nAt the > prompt, /new starts another conversation."
          "\nAt the > prompt an empty line quits.\n");
    return true;
  }
  if (line != "/y" && line != "/c") return false;
  options_.yolo = line == "/y";
  Print(std::string("Switched to ") + (options_.yolo ? "yolo" : "confirm") + " mode.\n");
  return true;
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
  Ask(kApprovalPrompt, base::BindOnce(&Session::OnApprovalAnswer, base::Unretained(this),
                                      std::move(reply)));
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

void Session::OnEvent(const Event& event) {
  switch (event.type) {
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
      agent::Display display;
      display.kind = agent::Display::Kind::kMessage;
      display.title = "[" + name + "]";
      display.text = SanitizeForTerminal(subject);
      io_.print.Run(display);
      break;
    }
    case Event::Type::kToolExecutionEnd:
      EndLine();
      Print((event.is_error ? "failed: " : "done: ") + call_labels_[event.tool_call_id] + "\n" +
            SanitizeForTerminal(Collapse(event.text)));
      break;
    case Event::Type::kCompactionStart:
      EndLine();
      Print("Compacting the conversation...\n");
      break;
    case Event::Type::kCompactionEnd:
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
    AskMessage();
  } else {
    Finish(std::move(result));
  }
}

void Session::AskMessage() {
  Ask("\n> ", base::BindOnce(&Session::OnMessage, base::Unretained(this)));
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
  if (*line == "/new") {
    StartNew();
    AskMessage();
    return;
  }
  constexpr char kCompact[] = "/compact";
  if (line->starts_with(kCompact) && (line->size() == sizeof(kCompact) - 1 ||
                                      base::IsAsciiWhitespace((*line)[sizeof(kCompact) - 1]))) {
    compacting_ = true;
    compact_interrupted_ = false;
    agent_->Compact(std::string(base::TrimWhitespaceASCII(line->substr(sizeof(kCompact) - 1),
                                                           base::TRIM_ALL)),
                    base::BindOnce(&Session::OnCompactDone, weak_factory_.GetWeakPtr()));
    return;
  }
  agent_->Prompt(std::move(*line), RunDone());
}

void Session::OnCompactDone() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  compacting_ = false;
  if (!agent_->save_error().empty()) Print(agent_->save_error() + "\n");
  if (cancelled_) {
    Finish({RunResult::Status::kAborted, ""});
    return;
  }
  EndLine();
  if (std::exchange(compact_interrupted_, false)) Print("\nInterrupted.\n");
  AskMessage();
}

void Session::AskLimits() {
  char text[200];
  std::snprintf(text, sizeof(text),
                "Limits exceeded. Limits: %d steps, $%g.\nCurrent spend: %d steps, $%.2f.\n",
                agent_->config().step_limit, agent_->config().cost_limit, agent_->n_calls(),
                agent_->cost());
  Print(text);
  Ask("New step limit: ", base::BindOnce(
      [](Session* self, std::optional<std::string> steps) {
        int step_limit = 0;
        if (!steps || !base::StringToInt(*steps, &step_limit)) {
          self->Finish(self->last_);
          return;
        }
        self->Ask("New cost limit: ", base::BindOnce(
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

}  // namespace miniswe::pi
