// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The coroutine loop of `pi::Agent`.

#include "miniswe/harness/pi/agent.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/json/json_writer.h"
#include "base/strings/string_util.h"
#include "base/task/single_thread_task_runner.h"
#include "miniswe/async/await.h"
#include "miniswe/harness/common/chat_history.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::pi {
namespace {

constexpr char kAborted[] = "Operation aborted";
constexpr char kTrajectoryFormat[] = "miniswe-pi-1";
constexpr char kVersion[] = "miniswe-cpp (port of pi 1.8.0)";
constexpr int kDefaultOutputLimit = 16384;  // pi's default when the model says nothing
constexpr char kRecoveryFailed[] =
    "Context overflow recovery failed after one compact-and-retry attempt. Try reducing "
    "context or switching to a larger-context model.";

double Now() { return base::Time::Now().InSecondsFSinceUnixEpoch(); }

base::DictValue UserMessage(const std::string& text) {
  return base::DictValue().Set("role", "user").Set("content", ToValidUtf8(text));
}

/// A reply that did not arrive whole. It is recorded but never sent back.
base::DictValue PartialReply(const openai::CompletionResult& result, const std::string& error) {
  std::string content;
  if (result.completion) {
    if (const openai::Choice* choice = result.completion->FirstChoice())
      content = choice->message.Text();
  }
  return base::DictValue()
      .Set("role", "assistant")
      .Set("content", ToValidUtf8(content))
      .Set("extra", base::DictValue()
                        .Set("partial", true)
                        .Set("error", ToValidUtf8(error))
                        .Set("timestamp", Now()));
}

base::DictValue CompactionConfig(const CompactionSettings& settings) {
  return base::DictValue()
      .Set("enabled", settings.enabled)
      .Set("context_window", static_cast<double>(settings.context_window))
      .Set("reserve", static_cast<double>(settings.reserve))
      .Set("keep_recent", static_cast<double>(settings.keep_recent));
}

std::string ErrorText(const openai::ChatError& error) {
  return ToValidUtf8(std::string(openai::ErrorCategoryToString(error.category)) + ": " +
                     error.message);
}

RunResult Aborted() {
  return {RunResult::Status::kAborted, ""};
}

}  // namespace

const char* StatusName(RunResult::Status status) {
  switch (status) {
    case RunResult::Status::kStopped: return "Stopped";
    case RunResult::Status::kAborted: return "Aborted";
    case RunResult::Status::kModelError: return "ModelError";
    case RunResult::Status::kLimitsExceeded: return "LimitsExceeded";
    case RunResult::Status::kTimeExceeded: return "TimeExceeded";
  }
  return "?";
}

Agent::Agent(openai::ChatCompletionClient* client,
             openai::ChatCompletionRequest model,
             std::vector<std::unique_ptr<Tool>> tools,
             AgentConfig config,
             ApproveCallback approve,
             EventCallback events)
    : client_(client),
      model_(std::move(model)),
      tools_(std::move(tools)),
      config_(std::move(config)),
      reasoning_effort_(model_.reasoning_effort),
      approve_(std::move(approve)),
      events_(std::move(events)) {}

Agent::~Agent() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  ResetRun();
  if (!running_) return;
  if (manual_done_) std::move(manual_done_).Run();
  else std::move(done_).Run({RunResult::Status::kAborted, ""});
}

void Agent::ResetRun() {
  approval_factory_.InvalidateWeakPtrs();
  run_factory_.InvalidateWeakPtrs();
  run_.Reset();
  stop_.reset();
}

void Agent::Prompt(std::string text, DoneCallback done) {
  Start(std::move(done), std::move(text));
}

void Agent::Continue(DoneCallback done) {
  Start(std::move(done), std::nullopt);
}

void Agent::Start(DoneCallback done, std::optional<std::string> prompt) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!running_);
  running_ = true;
  stop_.emplace();
  done_ = std::move(done);
  run_ = RunLoop(std::move(prompt));
  run_.Start(base::DoNothing());
}

void Agent::Steer(std::string text) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  steering_.push_back(std::move(text));
}

