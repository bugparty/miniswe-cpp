// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/mini/default_agent.h"

#include <sys/utsname.h>

#include <algorithm>
#include <utility>

#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "miniswe/async/await.h"
#include "miniswe/harness/common/chat_history.h"
#include "miniswe/harness/common/shell_command.h"

namespace miniswe::mini {
namespace {

constexpr char kVersion[] = "miniswe-cpp (port of mini-swe-agent 2.4.6)";
constexpr char kTrajectoryFormat[] = "mini-swe-agent-1.1";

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

Flow InterruptedFlow() {
  Flow flow;
  flow.kind = Flow::Kind::kInterrupted;
  return flow;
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
  ResetRun();
  if (running_) {
    std::move(on_done_).Run(
        base::DictValue().Set("exit_status", "Cancelled").Set("submission", ""));
  }
}

void DefaultAgent::ResetRun() {
  run_.Reset();
  operation_.reset();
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
  template_vars_ = {{"task", harness::DecodeOutput(task)},
                    {"system", u.sysname},   {"release", u.release},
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
  run_ = RunLoop();
  run_.Start(base::BindOnce(&DefaultAgent::Finish, weak_factory_.GetWeakPtr()));
}

async::Task<void> DefaultAgent::RunLoop() {
  do {
    operation_.emplace();
  } while (!RecordStep(co_await Step()));
  operation_.reset();
}

async::Task<std::optional<Flow>> DefaultAgent::Step() {
  base::expected<base::DictValue, Flow> message = co_await Query();
  if (!message.has_value()) co_return std::move(message.error());
  co_return co_await ExecuteActions(std::move(*message));
}

bool DefaultAgent::RecordStep(std::optional<Flow> flow) {
  if (!flow) {
    n_consecutive_format_errors_ = 0;
  } else if (flow->kind == Flow::Kind::kFormatError) {
    cost_ += flow->cost;
    ++n_consecutive_format_errors_;
    if (config_.max_consecutive_format_errors > 0 &&
        n_consecutive_format_errors_ >= config_.max_consecutive_format_errors)
      flow->messages.Append(ExitMessage("RepeatedFormatError", "", "RepeatedFormatError"));
    AddMessages(std::move(flow->messages));
  } else if (flow->kind == Flow::Kind::kCancelled) {
    AddMessage(ExitMessage("Cancelled", "", "Cancelled"));
  } else {
    AddMessages(std::move(flow->messages));
  }
  Save();
  const std::string* role =
      messages_.empty() ? nullptr : messages_.back().GetDict().FindString("role");
  return role && *role == "exit";
}

void DefaultAgent::Finish() {
  if (!running_) return;
  running_ = false;
  base::DictValue extra;
  if (!messages_.empty()) {
    if (const base::DictValue* e = messages_.back().GetDict().FindDict("extra")) extra = e->Clone();
  }
  if (on_done_) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(std::move(on_done_), std::move(extra)));
  }
}

void DefaultAgent::Cancel() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!running_) return;
  ResetRun();
  AddMessage(ExitMessage("Cancelled", "", "Cancelled"));
  Save();
  Finish();
}

void DefaultAgent::Interrupt() {
  Cancel();
}

std::optional<Flow> DefaultAgent::ReachedLimit() const {
  if ((config_.step_limit > 0 && n_calls_ >= config_.step_limit) ||
      (config_.cost_limit > 0 && cost_ >= config_.cost_limit)) {
    return ExitFlow("LimitsExceeded");
  }
  if (config_.wall_time_limit_seconds > 0 &&
      (base::TimeTicks::Now() - start_time_).InSeconds() >= config_.wall_time_limit_seconds) {
    return ExitFlow("TimeExceeded");
  }
  return std::nullopt;
}

openai::ChatCompletionRequest DefaultAgent::BuildRequest() const {
  openai::ChatCompletionRequest request = model_.Clone();
  request.messages.clear();
  for (const base::Value& m : messages_)
    request.messages.push_back(harness::ToChatMessage(m.GetDict()));
  request.tools.clear();
  request.tools.push_back(BashTool());
  return request;
}

base::TimeDelta DefaultAgent::Backoff(int attempt) const {
  const base::TimeDelta backoff = base::Seconds(1 << std::min(attempt - 1, 20));
  return std::clamp(backoff, config_.retry_min_delay, config_.retry_max_delay);
}

