// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Runs a program on a pseudo-terminal, as a shell would: the program is in a process group
/// of its own, in the foreground, so that Ctrl+C, Ctrl+Z, `fg` and the window size work as
/// they do for a user. What the program writes goes into a model of a terminal.

#ifndef MINISWE_TESTS_INTEGRATION_PTY_PROGRAM_H_
#define MINISWE_TESTS_INTEGRATION_PTY_PROGRAM_H_

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/files/file_descriptor_watcher_posix.h"
#include "base/functional/bind.h"
#include "tests/loop_util.h"
#include "tests/terminal_model.h"

#ifndef SYS_close_range  // the sysroot's headers are older than the kernel
#define SYS_close_range 436
#endif

extern char** environ;

namespace miniswe::testing {

/// The small shell between the test and the program. It uses only what is safe in a child
/// of a process with threads.
namespace pty_internal {

constexpr char kStarted = 'P';
constexpr char kStopped = 'S';
constexpr char kExited = 'X';

struct Event {
  char kind = 0;
  int value = 0;
};

inline void Report(int fd, char kind, int value) {
  Event event;
  event.kind = kind;
  event.value = value;
  const ssize_t ignored = write(fd, &event, sizeof(event));
  (void)ignored;
}

[[noreturn]] inline void Shell(int master, int slave, int report, int command, const char* cwd,
                               char* const* argv, char* const* envp) {
  close(master);
  setsid();
  ioctl(slave, TIOCSCTTY, 0);
  signal(SIGTTOU, SIG_IGN);  // to take the terminal back from the background
  signal(SIGHUP, SIG_IGN);   // the shell outlives its terminal long enough to tell
  const pid_t shell_group = getpgrp();
  const pid_t pid = fork();
  if (pid == 0) {
    setpgid(0, 0);
    signal(SIGTTOU, SIG_DFL);  // an ignored signal stays ignored after exec
    signal(SIGHUP, SIG_DFL);
    dup2(slave, 0);
    dup2(slave, 1);
    dup2(slave, 2);
    syscall(SYS_close_range, 3, ~0U, 0);
    if (chdir(cwd) == 0) execve(argv[0], argv, envp);
    _exit(127);
  }
  setpgid(pid, pid);
  tcsetpgrp(slave, pid);
  Report(report, kStarted, pid);
  for (;;) {
    int status = 0;
    const pid_t done = waitpid(pid, &status, WUNTRACED);
    if (done < 0 && errno == EINTR) continue;
    if (done < 0) _exit(1);
    if (WIFSTOPPED(status)) {
      tcsetpgrp(slave, shell_group);  // the shell has the terminal again
      Report(report, kStopped, 0);
      char go = 0;
      if (read(command, &go, 1) != 1) _exit(1);  // `fg`
      tcsetpgrp(slave, pid);
      kill(pid, SIGCONT);
      continue;
    }
    Report(report, kExited, status);
    _exit(0);
  }
}

}  // namespace pty_internal

inline bool SameAttributes(const termios& a, const termios& b) {
  return a.c_iflag == b.c_iflag && a.c_oflag == b.c_oflag && a.c_cflag == b.c_cflag &&
         a.c_lflag == b.c_lflag && std::memcmp(a.c_cc, b.c_cc, sizeof(a.c_cc)) == 0;
}

/// What a terminal answers to the questions the program asks when it starts.
enum class Replies { kNone, kDeviceAttributes, kKitty };

class PtyProgram {
 public:
  struct Options {
    std::string program;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;  ///< added to the environment, or replacing it
    std::string cwd = "/";
    int columns = 100;
    int rows = 30;
    Replies replies = Replies::kKitty;
  };

