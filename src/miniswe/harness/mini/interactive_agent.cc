// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/mini/interactive_agent.h"

#include <cstdio>
#include <utility>

#include "base/json/json_reader.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "miniswe/async/await.h"
#include "miniswe/harness/common/sanitize.h"
#include "miniswe/harness/common/shell_command.h"

namespace miniswe::mini {
namespace {

std::string Trim(const std::string& s) {
  return std::string(base::TrimWhitespaceASCII(s, base::TRIM_ALL));
}

std::optional<Mode> ModeCommand(const std::string& input) {
  if (input == "/u") return Mode::kHuman;
  if (input == "/c") return Mode::kConfirm;
  if (input == "/y") return Mode::kYolo;
  return std::nullopt;
}

Flow UserFlow(const std::string& content, const std::string& type) {
  Flow flow;
  flow.kind = Flow::Kind::kUserMessage;
  flow.messages.Append(base::DictValue()
                           .Set("role", "user")
                           .Set("content", content)
                           .Set("extra", base::DictValue().Set("interrupt_type", type)));
  return flow;
}

Flow CancelledFlow() {
  Flow flow;
  flow.kind = Flow::Kind::kCancelled;
  return flow;
}

}  // namespace

const char* ModeName(Mode mode) {
  switch (mode) {
    case Mode::kHuman: return "human";
    case Mode::kConfirm: return "confirm";
    case Mode::kYolo: return "yolo";
  }
  return "?";
}

std::string ContentString(const base::DictValue& message) {
  std::string out;
  auto add = [&](const std::string& text) {
    if (text.empty()) return;
    if (!out.empty()) out += "\n\n";
    out += text;
  };
  if (const std::string* content = message.FindString("content")) {
    // Observations are JSON objects: show them as "<key>\nvalue".
    std::optional<base::Value> data = base::JSONReader::Read(*content, base::JSON_PARSE_RFC);
    if (data && data->is_dict() && data->GetDict().Find("returncode")) {
      std::string text;
      for (const char* key : {"returncode", "output", "output_head", "output_tail",
                              "elided_chars", "warning", "exception_info"}) {
        const base::Value* v = data->GetDict().Find(key);
        if (!v) continue;
        if (!text.empty()) text += "\n";
        text += std::string("<") + key + ">\n";
        if (v->is_string()) text += v->GetString();
        else if (v->is_int()) text += std::to_string(v->GetInt());
      }
      add(text);
    } else {
      add(*content);
    }
  }
  if (const base::ListValue* calls = message.FindList("tool_calls")) {
    for (const base::Value& v : *calls) {
      const base::DictValue* function = v.GetDict().FindDict("function");
      const std::string* args = function ? function->FindString("arguments") : nullptr;
      if (!args) continue;
      std::optional<base::Value> parsed = base::JSONReader::Read(*args, base::JSON_PARSE_RFC);
      const std::string* command =
          parsed && parsed->is_dict() ? parsed->GetDict().FindString("command") : nullptr;
      add("```\n" + (command ? *command : *args) + "\n```");
    }
  }
  return out;
}

InteractiveAgent::InteractiveAgent(openai::ChatCompletionClient* client,
                                   environment::Environment* environment,
                                   openai::ChatCompletionRequest model,
                                   environment::CommandRequest command,
                                   AgentConfig config,
                                   InteractiveOptions options,
                                   harness::UserIO io)
    : DefaultAgent(client, environment, std::move(model), std::move(command), std::move(config)),
      options_(options),
      io_(std::move(io)) {}

InteractiveAgent::~InteractiveAgent() {
  // |io_| is destroyed after this body and before ~DefaultAgent.
  ResetRun();
}

std::string InteractiveAgent::AgentType() const {
  return "miniswe.agent.InteractiveAgent";
}

void InteractiveAgent::Interrupt() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!running()) return;
  if (operation_ && operation_->waiting()) {
    operation_->Stop();
    return;
  }
  Cancel();
}

void InteractiveAgent::AddMessages(base::ListValue messages) {
  for (const base::Value& v : messages) {
    const base::DictValue& m = v.GetDict();
    const std::string* role = m.FindString("role");
    harness::Display display;
    if (role && *role == "assistant") {
      char buffer[96];
      std::snprintf(buffer, sizeof(buffer), "mini-swe-agent (step %d, $%.2f):", n_calls(), cost());
      display.kind = harness::Display::Kind::kStep;
      display.title = buffer;
    } else {
      std::string name = role ? *role : "unknown";
      if (!name.empty()) name[0] = base::ToUpperASCII(name[0]);
      display.kind = harness::Display::Kind::kMessage;
      display.title = harness::SanitizeForTerminal(name) + ":";
    }
    // A reply holds the commands that the user approves: nothing is left out there.
    const std::string content = ContentString(m);
    display.text = display.kind == harness::Display::Kind::kStep
                       ? harness::SanitizeForTerminal(content)
                       : harness::SanitizeOutput(content);
    io_.print.Run(display);
  }
  DefaultAgent::AddMessages(std::move(messages));
}

void InteractiveAgent::Notice(std::string text) {
  harness::Display display;
  display.text = std::move(text);
  io_.print.Run(display);
}

