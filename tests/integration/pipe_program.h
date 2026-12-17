// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Runs a program with its standard input, output and error on pipes, as a client of a
/// program that speaks JSON lines (ACP) would. The program is in a process group of its
/// own. PtyProgram::Options say what to run.

#ifndef MINISWE_TESTS_INTEGRATION_PIPE_PROGRAM_H_
#define MINISWE_TESTS_INTEGRATION_PIPE_PROGRAM_H_

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_descriptor_watcher_posix.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/time/time.h"
#include "base/values.h"
#include "tests/integration/pty_program.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

namespace miniswe::testing {

class PipeProgram {
 public:
  explicit PipeProgram(const PtyProgram::Options& options) {
    // Everything the child needs is made before the fork: only async-signal-safe calls
    // are allowed in a child of a process with threads.
    std::vector<std::string> argv_text = {options.program};
    argv_text.insert(argv_text.end(), options.args.begin(), options.args.end());
    std::map<std::string, std::string> env;
    for (char** e = environ; *e; ++e) {
      const std::string entry = *e;
      env[entry.substr(0, entry.find('='))] = entry.substr(entry.find('=') + 1);
    }
    for (const auto& [name, value] : options.env) env[name] = value;
    std::vector<std::string> env_text;
    for (const auto& [name, value] : env) env_text.push_back(name + "=" + value);
    std::vector<char*> argv;
    for (std::string& text : argv_text) argv.push_back(text.data());
    argv.push_back(nullptr);
    std::vector<char*> envp;
    for (std::string& text : env_text) envp.push_back(text.data());
    envp.push_back(nullptr);

    int in[2];
    int out[2];
    int err[2];
    CHECK_EQ(pipe2(in, O_CLOEXEC), 0);
    CHECK_EQ(pipe2(out, O_CLOEXEC), 0);
    CHECK_EQ(pipe2(err, O_CLOEXEC), 0);
    pid_ = fork();
    CHECK_GE(pid_, 0);
    if (pid_ == 0) {
      setpgid(0, 0);
      dup2(in[0], 0);
      dup2(out[1], 1);
      dup2(err[1], 2);
      syscall(SYS_close_range, 3, ~0U, 0);
      if (chdir(options.cwd.c_str()) == 0) execve(argv[0], argv.data(), envp.data());
      _exit(127);
    }
    close(in[0]);
    close(out[1]);
    close(err[1]);
    in_ = in[1];
    out_ = out[0];
    err_ = err[0];
    fcntl(out_, F_SETFL, fcntl(out_, F_GETFL) | O_NONBLOCK);
    fcntl(err_, F_SETFL, fcntl(err_, F_GETFL) | O_NONBLOCK);
    out_watcher_ = base::FileDescriptorWatcher::WatchReadable(
        out_, base::BindRepeating(&PipeProgram::OnOutput, base::Unretained(this)));
    err_watcher_ = base::FileDescriptorWatcher::WatchReadable(
        err_, base::BindRepeating(&PipeProgram::OnError, base::Unretained(this)));
  }

  ~PipeProgram() {
    // The program is asked to end by the end of its input first: one that is killed does
    // not run its exit handlers, which write a coverage profile.
    CloseInput();
    WaitExit(base::Seconds(5));
    if (!exited_) {
      kill(-pid_, SIGKILL);
      kill(pid_, SIGKILL);
      waitpid(pid_, nullptr, 0);
    }
    out_watcher_.reset();
    err_watcher_.reset();
    if (in_ >= 0) close(in_);
    close(out_);
    close(err_);
  }

  /// What the client sends.
  void Write(const std::string& bytes) {
    // A program that has gone must not kill the test with SIGPIPE: block it in this thread
    // for the writes (not ignore it, which the program would inherit) and take away what
    // they raised.
    sigset_t pipe_signal, previous;
    sigemptyset(&pipe_signal);
    sigaddset(&pipe_signal, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_signal, &previous);
    std::string_view rest = bytes;
    while (!rest.empty() && in_ >= 0) {
      const ssize_t n = write(in_, rest.data(), rest.size());
      if (n > 0) {
        rest.remove_prefix(static_cast<size_t>(n));
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else {
        break;  // the program has gone
      }
    }
    const struct timespec none = {0, 0};
    while (sigtimedwait(&pipe_signal, nullptr, &none) == SIGPIPE) {
    }
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  }

  /// The client closes its end: the program reads the end of its input.
  void CloseInput() {
    if (in_ >= 0) close(in_);
    in_ = -1;
  }

  /// The next line of standard output as a JSON object; nullopt if there is none within
  /// |timeout|. A line that is not one JSON object fails the test.
  std::optional<base::Value> ReadMessage(base::TimeDelta timeout) {
    if (!RunUntil([&] { return !lines_.empty() || out_eof_; }, timeout) || lines_.empty())
      return std::nullopt;
    const std::string line = std::move(lines_.front());
    lines_.pop_front();
    std::optional<base::Value> message = base::JSONReader::Read(line, base::JSON_PARSE_RFC);
    if (!message || !message->is_dict()) {
      Fail(__FILE__, __LINE__, "standard output has a line that is not a JSON object: " + line);
      return std::nullopt;
    }
    return message;
  }

  /// Whether the program ended within |timeout|.
  bool WaitExit(base::TimeDelta timeout) {
    return RunUntil([&] { return Reap(); }, timeout);
  }

  bool exited() { return Reap(); }
  int exit_code() const { return WIFEXITED(status_) ? WEXITSTATUS(status_) : -1; }
  std::string stderr_text() const { return stderr_; }
  /// What standard output had that is not a line yet or was not read as a message.
  std::string unread_output() const {
    std::string out = partial_;
    for (const std::string& line : lines_) out += line + "\n";
    return out;
  }

 private:
  bool Reap() {
    if (exited_) return true;
    int status = 0;
    const pid_t done = waitpid(pid_, &status, WNOHANG);
    if (done == pid_) {
      exited_ = true;
      status_ = status;
      OnOutput();
      OnError();
    }
    return exited_;
  }

  void OnOutput() {
    char buffer[4096];
    for (;;) {
      const ssize_t n = read(out_, buffer, sizeof(buffer));
      if (n > 0) {
        partial_.append(buffer, static_cast<size_t>(n));
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else if (n < 0 && errno == EAGAIN) {
        break;
      } else {
        out_eof_ = true;
        out_watcher_.reset();
        break;
      }
    }
    for (size_t at = partial_.find('\n'); at != std::string::npos; at = partial_.find('\n')) {
      lines_.push_back(partial_.substr(0, at));
      partial_.erase(0, at + 1);
    }
    Poke();
  }

  void OnError() {
    char buffer[4096];
    for (;;) {
      const ssize_t n = read(err_, buffer, sizeof(buffer));
      if (n > 0) {
        stderr_.append(buffer, static_cast<size_t>(n));
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else {
        if (n == 0) err_watcher_.reset();
        break;
      }
    }
  }

  pid_t pid_ = -1;
  int in_ = -1;
  int out_ = -1;
  int err_ = -1;
  bool exited_ = false;
  bool out_eof_ = false;
  int status_ = 0;
  std::string partial_;
  std::deque<std::string> lines_;
  std::string stderr_;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> out_watcher_;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> err_watcher_;
};

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_INTEGRATION_PIPE_PROGRAM_H_
