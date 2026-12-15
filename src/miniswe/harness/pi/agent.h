// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The agent loop of the pi port: the model is asked until it answers without calling a
/// tool. Port of agent-loop.ts and agent.ts in pi's agent package. Approval, limits and
/// retries are added; the hooks of upstream that nothing here needs are not ported.

#ifndef MINISWE_HARNESS_PI_AGENT_H_
#define MINISWE_HARNESS_PI_AGENT_H_

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "miniswe/harness/pi/compaction.h"
#include "miniswe/harness/pi/tool.h"
#include "miniswe/model/openai/chat_completion_client.h"

namespace miniswe::pi {

struct AgentConfig {
  std::string system_prompt;
  int step_limit = 0;                   ///< model replies asked for; 0 = no limit
  double cost_limit = 3.0;              ///< only provider-reported cost counts; 0 = no limit
  base::TimeDelta wall_time_limit;      ///< since construction; 0 = no limit
  int max_retries = 3;                  ///< of a failed model request; tools are never retried
  base::TimeDelta retry_base_delay = base::Seconds(2);  ///< doubles with each retry
  base::TimeDelta max_retry_delay = base::Seconds(60);
  size_t max_parallel_tools = 16;       ///< as many as the environment runs at once; 0 is 1
  base::FilePath output_path;           ///< trajectory file; empty = do not save
  CompactionSettings compaction;
};

struct Approval {
  bool allowed = false;
  std::string reason;  ///< for the model, when not allowed; may be empty
};

/// Decides whether a call may run. |reply| may be run at once or later, on the agent's
/// sequence. |arguments| passed CheckArguments() and are only valid during the call.
using ApproveCallback = base::RepeatingCallback<void(const Tool& tool,
                                                     const base::DictValue& arguments,
                                                     base::OnceCallback<void(Approval)> reply)>;

/// Upstream's AgentEvent, plus kRetry, kCompactionStart and kCompactionEnd.
struct Event {
  enum class Type {
    kAgentStart,
    kAgentEnd,
    kTurnStart,
    kTurnEnd,
    kMessageStart,
    kMessageUpdate,
    kMessageEnd,
    kToolExecutionStart,
    kToolExecutionUpdate,
    kToolExecutionEnd,
    kRetry,
    kCompactionStart,  ///< |text| is the reason: "threshold", "overflow" or "manual"
    kCompactionEnd,    ///< |is_error| and |text|, or |tokens_before| and |tokens_after|
  };
  Type type = Type::kAgentStart;
  /// kMessageStart, kMessageEnd: the message. A reply that is still arriving has only
  /// its role. Valid during the callback.
  raw_ptr<const base::DictValue> message = nullptr;
  raw_ptr<const openai::ChatCompletionDelta> delta = nullptr;  ///< kMessageUpdate
  std::string tool_call_id;
  std::string tool_name;
  std::string arguments;  ///< kToolExecutionStart: as the model sent them
  std::string text;       ///< the output so far, the result, or the error being retried
  bool is_error = false;  ///< kToolExecutionEnd, kCompactionEnd
  bool aborted = false;   ///< kCompactionEnd: stopped by Abort(); |text| says so
  int64_t tokens_before = 0;  ///< kCompactionEnd: estimates
  int64_t tokens_after = 0;
  int attempt = 0;        ///< kRetry: which retry this is
  base::TimeDelta delay;  ///< kRetry
};

/// Called on the agent's sequence, synchronously. It may call Steer(), FollowUp() and
/// Abort(), but must not destroy the agent.
using EventCallback = base::RepeatingCallback<void(const Event&)>;

/// Called for each message and compaction record that enters the history, in order and
/// never for the system message, as soon as it is there: a reply before any of its calls
/// is prepared or approved, a record after its tokens_after was set. Synchronous, on the
/// agent's sequence; it must not call the agent.
using EntryCallback = base::RepeatingCallback<void(const base::DictValue& entry)>;

struct RunResult {
  enum class Status { kStopped, kAborted, kModelError, kLimitsExceeded, kTimeExceeded };
  Status status = Status::kStopped;
  std::string error;  ///< kModelError
};

const char* StatusName(RunResult::Status status);

/// Lives on one sequence, with the client, which must outlive it. The history is kept
/// from one run to the next. Messages are OpenAI-style dictionaries; `extra` holds what
/// is not sent.
///
/// A tool runs only if the approval callback allows it: without one, every call is blocked.
class Agent {
 public:
  using DoneCallback = base::OnceCallback<void(RunResult)>;