void Agent::FollowUp(std::string text) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  follow_up_.push_back(std::move(text));
}

std::vector<std::string> Agent::TakeQueued() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  std::vector<std::string> taken(std::make_move_iterator(steering_.begin()),
                                 std::make_move_iterator(steering_.end()));
  taken.insert(taken.end(), std::make_move_iterator(follow_up_.begin()),
               std::make_move_iterator(follow_up_.end()));
  steering_.clear();
  follow_up_.clear();
  return taken;
}

int64_t Agent::ContextTokens() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return EstimateContext(messages_, ToolTokens());
}

void Agent::SetHistory(base::ListValue history) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!running_);
  DCHECK(history.empty() || *history[0].GetDict().FindString("role") == "system");
  messages_ = std::move(history);
  if (!messages_.empty())
    messages_[0].GetDict().Set("content", ToValidUtf8(config_.system_prompt));
  message_json_.clear();  // the trajectory's cache is of the old messages
  steering_.clear();
  follow_up_.clear();
  overflow_recovered_ = false;
}

void Agent::SetLimits(int step_limit, double cost_limit) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  config_.step_limit = step_limit;
  config_.cost_limit = cost_limit;
}

void Agent::Abort() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!running_ || !stop_ || stop_->stopped()) return;
  // Nothing is reported from here: Abort() may be called from an event.
  // The session still holds the approval reply: cancel it before the wait ends, or a
  // read or write check that finishes later would ask.
  approval_factory_.InvalidateWeakPtrs();
  stop_->Stop();
}

async::Task<void> Agent::RunLoop(std::optional<std::string> prompt) {
  Emit(Event::Type::kAgentStart);
  if (messages_.empty()) {
    AddMessage(base::DictValue()
                   .Set("role", "system")
                   .Set("content", ToValidUtf8(config_.system_prompt)));
  }
  for (;;) {
    std::optional<RunResult> end = co_await Turn(std::move(prompt));
    prompt.reset();
    if (end) {
      Finish(std::move(*end));
      co_return;
    }
  }
}

async::Task<std::optional<RunResult>> Agent::Turn(std::optional<std::string> prompt) {
  // Before the turn starts and before the message is added: whatever the compaction
  // does, the message is still sent.
  if (!Stopped() && config_.compaction.enabled && !ReachedLimit(true) &&
      EstimateContext(messages_, ToolTokens()) >
          config_.compaction.context_window - config_.compaction.reserve) {
    if (std::optional<CompactionPlan> plan =
            PlanCompaction(messages_, config_.compaction.keep_recent, ToolTokens())) {
      // Whether it worked or not, the turn goes on.
      [[maybe_unused]] base::expected<void, std::string> compacted =
          co_await CompactHistory(CompactionKind::kThreshold, "", std::move(*plan));
    }
  }

  Emit(Event::Type::kTurnStart);
  if (prompt) AddUser(*prompt);
  if (!Stopped()) {
    // Follow-ups wait until the agent has nothing else to do: a reply was the last thing.
    // A compaction is not something the agent said.
    const std::string* last = nullptr;
    for (size_t i = messages_.size(); i > 0 && !last; --i) {
      const std::string* role = messages_[i - 1].GetDict().FindString("role");
      if (!role || *role != "compaction") last = role;
    }
    std::deque<std::string>* queue = !steering_.empty()             ? &steering_
                                     : last && *last == "assistant" ? &follow_up_
                                                                    : nullptr;
    if (queue && !queue->empty()) {
      std::string text = std::move(queue->front());
      queue->pop_front();
      AddUser(text);
    }
  }
  if (Stopped()) {
    Emit(Event::Type::kTurnEnd);
    co_return Aborted();
  }
  if (const auto limit = ReachedLimit(true)) {
    Emit(Event::Type::kTurnEnd);
    co_return RunResult{*limit, ""};
  }
  co_return co_await Ask(true);
}

