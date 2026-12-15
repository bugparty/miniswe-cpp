// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// How a harness talks to the user, without knowing what the terminal looks like.

#ifndef MINISWE_HARNESS_COMMON_USER_IO_H_
#define MINISWE_HARNESS_COMMON_USER_IO_H_

#include <optional>
#include <string>

#include "base/functional/callback.h"

namespace miniswe::harness {

/// Something to show the user: what it is, not how it looks. Text that came from the model
/// or a command has already been through SanitizeForTerminal().
struct Display {
  enum class Kind {
    kStep,     ///< a model reply; |title| names the step and cost
    kMessage,  ///< any other history message; |title| names its role
    kNotice,   ///< |text| only, ending in a newline
  };
  Kind kind = Kind::kNotice;
  std::string title;
  std::string text;
};

/// How the agent talks to the user. |ask| must answer asynchronously on the agent's
/// sequence with one line, or nullopt if no input is possible (end of file). nullopt is
/// never taken as consent: it cancels the run.
struct UserIO {
  using Answer = base::OnceCallback<void(std::optional<std::string>)>;
  base::RepeatingCallback<void(const std::string& prompt, Answer answer)> ask;
  base::RepeatingCallback<void(const Display& display)> print;
};

}  // namespace miniswe::harness

#endif  // MINISWE_HARNESS_COMMON_USER_IO_H_
