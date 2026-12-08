// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// bash_cli: runs one command through LocalEnvironment, streaming its output.
///
/// Exit codes: the command's own exit code when it exited (0-255); 128+N if it was
/// killed by signal N; 124 timeout; 130 cancelled (Ctrl+C, SIGTERM, SIGHUP); 126 could not be started;
/// 2 usage or invalid request; 75 rejected (limit); 70 internal error. A command that
/// itself exits with 124/126/130 is indistinguishable by exit code; the status line on
/// stderr says which case it was.

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "base/at_exit.h"
#include "base/command_line.h"
#include "base/feature_list.h"
#include "base/files/file_descriptor_watcher_posix.h"
#include "base/functional/bind.h"
#include "base/run_loop.h"
#include "base/strings/string_number_conversions.h"
#include "base/task/single_thread_task_executor.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "foundation/allocator/foundation_allocator.h"
#include "miniswe/environment/local/local_environment.h"

namespace {

using miniswe::environment::CommandRequest;
using miniswe::environment::CommandResult;
using miniswe::environment::ExecutionStatus;
using miniswe::environment::OutputChunk;
using miniswe::environment::OutputStream;

int g_signal_pipe[2] = {-1, -1};
void OnStopSignal(int) {
  const int saved = errno;
  const char byte = 1;
  ssize_t ignored = write(g_signal_pipe[1], &byte, 1);
  (void)ignored;
  errno = saved;
}

const char kUsage[] =
    "Usage: bash_cli --command=<text> [options]\n"
    "  --command=TEXT            command run with `bash --noprofile --norc -c`\n"
    "  --cwd=DIR                 absolute working directory (default: current)\n"
    "  --timeout=SECONDS         deadline (default: none)\n"
    "  --max-stdout-bytes=N      capture limit; output past it is counted, not kept\n"
    "  --max-stderr-bytes=N\n"
    "  --termination-grace=SECONDS  SIGTERM->SIGKILL delay (default 2)\n"
    "  --verbose                 print metrics\n"
    "  --help\n"
    "Output is streamed as it arrives; stdout and stderr are not interleaved in any\n"
    "guaranteed order. Ctrl+C (or SIGTERM/SIGHUP) cancels the command.\n"
    "Exit codes: command's code | 128+signal | 124 timeout | 130 cancelled |\n"
    "            126 not started | 2 usage/invalid | 75 rejected | 70 internal\n";

int Usage(const std::string& message) {
  std::fprintf(stderr, "bash_cli: %s\n\n%s", message.c_str(), kUsage);
  return 2;
}

bool ParseSeconds(const base::CommandLine& cl, const char* name, std::optional<base::TimeDelta>* out,
                  std::string* error) {
  if (!cl.HasSwitch(name)) return true;
  double seconds = 0;
  if (!base::StringToDouble(cl.GetSwitchValueASCII(name), &seconds) || seconds < 0) {
    *error = std::string("--") + name + " needs a non-negative number of seconds";
    return false;
  }
  *out = base::Seconds(seconds);
  return true;
}

bool ParseBytes(const base::CommandLine& cl, const char* name, std::optional<size_t>* out,
                std::string* error) {
  if (!cl.HasSwitch(name)) return true;
  uint64_t value = 0;
  if (!base::StringToUint64(cl.GetSwitchValueASCII(name), &value)) {
    *error = std::string("--") + name + " needs a non-negative integer";
    return false;
  }
  *out = static_cast<size_t>(value);
  return true;
}

int ExitCodeFor(const CommandResult& r) {
  switch (r.status) {
    case ExecutionStatus::kExited: return r.exit_code.value_or(0);
    case ExecutionStatus::kSignaled: return 128 + r.termination_signal.value_or(0);
    case ExecutionStatus::kTimedOut: return 124;
    case ExecutionStatus::kCancelled: return 130;
    case ExecutionStatus::kLaunchFailed: return 126;
    case ExecutionStatus::kInvalidRequest: return 2;
    case ExecutionStatus::kRejected: return 75;
    case ExecutionStatus::kInternalError: return 70;
  }
  return 70;
}

}  // namespace