std::optional<RunResult::Status> Agent::ReachedLimit(bool with_steps) const {
  if ((with_steps && config_.step_limit > 0 && n_calls_ >= config_.step_limit) ||
      (config_.cost_limit > 0 && cost_ >= config_.cost_limit))
    return RunResult::Status::kLimitsExceeded;
  if (config_.wall_time_limit.is_positive() &&
      base::TimeTicks::Now() - start_time_ >= config_.wall_time_limit)
    return RunResult::Status::kTimeExceeded;
  return std::nullopt;
}

openai::ChatCompletionRequest Agent::ModelRequest() const {
  openai::ChatCompletionRequest request = model_.Clone();
  request.reasoning_effort = reasoning_effort_;
  request.messages = MessagesToSend(messages_);
  request.tools.clear();
  for (const auto& tool : tools_) request.tools.push_back(tool->definition().Clone());
  request.stream_include_usage = true;
  return request;
}

async::Task<openai::CompletionResult> Agent::Stream(openai::ChatCompletionRequest request,
                                                    bool deltas) {
  reply_started_ = false;
  co_return co_await async::AwaitResult<openai::CompletionResult>(
      [this, request = std::move(request), deltas](openai::CompletionCallback done) mutable {
        openai::DeltaCallback on_delta;
        if (deltas) on_delta = base::BindRepeating(&Agent::OnDelta, run_factory_.GetWeakPtr());
        return client_->StreamCompletion(std::move(request), std::move(on_delta),
                                         std::move(done));
      },
      Stop());
}

void Agent::OnDelta(openai::ChatCompletionDelta delta) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (Stopped()) return;
  Event event;
  if (!reply_started_) {
    reply_started_ = true;
    const base::DictValue message = base::DictValue().Set("role", "assistant");
    event.type = Event::Type::kMessageStart;
    event.message = &message;
    Emit(event);
    event.message = nullptr;
  }
  event.type = Event::Type::kMessageUpdate;
  event.delta = &delta;
  Emit(event);
}

async::Task<std::optional<RunResult>> Agent::Ask(bool count_step) {
  if (count_step) ++n_calls_;
  int retries = 0;
  for (;;) {
    openai::CompletionResult result = co_await Stream(ModelRequest(), true);
    const openai::Choice* choice = result.completion ? result.completion->FirstChoice() : nullptr;
    if (Stopped()) {
      // A whole reply is still recorded, as OnResponse() did; a cancel keeps only what
      // the deltas had already shown.
      if (result.ok() && choice) co_return co_await UseReply(std::move(result));
      if (reply_started_) AddMessage(PartialReply(result, kAborted), true);
      Emit(Event::Type::kTurnEnd);
      co_return Aborted();
    }
    if (!result.ok() || !choice) {
      openai::ChatError error = result.error.value_or(openai::ChatError{
          .category = openai::ErrorCategory::kJsonParse, .message = "response has no choices"});
      std::optional<RunResult> end =
          co_await OnAskFailure(std::move(error), std::move(result), &retries);
      if (end) co_return end;
      continue;
    }
    co_return co_await UseReply(std::move(result));
  }
}

async::Task<std::optional<RunResult>> Agent::OnAskFailure(openai::ChatError error,
                                                          openai::CompletionResult result,
                                                          int* retries) {
  const std::string text = ErrorText(error);
  // Before the retry decision: an overflow reported inside a stream that came with status
  // 200 looks like a failure of the connection, and asking again would only repeat it.
  if (!Stopped() && IsContextOverflow(error)) {
    co_return co_await RecoverOverflow(std::move(result), text);
  }
  const bool retry =
      !Stopped() && harness::IsRetryable(error) && *retries < config_.max_retries;
  // What was shown to the user is kept in the history, and so is the final failure.
  if (reply_started_ || (!retry && !Stopped()))
    AddMessage(PartialReply(result, Stopped() ? kAborted : text), reply_started_);
  if (Stopped()) {
    Emit(Event::Type::kTurnEnd);
    co_return Aborted();
  }
  if (!retry) {
    Emit(Event::Type::kTurnEnd);
    co_return RunResult{RunResult::Status::kModelError, text};
  }
  if (!co_await WaitRetry(error, text, retries)) {
    Emit(Event::Type::kTurnEnd);
    co_return Aborted();
  }
  co_return std::nullopt;
}

