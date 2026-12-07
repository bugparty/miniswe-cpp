// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/environment/environment_types.h"

namespace miniswe::environment {

const char* ExecutionStatusToString(ExecutionStatus status) {
  switch (status) {
    case ExecutionStatus::kExited: return "exited";
    case ExecutionStatus::kSignaled: return "signaled";
    case ExecutionStatus::kLaunchFailed: return "launch_failed";
    case ExecutionStatus::kTimedOut: return "timed_out";
    case ExecutionStatus::kCancelled: return "cancelled";
    case ExecutionStatus::kInternalError: return "internal_error";
    case ExecutionStatus::kInvalidRequest: return "invalid_request";
    case ExecutionStatus::kRejected: return "rejected";
  }
  return "?";
}

}  // namespace miniswe::environment