  /// |model| supplies the request settings. |events| may be null.
  Agent(openai::ChatCompletionClient* client,
        openai::ChatCompletionRequest model,
        std::vector<std::unique_ptr<Tool>> tools,
        AgentConfig config,
        ApproveCallback approve,
        EventCallback events);
  /// Stops a running run, whose |done| is called here with kAborted.
  ~Agent();
  Agent(const Agent&) = delete;
  Agent& operator=(const Agent&) = delete;

  /// Adds the user's message and runs until the agent stops. Only when not running.
  /// |done| is called once, asynchronously.
  void Prompt(std::string text, DoneCallback done);
  /// Asks the model again with the history as it is, after a run that did not stop.
  void Continue(DoneCallback done);
  /// Queues a message for the next request, after the running tools. One per turn.
  void Steer(std::string text);
  /// Queues a message for when the agent would otherwise stop.
  void FollowUp(std::string text);
  /// Summarizes the old part of the history, as the context window filling up would, but
  /// only when not running, with or without automatic compaction, and whatever the limits.
  /// |focus| may be empty. Success or failure is reported by kCompactionEnd, "Nothing to
  /// compact" as an error. |done| is called once, asynchronously. It is not a run: there
  /// is no kAgentStart or kAgentEnd.
  void Compact(std::string focus, base::OnceClosure done);
  /// Stops the model request and the tools. The run ends once they have stopped; every
  /// call in the history gets a result. A compaction in progress stops and changes
  /// nothing. Does nothing when not running.
  void Abort();

  /// The messages that wait, in the order they will be taken.
  const std::deque<std::string>& steering() const { return steering_; }
  const std::deque<std::string>& follow_up() const { return follow_up_; }
  /// Removes and returns what waits: steering first, then follow-ups. Also while running.
  std::vector<std::string> TakeQueued();

  /// Replaces the history: element 0 is a system message, whose text is replaced by the
  /// configured prompt; an empty list starts afresh. Only when not running. Queued
  /// messages are dropped; steps, cost and time go on counting. The entry callback is not
  /// run for what is given.
  void SetHistory(base::ListValue history);
  void SetEntryCallback(EntryCallback callback) { entry_callback_ = std::move(callback); }

  void SetLimits(int step_limit, double cost_limit);
  /// From the next request on, also in a run and for summaries. nullopt: the server's
  /// default.
  void SetReasoningEffort(std::optional<std::string> effort) {
    reasoning_effort_ = std::move(effort);
  }
  const std::optional<std::string>& reasoning_effort() const { return reasoning_effort_; }
  const AgentConfig& config() const { return config_; }

  bool running() const { return running_; }
  const base::ListValue& messages() const { return messages_; }
  double cost() const { return cost_; }
  bool cost_reported() const { return cost_reported_; }
  int n_calls() const { return n_calls_; }
  /// Totals of what the provider reported, over all requests including summaries.
  int64_t prompt_tokens() const { return prompt_tokens_; }
  int64_t completion_tokens() const { return completion_tokens_; }
  /// What the next request needs, as the compaction counts it (EstimateContext()).
  int64_t ContextTokens();
  const std::string& save_error() const { return save_error_; }

 private:
  /// The summary requests of one compaction.
  struct Compaction {
    enum class Kind { kThreshold, kOverflow, kManual };
    Kind kind = Kind::kThreshold;
    CompactionPlan plan;
    std::vector<std::string> prompts;
    std::vector<std::string> replies;
    double cost = 0;
    std::optional<std::string> prompt;  ///< kThreshold: the message that waits for the turn
  };

  struct Call {
    std::string id;
    std::string name;
    std::string arguments;
    raw_ptr<Tool> tool = nullptr;
    base::DictValue checked;
    std::unique_ptr<ToolExecution> execution;
    std::optional<ToolResult> result;
  };

