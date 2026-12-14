// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/agent/interactive_agent.h"

#include <cstdio>
#include <utility>

#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversion_utils.h"

namespace miniswe::agent {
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

}  // namespace

const char* ModeName(Mode mode) {
  switch (mode) {
    case Mode::kHuman: return "human";
    case Mode::kConfirm: return "confirm";
    case Mode::kYolo: return "yolo";
  }
  return "?";
}

std::string SanitizeForTerminal(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    base_icu::UChar32 c = 0;
    if (!base::ReadUnicodeCharacter(text, &i, &c)) c = 0xFFFD;
    const bool control = (c < 0x20 && c != '\n' && c != '\t') || (c >= 0x7F && c <= 0x9F);
    const bool bidi = (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
    if (control || bidi) {
      char buffer[16];
      std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
      out += buffer;
    } else {
      base::WriteUnicodeCharacter(c, &out);
    }
  }
  return out;
}

std::string SanitizeOutput(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '\r') {
      const size_t end = text.find_first_not_of('\r', i);
      const bool line_end = end == std::string_view::npos || text[end] == '\n';
      if (!line_end) out.append(text.substr(i, end - i));
      i = end == std::string_view::npos ? text.size() : end;
      continue;
    }
    if (text.substr(i, 2) == "\x1b[") {
      const size_t end = text.find_first_not_of("0123456789;:", i + 2);
      if (end != std::string_view::npos && (text[end] == 'm' || text[end] == 'K')) {
        i = end + 1;
        continue;
      }
    }
    out += text[i++];
  }
  return SanitizeForTerminal(out);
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
                                   UserIO io)
    : DefaultAgent(client, environment, std::move(model), std::move(command), std::move(config)),
      options_(options),
      io_(std::move(io)) {}

InteractiveAgent::~InteractiveAgent() = default;

std::string InteractiveAgent::AgentType() const {
  return "miniswe.agent.InteractiveAgent";
}

void InteractiveAgent::Interrupt() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!running()) return;
  if (!InterruptCurrentOperation()) Cancel();
}

void InteractiveAgent::AddMessages(base::ListValue messages) {
  for (const base::Value& v : messages) {
    const base::DictValue& m = v.GetDict();
    const std::string* role = m.FindString("role");
    Display display;
    if (role && *role == "assistant") {
      char buffer[96];
      std::snprintf(buffer, sizeof(buffer), "mini-swe-agent (step %d, $%.2f):", n_calls(), cost());
      display.kind = Display::Kind::kStep;
      display.title = buffer;
    } else {
      std::string name = role ? *role : "unknown";
      if (!name.empty()) name[0] = base::ToUpperASCII(name[0]);
      display.kind = Display::Kind::kMessage;
      display.title = SanitizeForTerminal(name) + ":";
    }
    // A reply holds the commands that the user approves: nothing is left out there.
    const std::string content = ContentString(m);
    display.text = display.kind == Display::Kind::kStep ? SanitizeForTerminal(content)
                                                        : SanitizeOutput(content);
    io_.print.Run(display);
  }
  DefaultAgent::AddMessages(std::move(messages));
}

void InteractiveAgent::Notice(std::string text) {
  Display display;
  display.text = std::move(text);
  io_.print.Run(display);
}

void InteractiveAgent::Ask(std::string prompt, Input then) {
  io_.ask.Run(prompt,
              base::BindOnce(
                  [](base::WeakPtr<DefaultAgent> self, std::string prompt, Input then,
                     std::optional<std::string> line) {
                    if (self)
                      static_cast<InteractiveAgent*>(self.get())->OnAnswer(
                          std::move(prompt), std::move(then), std::move(line));
                  },
                  StepWeakPtr(), prompt, std::move(then)));
}

