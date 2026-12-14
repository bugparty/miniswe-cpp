// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// How the miniswe program shows what the agent reports: the one place that knows both
/// the agent's kinds of output and the terminal styles.

#ifndef MINISWE_CLI_VIEW_H_
#define MINISWE_CLI_VIEW_H_

#include <string>

#include "miniswe/harness/common/user_io.h"
#include "miniswe/terminal/style.h"

namespace miniswe::cli {

inline std::string View(const harness::Display& display, const terminal::Style& style, int width) {
  using Kind = harness::Display::Kind;
  switch (display.kind) {
    case Kind::kStep:
      return "\n" + style.Rule(width) + style.Bold(display.title, terminal::Color::kRed) + "\n" +
             display.text + "\n";
    case Kind::kMessage:
      return "\n" + style.Bold(display.title, terminal::Color::kGreen) + "\n" + display.text + "\n";
    case Kind::kNotice:
      break;
  }
  return display.text;
}

/// A question is shown in yellow; the "> " or label that the user types after, in bold.
/// The text is the same with and without color, so its width is that of |prompt|.
inline std::string ViewPrompt(const std::string& prompt, const terminal::Style& style) {
  const size_t last = prompt.rfind('\n') + 1;  // 0 if there is only one line
  std::string question = prompt.substr(0, last);
  if (!question.empty()) question.pop_back();
  std::string out = style.Paint(question, terminal::Color::kYellow);
  if (last > 0) out += "\n";
  return out + style.Bold(prompt.substr(last), terminal::Color::kYellow);
}

}  // namespace miniswe::cli

#endif  // MINISWE_CLI_VIEW_H_
