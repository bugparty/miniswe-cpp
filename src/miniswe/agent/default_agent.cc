// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/agent/default_agent.h"

#include <sys/utsname.h>

#include <algorithm>
#include <utility>

#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/task/single_thread_task_runner.h"

namespace miniswe::agent {
namespace {

constexpr char kVersion[] = "miniswe-cpp (port of mini-swe-agent 2.4.6)";
constexpr char kTrajectoryFormat[] = "mini-swe-agent-1.1";

/// |value| pretty-printed, continuation lines starting with |indent|. Newlines inside JSON
/// strings are escaped, so every newline in the text is layout.
std::optional<std::string> PrettyJson(base::ValueView value, std::string_view indent) {
  std::optional<std::string> json =
      base::WriteJsonWithOptions(value, base::JSONWriter::OPTIONS_PRETTY_PRINT);
  if (!json) return std::nullopt;
  if (json->ends_with('\n')) json->pop_back();
  std::string out;
  out.reserve(json->size() + json->size() / 4);
  for (char c : *json) {
    out += c;
    if (c == '\n') out += indent;
  }
  return out;
}

double Now() { return base::Time::Now().InSecondsFSinceUnixEpoch(); }

base::DictValue Message(const std::string& role, const std::string& content) {
  return base::DictValue().Set("role", role).Set("content", content);
}

base::ListValue ListOf(base::DictValue message) {
  return base::ListValue().Append(std::move(message));
}

Flow ExitFlow(const std::string& status) {
  Flow flow;
  flow.messages = ListOf(ExitMessage(status, "", status));
  return flow;
}

openai::ChatMessage ToChatMessage(const base::DictValue& m) {
  openai::ChatMessage out;
  const std::string* role = m.FindString("role");
  const std::string* content = m.FindString("content");
  const std::string text = content ? *content : std::string();
  if (role && *role == "system") {
    out = openai::ChatMessage::System(text);
  } else if (role && *role == "assistant") {
    out = openai::ChatMessage::Assistant(text);
    if (!content) out.content.reset();
  } else if (role && *role == "tool") {
    const std::string* id = m.FindString("tool_call_id");
    out = openai::ChatMessage::Tool(id ? *id : "", text);
  } else {
    out = openai::ChatMessage::User(text);
  }
  if (const base::ListValue* calls = m.FindList("tool_calls")) {
    for (const base::Value& v : *calls) {
      const base::DictValue& c = v.GetDict();
      openai::ToolCall call;
      if (const std::string* id = c.FindString("id")) call.id = *id;
      if (const base::DictValue* f = c.FindDict("function")) {
        if (const std::string* name = f->FindString("name")) call.name = *name;
        if (const std::string* args = f->FindString("arguments")) call.arguments = *args;
      }
      out.tool_calls.push_back(std::move(call));
    }
  }
  // Provider fields of an assistant turn go back as received, like upstream's model_dump.
  if (role && *role == "assistant") {
    for (const auto [key, value] : m) {
      if (key != "role" && key != "content" && key != "tool_calls" && key != "extra" &&
          !value.is_none())
        out.extra.Set(key, value.Clone());
    }
  }
  return out;
}

base::DictValue ResponseToDict(const openai::ChatCompletion& c) {
  base::DictValue usage;
  if (c.usage) {
    if (c.usage->prompt_tokens)
      usage.Set("prompt_tokens", static_cast<double>(*c.usage->prompt_tokens));
    if (c.usage->completion_tokens)
      usage.Set("completion_tokens", static_cast<double>(*c.usage->completion_tokens));
    if (c.usage->total_tokens)
      usage.Set("total_tokens", static_cast<double>(*c.usage->total_tokens));
    if (c.usage->cost) usage.Set("cost", *c.usage->cost);
  }
  base::ListValue choices;
  for (const auto& choice : c.choices) {
    base::ListValue calls;
    for (const auto& call : choice.message.tool_calls) {
      calls.Append(base::DictValue()
                       .Set("id", call.id)
                       .Set("type", "function")
                       .Set("function", base::DictValue()
                                            .Set("name", call.name)
                                            .Set("arguments", call.arguments)));
    }
    base::DictValue message = choice.message.extra.Clone();
    message.Set("role", "assistant");
    if (choice.message.content) message.Set("content", choice.message.Text());
    else message.Set("content", base::Value());
    if (choice.message.reasoning_content)
      message.Set("reasoning_content", *choice.message.reasoning_content);
    if (!calls.empty()) message.Set("tool_calls", std::move(calls));
    choices.Append(base::DictValue()
                       .Set("index", choice.index)
                       .Set("finish_reason", choice.finish_reason_raw)
                       .Set("message", std::move(message)));
  }
  return base::DictValue()
      .Set("id", c.id)
      .Set("model", c.model)
      .Set("choices", std::move(choices))
      .Set("usage", std::move(usage));
}

bool IsRetryable(const openai::ChatError& error) {
  using openai::ErrorCategory;
  const int status = error.http_status.value_or(0);
  switch (error.category) {
    case ErrorCategory::kNetwork:
    case ErrorCategory::kDns:
    case ErrorCategory::kRateLimited:
    case ErrorCategory::kTimeout:
    case ErrorCategory::kIncomplete:
    case ErrorCategory::kJsonParse:
    case ErrorCategory::kSseParse:
      return true;
    case ErrorCategory::kHttp:
      return status >= 500 || status == 408 || status == 409 || status == 425;
    case ErrorCategory::kProviderApi:
      return status < 400 || status >= 500;
    default:
      return false;  // configuration, authentication, bad request, cancelled...
  }
}

/// A short synchronous write on the agent's sequence. The rename keeps the previous file
/// whole if the process dies; there is deliberately no fsync (milliseconds per step, and
/// a run log need not survive a power cut). The temporary file is created with mode 0600.
bool WriteTrajectory(const base::FilePath& path, const std::string& json) {
  base::FilePath temporary;
  if (!base::CreateDirectory(path.DirName()) ||
      !base::CreateTemporaryFileInDir(path.DirName(), &temporary))
    return false;
  if (base::WriteFile(temporary, json) && base::ReplaceFile(temporary, path, nullptr)) return true;
  base::DeleteFile(temporary);
  return false;
}

}  // namespace

base::DictValue ExitMessage(const std::string& status, const std::string& submission,
                            const std::string& content) {
  return base::DictValue()
      .Set("role", "exit")
      .Set("content", content)
      .Set("extra", base::DictValue().Set("exit_status", status).Set("submission", submission));
}

DefaultAgent::DefaultAgent(openai::ChatCompletionClient* client,
                           environment::Environment* environment,
                           openai::ChatCompletionRequest model,
                           environment::CommandRequest command,
                           AgentConfig config)
    : config_(std::move(config)),
      client_(client),
      environment_(environment),
      model_(std::move(model)),
      command_(std::move(command)) {}

DefaultAgent::~DefaultAgent() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  step_factory_.InvalidateWeakPtrs();
  StopCurrentOperation();
  if (running_) {
    std::move(on_done_).Run(
        base::DictValue().Set("exit_status", "Cancelled").Set("submission", ""));
  }
}

