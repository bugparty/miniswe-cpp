// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The pi harness as an agent of the Agent Client Protocol (version 2): the client sends
/// `session/new`, `session/prompt` and the rest over a pair of descriptors, a
/// `pi::Session` does the work, and what it shows and asks becomes `session/update`
/// notifications and `session/request_permission` requests.

#ifndef MINISWE_CLI_PI_ACP_H_
#define MINISWE_CLI_PI_ACP_H_

#include <memory>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/task/sequenced_task_runner.h"
#include "base/values.h"
#include "miniswe/acp/connection.h"
#include "miniswe/harness/pi/session.h"
#include "miniswe/harness/pi/session_store.h"
#include "miniswe/harness/pi/session_view.h"
#include "miniswe/harness/pi/skills.h"
#include "miniswe/harness/pi/system_prompt.h"

namespace miniswe::cli {

/// Lives on one sequence. One session is open at a time; `session/new` and `session/resume`
/// close the one before it. Model output and everything from the client is untrusted: a
/// tool call runs only when the client allows it (or the session is in yolo mode), and a
/// broken connection or an answer that is not understood never counts as consent.
class PiAcp {
 public:
  /// Makes a session for |cwd| (absolute, existing); |store| is null for a new one that is
  /// not saved. The session reports to |view|, which it owns.
  using Factory = base::RepeatingCallback<std::unique_ptr<pi::Session>(
      const base::FilePath& cwd,
      std::unique_ptr<pi::SessionStore> store,
      std::vector<pi::ContextFile> context_files,
      std::vector<pi::Skill> skills,
      std::unique_ptr<pi::SessionView> view)>;
  /// Reads the context files (AGENTS.md and the like) for |cwd|. Runs on a thread pool
  /// thread, where it may block, and so from any thread at the same time. May be null.
  using ContextLoader = base::RepeatingCallback<pi::ContextFiles(const base::FilePath& cwd)>;
  /// Reads the skills for |cwd|, on the same kind of thread as ContextLoader. May be null.
  using SkillLoader = base::RepeatingCallback<pi::Skills(const base::FilePath& cwd)>;

  /// Speaks on |in_fd| and |out_fd|, which stay the caller's and must outlive this object.
  /// New conversations are saved below |sessions_root| (none if it is empty). |version| is
  /// what `initialize` tells.
  PiAcp(int in_fd, int out_fd, Factory factory, ContextLoader context_loader,
        SkillLoader skill_loader, base::FilePath sessions_root, std::string version);
  ~PiAcp();
  PiAcp(const PiAcp&) = delete;
  PiAcp& operator=(const PiAcp&) = delete;

  /// Runs until the connection closes and the session that was open has stopped (a command
  /// that it ran is stopped); then |done| runs with exit code 0, from a posted task. Call
  /// once.
  void Run(base::OnceCallback<void(int)> done);

  /// As if the connection had ended: the session is stopped and |done| runs. For a signal.
  void Shutdown();

 private:
  class View;
  struct Active;
  struct Created;
  struct Opened;

  base::DictValue Initialize(const base::DictValue& params);
  void OnRequest(const std::string& method, base::DictValue params, acp::Reply reply);
  void OnNotification(const std::string& method, base::DictValue params);

  void NewSession(base::DictValue params, acp::Reply reply);
  void OnCreated(base::FilePath cwd, acp::Reply reply, Created created);
  /// |request_id| is the id of the request, for a `$/cancel_request` that follows.
  void Prompt(base::DictValue params, acp::Reply reply, base::Value request_id);
  /// The client withdraws the request |id|: a prompt that waits in the queue is taken out
  /// and answered with `-32800`; one that the session has taken is left alone.
  void OnCancelRequest(const base::Value& id);
  void ListSessions(base::DictValue params, acp::Reply reply);
  void OnListed(acp::Reply reply, std::vector<pi::SessionInfo> sessions);
  void ResumeSession(base::DictValue params, acp::Reply reply);
  /// The saved session was found (or not); the open one is closed and the file opened.
  void OnLocated(bool replay, acp::Reply reply, Opened located);
  void OnOpened(bool replay, acp::Reply reply, Opened opened);
  /// |same|: the directory of the request is the one of the open session |generation|.
  void OnOpenChecked(uint64_t generation, bool replay, acp::Reply reply, bool same);
  /// A `session/new` or `session/resume` is over; what waited for it goes on.
  void FinishCreating();
  /// A `session/new` or `session/resume` ends with the error |code|: it is over, |reply|
  /// tells the client, and the process leaves if it was only waiting for this.
  void AbortCreating(acp::Reply reply, int code, std::string message);
  /// AbortCreating() with "shutting down" if the connection has ended; true then, and
  /// |reply| is used.
  bool AbortCreatingIfClosing(acp::Reply& reply);
  /// Starts the session that |store| (if any) holds and makes it the open one. It tells
  /// the client what it replays of its history, with |replay|, before this returns.
  View* StartSession(const base::FilePath& cwd,
                     std::string id,
                     std::unique_ptr<pi::SessionStore> store,
                     std::vector<pi::ContextFile> context_files,
                     std::vector<pi::Skill> skills,
                     bool replay);
  /// The sequence on which session files are listed and opened, one at a time.
  base::SequencedTaskRunner* Files();
  void Cancel(const base::DictValue& params);
  void CloseSession(base::DictValue params, acp::Reply reply);
  void SetConfigOption(base::DictValue params, acp::Reply reply);

  /// The open session if |params| names it; otherwise |reply| is given `-32002` (or
  /// `-32602` if there is no id) and this returns null.
  Active* Find(const base::DictValue& params, acp::Reply* reply);
  /// As `session/close`; |then| runs, asynchronously, when the session is gone (at once if
  /// there is none).
  void CloseActive(base::OnceClosure then);
  void OnActiveIdle(uint64_t generation);
  /// Destroys the session; returns what waited for it to be idle (to run with RunAll()).
  std::vector<base::OnceClosure> DestroyActive();
  static void RunAll(std::vector<base::OnceClosure> closures);
  void OnSessionDone(uint64_t generation, pi::RunResult result);
  void MaybeExit();

  const int in_fd_;
  const int out_fd_;
  const Factory factory_;
  const ContextLoader context_loader_;
  const SkillLoader skill_loader_;
  const base::FilePath sessions_root_;
  const std::string version_;
  std::unique_ptr<acp::Connection> connection_;
  std::unique_ptr<Active> active_;
  uint64_t next_generation_ = 1;
  bool creating_ = false;         ///< a `session/new` is being served
  bool closing_ = false;          ///< the connection ended: the process is on its way out
  bool exited_ = false;
  base::OnceCallback<void(int)> done_;
  scoped_refptr<base::SequencedTaskRunner> files_;
  /// Requests that must not run while a session is being created or opened.
  std::vector<base::OnceClosure> deferred_;

  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<PiAcp> weak_factory_{this};
};

}  // namespace miniswe::cli

#endif  // MINISWE_CLI_PI_ACP_H_
