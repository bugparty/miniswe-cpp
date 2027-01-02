// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_ENVIRONMENT_LOCAL_PROCESS_LIFECYCLE_H_
#define MINISWE_ENVIRONMENT_LOCAL_PROCESS_LIFECYCLE_H_

#include <optional>

#include "miniswe/environment/environment_types.h"

namespace miniswe::environment {

enum class LifecycleState {
  kCreated,
  kStarting,
  kRunning,      ///< process exists, no terminal reason yet
  kTerminating,  ///< a timeout or cancellation is being carried out
  kDraining,     ///< the main process is gone; reading what is left, then cleaning up
  kCompleted,
};
const char* LifecycleStateToString(LifecycleState state);

/// For a child before `execve` (async-signal-safe). An ignored signal stays ignored across
/// `execve`; a program that ignores `SIGPIPE` would pass that on to the commands.
/// `base::LaunchProcess` resets every signal on x86-64, but only a few on arm64.
void ResetSignalsToDefault();

/// The state machine of one execution, and the commit point of its terminal reason.
/// The reason is decided exactly once, by whichever of exit, timeout and cancellation
/// is observed first, and is never overwritten afterwards.
class ExecutionLifecycle {
 public:
  LifecycleState state() const { return state_; }
  bool completed() const { return state_ == LifecycleState::kCompleted; }

  /// Allowed: Created->Starting->{Running,Completed}; Running->{Terminating,Draining,
  /// Completed}; Terminating->{Draining,Completed}; Draining->Completed. Returns false
  /// (and changes nothing) for anything else, including leaving Completed.
  bool Transition(LifecycleState next);

  /// Commits |reason| if none is committed yet. Returns true if this call decided it.
  bool CommitReason(ExecutionStatus reason);
  const std::optional<ExecutionStatus>& reason() const { return reason_; }

  /// Exactly-once completion: true only for the first call.
  bool TryClaimCompletion();

 private:
  LifecycleState state_ = LifecycleState::kCreated;
  std::optional<ExecutionStatus> reason_;
  bool completion_claimed_ = false;
};

}  // namespace miniswe::environment

#endif  // MINISWE_ENVIRONMENT_LOCAL_PROCESS_LIFECYCLE_H_