void DefaultAgent::Run(std::string task, RunCallback on_done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!running_);
  running_ = true;
  on_done_ = std::move(on_done);
  messages_.clear();
  message_json_.clear();
  n_consecutive_format_errors_ = 0;

  struct utsname u = {};
  uname(&u);
  template_vars_ = {{"task", DecodeOutput(task)}, {"system", u.sysname},   {"release", u.release},
                    {"version", u.version},    {"machine", u.machine},  {"node", u.nodename}};
  auto system = RenderTemplate(config_.system_template, template_vars_);
  auto instance = RenderTemplate(config_.instance_template, template_vars_);
  if (!system.has_value() || !instance.has_value()) {
    const std::string& error = !system.has_value() ? system.error() : instance.error();
    AddMessage(ExitMessage("TemplateError", "", error));
    Save();
    Finish();
    return;
  }
  base::ListValue initial;
  initial.Append(Message("system", *system));
  initial.Append(Message("user", *instance));
  AddMessages(std::move(initial));
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&DefaultAgent::DoStep, StepWeakPtr()));
}

void DefaultAgent::DoStep() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  interrupted_ = false;
  Step(base::BindOnce(&DefaultAgent::OnStepDone, StepWeakPtr()));
}

void DefaultAgent::OnStepDone(std::optional<Flow> flow) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!flow) {
    n_consecutive_format_errors_ = 0;
  } else if (flow->kind == Flow::Kind::kFormatError) {
    cost_ += flow->cost;
    ++n_consecutive_format_errors_;
    if (config_.max_consecutive_format_errors > 0 &&
        n_consecutive_format_errors_ >= config_.max_consecutive_format_errors)
      flow->messages.Append(ExitMessage("RepeatedFormatError", "", "RepeatedFormatError"));
    AddMessages(std::move(flow->messages));
  } else {
    AddMessages(std::move(flow->messages));
  }
  Save();
  const std::string* role =
      messages_.empty() ? nullptr : messages_.back().GetDict().FindString("role");
  if (role && *role == "exit") {
    Finish();
    return;
  }
  // Through the task queue: no recursion however many steps there are.
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&DefaultAgent::DoStep, StepWeakPtr()));
}

