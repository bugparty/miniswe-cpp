// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// LocalEnvironment against real Bash processes. Synchronization uses FIFOs and pid
/// files, not sleeps; the only sleeping commands are ones the test intends to kill.

#include <signal.h>
#include <stdlib.h>

#include "tests/integration/environment_util.h"

namespace miniswe::testing {
namespace {

LocalEnvironmentConfig FastConfig() {
  LocalEnvironmentConfig c;
  c.termination_grace = base::Milliseconds(300);
  c.output_drain_grace = base::Milliseconds(300);
  c.kill_wait = base::Seconds(5);
  return c;
}

void ExpectReapedAndOnce(const Run& run) {
  EXPECT_EQ(run.completions, 1);
  if (run.result && run.result->metrics.pid) EXPECT_TRUE(DirectChildReaped(run.result->metrics.pid));
}

}  // namespace

/// 1
MINISWE_TEST(Env_SuccessfulCommand) {
  LocalEnvironment env;
  auto run = Start(env, Req("echo hello"));
  EXPECT_FALSE(run->done());  // the callback is never synchronous
  ASSERT_TRUE(Wait(*run));
  const auto& r = *run->result;
  EXPECT_EQ(r.status, ExecutionStatus::kExited);
  EXPECT_EQ(r.exit_code, std::optional<int>(0));
  EXPECT_FALSE(r.termination_signal.has_value());
  EXPECT_EQ(r.stdout_data, std::string("hello\n"));
  EXPECT_TRUE(r.ok());
  EXPECT_TRUE(r.metrics.pid > 0);
  EXPECT_TRUE(r.metrics.process_runtime.has_value());
  Settle();
  ExpectReapedAndOnce(*run);
}

/// 2
MINISWE_TEST(Env_NonzeroExitIsNotAnInfrastructureFailure) {
  LocalEnvironment env;
  auto r = RunOne(env, Req("echo partial; exit 7"));
  EXPECT_EQ(r.status, ExecutionStatus::kExited);
  EXPECT_EQ(r.exit_code, std::optional<int>(7));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.stdout_data, std::string("partial\n"));
  r = RunOne(env, Req("no_such_command_xyz"));
  EXPECT_EQ(r.status, ExecutionStatus::kExited);
  EXPECT_EQ(r.exit_code, std::optional<int>(127));  // bash: command not found
  r = RunOne(env, Req("kill -KILL $$"));
  EXPECT_EQ(r.status, ExecutionStatus::kSignaled);
  EXPECT_EQ(r.termination_signal, std::optional<int>(SIGKILL));
  EXPECT_FALSE(r.exit_code.has_value());  // no invented exit code
}

/// 3
MINISWE_TEST(Env_MissingBashIsALaunchFailure) {
  LocalEnvironmentConfig c;
  c.bash_path = "/nonexistent/bash";
  LocalEnvironment env(c);
  auto run = Start(env, Req("echo hi"));
  ASSERT_TRUE(Wait(*run));
  EXPECT_EQ(run->result->status, ExecutionStatus::kLaunchFailed);
  EXPECT_FALSE(run->result->exit_code.has_value());
  EXPECT_FALSE(run->result->termination_signal.has_value());
  EXPECT_EQ(run->result->os_error, ENOENT);
  EXPECT_FALSE(run->result->error_message.empty());
  EXPECT_EQ(env.active_executions(), size_t{0});
  run->handle->Cancel();  // after completion: harmless
  Settle();
  EXPECT_EQ(run->completions, 1);
}

/// 4
MINISWE_TEST(Env_InvalidWorkingDirectoryIsRejectedWithoutFallback) {
  LocalEnvironment env;
  CommandRequest request = Req("echo should-not-run");
  request.working_directory = base::FilePath("/definitely/not/here");
  auto run = Start(env, request);
  EXPECT_FALSE(run->done());
  ASSERT_TRUE(Wait(*run));
  EXPECT_EQ(run->result->status, ExecutionStatus::kInvalidRequest);
  EXPECT_TRUE(run->result->stdout_data.empty());
  EXPECT_EQ(run->result->metrics.pid, base::ProcessId(0));
  request.command = std::string("echo \0x", 7);
  request.working_directory = base::FilePath("/tmp");
  EXPECT_EQ(RunOne(env, request).status, ExecutionStatus::kInvalidRequest);
}

/// 5
MINISWE_TEST(Env_StdoutAndStderrAreSeparate) {
  LocalEnvironment env;
  auto r = RunOne(env, Req("echo out1; echo err1 >&2; echo out2; echo err2 >&2"));
  EXPECT_EQ(r.stdout_data, std::string("out1\nout2\n"));
  EXPECT_EQ(r.stderr_data, std::string("err1\nerr2\n"));
  EXPECT_EQ(r.stdout_bytes_received, uint64_t{10});
  EXPECT_EQ(r.stderr_bytes_received, uint64_t{10});
}

