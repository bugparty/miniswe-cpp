// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// C++ port of mini-swe-agent's agents/interactive.py: the user in the loop.
///   human   - the user types the commands
///   confirm - the model's commands run only after the user agrees (default)
///   yolo    - the model's commands run immediately
/// Not ported: whitelist_actions (regular expressions), /m multiline input, history file.

#ifndef MINISWE_AGENT_INTERACTIVE_AGENT_H_
#define MINISWE_AGENT_INTERACTIVE_AGENT_H_

#include <optional>
#include <string>

#include "miniswe/agent/default_agent.h"

namespace miniswe::agent {

enum class Mode { kHuman, kConfirm, kYolo };
const char* ModeName(Mode mode);

struct InteractiveOptions {
  Mode mode = Mode::kConfirm;
  bool confirm_exit = true;  ///< ask before ending when the agent submits
  /// Whether the user may be asked for new limits when they are exceeded.
  bool prompt_for_new_limits = false;
};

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

class InteractiveAgent : public DefaultAgent {
 public:
  InteractiveAgent(openai::ChatCompletionClient* client,
                   environment::Environment* environment,
                   openai::ChatCompletionRequest model,
                   environment::CommandRequest command,
                   AgentConfig config,
                   InteractiveOptions options,
                   UserIO io);
  ~InteractiveAgent() override;

  /// While a model request or a command is running: stop it, ask the user for a comment
  /// and continue. Otherwise (at a prompt): cancel the run.
  void Interrupt() override;

  Mode mode() const { return options_.mode; }

 protected:
  void Query(QueryCallback done) override;
  void ExecuteActions(base::DictValue message, StepCallback done) override;
  void AddMessages(base::ListValue messages) override;
  std::string AgentType() const override;

 private:
  using Input = base::OnceCallback<void(std::string)>;

  void Notice(std::string text);

  /// Prompts, handling /h and the mode switches /u /c /y (which are returned).
  void Ask(std::string prompt, Input then);
  void OnAnswer(std::string prompt, Input then, std::optional<std::string> line);
  void QueryModel(QueryCallback done);
  void AskForComment(base::OnceCallback<void(Flow)> then);
  void FinishActions(base::DictValue message, StepCallback done,
                     std::vector<CommandOutput> outputs, std::optional<Flow> flow);
  void ConfirmExit(Flow submitted, StepCallback done);

  InteractiveOptions options_;
  const UserIO io_;
};

/// Makes control and text-direction characters visible: model output is untrusted and
/// must not be able to disguise the command the user is asked to approve.
std::string SanitizeForTerminal(std::string_view text);

/// The same for what a command printed or a file holds, where Windows line ends and colors
/// are common and only disturb: CR before a line end, color sequences and the "erase to the
/// end of the line" that comes with them are left out. Everything else, also a CR inside a
/// line, stays visible. Not for what the user is asked to approve.
std::string SanitizeOutput(std::string_view text);

/// Display text of a history message (upstream's get_content_string).
std::string ContentString(const base::DictValue& message);

}  // namespace miniswe::agent

#endif  // MINISWE_AGENT_INTERACTIVE_AGENT_H_
