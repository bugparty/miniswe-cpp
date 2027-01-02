// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/environment/local/local_environment.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "base/files/file_descriptor_watcher_posix.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/posix/eintr_wrapper.h"
#include "base/process/launch.h"
#include "base/process/process.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/timer/timer.h"
#include "miniswe/environment/local/output_collector.h"
#include "miniswe/environment/local/process_lifecycle.h"

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif

namespace miniswe::environment {
namespace {

constexpr size_t kMaxCommandBytes = 128 * 1024 - 1;  ///< one execve argument (MAX_ARG_STRLEN)
constexpr size_t kMaxCaptureBytes = size_t{1} << 30;
constexpr size_t kReadChunk = 64 * 1024;
constexpr int kMaxReadsPerWakeup = 16;  ///< fairness between streams and executions
const char kDefaultPath[] = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

std::string ErrnoMessage(int err) { return std::string(std::strerror(err)); }

/// Runs on a ThreadPool thread: returns when |pid| has terminated, without reaping it.
bool BlockingWaitForExit(pid_t pid) {
  siginfo_t info = {};
  int rv;
  do {
    rv = waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOWAIT);
  } while (rv != 0 && errno == EINTR);
  return rv == 0;
}

void BlockingReap(pid_t pid) {
  int status = 0;
  HANDLE_EINTR(waitpid(pid, &status, 0));
}

/// Runs in the child between `fork` and `execve`. An ignored signal stays ignored across
/// `execve`; a program that ignores `SIGPIPE` would pass that on to the commands.
/// `base::LaunchProcess` resets every signal on x86-64, but only a few on arm64.
class ResetSignals : public base::LaunchOptions::PreExecDelegate {
 public:
  void RunAsyncSafe() override {
    for (int number = 1; number < NSIG; ++number) signal(number, SIG_DFL);
  }
};

}  // namespace

LocalEnvironmentConfig::LocalEnvironmentConfig()
    : inherited_environment_variables(DefaultInheritedEnvironment()) {}

std::vector<std::string> DefaultInheritedEnvironment() {
  return {"PATH", "HOME", "USER", "LOGNAME", "LANG", "LC_ALL", "LC_CTYPE", "TERM", "TMPDIR", "TZ"};
}

bool IsValidEnvironmentName(const std::string& name) {
  if (name.empty()) return false;
  for (size_t i = 0; i < name.size(); ++i) {
    const char c = name[i];
    const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    const bool digit = c >= '0' && c <= '9';
    if (!(alpha || (digit && i > 0))) return false;
  }
  return true;
}

std::optional<std::string> ValidateConfig(const LocalEnvironmentConfig& config) {
  if (config.bash_path.empty() || config.bash_path.find('\0') != std::string::npos)
    return "bash_path is empty or contains NUL";
  if (config.max_concurrent_executions == 0) return "max_concurrent_executions must be positive";
  if (config.default_timeout < base::TimeDelta()) return "default_timeout is negative";
  if (config.termination_grace < base::TimeDelta() || config.termination_grace > base::Seconds(600))
    return "termination_grace must be within [0, 600 s]";
  if (config.output_drain_grace < base::TimeDelta() || config.output_drain_grace > base::Seconds(600))
    return "output_drain_grace must be within [0, 600 s]";
  if (config.kill_wait <= base::TimeDelta()) return "kill_wait must be positive";
  if (config.default_max_stdout_bytes > kMaxCaptureBytes ||
      config.default_max_stderr_bytes > kMaxCaptureBytes)
    return "default capture limit exceeds 1 GiB";
  if (!config.default_working_directory.empty() && !config.default_working_directory.IsAbsolute())
    return "default_working_directory must be absolute";
  for (const auto& name : config.inherited_environment_variables)
    if (!IsValidEnvironmentName(name)) return "invalid inherited environment variable name";
  return std::nullopt;
}

