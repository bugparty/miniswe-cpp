// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/agent.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/strings/string_util.h"
#include "base/task/single_thread_task_runner.h"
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

void Post(base::OnceClosure task) {
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, std::move(task));
}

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
  approval_factory_.InvalidateWeakPtrs();
  run_factory_.InvalidateWeakPtrs();
  if (request_) request_->Cancel();
  for (Call& call : calls_) {
    if (call.execution) call.execution->Cancel();
  }
  if (!running_) return;
  if (manual_done_) std::move(manual_done_).Run();
  else std::move(done_).Run({RunResult::Status::kAborted, ""});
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
  aborted_ = false;
  done_ = std::move(done);
  Post(base::BindOnce(
      [](base::WeakPtr<Agent> self, std::optional<std::string> prompt) {
        if (!self) return;
        self->Emit(Event::Type::kAgentStart);
        if (self->messages_.empty()) {
          self->AddMessage(base::DictValue()
                               .Set("role", "system")
                               .Set("content", ToValidUtf8(self->config_.system_prompt)));
        }
        self->NextTurn(std::move(prompt));
      },
      run_factory_.GetWeakPtr(), std::move(prompt)));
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
  if (!running_ || aborted_) return;
  aborted_ = true;
  // Nothing is reported from here: Abort() may be called from an event.
  if (request_) request_->Cancel();
  for (Call& call : calls_) {
    if (call.execution) call.execution->Cancel();
  }
  if (retry_timer_.IsRunning()) {
    retry_timer_.Stop();
    // The wait was for a summary, or for a request of the turn.
    if (compaction_) Post(base::BindOnce(&Agent::AbortCompaction, run_factory_.GetWeakPtr()));
    else Post(base::BindOnce(&Agent::EndAbortedTurn, run_factory_.GetWeakPtr()));
  }
  if (awaiting_approval_) {
    awaiting_approval_ = false;
    approval_factory_.InvalidateWeakPtrs();  // a late answer counts for nothing
    Post(base::BindOnce(&Agent::PrepareCalls, run_factory_.GetWeakPtr()));
  }
}

void Agent::NextTurn(std::optional<std::string> prompt) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  calls_.clear();
  // Before the turn starts and before the message is added: whatever the compaction
  // does, the message is still sent.
  if (!aborted_ && config_.compaction.enabled && !ReachedLimit(true) &&
      EstimateContext(messages_, ToolTokens()) >
          config_.compaction.context_window - config_.compaction.reserve) {
    if (std::optional<CompactionPlan> plan =
            PlanCompaction(messages_, config_.compaction.keep_recent, ToolTokens())) {
      StartCompaction(Compaction::Kind::kThreshold, "", std::move(*plan), std::move(prompt));
      return;
    }
  }
  BeginTurn(std::move(prompt));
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

void Agent::BeginTurn(std::optional<std::string> prompt) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  Emit(Event::Type::kTurnStart);
  if (prompt) AddUser(*prompt);
  if (!aborted_) {
    // Follow-ups wait until the agent has nothing else to do: a reply was the last thing.
    // A compaction is not something the agent said.
    const std::string* last = nullptr;
    for (size_t i = messages_.size(); i > 0 && !last; --i) {
      const std::string* role = messages_[i - 1].GetDict().FindString("role");
      if (!role || *role != "compaction") last = role;
    }
    std::deque<std::string>* queue = !steering_.empty()           ? &steering_
                                     : last && *last == "assistant" ? &follow_up_
                                                                    : nullptr;
    if (queue && !queue->empty()) {
      std::string text = std::move(queue->front());
      queue->pop_front();
      AddUser(text);
    }
  }
  if (aborted_) {
    EndAbortedTurn();
    return;
  }
  if (const auto limit = ReachedLimit(true)) {
    Emit(Event::Type::kTurnEnd);
    Finish({*limit, ""});
    return;
  }
  ++n_calls_;
  retries_ = 0;
  SendRequest();
}

