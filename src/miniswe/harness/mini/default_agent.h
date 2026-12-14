// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// C++ port of mini-swe-agent's agents/default.py. The method names follow the original;
/// Python's synchronous calls become continuations and its exceptions become Flow.

#ifndef MINISWE_HARNESS_MINI_DEFAULT_AGENT_H_
#define MINISWE_HARNESS_MINI_DEFAULT_AGENT_H_

#include <map>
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
#include "base/types/expected.h"
#include "base/values.h"
#include "miniswe/environment/environment.h"
#include "miniswe/harness/mini/default_templates.h"
#include "miniswe/harness/mini/toolcall.h"
#include "miniswe/model/openai/chat_completion_client.h"

namespace miniswe::mini {

struct AgentConfig {
  std::string system_template = kDefaultSystemTemplate;
  std::string instance_template = kDefaultInstanceTemplate;
  int step_limit = 0;                     ///< model calls; 0 = no limit
  double cost_limit = 3.0;                ///< only provider-reported cost counts; 0 = no limit
  int wall_time_limit_seconds = 0;        ///< 0 = no limit
  int max_consecutive_format_errors = 3;  ///< 0 = no limit
  base::FilePath output_path;             ///< trajectory file; empty = do not save
  /// Retries of a failed model query (upstream: tenacity). Commands are never retried.
  int model_attempts = 10;
  base::TimeDelta retry_min_delay = base::Seconds(4);
  base::TimeDelta retry_max_delay = base::Seconds(60);
};

/// What upstream raises as InterruptAgentFlow: messages to add to the history.
struct Flow {
  enum class Kind {
    kExit,         ///< limits, model failure
    kSubmitted,
    kFormatError,
    kUserMessage,  ///< rejection, interruption, new task
    kInterrupted,  ///< internal: Interrupt() stopped the current operation
  };
  Kind kind = Kind::kExit;
  base::ListValue messages;
  double cost = 0;  ///< kFormatError: the call was billed although it could not be used
};

base::DictValue ExitMessage(const std::string& status, const std::string& submission = "",
                            const std::string& content = "");

/// Lives on one sequence, with the client and the environment, which must outlive it.
class DefaultAgent {
 public:
  /// Receives the `extra` of the final exit message: exit_status and submission.
  using RunCallback = base::OnceCallback<void(base::DictValue)>;

  /// |model| supplies the request settings (model name, temperature, extra_body...);
  /// |command| the execution settings (directory, environment, timeout, limits).
  DefaultAgent(openai::ChatCompletionClient* client,
               environment::Environment* environment,
               openai::ChatCompletionRequest model,
               environment::CommandRequest command,
               AgentConfig config);
  virtual ~DefaultAgent();
  DefaultAgent(const DefaultAgent&) = delete;
  DefaultAgent& operator=(const DefaultAgent&) = delete;

  /// Starts a fresh history for |task|. |on_done| is called once, asynchronously.
  void Run(std::string task, RunCallback on_done);
  /// Stops the run with exit_status "Cancelled".
  void Cancel();
  /// Ctrl+C. The default agent cancels; the interactive agent asks the user.
  virtual void Interrupt();

  base::DictValue Serialize() const;
  bool Save();  ///< writes Serialize() to output_path, if set

  const base::ListValue& messages() const { return messages_; }
  double cost() const { return cost_; }
  bool cost_reported() const { return cost_reported_; }
  int n_calls() const { return n_calls_; }
  bool running() const { return running_; }
  const std::string& save_error() const { return save_error_; }

 protected:
  using QueryCallback = base::OnceCallback<void(base::expected<base::DictValue, Flow>)>;
  using StepCallback = base::OnceCallback<void(std::optional<Flow>)>;
  using OutputsCallback = base::OnceCallback<void(std::vector<CommandOutput>, std::optional<Flow>)>;