async::Task<std::optional<std::string>> InteractiveAgent::Ask(std::string prompt) {
  for (;;) {
    std::optional<std::optional<std::string>> answer =
        co_await async::AwaitUserAnswer<std::optional<std::string>>(
            [this, prompt](base::OnceCallback<void(std::optional<std::string>)> done) {
              io_.ask.Run(prompt, std::move(done));
            },
            nullptr);
    std::optional<std::string> line = answer.value_or(std::nullopt);
    if (!line) co_return std::nullopt;
    line = harness::DecodeOutput(*line);
    if (*line == "/h") {
      Notice(std::string("Current mode: ") + ModeName(options_.mode) +
                    "\n/y to switch to yolo mode (execute LM commands without confirmation)"
                    "\n/c to switch to confirmation mode (ask for confirmation before executing LM commands)"
                    "\n/u to switch to human mode (execute commands issued by the user)\n");
      continue;
    }
    if (std::optional<Mode> mode = ModeCommand(*line)) {
      if (*mode == options_.mode) {
        prompt = std::string("Already in ") + ModeName(options_.mode) + " mode.\n" + prompt;
        continue;
      }
      options_.mode = *mode;
      Notice(std::string("Switched to ") + ModeName(options_.mode) + " mode.\n");
    }
    co_return *line;
  }
}

async::Task<base::expected<base::DictValue, Flow>> InteractiveAgent::Query() {
  if (options_.mode != Mode::kHuman) co_return co_await QueryModel();
  std::optional<std::string> command = co_await Ask("> ");
  if (!command) co_return base::unexpected(CancelledFlow());
  if (*command == "/y" || *command == "/c") co_return co_await QueryModel();
  base::DictValue message =
      base::DictValue()
          .Set("role", "user")
          .Set("content", "User command: \n```bash\n" + *command + "\n```")
          .Set("extra", base::DictValue().Set(
                            "actions", base::ListValue().Append(
                                           base::DictValue().Set("command", *command))));
  AddMessage(message.Clone());
  co_return message;
}

async::Task<base::expected<base::DictValue, Flow>> InteractiveAgent::QueryModel() {
  for (;;) {
    base::expected<base::DictValue, Flow> result = co_await DefaultAgent::Query();
    if (result.has_value()) co_return result;
    if (result.error().kind == Flow::Kind::kInterrupted) {
      Flow comment = co_await AskForComment();
      co_return base::unexpected(std::move(comment));
    }
    // Step and cost limits can be raised at a terminal; a time limit cannot.
    const base::ListValue& messages = result.error().messages;
    const bool limits =
        result.error().kind == Flow::Kind::kExit && !messages.empty() &&
        messages.front().GetDict().FindString("content") &&
        *messages.front().GetDict().FindString("content") == "LimitsExceeded";
    if (!limits || !options_.prompt_for_new_limits) co_return result;
    char text[200];
    std::snprintf(text, sizeof(text),
                  "Limits exceeded. Limits: %d steps, $%g.\nCurrent spend: %d steps, $%.2f.\n",
                  config_.step_limit, config_.cost_limit, n_calls(), cost());
    Notice(text);
    std::optional<std::string> steps = co_await Ask("New step limit: ");
    if (!steps) co_return base::unexpected(CancelledFlow());
    int step_limit = 0;
    if (!base::StringToInt(Trim(*steps), &step_limit)) co_return result;
    std::optional<std::string> cost = co_await Ask("New cost limit: ");
    if (!cost) co_return base::unexpected(CancelledFlow());
    double cost_limit = 0;
    if (!base::StringToDouble(Trim(*cost), &cost_limit)) co_return result;
    config_.step_limit = step_limit;
    config_.cost_limit = cost_limit;
  }
}

async::Task<Flow> InteractiveAgent::AskForComment() {
  std::optional<std::string> input =
      co_await Ask("\n\nInterrupted. Type a comment/command (/h for available commands)\n> ");
  if (!input) co_return CancelledFlow();
  std::string comment = Trim(*input);
  if (comment.empty() || ModeCommand(comment)) comment = "Temporary interruption caught.";
  co_return UserFlow("Interrupted by user: " + comment, "UserInterruption");
}

async::Task<std::optional<Flow>> InteractiveAgent::ExecuteActions(base::DictValue message) {
  const std::vector<Action> actions = ActionsOf(message);
  if (options_.mode == Mode::kConfirm && !actions.empty()) {
    const std::string prompt = "Execute " + std::to_string(actions.size()) +
                               " action(s)? Enter to confirm, type comment to reject, or /h to show "
                               "available commands\n> ";
    std::optional<std::string> input = co_await Ask(prompt);
    if (!input) co_return CancelledFlow();
    const std::string answer = Trim(*input);
    if (answer.empty() || answer == "/y") {
      // confirmed
    } else {
      AddObservations(message, {});  // "action was not executed"
      co_return UserFlow(
          answer == "/u" ? std::string("Commands not executed. Switching to human mode")
                         : "Commands not executed. The user rejected your commands with the "
                           "following message: " +
                               answer,
          "UserRejection");
    }
  }
  std::pair<std::vector<CommandOutput>, std::optional<Flow>> ran =
      co_await RunActions(ActionsOf(message));
  AddObservations(message, ran.first);  // upstream's `finally`: partial outputs are kept
  if (ran.second && ran.second->kind == Flow::Kind::kSubmitted)
    co_return co_await ConfirmExit(std::move(*ran.second));
  if (ran.second && ran.second->kind == Flow::Kind::kInterrupted)
    co_return co_await AskForComment();
  co_return std::move(ran.second);
}

async::Task<std::optional<Flow>> InteractiveAgent::ConfirmExit(Flow submitted) {
  if (!options_.confirm_exit) co_return std::move(submitted);
  for (;;) {
    std::optional<std::string> input = co_await Ask(
        "Agent wants to finish. Type new task or Enter to quit (/h for commands)\n> ");
    if (!input) co_return CancelledFlow();
    const std::string answer = Trim(*input);
    if (answer == "/u") co_return UserFlow("Switched to human mode.", "UserInterruption");
    if (ModeCommand(answer)) continue;
    if (!answer.empty())
      co_return UserFlow("The user added a new task: " + answer, "UserNewTask");
    co_return std::move(submitted);
  }
}

}  // namespace miniswe::mini