/// 6 and 7
MINISWE_TEST(Env_StdoutIsDeliveredBeforeTheProcessExits) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  Fifo fifo = Fifo::Make(dir.GetPath(), "gate");
  LocalEnvironment env;
  auto run = Start(env, Req("echo first; read -r _ < '" + fifo.path + "'; echo second"));
  bool seen_first_while_running = false;
  run->on_chunk = [&](Run& r, const OutputChunk&) {
    if (!seen_first_while_running && r.live_stdout == "first\n" && !r.done()) {
      seen_first_while_running = true;
      fifo.Release();  // the process is provably still alive: it waits for this
    }
  };
  ASSERT_TRUE(Wait(*run));
  EXPECT_TRUE(seen_first_while_running);
  EXPECT_EQ(run->result->stdout_data, std::string("first\nsecond\n"));
}

MINISWE_TEST(Env_StderrIsDeliveredBeforeTheProcessExits) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  Fifo fifo = Fifo::Make(dir.GetPath(), "gate");
  LocalEnvironment env;
  auto run = Start(env, Req("echo first >&2; read -r _ < '" + fifo.path + "'; echo second >&2"));
  bool seen = false;
  run->on_chunk = [&](Run& r, const OutputChunk& c) {
    if (c.stream == OutputStream::kStderr && r.live_stderr == "first\n" && !r.done()) {
      seen = true;
      fifo.Release();
    }
  };
  ASSERT_TRUE(Wait(*run));
  EXPECT_TRUE(seen);
  EXPECT_EQ(run->result->stderr_data, std::string("first\nsecond\n"));
}

/// 8, 9, 10
MINISWE_TEST(Env_LargeStdout) {
  LocalEnvironment env;
  CommandRequest request = Req("head -c 20000000 /dev/zero | tr '\\0' 'a'");
  request.max_stdout_bytes = 64 << 20;
  auto r = RunOne(env, request);
  EXPECT_EQ(r.status, ExecutionStatus::kExited);
  EXPECT_EQ(r.stdout_bytes_received, uint64_t{20000000});
  EXPECT_EQ(r.stdout_data.size(), size_t{20000000});
  EXPECT_FALSE(r.stdout_truncated);
}

MINISWE_TEST(Env_LargeStderr) {
  LocalEnvironment env;
  CommandRequest request = Req("head -c 20000000 /dev/zero | tr '\\0' 'b' >&2");
  request.max_stderr_bytes = 64 << 20;
  auto r = RunOne(env, request);
  EXPECT_EQ(r.stderr_bytes_received, uint64_t{20000000});
  EXPECT_EQ(r.stderr_data.size(), size_t{20000000});
  EXPECT_TRUE(r.stdout_data.empty());
}

MINISWE_TEST(Env_SimultaneousLargeOutputDoesNotDeadlock) {
  LocalEnvironment env;
  CommandRequest request =
      Req("head -c 10000000 /dev/zero | tr '\\0' 'o' & head -c 10000000 /dev/zero | tr '\\0' 'e' >&2 & wait");
  request.max_stdout_bytes = 16 << 20;
  request.max_stderr_bytes = 16 << 20;
  auto r = RunOne(env, request);
  EXPECT_EQ(r.status, ExecutionStatus::kExited);
  EXPECT_EQ(r.stdout_bytes_received, uint64_t{10000000});
  EXPECT_EQ(r.stderr_bytes_received, uint64_t{10000000});
  EXPECT_EQ(r.stdout_data.find_first_not_of('o'), std::string::npos);
  EXPECT_EQ(r.stderr_data.find_first_not_of('e'), std::string::npos);
}

/// 11
MINISWE_TEST(Env_TruncationKeepsDrainingAndNeverBlocksTheChild) {
  LocalEnvironment env;
  CommandRequest request = Req("head -c 50000000 /dev/zero | tr '\\0' 'x'; head -c 5000000 /dev/zero >&2");
  request.max_stdout_bytes = 1000;
  request.max_stderr_bytes = 0;
  auto run = Start(env, request);
  ASSERT_TRUE(Wait(*run));
  const auto& r = *run->result;
  EXPECT_EQ(r.status, ExecutionStatus::kExited);  // not killed for exceeding the limit
  EXPECT_EQ(r.stdout_data.size(), size_t{1000});
  EXPECT_TRUE(r.stdout_truncated);
  EXPECT_EQ(r.stdout_bytes_received, uint64_t{50000000});
  EXPECT_TRUE(r.stderr_data.empty());
  EXPECT_TRUE(r.stderr_truncated);
  EXPECT_EQ(r.stderr_bytes_received, uint64_t{5000000});
  // Live callbacks stop at the capture limit too: delivery is bounded.
  EXPECT_EQ(run->live_stdout.size(), size_t{1000});
  EXPECT_TRUE(run->live_stderr.empty());
}

/// 12
MINISWE_TEST(Env_BinaryOutputIsByteExact) {
  LocalEnvironment env;
  auto r = RunOne(env, Req("printf '\\000\\377\\376\\200\\n\\000'; printf '\\001\\377' >&2"));
  EXPECT_EQ(r.stdout_data, std::string("\x00\xff\xfe\x80\n\x00", 6));
  EXPECT_EQ(r.stderr_data, std::string("\x01\xff", 2));
}