void Agent::EndAbortedTurn() {
  Emit(Event::Type::kTurnEnd);
  Finish({RunResult::Status::kAborted, ""});
}

void Agent::SendRequest() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  openai::ChatCompletionRequest request = model_.Clone();
  request.reasoning_effort = reasoning_effort_;
  request.messages = MessagesToSend(messages_);
  request.tools.clear();
  for (const auto& tool : tools_) request.tools.push_back(tool->definition().Clone());
  request.stream_include_usage = true;
  reply_started_ = false;
  // Outcomes arrive asynchronously, so |request_| is set before OnResponse() runs.
  request_ = client_->StreamCompletion(
      std::move(request),
      base::BindRepeating(&Agent::OnDelta, run_factory_.GetWeakPtr()),
      base::BindOnce(&Agent::OnResponse, run_factory_.GetWeakPtr()));
}

void Agent::OnDelta(openai::ChatCompletionDelta delta) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (aborted_) return;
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

void Agent::OnResponse(openai::CompletionResult result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  request_.reset();
  const openai::Choice* choice = result.completion ? result.completion->FirstChoice() : nullptr;
  if (!result.ok() || !choice) {
    const openai::ChatError error = result.error.value_or(openai::ChatError{
        .category = openai::ErrorCategory::kJsonParse, .message = "response has no choices"});
    OnFailure(error, result);
    return;
  }

  const openai::ChatCompletion& completion = *result.completion;
  const double cost = AddUsage(completion.usage);

  base::DictValue response = harness::ResponseToDict(completion);
  base::DictValue message =
      response.FindList("choices")->front().GetDict().FindDict("message")->Clone();
  if (base::ListValue* calls = message.FindList("tool_calls")) {
    for (base::Value& value : *calls) {
      // A call without an id or a name could not be sent back with its result.
      base::DictValue& call = value.GetDict();
      std::string* id = call.FindString("id");
      if (id->empty()) *id = "call_miniswe_" + std::to_string(++next_call_id_);
      base::DictValue* function = call.FindDict("function");
      std::string* name = function->FindString("name");
      if (name->empty()) *name = "unknown";
      calls_.emplace_back();
      calls_.back().id = *id;
      calls_.back().name = *name;
      calls_.back().arguments = *function->FindString("arguments");
    }
  }
  const std::string* content = message.FindString("content");
  if (!content && calls_.empty()) message.Set("content", "");
  message.Set("extra", base::DictValue()
                           .Set("response", std::move(response))
                           .Set("cost", cost)
                           .Set("timestamp", Now()));
  const bool length = choice->finish_reason == openai::FinishReason::kLength;
  // A reply cut short below its limit may mean that the context left no room: summarize
  // and ask once more. The reply is kept as a failed one.
  if (length && calls_.empty() && !aborted_ && config_.compaction.enabled &&
      !overflow_recovered_ && !ReachedLimit(false) &&
      completion.usage.value_or(openai::Usage()).completion_tokens.value_or(0) < OutputLimit()) {
    if (std::optional<CompactionPlan> plan = PlanCompaction(
            messages_, config_.compaction.keep_recent, ToolTokens(), true)) {
      base::DictValue* extra = message.FindDict("extra");
      extra->Set("partial", true);
      extra->Set("error", "the reply was cut short at its output limit");
      AddMessage(std::move(message), reply_started_);
      overflow_recovered_ = true;
      StartCompaction(Compaction::Kind::kOverflow, "", std::move(*plan), std::nullopt);
      return;
    }
  }
  if (!length) overflow_recovered_ = false;
  AddMessage(std::move(message), reply_started_);

  if (calls_.empty()) {
    EndTurn(false);
    return;
  }
  if (choice->finish_reason == openai::FinishReason::kLength) {
    // The arguments may parse and still be cut off, so none of the calls runs.
    for (size_t i = 0; i < calls_.size(); ++i) {
      Event event;
      event.type = Event::Type::kToolExecutionStart;
      event.tool_call_id = calls_[i].id;
      event.tool_name = calls_[i].name;
      event.arguments = calls_[i].arguments;
      Emit(event);
      FinishCall(i, ErrorResult("Tool call \"" + calls_[i].name +
                                "\" was not executed: the response hit the output token limit, "
                                "so its arguments may be truncated. Re-issue the tool call with "
                                "complete arguments."));
    }
    FinishTools();
    return;
  }
  next_to_prepare_ = 0;
  ready_.clear();
  running_tools_ = 0;
  PrepareCalls();
}

