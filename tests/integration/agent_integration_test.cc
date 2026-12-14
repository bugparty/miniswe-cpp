// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The agent end to end: the real client and the real LocalEnvironment against a scripted
/// model on a local mock server. No live provider; only the scripted commands run.

#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/task/single_thread_task_runner.h"
#include "miniswe/environment/local/local_environment.h"
#include "miniswe/harness/common/user_io.h"
#include "miniswe/harness/mini/interactive_agent.h"
#include "tests/integration/mock_server.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

using namespace miniswe;
using namespace miniswe::harness;
using namespace miniswe::mini;
using miniswe::testing::MockServer;
using miniswe::testing::Poke;
using miniswe::testing::RunUntil;
using miniswe::testing::Settle;

namespace {

constexpr char kSubmit[] = "echo COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT";

struct Reply {
  int status = 200;
  std::string body;
  bool hang = false;
};

Reply Respond(base::DictValue message, const std::string& finish,
              std::optional<double> cost = std::nullopt) {
  base::DictValue usage = base::DictValue().Set("prompt_tokens", 10).Set("completion_tokens", 5);
  if (cost) usage.Set("cost", *cost);
  base::DictValue body =
      base::DictValue()
          .Set("id", "r")
          .Set("model", "mock")
          .Set("choices", base::ListValue().Append(base::DictValue()
                                                       .Set("index", 0)
                                                       .Set("finish_reason", finish)
                                                       .Set("message", std::move(message))))
          .Set("usage", std::move(usage));
  return {200, *base::WriteJson(body)};
}

/// A response with one bash call per command.
Reply Commands(const std::vector<std::string>& commands,
               std::optional<double> cost = std::nullopt) {
  static int next_id = 0;
  base::ListValue calls;
  for (const std::string& c : commands) {
    calls.Append(base::DictValue()
                     .Set("id", "call_" + std::to_string(++next_id))
                     .Set("type", "function")
                     .Set("function",
                          base::DictValue().Set("name", "bash").Set(
                              "arguments", *base::WriteJson(base::DictValue().Set("command", c)))));
  }
  return Respond(base::DictValue()
                     .Set("role", "assistant")
                     .Set("content", base::Value())
                     .Set("reasoning", "thinking")
                     .Set("tool_calls", std::move(calls)),
                 "tool_calls", cost);
}

Reply Text(const std::string& text, std::optional<double> cost = std::nullopt) {
  return Respond(base::DictValue().Set("role", "assistant").Set("content", text), "stop", cost);
}

struct Fixture {
  Fixture() {
    CHECK(dir.CreateUniqueTempDir());
    server.set_handler([this](const MockServer::Request& request) {
      Reply reply = script.empty() ? Reply{401, R"({"error":{"message":"script over"}})"}
                                   : script.front();
      if (!script.empty()) script.pop_front();
      if (!reply.hang) server.SendJson(request.connection, reply.status, reply.body);
      Poke();
    });
    openai::ClientConfig client_config;
    client_config.base_url = server.base_url();
    client_config.api_key = "test-key";
    client = std::make_unique<openai::ChatCompletionClient>(client_config);
    env = std::make_unique<environment::LocalEnvironment>();
    command.working_directory = dir.GetPath();
    command.timeout = base::Seconds(20);
    config.retry_min_delay = base::Milliseconds(1);
    config.retry_max_delay = base::Milliseconds(5);
    config.output_path = dir.GetPath().Append("out/run.traj.json");
  }

  openai::ChatCompletionRequest Model() {
    openai::ChatCompletionRequest model;
    model.model = "mock";
    return model;
  }

  void Start(const std::string& task = "do it") {
    if (!agent) {
      agent = std::make_unique<DefaultAgent>(client.get(), env.get(), Model(), command, config);
    }
    Run(task);
  }