void InteractiveAgent::OnAnswer(std::string prompt, Input then, std::optional<std::string> line) {
  if (!line) {
    Cancel();  // nobody to answer: never assume consent
    return;
  }
  line = DecodeOutput(*line);
  if (*line == "/h") {
    Notice(std::string("Current mode: ") + ModeName(options_.mode) +
                  "\n/y to switch to yolo mode (execute LM commands without confirmation)"
                  "\n/c to switch to confirmation mode (ask for confirmation before executing LM commands)"
                  "\n/u to switch to human mode (execute commands issued by the user)\n");
    Ask(std::move(prompt), std::move(then));
    return;
  }
  if (std::optional<Mode> mode = ModeCommand(*line)) {
    if (*mode == options_.mode) {
      Ask(std::string("Already in ") + ModeName(options_.mode) + " mode.\n" + prompt, std::move(then));
      return;
    }
    options_.mode = *mode;
    Notice(std::string("Switched to ") + ModeName(options_.mode) + " mode.\n");
  }
  std::move(then).Run(std::move(*line));
}

void InteractiveAgent::Query(QueryCallback done) {
  if (options_.mode != Mode::kHuman) {
    QueryModel(std::move(done));
    return;
  }
  Ask("> ", base::BindOnce(
                [](InteractiveAgent* self, QueryCallback done, std::string command) {
                  if (command == "/y" || command == "/c") {
                    self->QueryModel(std::move(done));
                    return;
                  }
                  base::DictValue message =
                      base::DictValue()
                          .Set("role", "user")
                          .Set("content", "User command: \n```bash\n" + command + "\n```")
                          .Set("extra", base::DictValue().Set(
                                            "actions", base::ListValue().Append(
                                                           base::DictValue().Set("command", command))));
                  self->AddMessage(message.Clone());
                  std::move(done).Run(std::move(message));
                },
                base::Unretained(this), std::move(done)));  // only run while |this| lives
}

void InteractiveAgent::QueryModel(QueryCallback done) {
  DefaultAgent::Query(base::BindOnce(
      [](base::WeakPtr<DefaultAgent> weak, QueryCallback done,
         base::expected<base::DictValue, Flow> result) {
        if (!weak) return;
        InteractiveAgent* self = static_cast<InteractiveAgent*>(weak.get());
        if (result.has_value()) {
          std::move(done).Run(std::move(result));
          return;
        }
        if (result.error().kind == Flow::Kind::kInterrupted) {
          self->AskForComment(base::BindOnce(
              [](QueryCallback done, Flow flow) {
                std::move(done).Run(base::unexpected(std::move(flow)));
              },
              std::move(done)));
          return;
        }
        // Step and cost limits can be raised at a terminal; a time limit cannot.
        const base::ListValue& messages = result.error().messages;
        const bool limits =
            result.error().kind == Flow::Kind::kExit && !messages.empty() &&
            messages.front().GetDict().FindString("content") &&
            *messages.front().GetDict().FindString("content") == "LimitsExceeded";
        if (!limits || !self->options_.prompt_for_new_limits) {
          std::move(done).Run(std::move(result));
          return;
        }
        char text[200];
        std::snprintf(text, sizeof(text),
                      "Limits exceeded. Limits: %d steps, $%g.\nCurrent spend: %d steps, $%.2f.\n",
                      self->config_.step_limit, self->config_.cost_limit, self->n_calls(),
                      self->cost());
        self->Notice(text);
        self->Ask("New step limit: ", base::BindOnce(
            [](InteractiveAgent* self, QueryCallback done, Flow stop, std::string steps) {
              int step_limit = 0;
              if (!base::StringToInt(Trim(steps), &step_limit)) {
                std::move(done).Run(base::unexpected(std::move(stop)));
                return;
              }
              self->Ask("New cost limit: ", base::BindOnce(
                  [](InteractiveAgent* self, QueryCallback done, Flow stop, int step_limit,
                     std::string cost) {
                    double cost_limit = 0;
                    if (!base::StringToDouble(Trim(cost), &cost_limit)) {
                      std::move(done).Run(base::unexpected(std::move(stop)));
                      return;
                    }
                    self->config_.step_limit = step_limit;
                    self->config_.cost_limit = cost_limit;
                    self->QueryModel(std::move(done));
                  },
                  base::Unretained(self), std::move(done), std::move(stop), step_limit));
            },
            base::Unretained(self), std::move(done), std::move(result.error())));
      },
      StepWeakPtr(), std::move(done)));
}