/// 13
MINISWE_TEST(Env_WorkingDirectoryWithSpaces) {
  base::ScopedTempDir temp;
  ASSERT_TRUE(temp.CreateUniqueTempDir());
  const base::FilePath dir = temp.GetPath().Append("my project dir");
  ASSERT_TRUE(base::CreateDirectory(dir));
  LocalEnvironment env;
  CommandRequest request = Req("pwd -P");
  request.working_directory = dir;
  auto r = RunOne(env, request);
  EXPECT_EQ(r.status, ExecutionStatus::kExited);
  EXPECT_EQ(r.stdout_data, base::MakeAbsoluteFilePath(dir).value() + "\n");
  // The environment default applies when the request names none.
  LocalEnvironmentConfig config;
  config.default_working_directory = dir;
  LocalEnvironment env2(config);
  request.working_directory.reset();
  EXPECT_EQ(RunOne(env2, request).stdout_data, base::MakeAbsoluteFilePath(dir).value() + "\n");
}

/// 14
MINISWE_TEST(Env_EnvironmentOverrides) {
  LocalEnvironment env;
  CommandRequest request = Req("printf '%s|%s|%s' \"$FOO\" \"$HOME\" \"${UNSET_BY_DEFAULT-unset}\"");
  request.environment["FOO"] = "a value with spaces and $dollar";
  request.environment["HOME"] = "/custom/home";
  auto r = RunOne(env, request);
  EXPECT_EQ(r.stdout_data, std::string("a value with spaces and $dollar|/custom/home|unset"));
}

/// 15
MINISWE_TEST(Env_ParentCredentialsAreNotInherited) {
  setenv("OPENROUTER_API_KEY", "sk-test-credential-12345", 1);
  setenv("OPENAI_API_KEY", "sk-test-credential-67890", 1);
  setenv("BASH_ENV", "/tmp/should-never-be-sourced", 1);
  setenv("MINISWE_TEST_MARKER", "visible?", 1);
  LocalEnvironment env;
  auto r = RunOne(env, Req("env"));
  EXPECT_EQ(r.status, ExecutionStatus::kExited);
  EXPECT_EQ(r.stdout_data.find("sk-test-credential"), std::string::npos);
  EXPECT_EQ(r.stdout_data.find("OPENROUTER"), std::string::npos);
  EXPECT_EQ(r.stdout_data.find("OPENAI"), std::string::npos);
  EXPECT_EQ(r.stdout_data.find("BASH_ENV"), std::string::npos);
  EXPECT_EQ(r.stdout_data.find("MINISWE_TEST_MARKER"), std::string::npos);
  EXPECT_NE(r.stdout_data.find("PATH="), std::string::npos);
  unsetenv("OPENROUTER_API_KEY");
  unsetenv("OPENAI_API_KEY");
  unsetenv("BASH_ENV");
  unsetenv("MINISWE_TEST_MARKER");
}

/// 16
MINISWE_TEST(Env_StandardInputIsEof) {
  LocalEnvironment env;
  CommandRequest request = Req("cat; echo cat-done; read x; echo read-rc=$?; readlink /proc/self/fd/0");
  request.timeout = base::Seconds(10);
  auto r = RunOne(env, request);
  EXPECT_EQ(r.status, ExecutionStatus::kExited);  // not a timeout
  EXPECT_EQ(r.stdout_data, std::string("cat-done\nread-rc=1\n/dev/null\n"));
}

/// 17
MINISWE_TEST(Env_Timeout) {
  LocalEnvironment env(FastConfig());
  CommandRequest request = Req("echo started; sleep 30");
  request.timeout = base::Milliseconds(300);
  const base::TimeTicks start = base::TimeTicks::Now();
  auto run = Start(env, request);
  ASSERT_TRUE(Wait(*run));
  EXPECT_EQ(run->result->status, ExecutionStatus::kTimedOut);
  EXPECT_EQ(run->result->stdout_data, std::string("started\n"));
  EXPECT_TRUE(base::TimeTicks::Now() - start < base::Seconds(5));
  EXPECT_TRUE(run->result->termination_signal.has_value());  // killed by SIGTERM, observed
  Settle();
  ExpectReapedAndOnce(*run);
}

/// 18
MINISWE_TEST(Env_ExplicitCancellationIsIdempotent) {
  LocalEnvironment env(FastConfig());
  auto run = Start(env, Req("echo ready; sleep 30"));
  run->on_chunk = [](Run& r, const OutputChunk&) {
    r.handle->Cancel();
    r.handle->Cancel();
  };
  ASSERT_TRUE(Wait(*run));
  EXPECT_EQ(run->result->status, ExecutionStatus::kCancelled);
  run->handle->Cancel();  // after completion
  Settle();
  ExpectReapedAndOnce(*run);
  EXPECT_EQ(env.active_executions(), size_t{0});
}

