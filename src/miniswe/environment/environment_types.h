// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_ENVIRONMENT_ENVIRONMENT_TYPES_H_
#define MINISWE_ENVIRONMENT_ENVIRONMENT_TYPES_H_

#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/process/process_handle.h"
#include "base/time/time.h"

namespace miniswe::environment {

/// One command to run in a fresh Bash process. Every optional field falls back to the
/// Environment's configured default; there is no other fallback (an invalid working
/// directory is an error, never replaced by some other directory).
struct CommandRequest {
  /// Bash command text, passed as the single argument of `bash -c`.
  std::string command;
  /// Absolute path of an existing directory.
  std::optional<base::FilePath> working_directory;
  /// Explicit overrides, applied on top of the filtered inherited environment.
  std::map<std::string, std::string> environment;
  /// Deadline measured from the moment the process was launched. Must be positive
  /// when set. Unset = the environment default (which may be "no deadline").
  std::optional<base::TimeDelta> timeout;
  /// Capture limits. 0 captures nothing (output is still drained and counted).
  std::optional<size_t> max_stdout_bytes;
  std::optional<size_t> max_stderr_bytes;
  /// Hand all output to the output callback and capture none of it. The capture limits
  /// then do not apply; for callers that need more than a prefix of the output.
  bool stream_only = false;
  /// Time between SIGTERM and SIGKILL when terminating (timeout or cancellation).
  std::optional<base::TimeDelta> termination_grace;
};

enum class OutputStream { kStdout, kStderr };

/// A piece of output as read from the pipe. Not line aligned, not necessarily valid
/// UTF-8. Order is preserved within one stream only.
struct OutputChunk {
  OutputStream stream = OutputStream::kStdout;
  std::string data;
};

enum class ExecutionStatus {
  kExited,         ///< exit_code is set (it may be non-zero: that is not a failure here)
  kSignaled,       ///< termination_signal is set; the command died by itself
  kLaunchFailed,   ///< fork/exec or setup failed; os_error may be set; no exit code
  kTimedOut,       ///< the deadline fired first; exit_code/termination_signal if known
  kCancelled,      ///< Cancel() (or environment destruction) came first
  kInternalError,  ///< infrastructure failure
  kInvalidRequest, ///< rejected by validation; nothing was started
  kRejected,       ///< rejected by the concurrency limit; nothing was started
};
const char* ExecutionStatusToString(ExecutionStatus status);

struct ExecutionMetrics {
  base::ProcessId pid = 0;
  /// From Execute() to the moment the process exists.
  base::TimeDelta launch_duration;
  std::optional<base::TimeDelta> time_to_first_stdout;  ///< since launch
  std::optional<base::TimeDelta> time_to_first_stderr;
  /// Launch to the observation of the main process' exit (unset if never observed).
  std::optional<base::TimeDelta> process_runtime;
  /// Exit (or termination request) to completion: draining and cleanup.
  base::TimeDelta cleanup_duration;
  /// Execute() to completion callback.
  base::TimeDelta total_duration;
};

struct CommandResult {
  ExecutionStatus status = ExecutionStatus::kInternalError;

  /// Real wait status of the direct Bash process, when it was observed. For kTimedOut
  /// and kCancelled they describe how the process ended (normally SIGTERM/SIGKILL).
  std::optional<int> exit_code;
  std::optional<int> termination_signal;

  /// Bounded captures (prefix of each stream).
  std::string stdout_data;
  std::string stderr_data;
  uint64_t stdout_bytes_received = 0;
  uint64_t stderr_bytes_received = 0;
  bool stdout_truncated = false;
  bool stderr_truncated = false;

  /// True if output descriptors were still open (held by descendants) when the bounded
  /// drain period ended; later output of those descendants was not captured.
  bool output_drain_incomplete = false;

  base::TimeDelta duration;  ///< same as metrics.total_duration
  ExecutionMetrics metrics;

  std::string error_message;  ///< human readable; never contains the environment
  int os_error = 0;           ///< errno, when one applies

  bool ok() const { return status == ExecutionStatus::kExited && exit_code == 0; }
};

using OutputCallback = base::RepeatingCallback<void(const OutputChunk&)>;
using ExecutionCallback = base::OnceCallback<void(CommandResult)>;

}  // namespace miniswe::environment

#endif  // MINISWE_ENVIRONMENT_ENVIRONMENT_TYPES_H_
