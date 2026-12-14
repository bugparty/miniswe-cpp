// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The modes of a terminal for the interactive UI: raw keys, bracketed paste, the Kitty
/// keyboard protocol. Everything that is set is undone on leaving, also after a crash.

#ifndef MINISWE_CLI_TERMINAL_MODE_H_
#define MINISWE_CLI_TERMINAL_MODE_H_

#include <termios.h>

#include <string_view>

namespace miniswe::cli {

/// Writes all of |bytes|: continues after a signal and a partial write, waits if the
/// descriptor is not ready. Returns false if the terminal does not take them any more.
bool WriteAll(int fd, std::string_view bytes);

/// Takes a terminal and gives it back. Does not read keys and draws nothing.
class TerminalMode {
 public:
  /// The descriptors must be the same terminal and outlive this.
  TerminalMode(int in, int out) : in_(in), out_(out) {}
  /// Leaves, if that was not done.
  ~TerminalMode();
  TerminalMode(const TerminalMode&) = delete;
  TerminalMode& operator=(const TerminalMode&) = delete;

  /// Saves the terminal's state, sets what is described in the spec and asks the terminal
  /// about the keyboard protocol. False, with nothing changed, if that is not possible.
  bool Enter();
  /// Undoes exactly what Enter() and UseModifyOtherKeys() set, drops the answers that are
  /// still on their way and restores the state saved. Does nothing if not entered.
  void Leave();
  /// Sets the modes again, for a terminal that something else may have changed.
  void Refresh();
  bool entered() const { return entered_; }

  /// The terminal has no Kitty keyboard protocol: ask for modifyOtherKeys instead.
  void UseModifyOtherKeys();
  /// The terminal answered every question that Enter() asked: there is nothing to drop.
  void SetRepliesComplete() { replies_complete_ = true; }

 private:
  void InstallCrashHandlers();
  void RemoveCrashHandlers();

  const int in_;
  const int out_;
  bool entered_ = false;
  bool modify_other_keys_ = false;
  bool replies_complete_ = false;
  termios saved_ = {};
  termios raw_ = {};
};

}  // namespace miniswe::cli

#endif  // MINISWE_CLI_TERMINAL_MODE_H_