  /// |answers| are given to the prompts in order; nullopt (end of file) when exhausted.
  void StartInteractive(InteractiveOptions options, std::vector<std::string> input) {
    answers.assign(input.begin(), input.end());
    UserIO io;
    io.ask = base::BindRepeating(
        [](Fixture* f, const std::string& prompt, UserIO::Answer answer) {
          f->prompts.push_back(prompt);
          Poke();
          if (f->hold_prompt) {
            f->held = std::move(answer);
            return;
          }
          std::optional<std::string> line;
          if (!f->answers.empty()) {
            line = f->answers.front();
            f->answers.pop_front();
          }
          base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
              FROM_HERE, base::BindOnce(std::move(answer), line));
        },
        this);
    io.print = base::BindRepeating(
        [](Fixture* f, const Display& d) { f->printed += d.title + "\n" + d.text + "\n"; }, this);
    agent = std::make_unique<InteractiveAgent>(client.get(), env.get(), Model(), command, config,
                                               options, io);
    Run("do it");
  }

  void Run(const std::string& task) {
    done_count = 0;
    agent->Run(task, base::BindOnce(
                         [](Fixture* f, base::DictValue extra) {
                           ++f->done_count;
                           f->result = std::move(extra);
                           Poke();
                         },
                         this));
  }

  bool Wait() { return RunUntil([this] { return done_count > 0; }); }
  std::string Status() {
    const std::string* s = result.FindString("exit_status");
    return s ? *s : "";
  }
  bool Exists(const char* name) { return base::PathExists(dir.GetPath().Append(name)); }

  std::string Roles() {
    std::string roles;
    for (const base::Value& m : agent->messages()) {
      if (!roles.empty()) roles += ' ';
      roles += *m.GetDict().FindString("role");
    }
    return roles;
  }
  std::string Content(size_t i) {
    const std::string* s = agent->messages()[i].GetDict().FindString("content");
    return s ? *s : "";
  }
  std::optional<base::DictValue> RequestBody(size_t i) {
    return base::JSONReader::ReadDict(server.requests()[i].body, base::JSON_PARSE_RFC);
  }

  base::ScopedTempDir dir;
  MockServer server;
  std::deque<Reply> script;
  std::unique_ptr<openai::ChatCompletionClient> client;
  std::unique_ptr<environment::LocalEnvironment> env;
  environment::CommandRequest command;
  AgentConfig config;
  std::unique_ptr<DefaultAgent> agent;

  std::deque<std::string> answers;
  std::vector<std::string> prompts;
  std::string printed;
  bool hold_prompt = false;
  UserIO::Answer held;

  int done_count = 0;
  base::DictValue result;
};

}  // namespace

MINISWE_TEST(FixesABugInARepositoryAndRunsItsTests) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.dir.GetPath().Append("add.sh"), "add() { echo $(($1 - $2)); }\n"));
  ASSERT_TRUE(base::WriteFile(f.dir.GetPath().Append("test.sh"),
                              ". ./add.sh\n[ \"$(add 2 3)\" = 5 ] || { echo FAIL >&2; exit 1; }\n"
                              "echo PASS\n"));
  f.script = {Commands({"cat add.sh", "bash test.sh"}),
              Commands({"sed -i 's/\\$1 - \\$2/$1 + $2/' add.sh"}), Commands({"bash test.sh"}),
              Commands({std::string(kSubmit) + " && cat add.sh"})};
  f.Start("fix add");
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("Submitted"));
  EXPECT_EQ(*f.result.FindString("submission"), std::string("add() { echo $(($1 + $2)); }\n"));
  EXPECT_EQ(f.Roles(), std::string("system user assistant tool tool assistant tool assistant tool "
                                   "assistant exit"));
  // stderr reached the model together with the exit code; afterwards the test passes.
  EXPECT_TRUE(f.Content(4).find("\"returncode\": 1") != std::string::npos);
  EXPECT_TRUE(f.Content(4).find("FAIL") != std::string::npos);
  EXPECT_TRUE(f.Content(8).find("PASS") != std::string::npos);

  // What the model received: the tool, matching call ids, provider fields, no `extra`.
  ASSERT_TRUE(f.server.requests().size() == 4u);
  auto body = f.RequestBody(1);
  ASSERT_TRUE(body.has_value());
  EXPECT_EQ(body->FindList("tools")->size(), size_t{1});
  const base::ListValue& sent = *body->FindList("messages");
  ASSERT_TRUE(sent.size() == 5u);
  const base::DictValue& assistant = sent[2].GetDict();
  const base::ListValue& calls = *assistant.FindList("tool_calls");
  EXPECT_EQ(*calls[0].GetDict().FindString("id"), *sent[3].GetDict().FindString("tool_call_id"));
  EXPECT_EQ(*calls[1].GetDict().FindString("id"), *sent[4].GetDict().FindString("tool_call_id"));
  // The client reports "reasoning" as reasoning_content; it is sent back under that name.
  ASSERT_TRUE(assistant.FindString("reasoning_content"));
  EXPECT_EQ(*assistant.FindString("reasoning_content"), std::string("thinking"));
  EXPECT_TRUE(assistant.Find("extra") == nullptr);

  std::string json;
  ASSERT_TRUE(base::ReadFileToString(f.config.output_path, &json));
  auto trajectory = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  ASSERT_TRUE(trajectory.has_value());
  EXPECT_EQ(*trajectory->FindString("trajectory_format"), std::string("mini-swe-agent-1.1"));
  EXPECT_EQ(*trajectory->FindStringByDottedPath("info.exit_status"), std::string("Submitted"));
  EXPECT_EQ(trajectory->FindIntByDottedPath("info.model_stats.api_calls"), std::optional<int>(4));
  EXPECT_EQ(trajectory->FindList("messages")->size(), f.agent->messages().size());
  // The file is assembled from cached pieces; it must equal a full serialization.
  EXPECT_TRUE(*trajectory == f.agent->Serialize());
  EXPECT_TRUE(json.find("test-key") == std::string::npos);
  int mode = 0;
  ASSERT_TRUE(base::GetPosixFilePermissions(f.config.output_path, &mode));
  EXPECT_EQ(mode & 077, 0);
  // Saving after every step leaves no temporary files behind.
  base::FileEnumerator saved(f.config.output_path.DirName(), false,
                             base::FileEnumerator::FILES);
  int files = 0;
  while (!saved.Next().empty()) ++files;
  EXPECT_EQ(files, 1);
  EXPECT_EQ(f.done_count, 1);
}

