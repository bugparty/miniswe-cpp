// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_ENVIRONMENT_EXECUTION_HANDLE_H_
#define MINISWE_ENVIRONMENT_EXECUTION_HANDLE_H_

namespace miniswe::environment {

/// Cancellation handle of one execution.
///
/// The handle is weak: destroying it does NOT cancel the execution, and the handle may
/// outlive the execution or the Environment (Cancel() is then a no-op). Cancel() must be
/// called on the sequence that created the Environment. It is idempotent, safe to call
/// from inside an output callback, never invokes the completion callback synchronously,
/// and has no effect once the execution's terminal reason is decided.
class ExecutionHandle {
 public:
  virtual ~ExecutionHandle() = default;
  virtual void Cancel() = 0;
};

}  // namespace miniswe::environment

#endif  // MINISWE_ENVIRONMENT_EXECUTION_HANDLE_H_
