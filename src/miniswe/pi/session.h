// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A conversation between the user and the pi agent: asks before tools run, shows what
/// happens and takes the next message. The counterpart of agent::InteractiveAgent.

#ifndef MINISWE_PI_SESSION_H_
#define MINISWE_PI_SESSION_H_

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "miniswe/agent/interactive_agent.h"
#include "miniswe/pi/agent.h"
#include "miniswe/pi/session_store.h"
#include "miniswe/pi/system_prompt.h"

namespace miniswe::pi {

struct SessionOptions {
  bool yolo = false;  ///< run tool calls without asking
  /// Ask for the next message when the agent stops.
  bool follow_up = true;
  /// Whether the user may be asked for new limits when they are exceeded.
  bool prompt_for_new_limits = false;
  /// Where /new saves the next conversation; empty: it is not saved.
  base::FilePath sessions;
};

/// Lives on one sequence, with the client and the environment, which must outlive it.
///
/// Without asking, only `read` of a file inside the working directory runs. That check is
/// a courtesy, not a sandbox.
class Session {
 public:
  using DoneCallback = base::OnceCallback<void(RunResult)>;

  /// |command| supplies the working directory, which must be set, and bash's settings.
  /// |config|'s system prompt is replaced by one built from the tools and
  /// |context_files|. |home| is what "~" means to the tools.
  Session(openai::ChatCompletionClient* client,
          environment::Environment* environment,
          openai::ChatCompletionRequest model,
          environment::CommandRequest command,
          AgentConfig config,
          SessionOptions options,
          const std::vector<ContextFile>& context_files,
          const std::string& home,
          agent::UserIO io);
  /// A conversation still running ends here, with kAborted.
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  /// Saves the conversation in |store|, and continues the one that it holds: its history
  /// is the agent's, and Run() first shows where it stands. Before Run(), once.
  void SetStore(std::unique_ptr<SessionStore> store);
  /// Where the conversation is saved; null if it is not. /new replaces it.
  const SessionStore* store() const { return store_.get(); }

  /// Runs |task| and, with follow_up, the messages that the user types afterwards. Call
  /// once. With no |task| it goes straight to the > prompt. |done| runs once,
  /// asynchronously, with the outcome of the last run.
  void Run(std::string task, DoneCallback done);
  /// Ctrl+C: stops the running agent and returns to the prompt; at a prompt, quits.
  void Interrupt();
  /// Ends the conversation.
  void Cancel();

  const Agent& agent() const { return *agent_; }
  bool yolo() const { return options_.yolo; }

 private:
  using Input = base::OnceCallback<void(std::optional<std::string>)>;

  void Ask(const std::string& prompt, Input then);
  void OnAnswer(Input then, std::optional<std::string> line);
  /// Handles /h, /y and /c. Returns true if |line| was one of them.
  bool Command(const std::string& line);
  /// Writes an entry of the history to the store; tells the user once if that fails.
  void OnEntry(const base::DictValue& entry);
  /// The size of a resumed conversation, its last question and the answer to it.
  void ShowResumed();
  /// /new: a conversation that has nothing to do with the one before, in a file of its own.
  void StartNew();
  void Print(std::string text);
  /// Ends the line that streamed text may have left open.
  void EndLine();

  void Approve(const Tool& tool, const base::DictValue& arguments,
               base::OnceCallback<void(Approval)> reply);
  void OnReadChecked(std::string path, base::OnceCallback<void(Approval)> reply, bool inside);
  void AskApproval(base::OnceCallback<void(Approval)> reply);
  void OnApprovalAnswer(base::OnceCallback<void(Approval)> reply,
                        std::optional<std::string> line);
  void OnEvent(const Event& event);

  Agent::DoneCallback RunDone();
  void OnRunDone(RunResult result);
  void AskMessage();
  void OnMessage(std::optional<std::string> line);
  void OnCompactDone();
  void AskLimits();
  void Finish(RunResult result);

  SessionOptions options_;
  const agent::UserIO io_;
  const base::FilePath cwd_;
  const std::string home_;
  std::unique_ptr<Agent> agent_;
  std::unique_ptr<SessionStore> store_;
  bool resumed_ = false;     ///< SetStore() gave a conversation: Run() shows it
  bool write_told_ = false;  ///< the user knows that |store_| failed
  DoneCallback done_;
  RunResult last_;
  bool cancelled_ = false;
  bool asking_ = false;
  bool compacting_ = false;         ///< a /compact is running
  bool compact_interrupted_ = false;  ///< and Ctrl+C was pressed meanwhile
  bool reply_open_ = false;  ///< text of the current reply was shown
  bool line_open_ = false;   ///< and it did not end with a newline
  std::map<std::string, std::string> call_labels_;  ///< by call id

  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<Session> ask_factory_{this};  ///< answers to pending prompts
  base::WeakPtrFactory<Session> weak_factory_{this};
};

}  // namespace miniswe::pi

#endif  // MINISWE_PI_SESSION_H_