/// 19
MINISWE_TEST(Env_CancellationImmediatelyAfterExecute) {
  LocalEnvironment env(FastConfig());
  for (const char* command : {"sleep 30", "true", "echo hi"}) {
    auto run = Start(env, Req(command));
    run->handle->Cancel();  // before the loop has run at all
    ASSERT_TRUE(Wait(*run));
    EXPECT_EQ(run->result->status, ExecutionStatus::kCancelled);  // cancellation came first
    Settle();
    ExpectReapedAndOnce(*run);
  }
}

/// 20
MINISWE_TEST(Env_CancellationFromInsideOutputCallbacks) {
  LocalEnvironment env(FastConfig());
  for (OutputStream stream : {OutputStream::kStdout, OutputStream::kStderr}) {
    const std::string redirect = stream == OutputStream::kStderr ? " >&2" : "";
    auto run = Start(env, Req("echo data" + redirect + "; sleep 30"));
    int callbacks_after_cancel = 0;
    bool cancelled = false;
    run->on_chunk = [&](Run& r, const OutputChunk&) {
      if (cancelled) ++callbacks_after_cancel;
      cancelled = true;
      r.handle->Cancel();
    };
    ASSERT_TRUE(Wait(*run));
    EXPECT_EQ(run->result->status, ExecutionStatus::kCancelled);
    EXPECT_FALSE(run->result->exit_code.has_value());
    Settle();
    ExpectReapedAndOnce(*run);
  }
}

/// Cancellation while terminating and while draining.
MINISWE_TEST(Env_CancelDuringTerminationKeepsTheTimeout) {
  LocalEnvironmentConfig c = FastConfig();
  c.termination_grace = base::Seconds(1);
  LocalEnvironment env(c);
  CommandRequest request = Req("trap '' TERM; echo ready; while :; do sleep 0.05; done");
  request.timeout = base::Milliseconds(200);
  auto run = Start(env, request);
  ASSERT_TRUE(RunUntil([&] { return run->live_stdout == "ready\n"; }));
  Settle(base::Milliseconds(500));  // the timeout fired; SIGTERM is being ignored
  EXPECT_FALSE(run->done());
  run->handle->Cancel();            // too late to change the reason
  ASSERT_TRUE(Wait(*run));
  EXPECT_EQ(run->result->status, ExecutionStatus::kTimedOut);
  EXPECT_EQ(run->result->termination_signal, std::optional<int>(SIGKILL));  // escalated
  ExpectReapedAndOnce(*run);
}

MINISWE_TEST(Env_CancelWhileDrainingCutsTheWaitShortButKeepsTheExit) {
  LocalEnvironmentConfig c = FastConfig();
  c.output_drain_grace = base::Seconds(8);
  LocalEnvironment env(c);
  auto run = Start(env, Req("sleep 100 & echo started"));  // sleep keeps the pipe open
  ASSERT_TRUE(RunUntil([&] { return run->live_stdout == "started\n"; }));
  Settle(base::Milliseconds(200));  // Bash has exited; we are draining
  EXPECT_FALSE(run->done());
  const base::TimeTicks before = base::TimeTicks::Now();
  run->handle->Cancel();
  ASSERT_TRUE(Wait(*run));
  EXPECT_TRUE(base::TimeTicks::Now() - before < base::Seconds(3));
  EXPECT_EQ(run->result->status, ExecutionStatus::kExited);  // the exit was decided first
  EXPECT_TRUE(run->result->output_drain_incomplete);
  ExpectReapedAndOnce(*run);
}

/// 21
MINISWE_TEST(Env_ConcurrentCommands) {
  for (int n : {8, 32}) {
    LocalEnvironmentConfig c;
    c.max_concurrent_executions = 64;
    LocalEnvironment env(c);
    std::vector<std::unique_ptr<Run>> runs;
    for (int i = 0; i < n; ++i)
      runs.push_back(Start(env, Req("echo id-" + std::to_string(i) + "; echo e" + std::to_string(i) + " >&2; exit " +
                                    std::to_string(i % 5))));
    EXPECT_EQ(env.active_executions(), static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
      ASSERT_TRUE(Wait(*runs[i]));
      EXPECT_EQ(runs[i]->result->stdout_data, "id-" + std::to_string(i) + "\n");
      EXPECT_EQ(runs[i]->result->stderr_data, "e" + std::to_string(i) + "\n");
      EXPECT_EQ(runs[i]->result->exit_code, std::optional<int>(i % 5));
    }
    Settle();
    for (auto& r : runs) ExpectReapedAndOnce(*r);
    EXPECT_EQ(env.active_executions(), size_t{0});
  }
}

MINISWE_TEST(Env_StreamOnlyDeliversEverythingAndCapturesNothing) {
  LocalEnvironment env;
  CommandRequest request = Req("head -c 3000000 /dev/zero; echo END; echo err >&2");
  request.max_stdout_bytes = 10;
  request.stream_only = true;
  auto run = Start(env, std::move(request));
  ASSERT_TRUE(Wait(*run));
  EXPECT_TRUE(run->result->ok());
  EXPECT_EQ(run->live_stdout.size(), size_t{3000004});
  EXPECT_TRUE(run->live_stdout.ends_with("END\n"));
  EXPECT_EQ(run->live_stderr, std::string("err\n"));
  EXPECT_TRUE(run->result->stdout_data.empty());
  EXPECT_EQ(run->result->stdout_bytes_received, uint64_t{3000004});
  EXPECT_FALSE(run->result->stdout_truncated);
}