MINISWE_TEST(ASecondRunStartsAFreshTrajectory) {
  Fixture f;
  f.script = {Commands({"echo first-run"}), Commands({kSubmit}), Commands({kSubmit})};
  f.Start("one");
  ASSERT_TRUE(f.Wait());
  f.Run("two");
  ASSERT_TRUE(f.Wait());
  std::string json;
  ASSERT_TRUE(base::ReadFileToString(f.config.output_path, &json));
  auto trajectory = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  ASSERT_TRUE(trajectory.has_value());
  EXPECT_TRUE(*trajectory == f.agent->Serialize());
  EXPECT_TRUE(json.find("first-run") == std::string::npos);
}

MINISWE_TEST(ResponseWithoutToolCallIsNotSuccess) {
  Fixture f;
  f.script = {Text("All done!", 0.5), Commands({kSubmit})};
  f.Start();
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("Submitted"));
  EXPECT_EQ(f.Roles(), std::string("system user user assistant exit"));
  EXPECT_TRUE(f.Content(2).starts_with("Tool call error:"));
  EXPECT_EQ(f.agent->cost(), 0.5);  // billed although unusable
}

MINISWE_TEST(RepeatedFormatErrorsStopAndNothingRuns) {
  Fixture f;
  // One valid and one invalid call: neither runs.
  Reply mixed = Respond(
      base::DictValue().Set("role", "assistant").Set(
          "tool_calls",
          base::ListValue()
              .Append(base::DictValue().Set("id", "a").Set("type", "function").Set(
                  "function", base::DictValue().Set("name", "bash").Set(
                                  "arguments", R"({"command":"touch ran"})")))
              .Append(base::DictValue().Set("id", "b").Set("type", "function").Set(
                  "function", base::DictValue().Set("name", "bash").Set("arguments", "{")))),
      "tool_calls");
  f.script = {mixed, mixed, mixed};
  f.Start();
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("RepeatedFormatError"));
  EXPECT_FALSE(f.Exists("ran"));
  EXPECT_EQ(f.server.requests().size(), size_t{3});
}

MINISWE_TEST(StepLimit) {
  Fixture f;
  f.config.step_limit = 2;
  f.script = {Commands({"true"}), Commands({"true"}), Commands({"touch third"})};
  f.Start();
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("LimitsExceeded"));
  EXPECT_EQ(f.server.requests().size(), size_t{2});
  EXPECT_FALSE(f.Exists("third"));
}