void DefaultAgent::Finish() {
  running_ = false;
  base::DictValue extra;
  if (!messages_.empty()) {
    if (const base::DictValue* e = messages_.back().GetDict().FindDict("extra")) extra = e->Clone();
  }
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(std::move(on_done_), std::move(extra)));
}

void DefaultAgent::Cancel() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!running_) return;
  step_factory_.InvalidateWeakPtrs();
  StopCurrentOperation();
  pending_query_.Reset();
  pending_outputs_.Reset();
  AddMessage(ExitMessage("Cancelled", "", "Cancelled"));
  Save();
  Finish();
}

void DefaultAgent::Interrupt() {
  Cancel();
}

bool DefaultAgent::InterruptCurrentOperation() {
  if (request_ || command_handle_) {
    interrupted_ = true;
    if (request_) request_->Cancel();
    if (command_handle_) command_handle_->Cancel();
    return true;
  }
  if (retry_timer_.IsRunning()) {
    retry_timer_.Stop();
    Flow flow;
    flow.kind = Flow::Kind::kInterrupted;
    std::move(pending_query_).Run(base::unexpected(std::move(flow)));
    return true;
  }
  return false;
}

void DefaultAgent::StopCurrentOperation() {
  if (request_) request_->Cancel();
  if (command_handle_) command_handle_->Cancel();
  request_.reset();
  command_handle_.reset();
  retry_timer_.Stop();
}

void DefaultAgent::Step(StepCallback done) {
  Query(base::BindOnce(
      [](base::WeakPtr<DefaultAgent> self, StepCallback done,
         base::expected<base::DictValue, Flow> message) {
        if (!self) return;
        if (!message.has_value()) {
          std::move(done).Run(std::move(message.error()));
          return;
        }
        self->ExecuteActions(std::move(*message), std::move(done));
      },
      StepWeakPtr(), std::move(done)));
}

void DefaultAgent::Query(QueryCallback done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if ((config_.step_limit > 0 && n_calls_ >= config_.step_limit) ||
      (config_.cost_limit > 0 && cost_ >= config_.cost_limit)) {
    std::move(done).Run(base::unexpected(ExitFlow("LimitsExceeded")));
    return;
  }
  if (config_.wall_time_limit_seconds > 0 &&
      (base::TimeTicks::Now() - start_time_).InSeconds() >= config_.wall_time_limit_seconds) {
    std::move(done).Run(base::unexpected(ExitFlow("TimeExceeded")));
    return;
  }
  ++n_calls_;
  attempt_ = 0;
  pending_query_ = std::move(done);
  SendQuery();
}

