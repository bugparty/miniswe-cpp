// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_ENVIRONMENT_ENVIRONMENT_H_
#define MINISWE_ENVIRONMENT_ENVIRONMENT_H_

#include <memory>

#include "miniswe/environment/environment_types.h"
#include "miniswe/environment/execution_handle.h"

namespace miniswe::environment {

/// Runs commands supplied by the caller. It does not interpret model output, decide
/// whether a command is allowed, or talk to any LLM provider.
///
/// Sequence: an Environment lives on the sequence that created it (which must run an IO
/// message pump with a base::FileDescriptorWatcher in scope for LocalEnvironment). All
/// calls and all callbacks happen on that sequence.
///
/// Execute(): every call produces exactly one |on_complete| call, including rejected
/// and invalid requests. |on_complete| is never called before Execute() returns.
/// |on_output| may be null; it is called repeatedly, on the same sequence, as output
/// arrives, before |on_complete|, never after.
///
/// Destroying the Environment cancels every active execution: process groups are
/// killed, direct children are reaped, and each |on_complete| runs synchronously inside
/// the destructor with status kCancelled. Handles stay valid objects but do nothing.
class Environment {
 public:
  virtual ~Environment() = default;

  virtual std::unique_ptr<ExecutionHandle> Execute(CommandRequest request,
                                                   OutputCallback on_output,
                                                   ExecutionCallback on_complete) = 0;
};

}  // namespace miniswe::environment

#endif  // MINISWE_ENVIRONMENT_ENVIRONMENT_H_
