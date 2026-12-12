// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_ENVIRONMENT_LOCAL_LOCAL_ENVIRONMENT_H_
#define MINISWE_ENVIRONMENT_LOCAL_LOCAL_ENVIRONMENT_H_

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/environment.h"
#include "base/files/file_path.h"
#include "base/files/scoped_file.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "miniswe/environment/environment.h"

namespace miniswe::environment {

struct LocalEnvironmentConfig {
  /// Executed as `<bash_path> --noprofile --norc -c <command>`. Must be an executable file.
  std::string bash_path = "/bin/bash";
  /// Absolute directory used when a request has none. Empty = the working directory of
  /// the process at the time the LocalEnvironment is constructed (recorded, not tracked).
  base::FilePath default_working_directory;
  /// Zero = no deadline.
  base::TimeDelta default_timeout;
  size_t default_max_stdout_bytes = 1 << 20;
  size_t default_max_stderr_bytes = 1 << 20;
  /// SIGTERM -> SIGKILL delay used for timeout and cancellation.
  base::TimeDelta termination_grace = base::Seconds(2);
  /// How long output may keep arriving after the main process is gone (or after
  /// SIGKILL) before the pipes are closed by force.
  base::TimeDelta output_drain_grace = base::Milliseconds(500);
  /// How long to wait for a SIGKILLed process to disappear before handing its reaping
  /// to a background task and completing with an error message.
  base::TimeDelta kill_wait = base::Seconds(5);
  /// Executions beyond this are rejected (status kRejected), not queued.
  size_t max_concurrent_executions = 16;
  /// Names copied from the parent environment when set there. Everything else, notably
  /// API keys, is not inherited. See DefaultInheritedEnvironment().
  std::vector<std::string> inherited_environment_variables;
  /// Test hook: false uses a ThreadPool task instead of a pidfd to wait for exit.
  bool use_pidfd = true;

  LocalEnvironmentConfig();
};

/// PATH, HOME, USER, LOGNAME, LANG, LC_ALL, LC_CTYPE, TERM, TMPDIR, TZ.
std::vector<std::string> DefaultInheritedEnvironment();

/// Request values after defaults were applied.
struct ResolvedRequest {
  std::string command;
  base::FilePath working_directory;
  base::TimeDelta timeout;  ///< zero = none
  size_t max_stdout_bytes = 0;
  size_t max_stderr_bytes = 0;
  bool stream_only = false;
  base::TimeDelta termination_grace;
};

/// Returns an error message, or nullopt if valid.
std::optional<std::string> ValidateConfig(const LocalEnvironmentConfig& config);
/// Validates the request against |config| and fills |resolved|.
std::optional<std::string> ResolveRequest(const CommandRequest& request,
                                          const LocalEnvironmentConfig& config,
                                          const base::FilePath& fallback_working_directory,
                                          ResolvedRequest* resolved);
/// The environment of the child: inherited allowlisted variables (plus a default PATH if
/// the parent has none), then |overrides|. Nothing else.
std::map<std::string, std::string> BuildChildEnvironment(
    const LocalEnvironmentConfig& config,
    const std::map<std::string, std::string>& overrides,
    base::Environment& parent);

bool IsValidEnvironmentName(const std::string& name);

/// Runs each command in a fresh `bash -c` process in its own process group, on the
/// calling sequence, with the operating system permissions of the current user. It is
/// NOT a sandbox: see docs/environment.md.
///
/// Requirements: construct and use on a sequence that runs an IO message pump with a
/// base::FileDescriptorWatcher in scope. Destroy before that sequence stops.
class LocalEnvironment : public Environment {
 public:
  explicit LocalEnvironment(LocalEnvironmentConfig config = LocalEnvironmentConfig());
  ~LocalEnvironment() override;
  LocalEnvironment(const LocalEnvironment&) = delete;
  LocalEnvironment& operator=(const LocalEnvironment&) = delete;

  std::unique_ptr<ExecutionHandle> Execute(CommandRequest request,
                                           OutputCallback on_output,
                                           ExecutionCallback on_complete) override;

  class Execution;  ///< implementation detail

  /// Executions that were accepted and have not completed.
  size_t active_executions() const { return active_; }
  const LocalEnvironmentConfig& config() const { return config_; }

 private:

  std::unique_ptr<ExecutionHandle> Reject(ExecutionStatus status,
                                          std::string message,
                                          base::TimeTicks requested,
                                          ExecutionCallback on_complete);
  void Enqueue(ExecutionCallback callback, CommandResult result);
  void DrainReady();
  void ExecutionFinished(uint64_t id);
  void Remove(uint64_t id);

  SEQUENCE_CHECKER(sequence_checker_);
  const LocalEnvironmentConfig config_;
  const std::optional<std::string> config_error_;
  const base::FilePath fallback_working_directory_;
  base::ScopedFD dev_null_;
  std::unique_ptr<base::Environment> parent_environment_;
  uint64_t next_id_ = 1;
  size_t active_ = 0;
  std::map<uint64_t, std::unique_ptr<Execution>> executions_;
  std::deque<std::pair<ExecutionCallback, CommandResult>> ready_;
  bool drain_posted_ = false;
  base::WeakPtrFactory<LocalEnvironment> weak_factory_{this};
};

}  // namespace miniswe::environment

#endif  // MINISWE_ENVIRONMENT_LOCAL_LOCAL_ENVIRONMENT_H_