void Agent::OnFailure(const openai::ChatError& error, const openai::CompletionResult& result) {
  const std::string text = ErrorText(error);
  // Before the retry decision: an overflow reported inside a stream that came with status
  // 200 looks like a failure of the connection, and asking again would only repeat it.
  if (!aborted_ && IsContextOverflow(error)) {
    OnOverflow(result, text);
    return;
  }
  const bool retry =
      !aborted_ && harness::IsRetryable(error) && retries_ < config_.max_retries;
  // What was shown to the user is kept in the history, and so is the final failure.
  if (reply_started_ || (!retry && !aborted_))
    AddMessage(PartialReply(result, aborted_ ? kAborted : text), reply_started_);
  if (aborted_) {
    EndAbortedTurn();
    return;
  }
  if (!retry) {
    Emit(Event::Type::kTurnEnd);
    Finish({RunResult::Status::kModelError, text});
    return;
  }
  ScheduleRetry(error, text, base::BindOnce(&Agent::SendRequest, base::Unretained(this)));
}

void Agent::OnOverflow(const openai::CompletionResult& result, const std::string& text) {
  const bool may_recover =
      config_.compaction.enabled && !overflow_recovered_ && !ReachedLimit(false);
  AddMessage(PartialReply(result, text), reply_started_);
  if (may_recover) {
    if (std::optional<CompactionPlan> plan = PlanCompaction(
            messages_, config_.compaction.keep_recent, ToolTokens(), true)) {
      overflow_recovered_ = true;
      StartCompaction(Compaction::Kind::kOverflow, "", std::move(*plan), std::nullopt);
      return;
    }
  }
  Emit(Event::Type::kTurnEnd);
  Finish({RunResult::Status::kModelError,
          overflow_recovered_ ? std::string(kRecoveryFailed) + "\n" + text : text});
}

void Agent::ScheduleRetry(const openai::ChatError& error, const std::string& text,
                          base::OnceClosure resend) {
  const base::TimeDelta delay = std::min(
      error.retry_after.value_or(config_.retry_base_delay * (1 << std::min(retries_, 20))),
      config_.max_retry_delay);
  ++retries_;
  retry_timer_.Start(FROM_HERE, delay, std::move(resend));
  Event event;
  event.type = Event::Type::kRetry;
  event.text = text;
  event.attempt = retries_;
  event.delay = delay;
  Emit(event);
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

// ---- Compaction ----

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
  aborted_ = false;
  manual_done_ = std::move(done);
  Post(base::BindOnce(&Agent::StartManualCompaction, run_factory_.GetWeakPtr(),
                      std::move(focus)));
}

void Agent::StartManualCompaction(const std::string& focus) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (aborted_) {
    FinishManual();
    return;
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
    return;
  }
  StartCompaction(Compaction::Kind::kManual, focus, std::move(*plan), std::nullopt);
}

void Agent::StartCompaction(Compaction::Kind kind, const std::string& focus, CompactionPlan plan,
                            std::optional<std::string> prompt) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!compaction_);
  compaction_.emplace();
  compaction_->kind = kind;
  compaction_->prompts = SummaryPrompts(plan, focus);
  compaction_->plan = std::move(plan);
  compaction_->prompt = std::move(prompt);
  Event event;
  event.type = Event::Type::kCompactionStart;
  switch (kind) {
    case Compaction::Kind::kThreshold: event.text = "threshold"; break;
    case Compaction::Kind::kOverflow: event.text = "overflow"; break;
    case Compaction::Kind::kManual: event.text = "manual"; break;
  }
  retries_ = 0;
  Emit(event);  // may call Abort()
  SendSummary();
}