MINISWE_TEST(Env_ConcurrencyLimitRejectsAndRecovers) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  Fifo gate = Fifo::Make(dir.GetPath(), "gate");
  LocalEnvironmentConfig c = FastConfig();
  c.max_concurrent_executions = 2;
  LocalEnvironment env(c);
  auto a = Start(env, Req("read -r _ < '" + gate.path + "'"));
  auto b = Start(env, Req("read -r _ < '" + gate.path + "'"));
  auto rejected = Start(env, Req("echo no"));
  ASSERT_TRUE(Wait(*rejected));
  EXPECT_EQ(rejected->result->status, ExecutionStatus::kRejected);
  EXPECT_EQ(rejected->result->metrics.pid, base::ProcessId(0));
  gate.Release();
  gate.Release();
  ASSERT_TRUE(Wait(*a));
  ASSERT_TRUE(Wait(*b));
  EXPECT_EQ(RunOne(env, Req("echo again")).status, ExecutionStatus::kExited);
}

/// 22
MINISWE_TEST(Env_ConcurrentCancellationIsIndependent) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  LocalEnvironment env(FastConfig());
  std::vector<Fifo> gates;
  std::vector<std::unique_ptr<Run>> runs;
  for (int i = 0; i < 4; ++i) gates.push_back(Fifo::Make(dir.GetPath(), "g" + std::to_string(i)));
  for (int i = 0; i < 4; ++i)
    runs.push_back(Start(env, Req("echo ready" + std::to_string(i) + "; read -r _ < '" + gates[i].path +
                                  "'; echo finished" + std::to_string(i))));
  for (int i = 0; i < 4; ++i)
    ASSERT_TRUE(RunUntil([&] { return runs[i]->live_stdout == "ready" + std::to_string(i) + "\n"; }));
  runs[2]->handle->Cancel();
  ASSERT_TRUE(Wait(*runs[2]));
  EXPECT_EQ(runs[2]->result->status, ExecutionStatus::kCancelled);
  for (int i : {0, 1, 3}) EXPECT_FALSE(runs[i]->done());  // untouched, still running
  for (int i : {0, 1, 3}) gates[i].Release();
  for (int i : {0, 1, 3}) {
    ASSERT_TRUE(Wait(*runs[i]));
    EXPECT_EQ(runs[i]->result->status, ExecutionStatus::kExited);
    EXPECT_EQ(runs[i]->result->stdout_data, "ready" + std::to_string(i) + "\nfinished" + std::to_string(i) + "\n");
  }
}

/// 23
MINISWE_TEST(Env_TimeoutKillsTheWholeProcessGroup) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const std::string pids = dir.GetPath().Append("pids").value();
  LocalEnvironment env(FastConfig());
  CommandRequest request = Req("sleep 100 & echo $! >> '" + pids + "'; sleep 100 | sleep 100 & echo $! >> '" + pids +
                               "'; echo ready; wait");
  request.timeout = base::Milliseconds(600);
  auto run = Start(env, request);
  ASSERT_TRUE(Wait(*run));
  EXPECT_EQ(run->result->status, ExecutionStatus::kTimedOut);
  std::string text;
  ASSERT_TRUE(base::ReadFileToString(base::FilePath(pids), &text));
  int checked = 0;
  for (size_t pos = 0; pos < text.size();) {
    const pid_t pid = static_cast<pid_t>(std::atoi(text.c_str() + pos));
    pos = text.find('\n', pos) + 1;
    EXPECT_TRUE(WaitProcessGone(pid));
    ++checked;
  }
  EXPECT_EQ(checked, 2);
  ExpectReapedAndOnce(*run);
}

/// 24
MINISWE_TEST(Env_DescendantIgnoringSigtermIsKilled) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const std::string pidfile = dir.GetPath().Append("pid").value();
  LocalEnvironment env(FastConfig());
  CommandRequest request = Req("(trap '' TERM; exec sleep 100) & echo $! > '" + pidfile + "'; trap '' TERM; wait");
  request.timeout = base::Milliseconds(500);
  const base::TimeTicks start = base::TimeTicks::Now();
  auto run = Start(env, request);
  ASSERT_TRUE(Wait(*run));
  EXPECT_EQ(run->result->status, ExecutionStatus::kTimedOut);
  EXPECT_EQ(run->result->termination_signal, std::optional<int>(SIGKILL));
  EXPECT_TRUE(base::TimeTicks::Now() - start < base::Seconds(6));  // timeout + grace + drain
  auto pid = ReadPidFile(pidfile);
  ASSERT_TRUE(pid.has_value());
  EXPECT_TRUE(WaitProcessGone(*pid));
  ExpectReapedAndOnce(*run);
}