  /// One turn of the agent: Query(), then ExecuteActions() on the reply. Upstream's
  /// `execute_actions(query())`.
  ///
  /// |done| runs once, when the turn is over: with no value if the commands ran normally,
  /// with a Flow if something else ends the turn (limits, an interruption, a format or
  /// model error, a submission). The caller is OnStepDone(), which saves the history and
  /// queues the next turn.
  ///
  /// Usually returns while the model request is still on its way.
  virtual void Step(StepCallback done);

  /// Gets the model's next reply.
  ///
  /// Checks the step, cost and time limits, then sends the history to the model, retrying
  /// transient errors with backoff. |done| runs once with either the reply, already added
  /// to the history and holding the commands in `extra.actions`, or a Flow saying why
  /// there is none.
  ///
  /// |done| normally runs later, from the event loop, and is kept in pending_query_ until
  /// then. If a limit is already reached it runs at once, before Query() returns.
  virtual void Query(QueryCallback done);

  virtual void ExecuteActions(base::DictValue message, StepCallback done);
  virtual void AddMessages(base::ListValue messages);
  virtual std::string AgentType() const;

  void AddMessage(base::DictValue message);
  /// Runs the actions one after another; stops at a submission or an interruption.
  void RunActions(std::vector<Action> actions, OutputsCallback done);
  /// One observation per action; actions without output are marked as not executed.
  void AddObservations(const base::DictValue& message, const std::vector<CommandOutput>& outputs);
  static std::vector<Action> ActionsOf(const base::DictValue& message);

  /// Invalidated by Cancel(), so no continuation of a cancelled run does anything.
  base::WeakPtr<DefaultAgent> StepWeakPtr() { return step_factory_.GetWeakPtr(); }
  /// Stops the running model request, backoff wait or command; its continuation then
  /// receives Flow::kInterrupted. Returns false if nothing is running.
  bool InterruptCurrentOperation();
  void StopCurrentOperation();

  AgentConfig config_;
  SEQUENCE_CHECKER(sequence_checker_);

 private:
  base::DictValue Info() const;  ///< the "info" object of the trajectory
  void DoStep();
  void OnStepDone(std::optional<Flow> flow);
  void Finish();
  void SendQuery();
  void OnResponse(openai::CompletionResult result);
  void RunNextAction();
  void OnCommandDone(environment::CommandResult result);

  const raw_ptr<openai::ChatCompletionClient> client_;
  const raw_ptr<environment::Environment> environment_;
  const openai::ChatCompletionRequest model_;
  const environment::CommandRequest command_;

  base::ListValue messages_;  ///< append-only during a run
  /// The JSON of messages_[i] as it appears in the file, so that saving after every step
  /// does not serialize the whole history again.
  std::vector<std::string> message_json_;
  std::map<std::string, std::string> template_vars_;
  RunCallback on_done_;
  bool running_ = false;
  bool interrupted_ = false;
  double cost_ = 0;
  bool cost_reported_ = false;
  int64_t prompt_tokens_ = 0;
  int64_t completion_tokens_ = 0;
  int n_calls_ = 0;
  int n_consecutive_format_errors_ = 0;
  int attempt_ = 0;
  const base::TimeTicks start_time_ = base::TimeTicks::Now();
  std::string save_error_;

  /// The |done| of the Query() in progress: whom to tell when the model has answered.
  /// Empty when no query is running.
  ///
  /// Set by Query() and run exactly once: by OnResponse() with the reply or the failure,
  /// or by InterruptCurrentOperation() while waiting to retry. Cancel() drops it unrun.
  QueryCallback pending_query_;
  std::unique_ptr<openai::RequestHandle> request_;
  base::OneShotTimer retry_timer_;

  std::vector<Action> actions_;
  std::vector<CommandOutput> outputs_;
  OutputsCallback pending_outputs_;
  environment::CommandRequest running_command_;
  std::unique_ptr<environment::ExecutionHandle> command_handle_;

  base::WeakPtrFactory<DefaultAgent> step_factory_{this};
};

}  // namespace miniswe::mini

#endif  // MINISWE_HARNESS_MINI_DEFAULT_AGENT_H_