std::optional<std::string> ResolveRequest(const CommandRequest& request,
                                          const LocalEnvironmentConfig& config,
                                          const base::FilePath& fallback_working_directory,
                                          ResolvedRequest* resolved) {
  if (request.command.empty()) return "command is empty";
  if (request.command.find('\0') != std::string::npos) return "command contains a NUL character";
  if (request.command.size() > kMaxCommandBytes)
    return "command is longer than " + std::to_string(kMaxCommandBytes) + " bytes";

  for (const auto& [name, value] : request.environment) {
    if (!IsValidEnvironmentName(name)) return "invalid environment variable name";
    if (value.find('\0') != std::string::npos)
      return "environment variable value contains a NUL character";
  }

  base::FilePath dir = request.working_directory.value_or(config.default_working_directory);
  if (dir.empty()) dir = fallback_working_directory;
  if (dir.value().find('\0') != std::string::npos) return "working directory contains a NUL character";
  if (!dir.IsAbsolute()) return "working directory must be an absolute path";
  if (dir.ReferencesParent()) return "working directory must not contain '..'";
  if (!base::DirectoryExists(dir)) return "working directory does not exist or is not a directory";
  if (access(dir.value().c_str(), X_OK) != 0)
    return "working directory is not accessible: " + ErrnoMessage(errno);

  const base::TimeDelta timeout = request.timeout.value_or(config.default_timeout);
  if (request.timeout && *request.timeout <= base::TimeDelta()) return "timeout must be positive";
  if (timeout > base::Hours(24)) return "timeout is longer than 24 hours";

  const size_t out = request.max_stdout_bytes.value_or(config.default_max_stdout_bytes);
  const size_t err = request.max_stderr_bytes.value_or(config.default_max_stderr_bytes);
  if (out > kMaxCaptureBytes || err > kMaxCaptureBytes) return "capture limit exceeds 1 GiB";

  const base::TimeDelta grace = request.termination_grace.value_or(config.termination_grace);
  if (grace < base::TimeDelta() || grace > base::Seconds(600))
    return "termination_grace must be within [0, 600 s]";

  resolved->command = request.command;
  resolved->working_directory = dir;
  resolved->timeout = timeout;
  resolved->max_stdout_bytes = request.stream_only ? 0 : out;
  resolved->stream_only = request.stream_only;
  resolved->max_stderr_bytes = request.stream_only ? 0 : err;
  resolved->termination_grace = grace;
  return std::nullopt;
}

std::map<std::string, std::string> BuildChildEnvironment(
    const LocalEnvironmentConfig& config,
    const std::map<std::string, std::string>& overrides,
    base::Environment& parent) {
  std::map<std::string, std::string> result;
  for (const auto& name : config.inherited_environment_variables) {
    if (std::optional<std::string> value = parent.GetVar(name)) result[name] = *value;
  }
  if (!result.count("PATH")) result["PATH"] = kDefaultPath;
  for (const auto& [name, value] : overrides) result[name] = value;
  return result;
}

// ---------------------------------------------------------------------------------
// One execution.
// ---------------------------------------------------------------------------------
class LocalEnvironment::Execution {
 public:
  Execution(LocalEnvironment* env,
            uint64_t id,
            ResolvedRequest request,
            std::map<std::string, std::string> child_env,
            OutputCallback on_output,
            ExecutionCallback on_complete,
            base::TimeTicks requested)
      : env_(env),
        id_(id),
        request_(std::move(request)),
        child_env_(std::move(child_env)),
        on_output_(std::move(on_output)),
        on_complete_(std::move(on_complete)),
        requested_(requested) {
    streams_[0].collector = std::make_unique<OutputCollector>(request_.max_stdout_bytes);
    streams_[1].collector = std::make_unique<OutputCollector>(request_.max_stderr_bytes);
  }

  ~Execution() { DCHECK(lifecycle_.completed() || !pid_); }

  base::WeakPtr<Execution> GetWeakPtr() { return weak_factory_.GetWeakPtr(); }
  bool completed() const { return lifecycle_.completed(); }