void DefaultAgent::SendQuery() {
  ++attempt_;
  openai::ChatCompletionRequest request = model_.Clone();
  request.messages.clear();
  for (const base::Value& m : messages_) request.messages.push_back(ToChatMessage(m.GetDict()));
  request.tools.clear();
  request.tools.push_back(BashTool());
  // The client reports every outcome asynchronously, so |request_| is set before it runs.
  request_ = client_->CreateCompletion(
      std::move(request), base::BindOnce(&DefaultAgent::OnResponse, StepWeakPtr()));
}

void DefaultAgent::OnResponse(openai::CompletionResult result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  request_.reset();
  if (interrupted_) {
    Flow flow;
    flow.kind = Flow::Kind::kInterrupted;
    std::move(pending_query_).Run(base::unexpected(std::move(flow)));
    return;
  }
  const openai::Choice* choice = result.completion ? result.completion->FirstChoice() : nullptr;
  if (!result.ok() || !choice) {
    openai::ChatError error = result.error.value_or(openai::ChatError{
        .category = openai::ErrorCategory::kJsonParse, .message = "response has no choices"});
    if (IsRetryable(error) && attempt_ < config_.model_attempts) {
      const base::TimeDelta backoff = base::Seconds(1 << std::min(attempt_ - 1, 20));
      retry_timer_.Start(
          FROM_HERE, std::clamp(backoff, config_.retry_min_delay, config_.retry_max_delay),
          base::BindOnce(&DefaultAgent::SendQuery, base::Unretained(this)));
      return;
    }
    // Upstream records the exception in an exit message and re-raises.
    const std::string text = DecodeOutput(
        std::string(openai::ErrorCategoryToString(error.category)) + ": " + error.message);
    base::DictValue message = ExitMessage("ModelError", "", text);
    message.FindDict("extra")->Set("exception_str", text);
    Flow flow;
    flow.messages = ListOf(std::move(message));
    std::move(pending_query_).Run(base::unexpected(std::move(flow)));
    return;
  }

  const openai::ChatCompletion& completion = *result.completion;
  double cost = 0;
  if (completion.usage) {
    if (completion.usage->cost) {
      cost = std::max(0.0, *completion.usage->cost);
      cost_reported_ = true;
    }
    prompt_tokens_ += completion.usage->prompt_tokens.value_or(0);
    completion_tokens_ += completion.usage->completion_tokens.value_or(0);
  }
  auto actions = ParseToolcallActions(choice->message.tool_calls);
  if (!actions.has_value()) {
    // As upstream: the unusable assistant message is not added to the history.
    Flow flow;
    flow.kind = Flow::Kind::kFormatError;
    flow.cost = cost;
    base::DictValue message = Message(
        "user", FormatErrorMessage(actions.error(), !choice->message.tool_calls.empty(),
                                   choice->finish_reason_raw));
    message.Set("extra", base::DictValue()
                             .Set("interrupt_type", "FormatError")
                             .Set("cost", cost)
                             .Set("response", ResponseToDict(completion)));
    flow.messages = ListOf(std::move(message));
    std::move(pending_query_).Run(base::unexpected(std::move(flow)));
    return;
  }

  cost_ += cost;
  base::DictValue response = ResponseToDict(completion);
  base::DictValue message =
      response.FindList("choices")->front().GetDict().FindDict("message")->Clone();
  base::ListValue action_list;
  for (const Action& a : *actions)
    action_list.Append(base::DictValue().Set("command", a.command).Set("tool_call_id", *a.tool_call_id));
  message.Set("extra", base::DictValue()
                           .Set("actions", std::move(action_list))
                           .Set("response", std::move(response))
                           .Set("cost", cost)
                           .Set("timestamp", Now()));
  AddMessage(message.Clone());
  std::move(pending_query_).Run(std::move(message));
}