/// 25
MINISWE_TEST(Env_DescendantHoldingTheOutputPipeDoesNotHangCompletion) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const std::string pidfile = dir.GetPath().Append("pid").value();
  LocalEnvironment env(FastConfig());
  const base::TimeTicks start = base::TimeTicks::Now();
  auto run = Start(env, Req("sleep 100 & echo $! > '" + pidfile + "'; echo started"));
  ASSERT_TRUE(Wait(*run));
  const auto& r = *run->result;
  EXPECT_EQ(r.status, ExecutionStatus::kExited);  // Bash itself exited normally
  EXPECT_EQ(r.exit_code, std::optional<int>(0));
  EXPECT_EQ(r.stdout_data, std::string("started\n"));
  EXPECT_TRUE(r.output_drain_incomplete);
  EXPECT_FALSE(r.error_message.empty());
  EXPECT_TRUE(base::TimeTicks::Now() - start < base::Seconds(5));
  auto pid = ReadPidFile(pidfile);
  ASSERT_TRUE(pid.has_value());
  EXPECT_TRUE(WaitProcessGone(*pid));  // same group: killed after the drain period
  ExpectReapedAndOnce(*run);
}

/// 26
MINISWE_TEST(Env_DescendantThatEscapedTheGroupIsBoundedAndReported) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const std::string pidfile = dir.GetPath().Append("pid").value();
  LocalEnvironment env(FastConfig());
  const base::TimeTicks start = base::TimeTicks::Now();
  auto run = Start(env, Req("setsid bash -c 'echo $$ > \"" + pidfile + "\"; exec sleep 100' & echo started"));
  const bool completed = Wait(*run);
  const auto pid = ReadPidFile(pidfile);
  const auto cleanup = [&] {
    if (pid) kill(*pid, SIGKILL);  // the escaped process is outside our group: kill it ourselves
  };
  if (!completed) {
    cleanup();
    EXPECT_TRUE(completed);
    return;
  }
  EXPECT_EQ(run->result->status, ExecutionStatus::kExited);
  EXPECT_TRUE(run->result->output_drain_incomplete);
  EXPECT_TRUE(base::TimeTicks::Now() - start < base::Seconds(5));
  EXPECT_TRUE(pid.has_value());
  if (pid) EXPECT_FALSE(ProcessGone(*pid));  // documented limitation: it is still alive
  cleanup();
  if (pid) EXPECT_TRUE(WaitProcessGone(*pid));
  ExpectReapedAndOnce(*run);
}

/// 27
MINISWE_TEST(Env_DestroyingTheEnvironmentCancelsActiveCommands) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  std::vector<std::unique_ptr<Run>> runs;
  std::vector<pid_t> pids;
  {
    LocalEnvironment env(FastConfig());
    for (int i = 0; i < 3; ++i) {
      const std::string pidfile = dir.GetPath().Append("pid" + std::to_string(i)).value();
      runs.push_back(Start(env, Req("sleep 100 & echo $! > '" + pidfile + "'; echo ready; wait")));
      auto pid = ReadPidFile(pidfile);
      ASSERT_TRUE(pid.has_value());
      pids.push_back(*pid);
    }
    for (auto& r : runs) EXPECT_FALSE(r->done());
    // An invalid request queued but not yet delivered is also completed by the destructor.
    CommandRequest bad = Req("x");
    bad.working_directory = base::FilePath("/nope");
    runs.push_back(Start(env, bad));
  }  // ~LocalEnvironment: completion callbacks run synchronously here
  for (size_t i = 0; i < 3; ++i) {
    ASSERT_TRUE(runs[i]->done());
    EXPECT_EQ(runs[i]->result->status, ExecutionStatus::kCancelled);
    EXPECT_TRUE(DirectChildReaped(runs[i]->result->metrics.pid));
    EXPECT_TRUE(WaitProcessGone(pids[i]));
  }
  ASSERT_TRUE(runs[3]->done());
  EXPECT_EQ(runs[3]->result->status, ExecutionStatus::kInvalidRequest);
  Settle();
  for (auto& r : runs) EXPECT_EQ(r->completions, 1);
}

MINISWE_TEST(Env_EnvironmentMayBeDestroyedFromACompletionCallback) {
  auto env = std::make_unique<LocalEnvironment>();
  auto run = std::make_unique<Run>();
  Run* r = run.get();
  auto other = Start(*env, Req("sleep 30"));
  run->handle = env->Execute(
      Req("echo bye"), OutputCallback(),
      base::BindOnce(
          [](Run* r, std::unique_ptr<LocalEnvironment>* env, CommandResult result) {
            ++r->completions;
            r->result = std::move(result);
            env->reset();  // legal: the destructor cancels `other` and drains the queue
            Poke();
          },
          r, &env));
  ASSERT_TRUE(Wait(*run));
  EXPECT_TRUE(env == nullptr);
  ASSERT_TRUE(other->done());
  EXPECT_EQ(other->result->status, ExecutionStatus::kCancelled);
  Settle();
  EXPECT_EQ(run->completions, 1);
  EXPECT_EQ(other->completions, 1);
}