void Agent::SendSummary() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (aborted_) {
    FinishCompaction(false, kAborted);
    return;
  }
  openai::ChatCompletionRequest request = model_.Clone();
  request.reasoning_effort = reasoning_effort_;
  request.messages.clear();
  request.messages.push_back(openai::ChatMessage::System(kSummarySystemPrompt));
  request.messages.push_back(
      openai::ChatMessage::User(compaction_->prompts[compaction_->replies.size()]));
  request.tools.clear();
  request.tool_choice.reset();
  request.parallel_tool_calls.reset();
  request.stream_include_usage = true;
  request_ = client_->StreamCompletion(
      std::move(request), openai::DeltaCallback(),
      base::BindOnce(&Agent::OnSummaryResponse, run_factory_.GetWeakPtr()));
}

void Agent::OnSummaryResponse(openai::CompletionResult result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  request_.reset();
  // Spent even if the reply is not used.
  if (result.completion) compaction_->cost += AddUsage(result.completion->usage);
  if (aborted_) {
    FinishCompaction(false, kAborted);
    return;
  }
  const bool turn_prefix = compaction_->plan.turn_prefix &&
                           compaction_->replies.size() + 1 == compaction_->prompts.size();
  const std::string label = turn_prefix ? "Turn prefix summarization" : "Summarization";
  const openai::Choice* choice = result.completion ? result.completion->FirstChoice() : nullptr;
  if (!result.ok() || !choice) {
    const openai::ChatError error = result.error.value_or(openai::ChatError{
        .category = openai::ErrorCategory::kJsonParse, .message = "response has no choices"});
    const std::string text = ErrorText(error);
    if (!IsContextOverflow(error) && harness::IsRetryable(error) &&
        retries_ < config_.max_retries) {
      ScheduleRetry(error, text, base::BindOnce(&Agent::SendSummary, base::Unretained(this)));
      return;
    }
    FinishCompaction(false, label + " failed: " + text);
    return;
  }
  if (choice->finish_reason == openai::FinishReason::kLength) {
    FinishCompaction(false, label + " failed: generation hit the token cap and the summary is "
                            "incomplete");
    return;
  }
  if (!choice->message.tool_calls.empty()) {
    FinishCompaction(false, label + " attempted to call a tool");
    return;
  }
  const std::string text = ToValidUtf8(choice->message.Text());
  if (base::TrimWhitespaceASCII(text, base::TRIM_ALL).empty()) {
    FinishCompaction(false, label + " failed: the model sent no summary");
    return;
  }
  compaction_->replies.push_back(text);
  if (compaction_->replies.size() < compaction_->prompts.size()) {
    retries_ = 0;
    SendSummary();
    return;
  }
  FinishCompaction(true, "");
}

void Agent::AbortCompaction() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (compaction_) FinishCompaction(false, kAborted);
}