  /// Launches the process. On failure the execution is completed (callback queued).
  void Start() {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    lifecycle_.Transition(LifecycleState::kStarting);

    struct stat st;
    if (stat(env_->config_.bash_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        access(env_->config_.bash_path.c_str(), X_OK) != 0) {
      const int err = errno ? errno : EACCES;
      FailLaunch("cannot execute " + env_->config_.bash_path + ": " + ErrnoMessage(err), err);
      return;
    }

    base::ScopedFD out_r, out_w, err_r, err_w;
    if (!CreatePipe(&out_r, &out_w) || !CreatePipe(&err_r, &err_w)) {
      FailLaunch("pipe creation failed: " + ErrnoMessage(errno), errno);
      return;
    }

    base::LaunchOptions options;
    options.current_directory = request_.working_directory;
    options.clear_environment = true;
    options.environment.insert(child_env_.begin(), child_env_.end());
    options.new_process_group = true;
    ResetSignals reset_signals;
    options.pre_exec_delegate = &reset_signals;
    options.fds_to_remap.emplace_back(env_->dev_null_.get(), STDIN_FILENO);
    options.fds_to_remap.emplace_back(out_w.get(), STDOUT_FILENO);
    options.fds_to_remap.emplace_back(err_w.get(), STDERR_FILENO);
    const std::vector<std::string> argv = {env_->config_.bash_path, "--noprofile", "--norc",
                                           "-c", request_.command};
    process_ = base::LaunchProcess(argv, options);
    out_w.reset();
    err_w.reset();
    if (!process_.IsValid()) {
      FailLaunch("process launch failed", errno);
      return;
    }
    pid_ = process_.Pid();
    launched_ = base::TimeTicks::Now();
    streams_[0].fd = std::move(out_r);
    streams_[1].fd = std::move(err_r);
    lifecycle_.Transition(LifecycleState::kRunning);

    for (int i = 0; i < 2; ++i) {
      streams_[i].controller = base::FileDescriptorWatcher::WatchReadable(
          streams_[i].fd.get(),
          base::BindRepeating(&Execution::ReadStream, base::Unretained(this), i));
    }
    WatchExit();
    if (!request_.timeout.is_zero()) {
      timeout_timer_.Start(FROM_HERE, request_.timeout,
                           base::BindOnce(&Execution::OnTimeout, base::Unretained(this)));
    }
  }

  void Cancel() {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    if (lifecycle_.completed()) return;
    if (lifecycle_.state() == LifecycleState::kDraining) {
      // The result is decided (the process exited); cancellation only cuts the wait for
      // descendants short. Deferred so it never closes descriptors inside a callback.
      base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
          FROM_HERE, base::BindOnce(&Execution::EndDrain, weak_factory_.GetWeakPtr()));
      return;
    }
    BeginTermination(ExecutionStatus::kCancelled);
  }

  /// Environment destruction: stop everything now and complete synchronously.
  void ForceShutdown() noexcept {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    if (lifecycle_.completed()) return;
    try {
      lifecycle_.CommitReason(ExecutionStatus::kCancelled);
      if (!leader_exited_) {
        KillGroup(SIGKILL);
        int status = 0;
        const pid_t rv = HANDLE_EINTR(waitpid(pid_, &status, 0));
        if (rv == pid_) {
          RecordExitStatus(status);
          leader_exited_ = true;
          reaped_ = true;
        }
      } else {
        KillGroup(SIGKILL);
      }
      for (int i = 0; i < 2; ++i) ReadAvailable(i, /*deliver=*/false);
      Finalize();
    } catch (...) {
    }
  }

 private:
  struct Stream {
    base::ScopedFD fd;
    std::unique_ptr<base::FileDescriptorWatcher::Controller> controller;
    std::unique_ptr<OutputCollector> collector;
    std::optional<base::TimeTicks> first_byte;
    bool eof = false;
  };