async::Task<bool> Agent::WaitRetry(const openai::ChatError& error, const std::string& text,
                                   int* retries) {
  const base::TimeDelta delay = std::min(
      error.retry_after.value_or(config_.retry_base_delay * (1 << std::min(*retries, 20))),
      config_.max_retry_delay);
  ++*retries;
  Event event;
  event.type = Event::Type::kRetry;
  event.text = text;
  event.attempt = *retries;
  event.delay = delay;
  Emit(event);  // may call Abort()
  co_return co_await async::Sleep(delay, Stop());
}

async::Task<std::optional<RunResult>> Agent::RecoverOverflow(
    openai::CompletionResult result, std::string text) {
  const bool may_recover =
      config_.compaction.enabled && !overflow_recovered_ && !ReachedLimit(false);
  AddMessage(PartialReply(result, text), reply_started_);
  if (may_recover) {
    if (std::optional<CompactionPlan> plan = PlanCompaction(
            messages_, config_.compaction.keep_recent, ToolTokens(), true)) {
      overflow_recovered_ = true;
      base::expected<void, std::string> compacted =
          co_await CompactHistory(CompactionKind::kOverflow, "", std::move(*plan));
      if (Stopped()) {
        Emit(Event::Type::kTurnEnd);
        co_return Aborted();
      }
      if (!compacted.has_value()) {
        Emit(Event::Type::kTurnEnd);
        co_return RunResult{RunResult::Status::kModelError,
                            "Context overflow recovery failed: " + compacted.error()};
      }
      if (const auto limit = ReachedLimit(false)) {
        Emit(Event::Type::kTurnEnd);
        co_return RunResult{*limit, ""};
      }
      // The same turn, asked again; not a step.
      co_return co_await Ask(false);
    }
  }
  Emit(Event::Type::kTurnEnd);
  co_return RunResult{RunResult::Status::kModelError,
                      overflow_recovered_ ? std::string(kRecoveryFailed) + "\n" + text : text};
}

async::Task<std::optional<RunResult>> Agent::UseReply(openai::CompletionResult result) {
  const openai::Choice* choice = result.completion->FirstChoice();
  const openai::ChatCompletion& completion = *result.completion;
  const double cost = AddUsage(completion.usage);

  base::DictValue response = harness::ResponseToDict(completion);
  base::DictValue message =
      response.FindList("choices")->front().GetDict().FindDict("message")->Clone();
  std::vector<Call> calls;
  if (base::ListValue* tool_calls = message.FindList("tool_calls")) {
    for (base::Value& value : *tool_calls) {
      // A call without an id or a name could not be sent back with its result.
      base::DictValue& call = value.GetDict();
      std::string* id = call.FindString("id");
      if (id->empty()) *id = "call_miniswe_" + std::to_string(++next_call_id_);
      base::DictValue* function = call.FindDict("function");
      std::string* name = function->FindString("name");
      if (name->empty()) *name = "unknown";
      calls.push_back({*id, *name, *function->FindString("arguments")});
    }
  }
  const std::string* content = message.FindString("content");
  if (!content && calls.empty()) message.Set("content", "");
  message.Set("extra", base::DictValue()
                           .Set("response", std::move(response))
                           .Set("cost", cost)
                           .Set("timestamp", Now()));
  const bool length = choice->finish_reason == openai::FinishReason::kLength;
  // A reply cut short below its limit may mean that the context left no room: summarize
  // and ask once more. The reply is kept as a failed one.
  if (length && calls.empty() && !Stopped() && config_.compaction.enabled &&
      !overflow_recovered_ && !ReachedLimit(false) &&
      completion.usage.value_or(openai::Usage()).completion_tokens.value_or(0) < OutputLimit()) {
    if (std::optional<CompactionPlan> plan = PlanCompaction(
            messages_, config_.compaction.keep_recent, ToolTokens(), true)) {
      base::DictValue* extra = message.FindDict("extra");
      extra->Set("partial", true);
      extra->Set("error", "the reply was cut short at its output limit");
      AddMessage(std::move(message), reply_started_);
      overflow_recovered_ = true;
      base::expected<void, std::string> compacted =
          co_await CompactHistory(CompactionKind::kOverflow, "", std::move(*plan));
      if (Stopped()) {
        Emit(Event::Type::kTurnEnd);
        co_return Aborted();
      }
      if (!compacted.has_value()) {
        Emit(Event::Type::kTurnEnd);
        co_return RunResult{RunResult::Status::kModelError,
                            "Context overflow recovery failed: " + compacted.error()};
      }
      if (const auto limit = ReachedLimit(false)) {
        Emit(Event::Type::kTurnEnd);
        co_return RunResult{*limit, ""};
      }
      co_return co_await Ask(false);
    }
  }
  if (!length) overflow_recovered_ = false;
  AddMessage(std::move(message), reply_started_);

  if (calls.empty()) co_return EndTurn(false);
  co_return co_await RunCalls(std::move(calls), length);
}