  explicit PtyProgram(const Options& options)
      : options_(options), model_(options.columns, options.rows, true) {
    master_ = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK_GE(master_, 0);
    CHECK_EQ(grantpt(master_), 0);
    CHECK_EQ(unlockpt(master_), 0);
    char name[128];
    CHECK_EQ(ptsname_r(master_, name, sizeof(name)), 0);
    const int slave = open(name, O_RDWR | O_NOCTTY);
    CHECK_GE(slave, 0);
    termios attributes = {};
    attributes.c_iflag = ICRNL | IXON;
    attributes.c_oflag = OPOST | ONLCR;
    attributes.c_cflag = CS8 | CREAD | B38400;
    attributes.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN;
    attributes.c_cc[VINTR] = 3;
    attributes.c_cc[VQUIT] = 28;
    attributes.c_cc[VERASE] = 127;
    attributes.c_cc[VKILL] = 21;
    attributes.c_cc[VEOF] = 4;
    attributes.c_cc[VSUSP] = 26;
    attributes.c_cc[VMIN] = 1;
    attributes.c_cc[VTIME] = 0;
    CHECK_EQ(tcsetattr(slave, TCSANOW, &attributes), 0);
    SetWindow(options.columns, options.rows);
    initial_ = Attributes();
    fcntl(master_, F_SETFL, fcntl(master_, F_GETFL) | O_NONBLOCK);

    // Everything the child needs is made before the fork.
    std::vector<std::string> argv_text = {options.program};
    argv_text.insert(argv_text.end(), options.args.begin(), options.args.end());
    std::map<std::string, std::string> env;
    for (char** e = environ; *e; ++e) {
      const std::string entry = *e;
      env[entry.substr(0, entry.find('='))] = entry.substr(entry.find('=') + 1);
    }
    for (const auto& [name_, value] : options.env) env[name_] = value;
    std::vector<std::string> env_text;
    for (const auto& [name_, value] : env) env_text.push_back(name_ + "=" + value);
    std::vector<char*> argv;
    for (std::string& text : argv_text) argv.push_back(text.data());
    argv.push_back(nullptr);
    std::vector<char*> envp;
    for (std::string& text : env_text) envp.push_back(text.data());
    envp.push_back(nullptr);

    int report[2];
    int command[2];
    CHECK_EQ(pipe2(report, O_CLOEXEC | O_NONBLOCK), 0);
    CHECK_EQ(pipe2(command, O_CLOEXEC), 0);
    shell_ = fork();
    CHECK_GE(shell_, 0);
    if (shell_ == 0) {
      pty_internal::Shell(master_, slave, report[1], command[0], options.cwd.c_str(), argv.data(),
                          envp.data());
    }
    close(slave);
    close(report[1]);
    close(command[0]);
    report_ = report[0];
    command_ = command[1];
    master_watcher_ = base::FileDescriptorWatcher::WatchReadable(
        master_, base::BindRepeating(&PtyProgram::OnOutput, base::Unretained(this)));
    report_watcher_ = base::FileDescriptorWatcher::WatchReadable(
        report_, base::BindRepeating(&PtyProgram::OnReport, base::Unretained(this)));
  }

  ~PtyProgram() {
    if (!exited_) {
      if (pid_ > 0) kill(pid_, SIGKILL);
      kill(shell_, SIGKILL);
    }
    waitpid(shell_, nullptr, 0);
    master_watcher_.reset();
    report_watcher_.reset();
    if (master_ >= 0) close(master_);
    close(report_);
    close(command_);
  }