  static bool CreatePipe(base::ScopedFD* read_end, base::ScopedFD* write_end) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0) return false;
    read_end->reset(fds[0]);
    write_end->reset(fds[1]);
    return base::SetNonBlocking(fds[0]);  // only our end; the child's stays blocking
  }

  void FailLaunch(std::string message, int err) {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    lifecycle_.CommitReason(ExecutionStatus::kLaunchFailed);
    error_message_ = std::move(message);
    os_error_ = err;
    Finalize();
  }

  void WatchExit() {
    if (env_->config_.use_pidfd) {
      const int fd = static_cast<int>(syscall(SYS_pidfd_open, pid_, 0));
      if (fd >= 0) {
        pidfd_.reset(fd);
        exit_controller_ = base::FileDescriptorWatcher::WatchReadable(
            pidfd_.get(), base::BindRepeating(&Execution::OnProcessExited, base::Unretained(this)));
        return;
      }
    }
    // No pidfd (old kernel, seccomp) or disabled: block one ThreadPool thread in
    // waitid(WNOWAIT) for the lifetime of the process; the reply comes back to this
    // sequence. No polling.
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE,
        {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&BlockingWaitForExit, static_cast<pid_t>(pid_)),
        base::BindOnce(
            [](base::WeakPtr<Execution> self, bool exited) {
              if (self && exited) self->OnProcessExited();
            },
            weak_factory_.GetWeakPtr()));
  }

  void KillGroup(int signal) {
    // |pid_| is the process group id (new_process_group). While the leader has not been
    // reaped its pid, hence the group id, cannot be reused, so this cannot reach an
    // unrelated group. A non-positive or tiny id is never signalled.
    if (pid_ <= 1 || reaped_) return;
    if (kill(-pid_, signal) != 0 && errno == ESRCH) {
      // The group may not exist yet (the child has not run setpgid) or is empty.
      kill(pid_, signal);
    }
  }

  void RecordExitStatus(int status) {
    if (WIFEXITED(status)) {
      exit_code_ = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
      termination_signal_ = WTERMSIG(status);
    }
  }

  void BeginTermination(ExecutionStatus reason) {
    if (!lifecycle_.CommitReason(reason)) return;  // exit/timeout/cancel already decided
    lifecycle_.Transition(LifecycleState::kTerminating);
    termination_started_ = base::TimeTicks::Now();
    timeout_timer_.Stop();
    KillGroup(SIGTERM);
    phase_timer_.Start(FROM_HERE, request_.termination_grace,
                       base::BindOnce(&Execution::OnGraceExpired, base::Unretained(this)));
  }

  void OnTimeout() {
    if (!lifecycle_.completed()) BeginTermination(ExecutionStatus::kTimedOut);
  }

  void OnGraceExpired() {
    sigkill_sent_ = true;
    KillGroup(SIGKILL);
    if (leader_exited_) {
      phase_timer_.Start(FROM_HERE, env_->config_.output_drain_grace,
                         base::BindOnce(&Execution::EndDrain, base::Unretained(this)));
    } else {
      phase_timer_.Start(FROM_HERE, env_->config_.kill_wait,
                         base::BindOnce(&Execution::OnKillWaitExpired, base::Unretained(this)));
    }
  }

  void OnKillWaitExpired() {
    // SIGKILL did not make the process disappear (uninterruptible sleep). Do not hang:
    // finish, and let a background task reap the process whenever it does exit.
    error_message_ += "process still alive after SIGKILL; reaping in background; ";
    base::ThreadPool::PostTask(
        FROM_HERE, {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&BlockingReap, static_cast<pid_t>(pid_)));
    reaped_ = true;  // ownership of the zombie moved to the background task
    EndDrain();
  }

  void OnProcessExited() {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    if (leader_exited_ || lifecycle_.completed()) return;
    siginfo_t info = {};
    int rv = HANDLE_EINTR(waitid(P_PID, static_cast<id_t>(pid_), &info, WEXITED | WNOHANG | WNOWAIT));
    if (rv != 0 || info.si_pid != pid_) {
      if (rv == 0) return;  // not exited yet (spurious wakeup)
      lifecycle_.CommitReason(ExecutionStatus::kInternalError);
      error_message_ += "waitid failed: " + ErrnoMessage(errno) + "; ";
      os_error_ = errno;
      leader_exited_ = true;
      EndDrain();
      return;
    }
    leader_exited_ = true;
    exit_observed_ = base::TimeTicks::Now();
    exit_controller_.reset();
    if (info.si_code == CLD_EXITED) {
      exit_code_ = info.si_status;
    } else {
      termination_signal_ = info.si_status;
    }
    timeout_timer_.Stop();
    lifecycle_.CommitReason(exit_code_.has_value() ? ExecutionStatus::kExited
                                                    : ExecutionStatus::kSignaled);

    if (lifecycle_.state() == LifecycleState::kTerminating) {
      // Timeout/cancel: descendants may still be running; the grace timer stays armed
      // (or the drain timer if SIGKILL was already sent).
      if (AllStreamsClosed()) {
        EndDrain();
      } else if (sigkill_sent_) {
        phase_timer_.Start(FROM_HERE, env_->config_.output_drain_grace,
                           base::BindOnce(&Execution::EndDrain, base::Unretained(this)));
      }
      return;
    }
    cleanup_started_ = exit_observed_;
    lifecycle_.Transition(LifecycleState::kDraining);
    if (AllStreamsClosed()) {
      Finalize();
    } else {
      phase_timer_.Start(FROM_HERE, env_->config_.output_drain_grace,
                         base::BindOnce(&Execution::EndDrain, base::Unretained(this)));
    }
  }

  bool AllStreamsClosed() const { return streams_[0].eof && streams_[1].eof; }

  /// The bounded drain period is over (or was cut short): take what is readable, then
  /// close the pipes and clean up descendants that still hold them.
  void EndDrain() {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    if (lifecycle_.completed()) return;
    phase_timer_.Stop();
    // An output callback may destroy the environment, and this object with it.
    auto weak = weak_factory_.GetWeakPtr();
    for (int i = 0; i < 2; ++i) {
      ReadAvailable(i, /*deliver=*/true);
      if (!weak) return;
    }
    if (!AllStreamsClosed()) {
      output_drain_incomplete_ = true;
      error_message_ +=
          "output descriptors were still open after the drain period (held by descendant "
          "processes); remaining processes in the group were killed; ";
    }
    // The leader is a zombie (not reaped yet), so the group id is still ours.
    KillGroup(SIGKILL);
    Finalize();
  }

  /// Reads what is available right now, up to a bounded amount.
  void ReadAvailable(int index, bool deliver) {
    Stream& s = streams_[index];
    if (!s.fd.is_valid() || s.eof) return;
    auto weak = weak_factory_.GetWeakPtr();
    char buffer[kReadChunk];
    for (int i = 0; i < kMaxReadsPerWakeup * 4; ++i) {
      const ssize_t n = read(s.fd.get(), buffer, sizeof(buffer));
      if (n > 0) {
        OnData(index, std::string_view(buffer, static_cast<size_t>(n)), deliver);
        if (!weak) return;
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n == 0) s.eof = true;
      break;
    }
  }

  void ReadStream(int index) {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    if (lifecycle_.completed()) return;
    Stream& s = streams_[index];
    if (!s.fd.is_valid() || s.eof) return;
    auto weak = weak_factory_.GetWeakPtr();
    char buffer[kReadChunk];
    for (int i = 0; i < kMaxReadsPerWakeup; ++i) {
      const ssize_t n = read(s.fd.get(), buffer, sizeof(buffer));
      if (n > 0) {
        OnData(index, std::string_view(buffer, static_cast<size_t>(n)), true);
        if (!weak) return;
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && errno == EAGAIN) return;
      // EOF, or a read error (treated as EOF; the error is reported).
      if (n < 0) error_message_ += "read error: " + ErrnoMessage(errno) + "; ";
      s.eof = true;
      s.controller.reset();
      s.fd.reset();
      if (AllStreamsClosed() && leader_exited_) {
        if (lifecycle_.state() == LifecycleState::kTerminating) {
          EndDrain();
        } else {
          Finalize();
        }
      }
      return;
    }
  }

  void OnData(int index, std::string_view data, bool deliver) {
    Stream& s = streams_[index];
    if (!s.first_byte) s.first_byte = base::TimeTicks::Now();
    const std::string_view captured = s.collector->Append(data);
    const std::string_view kept = request_.stream_only ? data : captured;
    if (deliver && !kept.empty() && on_output_) {
      OutputChunk chunk;
      chunk.stream = index == 0 ? OutputStream::kStdout : OutputStream::kStderr;
      chunk.data.assign(kept);
      on_output_.Run(chunk);
    }
  }

  void Finalize() {
    DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
    if (lifecycle_.completed()) return;
    timeout_timer_.Stop();
    phase_timer_.Stop();
    exit_controller_.reset();
    for (auto& s : streams_) {
      s.controller.reset();
      s.fd.reset();
    }
    pidfd_.reset();

    if (pid_ && !reaped_) {
      int status = 0;
      pid_t rv = HANDLE_EINTR(waitpid(pid_, &status, WNOHANG));
      if (rv == pid_) {
        RecordExitStatus(status);
        reaped_ = true;
      } else if (rv == 0) {
        // Still alive: only reachable through an internal error path. Kill and reap.
        kill(pid_, SIGKILL);
        rv = HANDLE_EINTR(waitpid(pid_, &status, 0));
        if (rv == pid_) {
          RecordExitStatus(status);
          reaped_ = true;
        }
      }
    }

    const base::TimeTicks now = base::TimeTicks::Now();
    CommandResult result;
    result.status = lifecycle_.reason().value_or(ExecutionStatus::kInternalError);
    result.exit_code = exit_code_;
    result.termination_signal = termination_signal_;
    result.stdout_bytes_received = streams_[0].collector->total_bytes();
    result.stderr_bytes_received = streams_[1].collector->total_bytes();
    result.stdout_truncated = !request_.stream_only && streams_[0].collector->truncated();
    result.stderr_truncated = !request_.stream_only && streams_[1].collector->truncated();
    result.stdout_data = streams_[0].collector->TakeData();
    result.stderr_data = streams_[1].collector->TakeData();
    result.output_drain_incomplete = output_drain_incomplete_;
    result.error_message = std::move(error_message_);
    result.os_error = os_error_;
    ExecutionMetrics& m = result.metrics;
    m.pid = pid_;
    if (launched_ != base::TimeTicks()) {
      m.launch_duration = launched_ - requested_;
      if (streams_[0].first_byte) m.time_to_first_stdout = *streams_[0].first_byte - launched_;
      if (streams_[1].first_byte) m.time_to_first_stderr = *streams_[1].first_byte - launched_;
      if (leader_exited_ && exit_observed_ != base::TimeTicks())
        m.process_runtime = exit_observed_ - launched_;
      base::TimeTicks cleanup_from = now;
      if (termination_started_ != base::TimeTicks()) cleanup_from = termination_started_;
      else if (cleanup_started_ != base::TimeTicks()) cleanup_from = cleanup_started_;
      m.cleanup_duration = now - cleanup_from;
    }
    m.total_duration = now - requested_;
    result.duration = m.total_duration;

    lifecycle_.Transition(LifecycleState::kCompleted);
    [[maybe_unused]] const bool claimed = lifecycle_.TryClaimCompletion();
    DCHECK(claimed);
    ExecutionCallback callback = std::move(on_complete_);
    env_->ExecutionFinished(id_);
    env_->Enqueue(std::move(callback), std::move(result));
  }

  SEQUENCE_CHECKER(sequence_checker_);
  LocalEnvironment* const env_;
  const uint64_t id_;
  const ResolvedRequest request_;
  const std::map<std::string, std::string> child_env_;
  OutputCallback on_output_;
  ExecutionCallback on_complete_;
  const base::TimeTicks requested_;

  ExecutionLifecycle lifecycle_;
  base::Process process_;
  base::ProcessId pid_ = 0;
  base::ScopedFD pidfd_;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> exit_controller_;
  Stream streams_[2];
  base::OneShotTimer timeout_timer_;
  base::OneShotTimer phase_timer_;

  bool leader_exited_ = false;
  bool reaped_ = false;
  bool sigkill_sent_ = false;
  bool output_drain_incomplete_ = false;
  std::optional<int> exit_code_;
  std::optional<int> termination_signal_;
  std::string error_message_;
  int os_error_ = 0;
  base::TimeTicks launched_, exit_observed_, termination_started_, cleanup_started_;

  base::WeakPtrFactory<Execution> weak_factory_{this};
};