int main(int argc, char** argv) {
  foundation::InitializeAllocator();
  base::AtExitManager at_exit;
  base::CommandLine::Init(argc, argv);
  const base::CommandLine& cl = *base::CommandLine::ForCurrentProcess();
  if (cl.HasSwitch("help")) {
    std::fputs(kUsage, stdout);
    return 0;
  }
  if (!cl.HasSwitch("command")) return Usage("--command is required");

  CommandRequest request;
  request.command = cl.GetSwitchValueASCII("command");
  if (cl.HasSwitch("cwd")) request.working_directory = cl.GetSwitchValuePath("cwd");
  std::string error;
  if (!ParseSeconds(cl, "timeout", &request.timeout, &error) ||
      !ParseSeconds(cl, "termination-grace", &request.termination_grace, &error) ||
      !ParseBytes(cl, "max-stdout-bytes", &request.max_stdout_bytes, &error) ||
      !ParseBytes(cl, "max-stderr-bytes", &request.max_stderr_bytes, &error))
    return Usage(error);
  const bool verbose = cl.HasSwitch("verbose");

  base::FeatureList::InitInstance("", "");
  base::SingleThreadTaskExecutor executor(base::MessagePumpType::IO);
  base::ThreadPoolInstance::CreateAndStartWithDefaultParams("bash_cli");

  if (pipe(g_signal_pipe) != 0) return Usage("pipe() failed");
  fcntl(g_signal_pipe[0], F_SETFL, O_NONBLOCK);
  fcntl(g_signal_pipe[1], F_SETFL, O_NONBLOCK);
  struct sigaction action = {};
  action.sa_handler = OnStopSignal;
  sigemptyset(&action.sa_mask);
  // The command runs in its own process group, so a signal aimed at this program would
  // not reach it: turn all the usual ones into a cancellation.
  for (int signal_number : {SIGINT, SIGTERM, SIGHUP}) sigaction(signal_number, &action, nullptr);

  int exit_code = 70;
  {
    base::FileDescriptorWatcher watcher(executor.task_runner());
    miniswe::environment::LocalEnvironment environment;
    base::RunLoop run_loop;
    auto handle = environment.Execute(
        std::move(request),
        base::BindRepeating([](const OutputChunk& chunk) {
          FILE* f = chunk.stream == OutputStream::kStdout ? stdout : stderr;
          std::fwrite(chunk.data.data(), 1, chunk.data.size(), f);
          std::fflush(f);
        }),
        base::BindOnce(
            [](int* exit_code, bool verbose, base::OnceClosure quit, CommandResult r) {
              std::fprintf(stderr, "\n[%s", miniswe::environment::ExecutionStatusToString(r.status));
              if (r.exit_code) std::fprintf(stderr, ", exit code %d", *r.exit_code);
              if (r.termination_signal) std::fprintf(stderr, ", signal %d", *r.termination_signal);
              std::fprintf(stderr, ", %.3f s", r.duration.InSecondsF());
              if (r.stdout_truncated)
                std::fprintf(stderr, ", stdout truncated (%llu bytes seen)",
                             static_cast<unsigned long long>(r.stdout_bytes_received));
              if (r.stderr_truncated)
                std::fprintf(stderr, ", stderr truncated (%llu bytes seen)",
                             static_cast<unsigned long long>(r.stderr_bytes_received));
              std::fprintf(stderr, "]\n");
              if (!r.error_message.empty())
                std::fprintf(stderr, "bash_cli: %s\n", r.error_message.c_str());
              if (verbose) {
                const auto& m = r.metrics;
                std::fprintf(stderr,
                             "pid %d, launch %.2f ms, runtime %.2f ms, cleanup %.2f ms, "
                             "stdout %llu B, stderr %llu B\n",
                             static_cast<int>(m.pid), m.launch_duration.InMillisecondsF(),
                             m.process_runtime ? m.process_runtime->InMillisecondsF() : -1.0,
                             m.cleanup_duration.InMillisecondsF(),
                             static_cast<unsigned long long>(r.stdout_bytes_received),
                             static_cast<unsigned long long>(r.stderr_bytes_received));
              }
              *exit_code = ExitCodeFor(r);
              std::move(quit).Run();
            },
            &exit_code, verbose, run_loop.QuitClosure()));
    auto controller = base::FileDescriptorWatcher::WatchReadable(
        g_signal_pipe[0], base::BindRepeating(
                              [](miniswe::environment::ExecutionHandle* handle) {
                                char buffer[16];
                                while (read(g_signal_pipe[0], buffer, sizeof(buffer)) > 0) {
                                }
                                handle->Cancel();
                              },
                              base::Unretained(handle.get())));
    run_loop.Run();
  }
  base::ThreadPoolInstance::Get()->Shutdown();
  return exit_code;
}
