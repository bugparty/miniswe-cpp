// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A conversation between the user and the pi agent: asks before tools run, shows what
/// happens and takes the next message. The counterpart of mini::InteractiveAgent.

#ifndef MINISWE_HARNESS_PI_SESSION_H_
#define MINISWE_HARNESS_PI_SESSION_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/task/sequenced_task_runner.h"
#include "miniswe/harness/common/user_io.h"
#include "miniswe/harness/pi/agent.h"
#include "miniswe/harness/pi/commands.h"
#include "miniswe/harness/pi/session_store.h"
#include "miniswe/harness/pi/session_view.h"
#include "miniswe/harness/pi/skills.h"
#include "miniswe/harness/pi/system_prompt.h"

namespace miniswe::pi {

struct SessionOptions {
  bool yolo = false;  ///< run tool calls without asking
  /// Ask for the next message when the agent stops.
  bool follow_up = true;
  /// Whether the user may be asked for new limits when they are exceeded.
  bool prompt_for_new_limits = false;
  /// When a limit ended the run and the user is not asked for new ones: tell them
  /// (Notice::Kind::kLimitsExceeded) and ask for the next message, instead of ending. The
  /// next run may hit the limit at once.
  bool stay_after_limits = false;
  /// Where /new saves the next conversation; empty: it is not saved.
  base::FilePath sessions;
  /// The user can type while the agent works: messages are shown when the agent takes
  /// them, and queued ones are sent instead of asking for the next.
  bool live_input = false;
  /// A level of /thinking, or "default", from the start; nullopt: default. It is not
  /// checked against the server.
  std::optional<std::string> thinking;
};

/// Lives on one sequence, with the client and the environment, which must outlive it. What
/// it shows and asks goes through a SessionView; the session keeps the state.
///
/// Without asking, only `read` of a file inside the working directory runs. That check is
/// a courtesy, not a sandbox.
class Session {
 public:
  using DoneCallback = base::OnceCallback<void(RunResult)>;

  /// How a message that is typed while the agent works is delivered.
  enum class Delivery {
    kSteer,     ///< after the running tools, before the next request
    kFollowUp,  ///< when the agent would otherwise stop
  };
  /// What the session has asked the user and not yet been answered.
  enum class Waiting { kNothing, kMessage, kApproval, kLimit };

  /// |command| supplies the working directory, which must be set, and bash's settings.
  /// |config|'s system prompt is replaced by one built from the tools,
  /// |context_files| and |skills|. |home| is what "~" means to the tools.
  Session(openai::ChatCompletionClient* client,
          environment::Environment* environment,
          openai::ChatCompletionRequest model,
          environment::CommandRequest command,
          AgentConfig config,
          SessionOptions options,
          const std::vector<ContextFile>& context_files,
          const std::string& home,
          std::unique_ptr<SessionView> view,
          std::vector<Skill> skills = {});
  /// The terminal's and the plain mode's text: a TextView over |io|.
  Session(openai::ChatCompletionClient* client,
          environment::Environment* environment,
          openai::ChatCompletionRequest model,
          environment::CommandRequest command,
          AgentConfig config,
          SessionOptions options,
          const std::vector<ContextFile>& context_files,
          const std::string& home,
          harness::UserIO io,
          std::vector<Skill> skills = {});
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

  /// For the live terminal, where the user types at any time. A line typed while no message
  /// is asked for (also while a question about approval or limits is open: it does not
  /// answer that). /h, /y, /c, /session and /thinking act at once; anything else is queued,
  /// and while a /compact runs both kinds are steering. Returns false, with nothing queued,
  /// if the text is empty, the conversation is over or a message is asked for (that line is
  /// its answer), and for /compact, /new and /resume, which need an idle agent; for those
  /// the user was told.
  bool Send(std::string text, Delivery delivery);
  /// Takes the first message that equals |text| back out of the queue it was put in, as
  /// TakeQueued() does for all; the others keep their order. A kSteer message is looked for
  /// among the steering ones; a kFollowUp one among the follow-ups and then the steering
  /// ones, as Send() puts it there while a compaction runs. False if there is none.
  bool Unqueue(Delivery delivery, const std::string& text);
  /// What waits in the queue, steering first; empties it.
  std::vector<std::string> TakeQueued();
  /// Stops the run or the compaction and returns to the message prompt. At an approval or
  /// a question about limits that question is withdrawn: an answer that arrives later is
  /// ignored. Nothing at the message prompt or after the end, nor while a file is being read
  /// for /resume. Queued messages stay. Interrupt() keeps its meaning for the plain mode.
  void Stop();