namespace {
class Handle : public ExecutionHandle {
 public:
  explicit Handle(base::WeakPtr<LocalEnvironment::Execution> execution)
      : execution_(std::move(execution)) {}
  void Cancel() override {
    if (execution_) execution_->Cancel();
  }

 private:
  base::WeakPtr<LocalEnvironment::Execution> execution_;
};
}  // namespace

// ---------------------------------------------------------------------------------

LocalEnvironment::LocalEnvironment(LocalEnvironmentConfig config)
    : config_(std::move(config)),
      config_error_(ValidateConfig(config_)),
      fallback_working_directory_([] {
        base::FilePath cwd;
        base::GetCurrentDirectory(&cwd);
        return cwd;
      }()),
      dev_null_(HANDLE_EINTR(open("/dev/null", O_RDONLY | O_CLOEXEC))),
      parent_environment_(base::Environment::Create()) {}

LocalEnvironment::~LocalEnvironment() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  try {
    weak_factory_.InvalidateWeakPtrs();
    // ForceShutdown() queues completions into ready_; Execution objects stay alive until
    // the map is cleared below.
    for (auto& [id, execution] : executions_) {
      try {
        execution->ForceShutdown();
      } catch (...) {
      }
    }
    executions_.clear();
    while (!ready_.empty()) {
      auto [callback, result] = std::move(ready_.front());
      ready_.pop_front();
      if (callback) {
        try {
          std::move(callback).Run(std::move(result));
        } catch (...) {
        }
      }
    }
  } catch (...) {
  }
}