MINISWE_TEST(CostLimitUsesOnlyReportedCost) {
  Fixture f;
  f.config.cost_limit = 1.0;
  f.script = {Commands({"true"}, 0.7), Commands({"true"}, 0.7), Commands({kSubmit})};
  f.Start();
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("LimitsExceeded"));
  EXPECT_TRUE(f.agent->cost_reported());
  EXPECT_EQ(f.server.requests().size(), size_t{2});

  Fixture g;
  g.config.cost_limit = 0.000001;
  g.script = {Commands({"true"}), Commands({kSubmit})};  // no cost in the usage
  g.Start();
  ASSERT_TRUE(g.Wait());
  EXPECT_EQ(g.Status(), std::string("Submitted"));
  EXPECT_FALSE(g.agent->cost_reported());
  EXPECT_EQ(g.agent->cost(), 0.0);
}

MINISWE_TEST(CommandTimeoutIsReportedToTheModel) {
  Fixture f;
  f.command.timeout = base::Milliseconds(300);
  f.script = {Commands({"echo before; sleep 10"}), Commands({kSubmit})};
  f.Start();
  ASSERT_TRUE(f.Wait());
  EXPECT_TRUE(f.Content(3).find("before") != std::string::npos);
  EXPECT_TRUE(f.Content(3).find("timed out after 0.3 seconds") != std::string::npos);
  EXPECT_TRUE(f.Content(3).find("\"returncode\": -1") != std::string::npos);
}

MINISWE_TEST(ModelQueriesAreRetriedButNotOnAuthenticationFailure) {
  Fixture f;
  f.script = {{500, "{}"}, {429, "{}"}, Commands({kSubmit})};
  f.Start();
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("Submitted"));
  EXPECT_EQ(f.agent->n_calls(), 1);

  Fixture g;
  g.script = {{401, R"({"error":{"message":"bad key"}})"}, Commands({kSubmit})};
  g.Start();
  ASSERT_TRUE(g.Wait());
  EXPECT_EQ(g.Status(), std::string("ModelError"));
  EXPECT_EQ(g.server.requests().size(), size_t{1});
}

MINISWE_TEST(CancelDuringModelRequest) {
  Fixture f;
  f.script = {{200, "", true}};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.server.requests().size() == 1; }));
  f.agent->Cancel();
  ASSERT_TRUE(f.Wait());
  Settle();
  EXPECT_EQ(f.Status(), std::string("Cancelled"));
  EXPECT_EQ(f.done_count, 1);
}

MINISWE_TEST(CancelDuringCommandKillsItAndRunsNothingMore) {
  Fixture f;
  f.script = {Commands({"touch started; sleep 30; touch finished", "touch second"})};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  f.agent->Cancel();
  ASSERT_TRUE(f.Wait());
  Settle(base::Milliseconds(500));
  EXPECT_EQ(f.Status(), std::string("Cancelled"));
  EXPECT_FALSE(f.Exists("finished"));
  EXPECT_FALSE(f.Exists("second"));
  EXPECT_EQ(f.done_count, 1);
}

MINISWE_TEST(DestroyingARunningAgentReportsCancelled) {
  Fixture f;
  f.script = {{200, "", true}};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.server.requests().size() == 1; }));
  f.agent.reset();
  EXPECT_EQ(f.done_count, 1);
  EXPECT_EQ(f.Status(), std::string("Cancelled"));
}

MINISWE_TEST(ConfirmModeRunsOnlyAfterEnter) {
  Fixture f;
  f.script = {Commands({"touch ran"}), Commands({kSubmit})};
  f.StartInteractive({}, {"", "", ""});  // run, submit, confirm exit
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("Submitted"));
  EXPECT_TRUE(f.Exists("ran"));
  ASSERT_TRUE(f.prompts.size() == 3u);
  EXPECT_TRUE(f.prompts[0].starts_with("Execute 1 action(s)?"));
  EXPECT_TRUE(f.printed.find("touch ran") != std::string::npos);
}