  /// What the user types.
  void Type(std::string_view bytes) {
    while (!bytes.empty()) {
      const ssize_t n = write(master_, bytes.data(), bytes.size());
      if (n > 0) {
        bytes.remove_prefix(static_cast<size_t>(n));
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else if (n < 0 && errno == EAGAIN) {
        pollfd wait = {master_, POLLOUT, 0};
        poll(&wait, 1, 100);
      } else {
        return;
      }
    }
  }

  /// The window changes: the terminal rewraps, and the program is told.
  void Resize(int columns, int rows) {
    ReadOutput();  // what was written before is shown at the old size
    SetWindow(columns, rows);
    model_.Resize(columns, rows);
  }

  void Signal(int number) { kill(pid_, number); }
  /// The terminal goes away: the program is hung up on and reads the end of its input.
  void HangUp() {
    master_watcher_.reset();
    close(master_);
    master_ = -1;
  }
  /// `fg` after a stop.
  void Continue() {
    stopped_ = false;
    const ssize_t ignored = write(command_, "g", 1);
    (void)ignored;
  }

  termios Attributes() const {
    termios attributes = {};
    if (master_ >= 0) tcgetattr(master_, &attributes);
    return attributes;
  }
  const termios& initial() const { return initial_; }

  Model& screen() { return model_; }
  const std::string& output() const { return output_; }
  bool exited() const { return exited_; }
  bool stopped() const { return stopped_; }
  int status() const { return status_; }
  bool exited_normally() const { return exited_ && WIFEXITED(status_); }
  int exit_code() const { return WIFEXITED(status_) ? WEXITSTATUS(status_) : -1; }
  pid_t pid() const { return pid_; }

  /// Everything on the screen and in the scrollback, a line to a row, without trailing
  /// blanks and blank rows at the end.
  std::string Text() {
    std::string text;
    for (const Row& row : model_.All()) {
      std::string line = TextOf(row);
      line.erase(line.find_last_not_of(' ') + 1);
      text += line + "\n";
    }
    text.erase(text.find_last_not_of('\n') + 1);
    return text;
  }
  /// Rows joined by wraps are one line.
  std::vector<std::string> Lines() {
    std::vector<std::string> lines;
    std::string current;
    for (const Row& row : model_.All()) {
      std::string line = TextOf(row);
      if (!row.soft) line.erase(line.find_last_not_of(' ') + 1);
      current += line;
      if (!row.soft) {
        lines.push_back(current);
        current.clear();
      }
    }
    if (!current.empty()) lines.push_back(current);
    return lines;
  }

 private:
  void SetWindow(int columns, int rows) {
    winsize size = {};
    size.ws_col = static_cast<unsigned short>(columns);
    size.ws_row = static_cast<unsigned short>(rows);
    ioctl(master_, TIOCSWINSZ, &size);
  }

  void OnOutput() {
    ReadOutput();
    Poke();
  }

  void ReadOutput() {
    if (master_ < 0) return;
    char buffer[4096];
    for (;;) {
      const ssize_t n = read(master_, buffer, sizeof(buffer));
      if (n > 0) {
        output_.append(buffer, static_cast<size_t>(n));
        held_.append(buffer, static_cast<size_t>(n));
        Show();
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else if (n < 0 && errno == EAGAIN) {
        return;
      } else {
        master_watcher_.reset();  // the program and its shell are gone
        return;
      }
    }
  }

  /// Feeds the model what is complete; a sequence or character cut by the read waits.
  void Show() {
    size_t end = held_.size();
    const size_t escape = held_.rfind('\x1b');
    if (escape != std::string::npos && held_.size() - escape < 64) {
      size_t i = escape + 1;
      if (i < held_.size() && held_[i] == '[') {
        ++i;
        while (i < held_.size() && held_[i] >= 0x30 && held_[i] <= 0x3F) ++i;
        if (i >= held_.size()) end = escape;
      } else if (i >= held_.size()) {
        end = escape;
      }
    }
    for (size_t i = held_.size(); i > 0 && held_.size() - i < 4 && end == held_.size(); --i) {
      const unsigned char c = static_cast<unsigned char>(held_[i - 1]);
      if (c < 0x80) break;
      if (c >= 0xC0) {  // the start of a character: is it all here?
        char32_t code = 0;
        if (miniswe::terminal::DecodeUtf8(held_, i - 1, &code) == 0) end = i - 1;
        break;
      }
    }
    model_.Feed(std::string_view(held_).substr(0, end));
    held_.erase(0, end);
    Answer();
  }

  /// A terminal answers in order: the Kitty question, then the device attributes.
  void Answer() {
    if (model_.kitty_queries() > kitty_answered_) {
      kitty_answered_ = model_.kitty_queries();
      if (options_.replies == Replies::kKitty) Type("\x1b[?0u");
    }
    if (model_.device_queries() > device_answered_) {
      device_answered_ = model_.device_queries();
      if (options_.replies != Replies::kNone) Type("\x1b[?62;4c");
    }
  }

  void OnReport() {
    pty_internal::Event event;
    while (read(report_, &event, sizeof(event)) == static_cast<ssize_t>(sizeof(event))) {
      if (event.kind == pty_internal::kStarted) pid_ = event.value;
      if (event.kind == pty_internal::kStopped) stopped_ = true;
      if (event.kind == pty_internal::kExited) {
        exited_ = true;
        status_ = event.value;
        ReadOutput();
      }
    }
    Poke();
  }

  Options options_;
  Model model_;
  int master_ = -1;
  int report_ = -1;
  int command_ = -1;
  pid_t shell_ = -1;
  pid_t pid_ = -1;
  bool exited_ = false;
  bool stopped_ = false;
  int status_ = 0;
  termios initial_ = {};
  std::string output_;
  std::string held_;
  int kitty_answered_ = 0;
  int device_answered_ = 0;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> master_watcher_;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> report_watcher_;
};

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_INTEGRATION_PTY_PROGRAM_H_