std::unique_ptr<ExecutionHandle> LocalEnvironment::Execute(CommandRequest request,
                                                           OutputCallback on_output,
                                                           ExecutionCallback on_complete) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const base::TimeTicks requested = base::TimeTicks::Now();
  if (config_error_)
    return Reject(ExecutionStatus::kInternalError, "invalid configuration: " + *config_error_,
                  requested, std::move(on_complete));
  if (!dev_null_.is_valid())
    return Reject(ExecutionStatus::kInternalError, "cannot open /dev/null", requested,
                  std::move(on_complete));
  ResolvedRequest resolved;
  if (auto error = ResolveRequest(request, config_, fallback_working_directory_, &resolved))
    return Reject(ExecutionStatus::kInvalidRequest, *error, requested, std::move(on_complete));
  if (active_ >= config_.max_concurrent_executions)
    return Reject(ExecutionStatus::kRejected,
                  "too many concurrent executions (limit " +
                      std::to_string(config_.max_concurrent_executions) + ")",
                  requested, std::move(on_complete));

  const uint64_t id = next_id_++;
  auto execution = std::make_unique<Execution>(
      this, id, std::move(resolved),
      BuildChildEnvironment(config_, request.environment, *parent_environment_),
      std::move(on_output), std::move(on_complete), requested);
  auto handle = std::make_unique<Handle>(execution->GetWeakPtr());
  Execution* raw = execution.get();
  executions_[id] = std::move(execution);
  ++active_;
  raw->Start();  // may complete immediately (launch failure)
  return handle;
}