void InteractiveAgent::AskForComment(base::OnceCallback<void(Flow)> then) {
  Ask("\n\nInterrupted. Type a comment/command (/h for available commands)\n> ",
      base::BindOnce(
          [](base::OnceCallback<void(Flow)> then, std::string input) {
            std::string comment = Trim(input);
            if (comment.empty() || ModeCommand(comment)) comment = "Temporary interruption caught.";
            std::move(then).Run(UserFlow("Interrupted by user: " + comment, "UserInterruption"));
          },
          std::move(then)));
}

void InteractiveAgent::ExecuteActions(base::DictValue message, StepCallback done) {
  const std::vector<Action> actions = ActionsOf(message);
  auto run = [](InteractiveAgent* self, base::DictValue message, StepCallback done) {
    std::vector<Action> actions = ActionsOf(message);
    self->RunActions(std::move(actions),
                     base::BindOnce(
                         [](base::WeakPtr<DefaultAgent> weak, base::DictValue message,
                            StepCallback done, std::vector<CommandOutput> outputs,
                            std::optional<Flow> flow) {
                           if (weak)
                             static_cast<InteractiveAgent*>(weak.get())->FinishActions(
                                 std::move(message), std::move(done), std::move(outputs),
                                 std::move(flow));
                         },
                         self->StepWeakPtr(), std::move(message), std::move(done)));
  };
  if (options_.mode != Mode::kConfirm || actions.empty()) {
    run(this, std::move(message), std::move(done));
    return;
  }
  const std::string prompt = "Execute " + std::to_string(actions.size()) +
                             " action(s)? Enter to confirm, type comment to reject, or /h to show "
                             "available commands\n> ";
  Ask(prompt, base::BindOnce(
                  [](InteractiveAgent* self, base::DictValue message, StepCallback done,
                     decltype(run) run, std::string input) {
                    const std::string answer = Trim(input);
                    if (answer.empty() || answer == "/y") {
                      run(self, std::move(message), std::move(done));
                      return;
                    }
                    self->AddObservations(message, {});  // "action was not executed"
                    std::move(done).Run(UserFlow(
                        answer == "/u"
                            ? std::string("Commands not executed. Switching to human mode")
                            : "Commands not executed. The user rejected your commands with the "
                              "following message: " + answer,
                        "UserRejection"));
                  },
                  base::Unretained(this), std::move(message), std::move(done), run));
}

void InteractiveAgent::FinishActions(base::DictValue message, StepCallback done,
                                     std::vector<CommandOutput> outputs, std::optional<Flow> flow) {
  AddObservations(message, outputs);  // upstream's `finally`: partial outputs are kept
  if (flow && flow->kind == Flow::Kind::kSubmitted) {
    ConfirmExit(std::move(*flow), std::move(done));
    return;
  }
  if (flow && flow->kind == Flow::Kind::kInterrupted) {
    AskForComment(base::BindOnce([](StepCallback done, Flow f) { std::move(done).Run(std::move(f)); },
                                 std::move(done)));
    return;
  }
  std::move(done).Run(std::move(flow));
}

void InteractiveAgent::ConfirmExit(Flow submitted, StepCallback done) {
  if (!options_.confirm_exit) {
    std::move(done).Run(std::move(submitted));
    return;
  }
  Ask("Agent wants to finish. Type new task or Enter to quit (/h for commands)\n> ",
      base::BindOnce(
          [](InteractiveAgent* self, Flow submitted, StepCallback done, std::string input) {
            const std::string answer = Trim(input);
            if (answer == "/u") {
              std::move(done).Run(UserFlow("Switched to human mode.", "UserInterruption"));
            } else if (ModeCommand(answer)) {
              self->ConfirmExit(std::move(submitted), std::move(done));
            } else if (!answer.empty()) {
              std::move(done).Run(UserFlow("The user added a new task: " + answer, "UserNewTask"));
            } else {
              std::move(done).Run(std::move(submitted));
            }
          },
          base::Unretained(this), std::move(submitted), std::move(done)));
}

}  // namespace miniswe::agent