std::vector<Action> DefaultAgent::ActionsOf(const base::DictValue& message) {
  std::vector<Action> actions;
  const base::DictValue* extra = message.FindDict("extra");
  const base::ListValue* list = extra ? extra->FindList("actions") : nullptr;
  if (!list) return actions;
  for (const base::Value& v : *list) {
    Action action;
    if (const std::string* command = v.GetDict().FindString("command")) action.command = *command;
    if (const std::string* id = v.GetDict().FindString("tool_call_id")) action.tool_call_id = *id;
    actions.push_back(std::move(action));
  }
  return actions;
}

void DefaultAgent::ExecuteActions(base::DictValue message, StepCallback done) {
  std::vector<Action> actions = ActionsOf(message);
  RunActions(std::move(actions),
             base::BindOnce(
                 [](base::WeakPtr<DefaultAgent> self, base::DictValue message, StepCallback done,
                    std::vector<CommandOutput> outputs, std::optional<Flow> flow) {
                   if (!self) return;
                   // As upstream's DefaultAgent: a submission ends the step before any
                   // observation of this turn is added.
                   if (!flow) self->AddObservations(message, outputs);
                   std::move(done).Run(std::move(flow));
                 },
                 StepWeakPtr(), std::move(message), std::move(done)));
}

void DefaultAgent::RunActions(std::vector<Action> actions, OutputsCallback done) {
  actions_ = std::move(actions);
  outputs_.clear();
  pending_outputs_ = std::move(done);
  RunNextAction();
}

void DefaultAgent::RunNextAction() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (outputs_.size() == actions_.size()) {
    std::move(pending_outputs_).Run(std::move(outputs_), std::nullopt);
    return;
  }
  running_command_ = CommandFor(command_, actions_[outputs_.size()].command);
  command_handle_ = environment_->Execute(
      running_command_, environment::OutputCallback(),
      base::BindOnce(&DefaultAgent::OnCommandDone, StepWeakPtr()));
}

void DefaultAgent::OnCommandDone(environment::CommandResult result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  command_handle_.reset();
  if (interrupted_) {
    // Unlike upstream, do not report this command as "not executed": it may have had
    // effects, and the model must not blindly repeat it.
    CommandOutput partial =
        ToCommandOutput(result, actions_[outputs_.size()].command, running_command_);
    partial.returncode = -1;
    partial.exception_info = "The command was interrupted by the user; it may have partially run.";
    partial.exception_type = "Interrupted";
    outputs_.push_back(std::move(partial));
    Flow flow;
    flow.kind = Flow::Kind::kInterrupted;
    std::move(pending_outputs_).Run(std::move(outputs_), std::move(flow));
    return;
  }
  CommandOutput output =
      ToCommandOutput(result, actions_[outputs_.size()].command, running_command_);
  if (std::optional<std::string> submission = SubmissionFrom(output)) {
    Flow flow;
    flow.kind = Flow::Kind::kSubmitted;
    flow.messages = ListOf(ExitMessage("Submitted", *submission, *submission));
    std::move(pending_outputs_).Run(std::move(outputs_), std::move(flow));
    return;
  }
  outputs_.push_back(std::move(output));
  RunNextAction();
}

void DefaultAgent::AddObservations(const base::DictValue& message,
                                   const std::vector<CommandOutput>& outputs) {
  const std::vector<Action> actions = ActionsOf(message);
  base::ListValue observations;
  for (size_t i = 0; i < actions.size(); ++i) {
    CommandOutput not_executed;
    not_executed.exception_info = "action was not executed";
    const CommandOutput& o = i < outputs.size() ? outputs[i] : not_executed;
    base::DictValue extra = base::DictValue()
                                .Set("raw_output", o.output)
                                .Set("returncode", o.returncode)
                                .Set("timestamp", Now())
                                .Set("exception_info", o.exception_info);
    if (!o.exception_type.empty()) extra.Set("exception_type", o.exception_type);
    base::DictValue observation = base::DictValue()
                                      .Set("content", FormatObservation(o))
                                      .Set("extra", std::move(extra));
    if (actions[i].tool_call_id) {
      observation.Set("tool_call_id", *actions[i].tool_call_id);
      observation.Set("role", "tool");
    } else {
      observation.Set("role", "user");  // a command the user issued
    }
    observations.Append(std::move(observation));
  }
  AddMessages(std::move(observations));
}

