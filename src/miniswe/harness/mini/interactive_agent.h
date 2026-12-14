// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// C++ port of mini-swe-agent's agents/interactive.py: the user in the loop.
///   human   - the user types the commands
///   confirm - the model's commands run only after the user agrees (default)
///   yolo    - the model's commands run immediately
/// Not ported: whitelist_actions (regular expressions), /m multiline input, history file.

#ifndef MINISWE_HARNESS_MINI_INTERACTIVE_AGENT_H_
#define MINISWE_HARNESS_MINI_INTERACTIVE_AGENT_H_

#include <optional>
#include <string>

#include "miniswe/harness/common/user_io.h"
#include "miniswe/harness/mini/default_agent.h"

namespace miniswe::mini {

enum class Mode { kHuman, kConfirm, kYolo };
const char* ModeName(Mode mode);

struct InteractiveOptions {
  Mode mode = Mode::kConfirm;
  bool confirm_exit = true;  ///< ask before ending when the agent submits
  /// Whether the user may be asked for new limits when they are exceeded.
  bool prompt_for_new_limits = false;
};

class InteractiveAgent : public DefaultAgent {
 public:
  InteractiveAgent(openai::ChatCompletionClient* client,
                   environment::Environment* environment,
                   openai::ChatCompletionRequest model,
                   environment::CommandRequest command,
                   AgentConfig config,
                   InteractiveOptions options,
                   harness::UserIO io);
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
  const harness::UserIO io_;
};

/// Display text of a history message (upstream's get_content_string).
std::string ContentString(const base::DictValue& message);

}  // namespace miniswe::mini

#endif  // MINISWE_HARNESS_MINI_INTERACTIVE_AGENT_H_
