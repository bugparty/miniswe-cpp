// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/cli/terminal_mode.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "base/time/time.h"

namespace miniswe::cli {
namespace {

// Bracketed paste; the Kitty keyboard protocol with flag 1 pushed and asked for; the
// device attributes, which every terminal answers after the Kitty reply, if it has one.
constexpr char kEnable[] = "\x1b[?2004h\x1b[>1u\x1b[?u\x1b[c";
constexpr char kEnableModifyOtherKeys[] = "\x1b[>4;2m";
constexpr char kDisableModifyOtherKeys[] = "\x1b[>4;0m";
// The Kitty flags are always popped: they were always pushed. The cursor and the wrapping
// are put back in case a crash came while the block was drawn.
constexpr char kDisable[] = "\x1b[<u\x1b[?2004l";
constexpr char kRestoreDisplay[] = "\x1b[?2026l\x1b[?25h\x1b[?7h";

constexpr int kDrainMilliseconds = 50;
constexpr int kStuckMilliseconds = 2000;

const int kCrashSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT};
constexpr size_t kCrashSignalCount = sizeof(kCrashSignals) / sizeof(kCrashSignals[0]);

/// What the crash handler needs; it may only use this and async-signal-safe calls.
struct CrashState {
  int in = -1;
  int out = -1;
  termios saved = {};
  volatile sig_atomic_t modify_other_keys = 0;
  volatile sig_atomic_t restored = 0;
  struct sigaction previous[kCrashSignalCount] = {};
  bool installed[kCrashSignalCount] = {};
  bool own_stack = false;
  alignas(16) char stack[1 << 16];
};
CrashState g_crash;

void RawWrite(int fd, const char* text) {
  size_t left = std::strlen(text);
  while (left > 0) {
    const ssize_t n = write(fd, text, left);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return;
    text += n;
    left -= static_cast<size_t>(n);
  }
}

/// Gives the terminal back, then dies of the signal as it would have. Only calls that are
/// safe in a signal handler.
void OnCrash(int number) {
  if (!g_crash.restored) {
    g_crash.restored = 1;
    RawWrite(g_crash.out, kDisable);
    if (g_crash.modify_other_keys) RawWrite(g_crash.out, kDisableModifyOtherKeys);
    RawWrite(g_crash.out, kRestoreDisplay);
    RawWrite(g_crash.out, "\x1b[0m\r\n");  // the block's rows below the cursor stay
    tcsetattr(g_crash.in, TCSAFLUSH, &g_crash.saved);
  }
  // SA_RESETHAND brought the default action back and SA_NODEFER lets raise() use it now.
  raise(number);
}

}  // namespace

bool WriteAll(int fd, std::string_view bytes) {
  int stuck = 0;
  while (!bytes.empty()) {
    const ssize_t n = write(fd, bytes.data(), bytes.size());
    if (n > 0) {
      bytes.remove_prefix(static_cast<size_t>(n));
      stuck = 0;
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else if (n < 0 && errno == EAGAIN) {
      pollfd wait = {fd, POLLOUT, 0};
      if (poll(&wait, 1, 100) <= 0 && (stuck += 100) >= kStuckMilliseconds) return false;
    } else {
      return false;
    }
  }
  return true;
}

TerminalMode::~TerminalMode() {
  Leave();
}

bool TerminalMode::Enter() {
  if (entered_) return true;
  if (tcgetattr(in_, &saved_) != 0) return false;
  raw_ = saved_;
  // Ctrl+C and Ctrl+Z are keys here, but Ctrl+\ stays a signal: ISIG stays on, and the
  // two characters that would make signals are turned off.
  raw_.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | IEXTEN);
  raw_.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL | INLCR | IGNCR);
  raw_.c_cc[VINTR] = _POSIX_VDISABLE;
  raw_.c_cc[VSUSP] = _POSIX_VDISABLE;
#ifdef VDSUSP
  raw_.c_cc[VDSUSP] = _POSIX_VDISABLE;