async::Task<base::expected<base::DictValue, Flow>> DefaultAgent::Query() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (std::optional<Flow> limit = ReachedLimit()) co_return base::unexpected(std::move(*limit));
  ++n_calls_;
  for (int attempt = 1;; ++attempt) {
    openai::CompletionResult result = co_await async::AwaitResult<openai::CompletionResult>(
        [this](openai::CompletionCallback done) {
          return client_->CreateCompletion(BuildRequest(), std::move(done));
        },
        &*operation_);
    if (operation_->stopped()) co_return base::unexpected(InterruptedFlow());
    if (result.ok() && result.completion && result.completion->FirstChoice())
      co_return UseReply(std::move(result));
    openai::ChatError error = result.error.value_or(openai::ChatError{
        .category = openai::ErrorCategory::kJsonParse, .message = "response has no choices"});
    if (harness::IsRetryable(error) && attempt < config_.model_attempts) {
      if (!co_await async::Sleep(Backoff(attempt), &*operation_))
        co_return base::unexpected(InterruptedFlow());
      continue;
    }
    // Upstream records the exception in an exit message and re-raises.
    const std::string text = harness::DecodeOutput(
        std::string(openai::ErrorCategoryToString(error.category)) + ": " + error.message);
    base::DictValue message = ExitMessage("ModelError", "", text);
    message.FindDict("extra")->Set("exception_str", text);
    Flow flow;
    flow.messages = ListOf(std::move(message));
    co_return base::unexpected(std::move(flow));
  }
}

base::expected<base::DictValue, Flow> DefaultAgent::UseReply(openai::CompletionResult result) {
  const openai::Choice* choice = result.completion->FirstChoice();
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
                             .Set("response", harness::ResponseToDict(completion)));
    flow.messages = ListOf(std::move(message));
    return base::unexpected(std::move(flow));
  }

  cost_ += cost;
  base::DictValue response = harness::ResponseToDict(completion);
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
  return message;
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

async::Task<std::optional<Flow>> DefaultAgent::ExecuteActions(base::DictValue message) {
  std::pair<std::vector<CommandOutput>, std::optional<Flow>> ran =
      co_await RunActions(ActionsOf(message));
  // As upstream's DefaultAgent: a submission ends the step before any observation of
  // this turn is added.
  if (!ran.second) AddObservations(message, ran.first);
  co_return std::move(ran.second);
}

async::Task<std::pair<std::vector<CommandOutput>, std::optional<Flow>>> DefaultAgent::RunActions(
    std::vector<Action> actions) {
  std::vector<CommandOutput> outputs;
  for (const Action& action : actions) {
    environment::CommandRequest request = harness::CommandFor(command_, action.command);
    environment::CommandResult result = co_await async::AwaitResult<environment::CommandResult>(
        [this, request](environment::ExecutionCallback done) {
          return environment_->Execute(request, environment::OutputCallback(), std::move(done));
        },
        &*operation_);
    if (operation_->stopped()) {
      // Unlike upstream, do not report this command as "not executed": it may have had
      // effects, and the model must not blindly repeat it.
      CommandOutput partial = ToCommandOutput(result, action.command, request);
      partial.returncode = -1;
      partial.exception_info = "The command was interrupted by the user; it may have partially run.";
      partial.exception_type = "Interrupted";
      outputs.push_back(std::move(partial));
      co_return std::pair{std::move(outputs), InterruptedFlow()};
    }
    CommandOutput output = ToCommandOutput(result, action.command, request);
    if (std::optional<std::string> submission = SubmissionFrom(output)) {
      Flow flow;
      flow.kind = Flow::Kind::kSubmitted;
      flow.messages = ListOf(ExitMessage("Submitted", *submission, *submission));
      co_return std::pair{std::move(outputs), std::move(flow)};
    }
    outputs.push_back(std::move(output));
  }
  co_return std::pair{std::move(outputs), std::nullopt};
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
  const bool saved =
      harness::SaveTrajectory(config_.output_path, Info(), messages_, kTrajectoryFormat,
                              message_json_);
  if (!saved) {
    save_error_ = "could not write " + config_.output_path.value();
    return false;
  }
  return true;
}

}  // namespace miniswe::mini