MINISWE_TEST(ConfirmModeRejectionIsSentToTheModel) {
  Fixture f;
  f.script = {Commands({"touch ran"}), Commands({kSubmit})};
  f.StartInteractive({.confirm_exit = false}, {"not that", ""});
  ASSERT_TRUE(f.Wait());
  EXPECT_FALSE(f.Exists("ran"));
  EXPECT_EQ(f.Roles(), std::string("system user assistant tool user assistant tool exit"));
  EXPECT_TRUE(f.Content(3).find("action was not executed") != std::string::npos);
  EXPECT_EQ(f.Content(4), std::string("Commands not executed. The user rejected your commands with "
                                      "the following message: not that"));
}

MINISWE_TEST(EndOfInputNeverApproves) {
  Fixture f;
  f.script = {Commands({"touch ran"})};
  f.StartInteractive({}, {});
  ASSERT_TRUE(f.Wait());
  Settle();
  EXPECT_EQ(f.Status(), std::string("Cancelled"));
  EXPECT_FALSE(f.Exists("ran"));
}

MINISWE_TEST(YoloModeDoesNotAsk) {
  Fixture f;
  f.script = {Commands({"touch ran"}), Commands({kSubmit})};
  f.StartInteractive({.mode = Mode::kYolo, .confirm_exit = false}, {});
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("Submitted"));
  EXPECT_TRUE(f.Exists("ran"));
  EXPECT_TRUE(f.prompts.empty());
}

MINISWE_TEST(HumanModeThenBackToTheModel) {
  Fixture f;
  f.script = {Commands({kSubmit})};
  f.StartInteractive({.mode = Mode::kHuman, .confirm_exit = false}, {"touch mine", "/y"});
  ASSERT_TRUE(f.Wait());
  EXPECT_TRUE(f.Exists("mine"));
  EXPECT_EQ(f.Roles(), std::string("system user user user assistant tool exit"));
  EXPECT_EQ(f.server.requests().size(), size_t{1});
}

MINISWE_TEST(NewTaskInsteadOfExitKeepsHistoryValid) {
  Fixture f;
  f.script = {Commands({kSubmit}), Commands({kSubmit})};
  f.StartInteractive({.mode = Mode::kYolo}, {"one more thing", ""});
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Roles(), std::string("system user assistant tool user assistant tool exit"));
  EXPECT_EQ(f.Content(4), std::string("The user added a new task: one more thing"));
}

MINISWE_TEST(InterruptingACommandAsksForAComment) {
  Fixture f;
  f.script = {Commands({"touch started; sleep 30", "touch second"}), Commands({kSubmit})};
  f.StartInteractive({.mode = Mode::kYolo, .confirm_exit = false}, {"stop that"});
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  f.agent->Interrupt();
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("Submitted"));
  EXPECT_FALSE(f.Exists("second"));
  EXPECT_EQ(f.Roles(), std::string("system user assistant tool tool user assistant tool exit"));
  EXPECT_TRUE(f.Content(3).find("may have partially run") != std::string::npos);
  EXPECT_TRUE(f.Content(4).find("action was not executed") != std::string::npos);
  EXPECT_EQ(f.Content(5), std::string("Interrupted by user: stop that"));
}

MINISWE_TEST(InterruptingTheModelAsksForACommentAndAtAPromptCancels) {
  Fixture f;
  f.script = {{200, "", true}, Commands({"touch ran"})};
  f.StartInteractive({}, {"hint"});
  ASSERT_TRUE(RunUntil([&] { return f.server.requests().size() == 1; }));
  f.agent->Interrupt();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  f.hold_prompt = true;  // the confirmation prompt stays open
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 2; }));
  f.agent->Interrupt();
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("Cancelled"));
  std::move(f.held).Run(std::string());  // a late "yes" does nothing
  Settle();
  EXPECT_FALSE(f.Exists("ran"));
}

MINISWE_TEST(LimitsCanBeRaisedByTheUser) {
  Fixture f;
  f.config.step_limit = 1;
  f.script = {Commands({"true"}), Commands({kSubmit})};
  f.StartInteractive({.mode = Mode::kYolo, .confirm_exit = false, .prompt_for_new_limits = true},
                     {"5", "3"});
  ASSERT_TRUE(f.Wait());
  EXPECT_EQ(f.Status(), std::string("Submitted"));
  EXPECT_EQ(f.prompts.size(), size_t{2});
}