MINISWE_TEST(Env_EnvironmentMayBeDestroyedFromAnOutputCallback) {
  auto env = std::make_unique<LocalEnvironment>();
  auto run = Start(*env, Req("echo data; sleep 30"));
  run->on_chunk = [&](Run&, const OutputChunk&) { env.reset(); };
  ASSERT_TRUE(Wait(*run));
  EXPECT_TRUE(env == nullptr);
  EXPECT_EQ(run->result->status, ExecutionStatus::kCancelled);
  EXPECT_EQ(run->result->stdout_data, std::string("data\n"));
  Settle();
  ExpectReapedAndOnce(*run);
}

MINISWE_TEST(Env_RunDestroyedWhileExecutionRunsDoesNotCrash) {
  LocalEnvironment env(FastConfig());
  {
    auto run = Start(env, Req("echo data1; sleep 0.05; echo data2"));
    (void)run;
  }
  Settle(base::Milliseconds(200));
  EXPECT_EQ(env.active_executions(), size_t{0});
}

/// 28
MINISWE_TEST(Env_ExactlyOnceUnderTimeoutCancelAndExitRaces) {
  LocalEnvironment env(FastConfig());
  std::vector<std::unique_ptr<Run>> runs;
  for (int i = 0; i < 60; ++i) {
    CommandRequest request = Req(i % 2 ? "true" : "sleep 0.01");
    request.timeout = base::Milliseconds(1 + (i % 7) * 3);
    runs.push_back(Start(env, request));
    if (i % 3 == 0) runs.back()->handle->Cancel();
    if (i % 5 == 0) Settle(base::Milliseconds(i % 4));
    if (i % 4 == 0) runs.back()->handle->Cancel();
  }
  for (auto& r : runs) {
    ASSERT_TRUE(Wait(*r));
    const auto s = r->result->status;
    EXPECT_TRUE(s == ExecutionStatus::kExited || s == ExecutionStatus::kTimedOut ||
                s == ExecutionStatus::kCancelled || s == ExecutionStatus::kSignaled);
  }
  Settle(base::Milliseconds(300));
  for (auto& r : runs) ExpectReapedAndOnce(*r);
  EXPECT_EQ(env.active_executions(), size_t{0});
}

/// 29 is checked by ExpectReapedAndOnce throughout; this one covers the odd paths.
MINISWE_TEST(Env_NoZombiesAfterAnyTerminalPath) {
  LocalEnvironment env(FastConfig());
  std::vector<std::unique_ptr<Run>> runs;
  runs.push_back(Start(env, Req("exit 3")));
  runs.push_back(Start(env, Req("kill -SEGV $$")));
  CommandRequest timeout = Req("sleep 30");
  timeout.timeout = base::Milliseconds(100);
  runs.push_back(Start(env, timeout));
  runs.push_back(Start(env, Req("sleep 100 & echo x")));
  auto cancelled = Start(env, Req("sleep 30"));
  Settle(base::Milliseconds(50));
  cancelled->handle->Cancel();
  for (auto& r : runs) ASSERT_TRUE(Wait(*r));
  ASSERT_TRUE(Wait(*cancelled));
  runs.push_back(std::move(cancelled));
  Settle();
  for (auto& r : runs) ExpectReapedAndOnce(*r);
}

/// 30
MINISWE_TEST(Env_ChildrenDoNotInheritDescriptors) {
  const int leaked = open("/dev/null", O_RDONLY);  // deliberately without O_CLOEXEC
  ASSERT_TRUE(leaked >= 0);
  LocalEnvironment env;
  auto r = RunOne(env, Req("ls /proc/$$/fd"));
  close(leaked);
  // 0-2 are the redirected stdio; 3 is `ls`'s own handle on the directory it lists.
  // Anything else, in particular `leaked` or one of our pipes, would show up here.
  EXPECT_EQ(r.stdout_data, std::string("0\n1\n2\n3\n"));
}

/// A signal that the host ignores stays ignored across `execve`, unless it is reset.
/// `base::LaunchProcess` resets all of them on x86-64 but only a few on arm64.
MINISWE_TEST(Env_ChildrenDoNotInheritIgnoredSignals) {
  const auto old_pipe = signal(SIGPIPE, SIG_IGN);
  const auto old_usr1 = signal(SIGUSR1, SIG_IGN);
  LocalEnvironment env;
  auto r = RunOne(env, Req("grep SigIgn /proc/self/status; yes | head -n 1; echo ${PIPESTATUS[0]}"));
  signal(SIGPIPE, old_pipe);
  signal(SIGUSR1, old_usr1);
  EXPECT_EQ(r.stdout_data, std::string("SigIgn:\t0000000000000000\ny\n141\n"));
  EXPECT_EQ(r.stderr_data, std::string());
}