/// Appends the record on success, tells the end, and goes on with what the compaction was
/// for.
void Agent::FinishCompaction(bool ok, const std::string& error) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(compaction_);
  retry_timer_.Stop();
  request_.reset();
  Event event;
  event.type = Event::Type::kCompactionEnd;
  if (ok) {
    const CompactionPlan& plan = compaction_->plan;
    base::ListValue read;
    for (const std::string& path : plan.read_files) read.Append(ToValidUtf8(path));
    base::ListValue modified;
    for (const std::string& path : plan.modified_files) modified.Append(ToValidUtf8(path));
    std::string reason = "manual";
    if (compaction_->kind == Compaction::Kind::kThreshold) reason = "threshold";
    if (compaction_->kind == Compaction::Kind::kOverflow) reason = "overflow";
    messages_.Append(
        base::DictValue()
            .Set("role", "compaction")
            .Set("content", ToValidUtf8(JoinSummaries(plan, compaction_->replies)))
            .Set("extra", base::DictValue()
                              .Set("first_kept", static_cast<int>(plan.first_kept))
                              .Set("tokens_before", static_cast<double>(plan.tokens_before))
                              .Set("tokens_after", 0.0)
                              .Set("reason", reason)
                              .Set("read_files", std::move(read))
                              .Set("modified_files", std::move(modified))
                              .Set("cost", compaction_->cost)
                              .Set("timestamp", Now())));
    event.tokens_before = plan.tokens_before;
    event.tokens_after = EstimateContext(messages_, ToolTokens());
    messages_.back().GetDict().FindDict("extra")->Set("tokens_after",
                                                      static_cast<double>(event.tokens_after));
    if (entry_callback_) entry_callback_.Run(messages_.back().GetDict());
  } else {
    event.is_error = true;
    event.text = error;
    event.aborted = error == kAborted;
  }
  const Compaction::Kind kind = compaction_->kind;
  std::optional<std::string> prompt = std::move(compaction_->prompt);
  compaction_.reset();
  Emit(event);  // may call Abort(); a compaction that is done stays done

  switch (kind) {
    case Compaction::Kind::kThreshold:
      // Whether it worked or not, the turn goes on.
      BeginTurn(std::move(prompt));
      return;
    case Compaction::Kind::kManual:
      FinishManual();
      return;
    case Compaction::Kind::kOverflow:
      if (aborted_) {
        EndAbortedTurn();
      } else if (!ok) {
        Emit(Event::Type::kTurnEnd);
        Finish({RunResult::Status::kModelError, "Context overflow recovery failed: " + error});
      } else if (const auto limit = ReachedLimit(false)) {
        Emit(Event::Type::kTurnEnd);
        Finish({*limit, ""});
      } else {
        // The same turn, asked again; not a step.
        retries_ = 0;
        SendRequest();
      }
      return;
  }
}

void Agent::FinishManual() {
  run_factory_.InvalidateWeakPtrs();
  approval_factory_.InvalidateWeakPtrs();
  request_.reset();
  retry_timer_.Stop();
  compaction_.reset();
  Save(last_exit_status_.c_str());
  running_ = false;
  Post(std::move(manual_done_));
}

/// One call at a time: looked up, checked and approved. All allowed calls run afterwards.
void Agent::PrepareCalls() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  while (next_to_prepare_ < calls_.size()) {
    const size_t i = next_to_prepare_;
    Call& call = calls_[i];
    // Already announced if the answer to its approval was given up by Abort().
    if (!call.tool) {
      Event event;
      event.type = Event::Type::kToolExecutionStart;
      event.tool_call_id = call.id;
      event.tool_name = call.name;
      event.arguments = call.arguments;
      Emit(event);
    }
    ++next_to_prepare_;
    if (aborted_) {
      FinishCall(i, ErrorResult(kAborted));
      continue;
    }
    for (const auto& tool : tools_) {
      if (tool->name() == call.name) call.tool = tool.get();
    }
    if (!call.tool) {
      FinishCall(i, ErrorResult("Tool " + call.name + " not found"));
      continue;
    }
    auto checked = CheckArguments(*call.tool, call.arguments);
    if (!checked.has_value()) {
      FinishCall(i, ErrorResult(checked.error()));
      continue;
    }
    call.checked = std::move(*checked);
    if (!approve_) {
      FinishCall(i, ErrorResult("Tool execution was blocked"));
      continue;
    }
    // Stays on this call until it is answered.
    --next_to_prepare_;
    awaiting_approval_ = true;
    approve_.Run(*call.tool, call.checked,
                 base::BindOnce(&Agent::OnApproval, approval_factory_.GetWeakPtr(), i));
    return;
  }
  StartTools();
}

