// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/environment/local/process_lifecycle.h"

#include <signal.h>

namespace miniswe::environment {

const char* LifecycleStateToString(LifecycleState state) {
  switch (state) {
    case LifecycleState::kCreated: return "created";
    case LifecycleState::kStarting: return "starting";
    case LifecycleState::kRunning: return "running";
    case LifecycleState::kTerminating: return "terminating";
    case LifecycleState::kDraining: return "draining";
    case LifecycleState::kCompleted: return "completed";
  }
  return "?";
}

void ResetSignalsToDefault() {
  for (int number = 1; number < NSIG; ++number) signal(number, SIG_DFL);
}

bool ExecutionLifecycle::Transition(LifecycleState next) {
  using S = LifecycleState;
  bool ok = false;
  switch (state_) {
    case S::kCreated: ok = next == S::kStarting; break;
    case S::kStarting: ok = next == S::kRunning || next == S::kCompleted; break;
    case S::kRunning:
      ok = next == S::kTerminating || next == S::kDraining || next == S::kCompleted;
      break;
    case S::kTerminating: ok = next == S::kDraining || next == S::kCompleted; break;
    case S::kDraining: ok = next == S::kCompleted; break;
    case S::kCompleted: ok = false; break;
  }
  if (ok) state_ = next;
  return ok;
}

bool ExecutionLifecycle::CommitReason(ExecutionStatus reason) {
  if (reason_) return false;
  reason_ = reason;
  return true;
}

bool ExecutionLifecycle::TryClaimCompletion() {
  if (completion_claimed_) return false;
  completion_claimed_ = true;
  return true;
}

}  // namespace miniswe::environment