  /// What the user is being asked; already set when UserIO::ask runs, kNothing again when
  /// the answer was taken or the question withdrawn.
  Waiting waiting() const { return waiting_; }
  /// A /compact or an automatic compaction is running.
  bool compacting() const { return compacting_ || compaction_active_; }
  /// Not finished and not waiting for a message: the agent works, or a question about
  /// approval or limits is open.
  bool busy() const { return done_ && !cancelled_ && waiting_ != Waiting::kMessage; }
  /// |changed| runs after what the user sees changed: an event, a question or its end, a
  /// mode, the queue, a compaction. The state is consistent then and the getters may be
  /// called. It runs on the session's sequence, possibly from inside the agent's events,
  /// so it must not destroy the session or call Send(), Stop() or TakeQueued(); post a task
  /// for that. Before Run().
  void SetChangeCallback(base::RepeatingClosure changed);

  /// The latest 20 conversations of the working directory without the present one, newest
  /// first. Empty while one is being opened, and when conversations are not saved. |done|
  /// runs asynchronously on this sequence, after any list or opening that was asked for
  /// before. It is dropped, not run, if the session is destroyed first.
  void ListOthers(base::OnceCallback<void(std::vector<SessionInfo>)> done);
  /// "default" and the levels to offer for /thinking, as the server tells: it is asked the
  /// first time, and not before. Callers while it is being asked are all answered. |done|
  /// runs asynchronously, also when the answer is known; it is dropped if the session is
  /// destroyed first.
  void ThinkingLevels(base::OnceCallback<void(std::vector<std::string>)> done);
  /// "default", or a level as the user names it: off, minimal, low, medium, high, xhigh, max.
  const std::string& thinking() const { return thinking_; }
  /// A file is being opened for /resume. busy() is true and Stop() does nothing; Interrupt()
  /// and Cancel() end the conversation, and the result of the opening is dropped.
  bool resuming() const { return resuming_; }

  const Agent& agent() const { return *agent_; }
  /// What the next request needs, as Agent::ContextTokens(); not free: ask only when the
  /// history changed.
  int64_t ContextTokens() { return agent_->ContextTokens(); }
  bool yolo() const { return options_.yolo; }
  /// What /y and /c do: runs tool calls without asking, or asks again; tells the user.
  void SetYolo(bool yolo);
  /// What /thinking LEVEL does: a level from ThinkingLevels() or all of them if those are
  /// not known yet; otherwise the user is told which there are.
  void SetThinking(const std::string& level);
  /// For tests: |hook| runs on the thread pool before the file of a `write` is looked at,
  /// so that a test can hold the look open. Set it while no session runs; null clears it.
  static void SetWriteLookHookForTesting(base::RepeatingClosure hook);
  /// The working directory.
  const std::string& cwd_path() const { return cwd_.value(); }
  /// The skills loaded for this session, in discovery order.
  const std::vector<Skill>& skills() const { return skills_; }