void Agent::OnApproval(size_t index, Approval approval) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!awaiting_approval_ || index != next_to_prepare_) return;
  awaiting_approval_ = false;
  ++next_to_prepare_;
  if (approval.allowed) {
    ready_.push_back(index);
  } else {
    calls_[index].result = ErrorResult(approval.reason.empty() ? "Tool execution was blocked"
                                                               : approval.reason);
  }
  // Posted: the answer may come from inside the approval callback.
  Post(base::BindOnce(
      [](base::WeakPtr<Agent> self, size_t index) {
        if (!self) return;
        if (self->calls_[index].result)
          self->FinishCall(index, std::move(*self->calls_[index].result));
        self->PrepareCalls();
      },
      run_factory_.GetWeakPtr(), index));
}

void Agent::StartTools() {
  while (!ready_.empty() && running_tools_ < std::max<size_t>(config_.max_parallel_tools, 1)) {
    const size_t i = ready_.front();
    ready_.pop_front();
    if (aborted_) {
      FinishCall(i, ErrorResult(kAborted));
      continue;
    }
    ++running_tools_;
    Call& call = calls_[i];
    call.execution = call.tool->Execute(
        std::move(call.checked),
        base::BindRepeating(&Agent::OnUpdate, run_factory_.GetWeakPtr(), i),
        base::BindOnce(&Agent::OnResult, run_factory_.GetWeakPtr(), i));
  }
  if (running_tools_ == 0 && ready_.empty()) FinishTools();
}

void Agent::OnUpdate(size_t index, const std::string& text) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  Event event;
  event.type = Event::Type::kToolExecutionUpdate;
  event.tool_call_id = calls_[index].id;
  event.tool_name = calls_[index].name;
  event.text = text;
  Emit(event);
}

void Agent::OnResult(size_t index, ToolResult result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  calls_[index].execution.reset();
  --running_tools_;
  FinishCall(index, std::move(result));
  StartTools();
}

void Agent::FinishCall(size_t index, ToolResult result) {
  result.text = ToValidUtf8(result.text);  // it goes into a request
  Event event;
  event.type = Event::Type::kToolExecutionEnd;
  event.tool_call_id = calls_[index].id;
  event.tool_name = calls_[index].name;
  event.text = result.text;
  event.is_error = result.is_error;
  calls_[index].result = std::move(result);
  Emit(event);
}

/// The results enter the history in the order of the calls, whatever order they came in.
void Agent::FinishTools() {
  for (const Call& call : calls_) {
    AddMessage(base::DictValue()
                   .Set("role", "tool")
                   .Set("tool_call_id", call.id)
                   .Set("content", call.result->text)
                   .Set("extra", base::DictValue()
                                     .Set("is_error", call.result->is_error)
                                     .Set("timestamp", Now())));
  }
  EndTurn(true);
}

void Agent::EndTurn(bool had_calls) {
  Emit(Event::Type::kTurnEnd);
  Save("");
  if (aborted_) {
    Finish({RunResult::Status::kAborted, ""});
    return;
  }
  if (had_calls || !steering_.empty() || !follow_up_.empty()) {
    // Through the task queue: no recursion however many turns there are.
    Post(base::BindOnce(&Agent::NextTurn, run_factory_.GetWeakPtr(), std::nullopt));
    return;
  }
  Finish({RunResult::Status::kStopped, ""});
}

void Agent::Finish(RunResult result) {
  run_factory_.InvalidateWeakPtrs();
  approval_factory_.InvalidateWeakPtrs();
  awaiting_approval_ = false;
  request_.reset();
  retry_timer_.Stop();
  calls_.clear();
  ready_.clear();
  last_exit_status_ = StatusName(result.status);
  Save(last_exit_status_.c_str());
  DoneCallback done = std::move(done_);
  running_ = false;
  Emit(Event::Type::kAgentEnd);
  Post(base::BindOnce(std::move(done), std::move(result)));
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
