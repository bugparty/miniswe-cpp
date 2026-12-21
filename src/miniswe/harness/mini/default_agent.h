// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// C++ port of mini-swe-agent's agents/default.py. The method names follow the original;
/// the sequential loop is a coroutine, and upstream's exceptions become Flow.

#ifndef MINISWE_HARNESS_MINI_DEFAULT_AGENT_H_
#define MINISWE_HARNESS_MINI_DEFAULT_AGENT_H_

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "base/types/expected.h"
#include "base/values.h"
#include "miniswe/async/stop_signal.h"
#include "miniswe/async/task.h"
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
    kCancelled,    ///< end of input: the run ends with exit_status Cancelled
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
  /// One turn of the agent: Query(), then ExecuteActions() on the reply. Upstream's
  /// `execute_actions(query())`.
  async::Task<std::optional<Flow>> Step();

  /// Gets the model's next reply.
  ///
  /// Checks the step, cost and time limits, then sends the history to the model, retrying
  /// transient errors with backoff. Returns either the reply, already added to the
  /// history and holding the commands in `extra.actions`, or a Flow saying why there is
  /// none.
  virtual async::Task<base::expected<base::DictValue, Flow>> Query();

  virtual async::Task<std::optional<Flow>> ExecuteActions(base::DictValue message);
  virtual void AddMessages(base::ListValue messages);
  virtual std::string AgentType() const;

  void AddMessage(base::DictValue message);
  /// One observation per action; actions without output are marked as not executed.
  void AddObservations(const base::DictValue& message, const std::vector<CommandOutput>& outputs);
  static std::vector<Action> ActionsOf(const base::DictValue& message);

  /// Runs the actions one after another; stops at a submission or an interruption.
  /// Does not add observations.
  async::Task<std::pair<std::vector<CommandOutput>, std::optional<Flow>>> RunActions(
      std::vector<Action> actions);

  /// Destroys the run coroutine, if any, while the members it uses are still alive.
  void ResetRun();

  AgentConfig config_;
  SEQUENCE_CHECKER(sequence_checker_);
  /// Soft stop of the current model request, retry wait or command. Empty between steps.
  std::optional<async::StopSignal> operation_;

 private:
  base::DictValue Info() const;  ///< the "info" object of the trajectory
  async::Task<void> RunLoop();
  /// Records |flow| and saves. True when the last message is an exit.
  bool RecordStep(std::optional<Flow> flow);
  void Finish();
  openai::ChatCompletionRequest BuildRequest() const;
  std::optional<Flow> ReachedLimit() const;
  base::TimeDelta Backoff(int attempt) const;
  base::expected<base::DictValue, Flow> UseReply(openai::CompletionResult result);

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
  double cost_ = 0;
  bool cost_reported_ = false;
  int64_t prompt_tokens_ = 0;
  int64_t completion_tokens_ = 0;
  int n_calls_ = 0;
  int n_consecutive_format_errors_ = 0;
  const base::TimeTicks start_time_ = base::TimeTicks::Now();
  std::string save_error_;

  base::WeakPtrFactory<DefaultAgent> weak_factory_{this};
  /// Declared last so that, if the destructor body did not reset it, it is destroyed
  /// before the members the coroutine uses.
  async::Task<void> run_;
};

}  // namespace miniswe::mini

#endif  // MINISWE_HARNESS_MINI_DEFAULT_AGENT_H_