async::Task<std::optional<RunResult>> Agent::RunCalls(std::vector<Call> calls, bool truncated) {
  if (truncated) {
    // The arguments may parse and still be cut off, so none of the calls runs.
    for (Call& call : calls) {
      Event event;
      event.type = Event::Type::kToolExecutionStart;
      event.tool_call_id = call.id;
      event.tool_name = call.name;
      event.arguments = call.arguments;
      Emit(event);
      FinishCall(&call, ErrorResult("Tool call \"" + call.name +
                                    "\" was not executed: the response hit the output token limit, "
                                    "so its arguments may be truncated. Re-issue the tool call with "
                                    "complete arguments."));
    }
    AddToolResults(calls);
    co_return EndTurn(true);
  }

  ToolRun run;
  run.calls = std::move(calls);
  co_await PrepareCalls(&run);
  if (!run.ready.empty()) {
    const size_t workers =
        std::min(std::max(config_.max_parallel_tools, size_t{1}), run.ready.size());
    std::vector<async::Task<void>> tasks;
    tasks.reserve(workers);
    for (size_t i = 0; i < workers; ++i) tasks.push_back(RunOneTool(&run));
    co_await async::AwaitAll(std::move(tasks));
  }
  AddToolResults(run.calls);
  co_return EndTurn(true);
}

async::Task<void> Agent::PrepareCalls(ToolRun* run) {
  for (size_t i = 0; i < run->calls.size(); ++i) {
    Call& call = run->calls[i];
    Event event;
    event.type = Event::Type::kToolExecutionStart;
    event.tool_call_id = call.id;
    event.tool_name = call.name;
    event.arguments = call.arguments;
    Emit(event);  // may call Abort()
    if (Stopped()) {
      FinishCall(&call, ErrorResult(kAborted));
      continue;
    }
    for (const auto& tool : tools_) {
      if (tool->name() == call.name) call.tool = tool.get();
    }
    if (!call.tool) {
      FinishCall(&call, ErrorResult("Tool " + call.name + " not found"));
      continue;
    }
    auto checked = CheckArguments(*call.tool, call.arguments);
    if (!checked.has_value()) {
      FinishCall(&call, ErrorResult(checked.error()));
      continue;
    }
    call.checked = std::move(*checked);
    if (!approve_) {
      FinishCall(&call, ErrorResult("Tool execution was blocked"));
      continue;
    }
    Tool* tool = call.tool;
    base::DictValue arguments = call.checked.Clone();
    std::optional<Approval> approval = co_await async::AwaitAnswer<Approval>(
        [this, tool, arguments = std::move(arguments)](
            base::OnceCallback<void(Approval)> reply) mutable {
          approve_.Run(*tool, arguments,
                       base::BindOnce(&Agent::OnApprovalReply, approval_factory_.GetWeakPtr(),
                                      std::move(reply)));
        },
        Stop());
    if (!approval) {
      FinishCall(&run->calls[i], ErrorResult(kAborted));
      continue;
    }
    if (approval->allowed) {
      run->ready.push_back(i);
    } else {
      FinishCall(&run->calls[i],
                 ErrorResult(approval->reason.empty() ? "Tool execution was blocked"
                                                      : approval->reason));
    }
  }
}