  void Start(DoneCallback done, std::optional<std::string> prompt);
  void NextTurn(std::optional<std::string> prompt);
  void BeginTurn(std::optional<std::string> prompt);
  /// The limit that is reached, if any. Steps are not counted for a request that repeats
  /// one that did not fit.
  std::optional<RunResult::Status> ReachedLimit(bool with_steps) const;
  void SendRequest();
  void OnDelta(openai::ChatCompletionDelta delta);
  void OnResponse(openai::CompletionResult result);
  void OnFailure(const openai::ChatError& error, const openai::CompletionResult& result);
  void OnOverflow(const openai::CompletionResult& result, const std::string& text);
  /// Runs |resend| after a delay that grows with each retry. Tells kRetry.
  void ScheduleRetry(const openai::ChatError& error, const std::string& text,
                     base::OnceClosure resend);
  /// Adds the usage of a reply to the totals; returns its cost.
  double AddUsage(const std::optional<openai::Usage>& usage);

  void StartCompaction(Compaction::Kind kind, const std::string& focus, CompactionPlan plan,
                       std::optional<std::string> prompt);
  void StartManualCompaction(const std::string& focus);
  void SendSummary();
  void OnSummaryResponse(openai::CompletionResult result);
  void AbortCompaction();
  void FinishCompaction(bool ok, const std::string& error);
  void FinishManual();
  int64_t ToolTokens();
  int OutputLimit() const;
  void EndAbortedTurn();
  void PrepareCalls();
  void OnApproval(size_t index, Approval approval);
  void StartTools();
  void OnUpdate(size_t index, const std::string& text);
  void OnResult(size_t index, ToolResult result);
  void FinishCall(size_t index, ToolResult result);
  void FinishTools();
  void EndTurn(bool had_calls);
  void Finish(RunResult result);

  void AddUser(const std::string& text);
  void AddMessage(base::DictValue message, bool started = false);
  void Emit(const Event& event);
  void Emit(Event::Type type);
  void Save(const char* exit_status);

  const raw_ptr<openai::ChatCompletionClient> client_;
  const openai::ChatCompletionRequest model_;
  const std::vector<std::unique_ptr<Tool>> tools_;
  AgentConfig config_;
  std::optional<std::string> reasoning_effort_;  ///< starts as the one of |model_|
  const ApproveCallback approve_;
  const EventCallback events_;
  EntryCallback entry_callback_;
  const base::TimeTicks start_time_ = base::TimeTicks::Now();

  base::ListValue messages_;  ///< append-only
  std::vector<std::string> message_json_;
  std::deque<std::string> steering_;
  std::deque<std::string> follow_up_;
  double cost_ = 0;
  bool cost_reported_ = false;
  int64_t prompt_tokens_ = 0;
  int64_t completion_tokens_ = 0;
  int n_calls_ = 0;
  std::string save_error_;
  std::string last_exit_status_;       ///< of the last run, for the trajectory
  std::optional<int64_t> tool_tokens_;  ///< of the tool definitions
  bool overflow_recovered_ = false;     ///< one compact-and-retry was used up

  // Of the run in progress.
  DoneCallback done_;
  base::OnceClosure manual_done_;  ///< of Compact(), instead of |done_|
  std::optional<Compaction> compaction_;
  bool running_ = false;
  bool aborted_ = false;
  int retries_ = 0;
  bool reply_started_ = false;  ///< kMessageStart of the reply was sent
  std::unique_ptr<openai::RequestHandle> request_;
  base::OneShotTimer retry_timer_;
  std::vector<Call> calls_;
  size_t next_to_prepare_ = 0;
  std::deque<size_t> ready_;  ///< allowed calls that have not started
  size_t running_tools_ = 0;
  bool awaiting_approval_ = false;
  int64_t next_call_id_ = 0;  ///< for calls that the provider gave no id

  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<Agent> approval_factory_{this};
  base::WeakPtrFactory<Agent> run_factory_{this};  ///< invalidated when a run ends
};

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_AGENT_H_