MINISWE_TEST(Env_NoDescriptorLeaksAcrossAllPaths) {
  {
    LocalEnvironment warmup(FastConfig());  // lazily created process-wide state
    RunOne(warmup, Req("echo warm"));
  }
  Settle();
  const int before = CountOpenFds();
  {
    LocalEnvironment env(FastConfig());
    for (int i = 0; i < 25; ++i) {
      RunOne(env, Req("echo a; echo b >&2"));
      CommandRequest timeout = Req("sleep 30");
      timeout.timeout = base::Milliseconds(30);
      RunOne(env, timeout);
      auto run = Start(env, Req("sleep 30"));
      run->handle->Cancel();
      Wait(*run);
      CommandRequest big = Req("head -c 3000000 /dev/zero");
      big.max_stdout_bytes = 10;
      RunOne(env, big);
      RunOne(env, Req("sleep 100 & echo x"));
      CommandRequest bad = Req("x");
      bad.working_directory = base::FilePath("/nope");
      RunOne(env, bad);
    }
  }
  Settle();
  EXPECT_EQ(CountOpenFds(), before);
}

/// Fresh process semantics.
MINISWE_TEST(Env_NoStateSurvivesBetweenInvocations) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const std::string marker = dir.GetPath().Append("persist").value();
  LocalEnvironment env;
  CommandRequest first = Req("cd /usr; export LEAK=1; MYVAR=2; alias ll=ls; f() { echo f; }; touch '" + marker + "'");
  EXPECT_EQ(RunOne(env, first).exit_code, std::optional<int>(0));
  auto r = RunOne(env, Req("pwd; echo \"[$LEAK][$MYVAR]\"; type f 2>&1 | head -1; test -e '" + marker + "' && echo file-persists"));
  EXPECT_EQ(r.stdout_data.substr(0, 11), std::string("/tmp\n[][]\n/"));
  EXPECT_NE(r.stdout_data.find("f: not found"), std::string::npos);  // function is gone
  EXPECT_NE(r.stdout_data.find("file-persists"), std::string::npos);  // the filesystem does persist
}

MINISWE_TEST(Env_BashIsNeitherInteractiveNorLogin) {
  LocalEnvironment env;
  auto r = RunOne(env, Req("case $- in *i*) echo interactive;; *) echo non-interactive;; esac; shopt -q login_shell && echo login || echo not-login"));
  EXPECT_EQ(r.stdout_data, std::string("non-interactive\nnot-login\n"));
}

MINISWE_TEST(Env_DoesNotBlockOtherWorkWhileCommandsRun) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  Fifo gate = Fifo::Make(dir.GetPath(), "gate");
  LocalEnvironment env;
  auto slow = Start(env, Req("read -r _ < '" + gate.path + "'"));
  int ticks = 0;
  base::RepeatingTimer timer;
  timer.Start(FROM_HERE, base::Milliseconds(5), base::BindRepeating([](int* t) { ++*t; }, &ticks));
  for (int i = 0; i < 20; ++i) EXPECT_EQ(RunOne(env, Req("true")).exit_code, std::optional<int>(0));
  EXPECT_FALSE(slow->done());
  Settle(base::Milliseconds(100));
  EXPECT_TRUE(ticks >= 10);  // the loop kept running its timer all along
  gate.Release();
  ASSERT_TRUE(Wait(*slow));
}

MINISWE_TEST(Env_WithoutPidfdUsesTheThreadPoolFallback) {
  LocalEnvironmentConfig c = FastConfig();
  c.use_pidfd = false;
  LocalEnvironment env(c);
  EXPECT_EQ(RunOne(env, Req("echo viathread; exit 4")).exit_code, std::optional<int>(4));
  CommandRequest timeout = Req("sleep 30");
  timeout.timeout = base::Milliseconds(100);
  EXPECT_EQ(RunOne(env, timeout).status, ExecutionStatus::kTimedOut);
  auto run = Start(env, Req("sleep 30"));
  Settle(base::Milliseconds(50));
  run->handle->Cancel();
  ASSERT_TRUE(Wait(*run));
  EXPECT_EQ(run->result->status, ExecutionStatus::kCancelled);
  Settle();
  ExpectReapedAndOnce(*run);
}

/// 32
MINISWE_TEST(Env_RepeatedExecutionStress) {
  LocalEnvironmentConfig c;
  c.max_concurrent_executions = 32;
  LocalEnvironment env(c);
  const int fds_before = CountOpenFds();
  for (int i = 0; i < 300; ++i) {
    auto r = RunOne(env, Req("echo " + std::to_string(i)));
    ASSERT_TRUE(r.status == ExecutionStatus::kExited);
    EXPECT_EQ(r.stdout_data, std::to_string(i) + "\n");
  }
  for (int round = 0; round < 10; ++round) {
    std::vector<std::unique_ptr<Run>> runs;
    for (int i = 0; i < 32; ++i) runs.push_back(Start(env, Req("echo " + std::to_string(i) + "; echo e >&2")));
    for (int i = 0; i < 32; ++i) {
      ASSERT_TRUE(Wait(*runs[i]));
      EXPECT_EQ(runs[i]->result->stdout_data, std::to_string(i) + "\n");
      EXPECT_EQ(runs[i]->result->exit_code, std::optional<int>(0));
    }
  }
  Settle();
  EXPECT_EQ(CountOpenFds(), fds_before);
  EXPECT_EQ(env.active_executions(), size_t{0});
}

}  // namespace miniswe::testing