async::Task<void> Agent::RunOneTool(ToolRun* run) {
  while (!run->ready.empty()) {
    const size_t i = run->ready.front();
    run->ready.pop_front();
    if (Stopped()) {
      FinishCall(&run->calls[i], ErrorResult(kAborted));
      continue;
    }
    Tool* tool = run->calls[i].tool;
    base::DictValue arguments = run->calls[i].checked.Clone();
    std::string id = run->calls[i].id;
    std::string name = run->calls[i].name;
    ToolResult result = co_await async::AwaitResult<ToolResult>(
        [this, tool, arguments = std::move(arguments), id, name](Tool::ResultCallback done) mutable {
          return tool->Execute(
              std::move(arguments),
              base::BindRepeating(&Agent::OnToolUpdate, run_factory_.GetWeakPtr(), id, name),
              std::move(done));
        },
        Stop());
    FinishCall(&run->calls[i], std::move(result));
  }
}

void Agent::OnApprovalReply(base::OnceCallback<void(Approval)> reply, Approval approval) {
  std::move(reply).Run(std::move(approval));
}

void Agent::OnToolUpdate(std::string id, std::string name, const std::string& text) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  Event event;
  event.type = Event::Type::kToolExecutionUpdate;
  event.tool_call_id = std::move(id);
  event.tool_name = std::move(name);
  event.text = text;
  Emit(event);
}

void Agent::FinishCall(Call* call, ToolResult result) {
  result.text = ToValidUtf8(result.text);  // it goes into a request
  Event event;
  event.type = Event::Type::kToolExecutionEnd;
  event.tool_call_id = call->id;
  event.tool_name = call->name;
  event.text = result.text;
  event.is_error = result.is_error;
  call->result = std::move(result);
  Emit(event);
}

void Agent::AddToolResults(const std::vector<Call>& calls) {
  for (const Call& call : calls) {
    AddMessage(base::DictValue()
                   .Set("role", "tool")
                   .Set("tool_call_id", call.id)
                   .Set("content", call.result->text)
                   .Set("extra", base::DictValue()
                                     .Set("is_error", call.result->is_error)
                                     .Set("timestamp", Now())));
  }
}

std::optional<RunResult> Agent::EndTurn(bool had_calls) {
  Emit(Event::Type::kTurnEnd);
  Save("");
  if (Stopped()) return Aborted();
  if (had_calls || !steering_.empty() || !follow_up_.empty()) return std::nullopt;
  return RunResult{RunResult::Status::kStopped, ""};
}

double Agent::AddUsage(const std::optional<openai::Usage>& usage) {
  double cost = 0;
  if (usage) {
    if (usage->cost) {
      cost = std::max(0.0, *usage->cost);
      cost_reported_ = true;
    }
    prompt_tokens_ += usage->prompt_tokens.value_or(0);
    completion_tokens_ += usage->completion_tokens.value_or(0);
  }
  cost_ += cost;
  return cost;
}

int64_t Agent::ToolTokens() {
  if (!tool_tokens_) {
    int64_t tokens = 0;
    for (const auto& tool : tools_) {
      const openai::ToolDefinition& definition = tool->definition();
      tokens += EstimateTokens(definition.name);
      if (definition.description) tokens += EstimateTokens(*definition.description);
      tokens += EstimateTokens(base::WriteJson(definition.parameters).value_or(""));
    }
    tool_tokens_ = tokens;
  }
  return *tool_tokens_;
}

int Agent::OutputLimit() const {
  return model_.max_completion_tokens.value_or(model_.max_tokens.value_or(kDefaultOutputLimit));
}

void Agent::Compact(std::string focus, base::OnceClosure done) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!running_);
  running_ = true;
  stop_.emplace();
  manual_done_ = std::move(done);
  run_ = CompactLoop(std::move(focus));
  run_.Start(base::DoNothing());
}