#endif
  raw_.c_cc[VMIN] = 1;
  raw_.c_cc[VTIME] = 0;
  g_crash.in = in_;
  g_crash.out = out_;
  g_crash.saved = saved_;
  g_crash.modify_other_keys = 0;
  g_crash.restored = 0;
  InstallCrashHandlers();
  // FLUSH: what was typed before this must not be taken for an answer.
  if (tcsetattr(in_, TCSAFLUSH, &raw_) != 0) {
    RemoveCrashHandlers();
    return false;
  }
  entered_ = true;
  modify_other_keys_ = false;
  replies_complete_ = false;
  WriteAll(out_, kEnable);
  return true;
}

void TerminalMode::Refresh() {
  if (!entered_) return;
  tcsetattr(in_, TCSAFLUSH, &raw_);
  // Enter() pushed the Kitty flags already, unless the other program reset the terminal.
  std::string modes = "\x1b[<u";
  modes += kEnable;
  if (modify_other_keys_) modes += kEnableModifyOtherKeys;
  WriteAll(out_, modes);
}

void TerminalMode::UseModifyOtherKeys() {
  if (!entered_ || modify_other_keys_) return;
  modify_other_keys_ = true;
  g_crash.modify_other_keys = 1;
  WriteAll(out_, kEnableModifyOtherKeys);
}

void TerminalMode::Leave() {
  if (!entered_) return;
  entered_ = false;
  // Not joined in a std::string: the destructor calls this, and must not allocate or throw.
  bool writable = WriteAll(out_, kDisable);
  if (writable && modify_other_keys_) writable = WriteAll(out_, kDisableModifyOtherKeys);
  if (writable) WriteAll(out_, kRestoreDisplay);
  // The terminal may still be answering what Enter() asked; the shell must not read that.
  if (!replies_complete_) {
    const base::TimeTicks end = base::TimeTicks::Now() + base::Milliseconds(kDrainMilliseconds);
    char scratch[256];
    for (base::TimeDelta left = end - base::TimeTicks::Now(); left.is_positive();
         left = end - base::TimeTicks::Now()) {
      pollfd wait = {in_, POLLIN, 0};
      const int ready = poll(&wait, 1, static_cast<int>(left.InMillisecondsRoundedUp()));
      if (ready < 0 && errno == EINTR) continue;
      if (ready <= 0 || read(in_, scratch, sizeof(scratch)) <= 0) break;
    }
  }
  tcsetattr(in_, TCSAFLUSH, &saved_);
  RemoveCrashHandlers();
}

void TerminalMode::InstallCrashHandlers() {
  // Not where a sanitizer or a debugger helper has its own handler: theirs is better
  // than none, and it would not survive being replaced.
  stack_t current = {};
  if (sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE)) {
    stack_t own = {};
    own.ss_sp = g_crash.stack;
    own.ss_size = sizeof(g_crash.stack);
    g_crash.own_stack = sigaltstack(&own, nullptr) == 0;
  }
  for (size_t i = 0; i < kCrashSignalCount; ++i) {
    struct sigaction old = {};
    if (sigaction(kCrashSignals[i], nullptr, &old) != 0 || old.sa_handler != SIG_DFL ||
        (old.sa_flags & SA_SIGINFO)) {
      continue;
    }
    struct sigaction action = {};
    action.sa_handler = OnCrash;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESETHAND | SA_NODEFER | SA_ONSTACK;
    if (sigaction(kCrashSignals[i], &action, nullptr) != 0) continue;
    g_crash.previous[i] = old;
    g_crash.installed[i] = true;
  }
}

void TerminalMode::RemoveCrashHandlers() {
  for (size_t i = 0; i < kCrashSignalCount; ++i) {
    if (!g_crash.installed[i]) continue;
    sigaction(kCrashSignals[i], &g_crash.previous[i], nullptr);
    g_crash.installed[i] = false;
  }
  if (g_crash.own_stack) {
    stack_t off = {};
    off.ss_flags = SS_DISABLE;
    sigaltstack(&off, nullptr);
    g_crash.own_stack = false;
  }
}

}  // namespace miniswe::cli