std::unique_ptr<ExecutionHandle> LocalEnvironment::Reject(ExecutionStatus status,
                                                          std::string message,
                                                          base::TimeTicks requested,
                                                          ExecutionCallback on_complete) {
  CommandResult result;
  result.status = status;
  result.error_message = std::move(message);
  result.metrics.total_duration = base::TimeTicks::Now() - requested;
  result.duration = result.metrics.total_duration;
  Enqueue(std::move(on_complete), std::move(result));
  class NullHandle : public ExecutionHandle {
   public:
    void Cancel() override {
      // Intentionally empty: rejected requests have no active execution to cancel.
    }
  };
  return std::make_unique<NullHandle>();
}

void LocalEnvironment::Enqueue(ExecutionCallback callback, CommandResult result) {
  ready_.emplace_back(std::move(callback), std::move(result));
  if (!drain_posted_) {
    drain_posted_ = true;
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&LocalEnvironment::DrainReady, weak_factory_.GetWeakPtr()));
  }
}

void LocalEnvironment::DrainReady() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  drain_posted_ = false;
  auto weak = weak_factory_.GetWeakPtr();
  while (!ready_.empty()) {
    auto [callback, result] = std::move(ready_.front());
    ready_.pop_front();
    if (callback) std::move(callback).Run(std::move(result));
    if (!weak) return;  // the callback destroyed the environment; its destructor drained
  }
}

void LocalEnvironment::ExecutionFinished(uint64_t id) {
  --active_;
  // The Execution is still on the stack; remove it once control is back in the loop.
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&LocalEnvironment::Remove, weak_factory_.GetWeakPtr(), id));
}

void LocalEnvironment::Remove(uint64_t id) {
  executions_.erase(id);
}

}  // namespace miniswe::environment