async::Task<void> Agent::CompactLoop(std::string focus) {
  if (Stopped()) {
    FinishManual();
    co_return;
  }
  std::optional<CompactionPlan> plan =
      PlanCompaction(messages_, config_.compaction.keep_recent, ToolTokens());
  if (!plan) {
    Event event;
    event.type = Event::Type::kCompactionEnd;
    event.is_error = true;
    event.text = "Nothing to compact";
    Emit(event);
    FinishManual();
    co_return;
  }
  [[maybe_unused]] base::expected<void, std::string> compacted =
      co_await CompactHistory(CompactionKind::kManual, std::move(focus), std::move(*plan));
  FinishManual();
}

async::Task<base::expected<void, std::string>> Agent::CompactHistory(CompactionKind kind,
                                                                     std::string focus,
                                                                     CompactionPlan plan) {
  std::vector<std::string> prompts = SummaryPrompts(plan, focus);
  std::vector<std::string> replies;
  double cost = 0;
  Event start;
  start.type = Event::Type::kCompactionStart;
  switch (kind) {
    case CompactionKind::kThreshold: start.text = "threshold"; break;
    case CompactionKind::kOverflow: start.text = "overflow"; break;
    case CompactionKind::kManual: start.text = "manual"; break;
  }
  Emit(start);  // may call Abort()

  auto fail = [this](const std::string& error) {
    Event event;
    event.type = Event::Type::kCompactionEnd;
    event.is_error = true;
    event.text = error;
    event.aborted = error == kAborted;
    Emit(event);  // may call Abort(); a compaction that is done stays done
    return base::unexpected(error);
  };

  int retries = 0;
  while (replies.size() < prompts.size()) {
    if (Stopped()) co_return fail(kAborted);
    openai::ChatCompletionRequest request = model_.Clone();
    request.reasoning_effort = reasoning_effort_;
    request.messages.clear();
    request.messages.push_back(openai::ChatMessage::System(kSummarySystemPrompt));
    request.messages.push_back(openai::ChatMessage::User(prompts[replies.size()]));
    request.tools.clear();
    request.tool_choice.reset();
    request.parallel_tool_calls.reset();
    request.stream_include_usage = true;
    openai::CompletionResult result = co_await Stream(std::move(request), false);
    // Spent even if the reply is not used.
    if (result.completion) cost += AddUsage(result.completion->usage);
    if (Stopped()) co_return fail(kAborted);
    const bool turn_prefix =
        plan.turn_prefix && replies.size() + 1 == prompts.size();
    const std::string label = turn_prefix ? "Turn prefix summarization" : "Summarization";
    const openai::Choice* choice = result.completion ? result.completion->FirstChoice() : nullptr;
    if (!result.ok() || !choice) {
      const openai::ChatError error = result.error.value_or(openai::ChatError{
          .category = openai::ErrorCategory::kJsonParse, .message = "response has no choices"});
      const std::string text = ErrorText(error);
      if (!IsContextOverflow(error) && harness::IsRetryable(error) &&
          retries < config_.max_retries) {
        if (!co_await WaitRetry(error, text, &retries)) co_return fail(kAborted);
        continue;
      }
      co_return fail(label + " failed: " + text);
    }
    if (choice->finish_reason == openai::FinishReason::kLength) {
      co_return fail(label + " failed: generation hit the token cap and the summary is "
                     "incomplete");
    }
    if (!choice->message.tool_calls.empty()) {
      co_return fail(label + " attempted to call a tool");
    }
    const std::string text = ToValidUtf8(choice->message.Text());
    if (base::TrimWhitespaceASCII(text, base::TRIM_ALL).empty()) {
      co_return fail(label + " failed: the model sent no summary");
    }
    replies.push_back(text);
    retries = 0;
  }

  base::ListValue read;
  for (const std::string& path : plan.read_files) read.Append(ToValidUtf8(path));
  base::ListValue modified;
  for (const std::string& path : plan.modified_files) modified.Append(ToValidUtf8(path));
  std::string reason = "manual";
  if (kind == CompactionKind::kThreshold) reason = "threshold";
  if (kind == CompactionKind::kOverflow) reason = "overflow";
  messages_.Append(
      base::DictValue()
          .Set("role", "compaction")
          .Set("content", ToValidUtf8(JoinSummaries(plan, replies)))
          .Set("extra", base::DictValue()
                            .Set("first_kept", static_cast<int>(plan.first_kept))
                            .Set("tokens_before", static_cast<double>(plan.tokens_before))
                            .Set("tokens_after", 0.0)
                            .Set("reason", reason)
                            .Set("read_files", std::move(read))
                            .Set("modified_files", std::move(modified))
                            .Set("cost", cost)
                            .Set("timestamp", Now())));
  Event end;
  end.type = Event::Type::kCompactionEnd;
  end.tokens_before = plan.tokens_before;
  end.tokens_after = EstimateContext(messages_, ToolTokens());
  messages_.back().GetDict().FindDict("extra")->Set("tokens_after",
                                                    static_cast<double>(end.tokens_after));
  if (entry_callback_) entry_callback_.Run(messages_.back().GetDict());
  Emit(end);  // may call Abort(); a compaction that is done stays done
  co_return base::ok();
}

