// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_TESTS_INTEGRATION_ENVIRONMENT_UTIL_H_
#define MINISWE_TESTS_INTEGRATION_ENVIRONMENT_UTIL_H_

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/memory/weak_ptr.h"
#include "base/timer/timer.h"
#include "miniswe/environment/local/local_environment.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

namespace miniswe::testing {

using namespace miniswe::environment;

/// Everything one execution reported.
struct Run {
  std::vector<OutputChunk> chunks;
  std::string live_stdout, live_stderr;
  std::optional<CommandResult> result;
  int completions = 0;
  std::unique_ptr<ExecutionHandle> handle;
  std::function<void(Run&, const OutputChunk&)> on_chunk;  ///< optional hook
  bool done() const { return result.has_value(); }

  base::WeakPtrFactory<Run> weak_factory_{this};
};

inline std::unique_ptr<Run> Start(Environment& env, CommandRequest request) {
  auto run = std::make_unique<Run>();
  run->handle = env.Execute(
      std::move(request),
      base::BindRepeating(
          [](base::WeakPtr<Run> r, const OutputChunk& chunk) {
            if (!r) return;
            r->chunks.push_back(chunk);
            (chunk.stream == OutputStream::kStdout ? r->live_stdout : r->live_stderr) += chunk.data;
            if (r->on_chunk) r->on_chunk(*r, chunk);
            Poke();
          },
          run->weak_factory_.GetWeakPtr()),
      base::BindOnce(
          [](base::WeakPtr<Run> r, CommandResult result) {
            if (!r) return;
            ++r->completions;
            r->result = std::move(result);
            Poke();
          },
          run->weak_factory_.GetWeakPtr()));
  return run;
}

inline bool Wait(Run& run, base::TimeDelta limit = base::Seconds(20)) {
  return RunUntil([&] { return run.done(); }, limit);
}

inline CommandRequest Req(const std::string& command) {
  CommandRequest r;
  r.command = command;
  r.working_directory = base::FilePath("/tmp");
  return r;
}

/// Runs one command to completion.
inline CommandResult RunOne(Environment& env, CommandRequest request) {
  auto run = Start(env, std::move(request));
  if (!Wait(*run)) {
    Fail(__FILE__, __LINE__, "command did not complete");
    return CommandResult();
  }
  return *run->result;
}

inline int CountOpenFds() {
  int count = 0;
  if (DIR* d = opendir("/proc/self/fd")) {
    while (readdir(d)) ++count;
    closedir(d);
  }
  return count - 3;  // ".", ".." and the descriptor of this scan
}

/// A FIFO opened read-write so that neither side blocks on open().
struct Fifo {
  std::string path;
  base::ScopedFD fd;
  static Fifo Make(const base::FilePath& dir, const std::string& name) {
    Fifo f;
    f.path = dir.Append(name).value();
    mkfifo(f.path.c_str(), 0600);
    f.fd.reset(open(f.path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
    return f;
  }
  void Release() const {
    const ssize_t n = write(fd.get(), "go\n", 3);
    (void)n;
  }
};

inline std::optional<pid_t> ReadPidFile(const std::string& path, base::TimeDelta limit = base::Seconds(5)) {
  std::optional<pid_t> pid;
  RunUntil(
      [&] {
        std::string text;
        if (base::ReadFileToString(base::FilePath(path), &text) && !text.empty() &&
            text.back() == '\n') {
          pid = static_cast<pid_t>(std::atoi(text.c_str()));
          return true;
        }
        return false;
      },
      limit);
  return pid;
}

/// Gone, or only a zombie waiting for its (non-test) parent to reap it.
inline bool ProcessGone(pid_t pid) {
  std::string stat;
  if (!base::ReadFileToString(base::FilePath("/proc/" + std::to_string(pid) + "/stat"), &stat))
    return true;
  const size_t close = stat.rfind(')');
  return close != std::string::npos && close + 2 < stat.size() && stat[close + 2] == 'Z';
}

inline bool WaitProcessGone(pid_t pid, base::TimeDelta limit = base::Seconds(5)) {
  return RunUntil([&] { return ProcessGone(pid); }, limit);
}

/// True if the direct child was reaped (waitpid says there is no such child).
inline bool DirectChildReaped(pid_t pid) {
  int status = 0;
  return waitpid(pid, &status, WNOHANG) == -1 && errno == ECHILD;
}

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_INTEGRATION_ENVIRONMENT_UTIL_H_