 private:
  /// Marks that |waiting| is asked, and wraps |then| as the answer: it is dropped if the
  /// question is withdrawn.
  Input Answering(Waiting waiting, Input then);
  void AskLine(const std::string& prompt, Input then);
  /// Tells the user |text|, which may be several lines.
  void Info(std::string text);
  void Notify(Notice::Kind kind,
              std::string text,
              Notice::Compaction compaction = Notice::Compaction::kNone);
  void OnAnswer(Input then, std::optional<std::string> line);
  /// Handles /h, /y and /c. Returns true if |line| was one of them.
  bool Command(const std::string& line);
  /// Handles /session and /thinking. Returns false if |command| is neither. With |then_ask|,
  /// the next message is asked for when it is done: the answer may take a moment.
  bool Inform(const CommandLine& command, bool then_ask);
  std::string HelpText() const;
  /// Where the conversation is saved and how large it is.
  void ShowSession();
  void ShowThinking(bool then_ask);
  void OnLevelsShown(bool then_ask, std::vector<std::string> levels);
  void OnModelInfo(std::optional<openai::ModelInfo> info);
  void AnswerLevels(base::OnceCallback<void(std::vector<std::string>)> done);
  void AnswerList(base::OnceCallback<void(std::vector<SessionInfo>)> done,
                  std::vector<SessionInfo> sessions);
  /// /resume: |id| may be empty or the start of one.
  void Resume(const std::string& id);
  void OnListed(std::vector<SessionInfo> sessions);
  /// What the opening of a file for /resume gives: the store, or what to tell the user.
  struct Opened {
    std::unique_ptr<SessionStore> store;
    std::string error;
  };
  /// Finds the conversation |id| names below |root|, refuses the |present| one before any
  /// descriptor of it is opened (closing one would let go of its lock) and one that was held
  /// in another directory than |cwd|, and opens it. Blocks: for Files().
  static Opened OpenForResume(base::FilePath root,
                              std::string id,
                              base::FilePath present,
                              base::FilePath cwd);
  void OnResumed(Opened opened);
  /// The sequence on which files are read, one at a time and in order.
  base::SequencedTaskRunner* Files();
  /// Writes an entry of the history to the store; tells the user once if that fails.
  void OnEntry(const base::DictValue& entry);
  /// /new: a conversation that has nothing to do with the one before, in a file of its own.
  void StartNew();
  /// The question that is open is given up; its answer will not be taken.
  void Withdraw();
  bool HasQueued() const;
  /// Tells the change callback.
  void Changed();

  void Approve(const Tool& tool, const base::DictValue& arguments,
               base::OnceCallback<void(Approval)> reply);
  void OnReadChecked(ApprovalRequest request,
                     base::OnceCallback<void(Approval)> reply,
                     bool inside);
  void OnWriteChecked(ApprovalRequest request,
                      base::OnceCallback<void(Approval)> reply,
                      WriteTarget target);
  void AskApproval(ApprovalRequest request, base::OnceCallback<void(Approval)> reply);
  /// |request| is the one that was asked, which a kCommand answer asks again.
  void OnApprovalAnswer(std::unique_ptr<ApprovalRequest> request,
                        base::OnceCallback<void(Approval)> reply,
                        ApprovalAnswer answer);
  void OnEvent(const Event& event);
  void OnEventInner(const Event& event);

  Agent::DoneCallback RunDone();
  void OnRunDone(RunResult result);
  void AskMessage();
  void OnMessage(std::optional<std::string> line);
  void OnCompactDone();
  void AskLimits();
  /// Which limit was reached and what the run has used.
  std::string LimitsText(RunResult::Status status) const;
  void Finish(RunResult result);

  SessionOptions options_;
  const raw_ptr<openai::ChatCompletionClient> client_;
  const std::string model_name_;
  const std::unique_ptr<SessionView> view_;
  const base::FilePath cwd_;
  const std::string home_;
  std::vector<Skill> skills_;
  std::unique_ptr<Agent> agent_;
  std::unique_ptr<SessionStore> store_;
  bool resumed_ = false;     ///< SetStore() gave a conversation: Run() shows it
  bool write_told_ = false;  ///< the user knows that |store_| failed
  DoneCallback done_;
  RunResult last_;
  bool cancelled_ = false;
  bool asking_ = false;
  Waiting waiting_ = Waiting::kNothing;
  bool compaction_active_ = false;  ///< between kCompactionStart and kCompactionEnd
  bool stop_requested_ = false;     ///< Stop() came after the agent stopped, before OnRunDone()
  bool notifying_ = false;          ///< in the change callback
  base::RepeatingClosure change_;
  bool compacting_ = false;         ///< a /compact is running
  bool compact_interrupted_ = false;  ///< and Ctrl+C was pressed meanwhile
  std::string current_call_id_;  ///< the call that was announced last: the one to approve
  scoped_refptr<base::SequencedTaskRunner> files_;
  bool resuming_ = false;   ///< a file is being opened
  bool fetching_ = false;   ///< a list for the > prompt is being got, after which it asks
  std::string thinking_ = "default";
  std::optional<std::vector<std::string>> levels_;  ///< what the server takes; once known
  bool levels_asked_ = false;
  std::vector<base::OnceCallback<void(std::vector<std::string>)>> level_waiters_;

  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<Session> ask_factory_{this};  ///< answers to pending prompts
  base::WeakPtrFactory<Session> weak_factory_{this};
};

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_SESSION_H_