void Agent::FinishManual() {
  approval_factory_.InvalidateWeakPtrs();
  run_factory_.InvalidateWeakPtrs();
  Save(last_exit_status_.c_str());
  running_ = false;
  stop_.reset();
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, std::move(manual_done_));
}

void Agent::Finish(RunResult result) {
  approval_factory_.InvalidateWeakPtrs();
  run_factory_.InvalidateWeakPtrs();
  last_exit_status_ = StatusName(result.status);
  Save(last_exit_status_.c_str());
  DoneCallback done = std::move(done_);
  running_ = false;
  stop_.reset();
  Emit(Event::Type::kAgentEnd);
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(std::move(done), std::move(result)));
}

void Agent::AddUser(const std::string& text) {
  overflow_recovered_ = false;
  AddMessage(UserMessage(text));
}

void Agent::AddMessage(base::DictValue message, bool started) {
  Event event;
  event.message = &message;
  if (!started) {
    event.type = Event::Type::kMessageStart;
    Emit(event);
  }
  event.type = Event::Type::kMessageEnd;
  Emit(event);
  event.message = nullptr;
  messages_.Append(std::move(message));
  const base::DictValue& added = messages_.back().GetDict();
  if (entry_callback_ && *added.FindString("role") != "system") entry_callback_.Run(added);
}

void Agent::Emit(const Event& event) {
  if (events_) events_.Run(event);
}

void Agent::Emit(Event::Type type) {
  Event event;
  event.type = type;
  Emit(event);
}

void Agent::Save(const char* exit_status) {
  if (config_.output_path.empty()) return;
  base::DictValue model_info = base::DictValue().Set("model_name", model_.model);
  if (reasoning_effort_) model_info.Set("reasoning_effort", *reasoning_effort_);
  base::ListValue names;
  for (const auto& tool : tools_) names.Append(tool->name());
  const base::DictValue info =
      base::DictValue()
          .Set("model_stats",
               base::DictValue()
                   .Set("instance_cost", cost_)
                   .Set("api_calls", n_calls_)
                   .Set("cost_reported", cost_reported_)
                   .Set("prompt_tokens", static_cast<double>(prompt_tokens_))
                   .Set("completion_tokens", static_cast<double>(completion_tokens_)))
          .Set("config",
               base::DictValue()
                   .Set("agent_type", "miniswe.pi.Agent")
                   .Set("agent", base::DictValue()
                                     .Set("step_limit", config_.step_limit)
                                     .Set("cost_limit", config_.cost_limit)
                                     .Set("compaction", CompactionConfig(config_.compaction))
                                     .Set("output_path", config_.output_path.value()))
                   .Set("model", std::move(model_info))
                   .Set("tools", std::move(names)))
          .Set("mini_version", kVersion)
          .Set("exit_status", exit_status);
  save_error_.clear();
  if (!harness::SaveTrajectory(config_.output_path, info, messages_, kTrajectoryFormat,
                             message_json_))
    save_error_ = "could not write " + config_.output_path.value();
}

}  // namespace miniswe::pi