void DefaultAgent::AddMessage(base::DictValue message) {
  AddMessages(ListOf(std::move(message)));
}

void DefaultAgent::AddMessages(base::ListValue messages) {
  for (base::Value& m : messages) messages_.Append(std::move(m));
}

std::string DefaultAgent::AgentType() const {
  return "miniswe.agent.DefaultAgent";
}

base::DictValue DefaultAgent::Info() const {
  std::string exit_status, submission;
  if (!messages_.empty()) {
    if (const base::DictValue* extra = messages_.back().GetDict().FindDict("extra")) {
      if (const std::string* s = extra->FindString("exit_status")) exit_status = *s;
      if (const std::string* s = extra->FindString("submission")) submission = *s;
    }
  }
  base::DictValue agent = base::DictValue()
                              .Set("system_template", config_.system_template)
                              .Set("instance_template", config_.instance_template)
                              .Set("step_limit", config_.step_limit)
                              .Set("cost_limit", config_.cost_limit)
                              .Set("wall_time_limit_seconds", config_.wall_time_limit_seconds)
                              .Set("max_consecutive_format_errors", config_.max_consecutive_format_errors)
                              .Set("output_path", config_.output_path.value());
  base::DictValue environment_vars;
  for (const auto& [k, v] : command_.environment) environment_vars.Set(k, v);
  base::DictValue environment =
      base::DictValue()
          .Set("cwd", command_.working_directory ? command_.working_directory->value() : "")
          .Set("env", std::move(environment_vars))
          .Set("timeout", command_.timeout ? command_.timeout->InSecondsF() : 0.0);
  base::DictValue stats = base::DictValue()
                              .Set("instance_cost", cost_)
                              .Set("api_calls", n_calls_)
                              .Set("cost_reported", cost_reported_)
                              .Set("prompt_tokens", static_cast<double>(prompt_tokens_))
                              .Set("completion_tokens", static_cast<double>(completion_tokens_));
  base::DictValue config = base::DictValue()
                               .Set("agent", std::move(agent))
                               .Set("agent_type", AgentType())
                               .Set("model", base::DictValue().Set("model_name", model_.model))
                               .Set("model_type", "miniswe.openai.ChatCompletionClient")
                               .Set("environment", std::move(environment))
                               .Set("environment_type", "miniswe.environment.LocalEnvironment");
  return base::DictValue()
      .Set("model_stats", std::move(stats))
      .Set("config", std::move(config))
      .Set("mini_version", kVersion)
      .Set("exit_status", exit_status)
      .Set("submission", submission);
}

base::DictValue DefaultAgent::Serialize() const {
  return base::DictValue()
      .Set("info", Info())
      .Set("messages", messages_.Clone())
      .Set("trajectory_format", kTrajectoryFormat);
}

bool DefaultAgent::Save() {
  if (config_.output_path.empty()) return true;
  save_error_.clear();
  while (message_json_.size() < messages_.size()) {
    std::optional<std::string> message = PrettyJson(messages_[message_json_.size()], "      ");
    if (!message) break;
    message_json_.push_back(std::move(*message));
  }
  std::optional<std::string> info = PrettyJson(Info(), "   ");
  bool saved = info && message_json_.size() == messages_.size();
  if (saved) {
    std::string json = "{\n   \"info\": " + *info + ",\n   \"messages\": [";
    for (size_t i = 0; i < message_json_.size(); ++i) {
      json += i == 0 ? "\n      " : ",\n      ";
      json += message_json_[i];
    }
    json += std::string("\n   ],\n   \"trajectory_format\": \"") + kTrajectoryFormat + "\"\n}\n";
    saved = WriteTrajectory(config_.output_path, json);
  }
  if (!saved) {
    save_error_ = "could not write " + config_.output_path.value();
    return false;
  }
  return true;
}

}  // namespace miniswe::agent
