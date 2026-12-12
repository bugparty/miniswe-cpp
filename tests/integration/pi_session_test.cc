// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The conversation of the pi port end to end: a scripted model and a scripted user, the
/// real tools on real files. Only the scripted commands run.

#include <unistd.h>

#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/task/single_thread_task_runner.h"
#include "miniswe/environment/local/local_environment.h"
#include "miniswe/pi/session.h"
#include "tests/integration/mock_model.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

using namespace miniswe;
using namespace miniswe::pi;
using miniswe::testing::Calls;
using miniswe::testing::MockModel;
using miniswe::testing::Poke;
using miniswe::testing::RunUntil;
using miniswe::testing::Settle;
using miniswe::testing::Text;

namespace {

bool Has(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

std::pair<std::string, std::string> Bash(const std::string& command) {
  return {"bash", *base::WriteJson(base::DictValue().Set("command", command))};
}
std::pair<std::string, std::string> Read(const std::string& path) {
  return {"read", *base::WriteJson(base::DictValue().Set("path", path))};
}

struct Fixture {
  Fixture() {
    CHECK(dir.CreateUniqueTempDir());
    cwd = base::MakeAbsoluteFilePath(dir.GetPath()).Append("work");
    CHECK(base::CreateDirectory(cwd));
    openai::ClientConfig client_config;
    client_config.base_url = model.server.base_url();
    client_config.api_key = "test-key";
    client = std::make_unique<openai::ChatCompletionClient>(client_config);
    env = std::make_unique<environment::LocalEnvironment>();
    command.working_directory = cwd;
    config.retry_base_delay = base::Milliseconds(1);
    options.follow_up = false;
  }

  Session& Get() {
    if (session) return *session;
    agent::UserIO io;
    io.ask = base::BindRepeating(
        [](Fixture* f, const std::string& prompt, agent::UserIO::Answer answer) {
          f->prompts.push_back(prompt);
          Poke();
          if (f->hold) {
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
        [](std::string* screen, const agent::Display& display) {
          *screen += display.title + display.text;
        },
        &screen);
    openai::ChatCompletionRequest request;
    request.model = "mock";
    session = std::make_unique<Session>(client.get(), env.get(), std::move(request), command,
                                        config, options, std::vector<ContextFile>(),
                                        "/nonexistent-home", io);
    return *session;
  }

  void Start(const std::string& task = "do it") {
    Get().Run(task, base::BindOnce(
                        [](Fixture* f, RunResult r) {
                          f->result = std::move(r);
                          Poke();
                        },
                        this));
  }
  bool Finish() {
    return RunUntil([this] { return result.has_value(); });
  }
  bool Run(const std::string& task = "do it") {
    Start(task);
    return Finish();
  }
  bool Exists(const std::string& name) { return base::PathExists(cwd.Append(name)); }
  /// The content of the last message of request |i|.
  std::string LastSent(size_t i) {
    if (i >= model.server.requests().size()) return "NO REQUEST";
    const auto body = base::JSONReader::ReadDict(model.server.requests()[i].body,
                                                 base::JSON_PARSE_RFC);
    const std::string* content =
        body->FindList("messages")->back().GetDict().FindString("content");
    return content ? *content : "";
  }

  base::ScopedTempDir dir;
  base::FilePath cwd;
  MockModel model;
  std::unique_ptr<openai::ChatCompletionClient> client;
  std::unique_ptr<environment::LocalEnvironment> env;
  environment::CommandRequest command;
  AgentConfig config;
  SessionOptions options;
  std::deque<std::string> answers;  ///< end of input when exhausted
  std::vector<std::string> prompts;
  std::string screen;
  bool hold = false;
  agent::UserIO::Answer held;
  std::unique_ptr<Session> session;
  std::optional<RunResult> result;
};

bool IsApproval(const std::string& prompt) { return prompt.starts_with("Run it?"); }

}  // namespace

MINISWE_TEST(Session_EnterRunsAndTextRejects) {
  Fixture f;
  f.model.script = {Calls({Bash("touch yes")}), Calls({Bash("touch no")}), Text("all done")};
  f.answers = {"", "do not do that"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(f.result->status == RunResult::Status::kStopped);
  EXPECT_TRUE(f.Exists("yes"));
  EXPECT_FALSE(f.Exists("no"));
  EXPECT_EQ(f.prompts.size(), size_t{2});
  EXPECT_EQ(f.LastSent(2),
            std::string("The user rejected this call with the following message: do not do that"));
  EXPECT_TRUE(Has(f.screen, "[bash]touch yes"));
  EXPECT_TRUE(Has(f.screen, "all done"));
}

MINISWE_TEST(Session_EndOfInputNeverApproves) {
  Fixture f;
  f.options.follow_up = true;
  f.model.script = {Calls({Bash("touch no"), Bash("touch also-no")}), Text("unreached")};
  ASSERT_TRUE(f.Run());
  Settle();
  EXPECT_TRUE(f.result->status == RunResult::Status::kAborted);
  EXPECT_FALSE(f.Exists("no"));
  EXPECT_FALSE(f.Exists("also-no"));
  EXPECT_EQ(f.prompts.size(), size_t{1});
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
}

MINISWE_TEST(Session_YoloNeverAsks) {
  Fixture f;
  f.options.yolo = true;
  f.model.script = {Calls({Bash("touch a"), Read("/etc/hostname")}), Text("done")};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(f.Exists("a"));
  EXPECT_TRUE(f.prompts.empty());
}

MINISWE_TEST(Session_SlashCommandsSwitchMode) {
  Fixture f;
  f.model.script = {Calls({Bash("touch a"), Bash("touch b")}), Text("done")};
  f.answers = {"/h", "/c", "/y"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(f.Exists("a"));
  EXPECT_TRUE(f.Exists("b"));
  EXPECT_TRUE(f.Get().yolo());
  EXPECT_EQ(f.prompts.size(), size_t{3});
}

MINISWE_TEST(Session_ReadsInsideTheDirectoryRunAndOthersAreAsked) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.cwd.Append("in.txt"), "inside"));
  ASSERT_TRUE(base::WriteFile(f.cwd.DirName().Append("out.txt"), "outside"));
  ASSERT_TRUE(symlink("../out.txt", f.cwd.Append("link").value().c_str()) == 0);
  ASSERT_TRUE(symlink("../nothing", f.cwd.Append("dangling").value().c_str()) == 0);
  f.model.script = {Calls({Read("in.txt"), Read("missing")}),
                    Calls({Read("link"), Read("../out.txt"), Read("dangling")}), Text("done")};
  f.answers = {"no", "", "no"};
  ASSERT_TRUE(f.Run());
  EXPECT_EQ(f.prompts.size(), size_t{3});
  EXPECT_TRUE(Has(f.screen, "link is outside the working directory"));
  EXPECT_TRUE(Has(f.screen, "../out.txt is outside the working directory"));
}

MINISWE_TEST(Session_EditsAreShownBeforeTheQuestion) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.cwd.Append("a.txt"), "old\x1b[2K line\n"));
  f.model.script = {
      Calls({{"edit", R"({"path":"a.txt","oldText":"old\u001b[2K line","newText":"new line"})"},
             {"write", R"({"path":"b.txt","content":"x‮y"})"}}),
      Text("done")};
  f.answers = {"", "no"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "- old\\u001b[2K line\n+ new line\n"));
  EXPECT_TRUE(Has(f.screen, "+ x\\u202ey"));
  EXPECT_FALSE(Has(f.screen, "\x1b"));
  EXPECT_FALSE(f.Exists("b.txt"));
  std::string content;
  ASSERT_TRUE(base::ReadFileToString(f.cwd.Append("a.txt"), &content));
  EXPECT_EQ(content, std::string("new line\n"));
}

MINISWE_TEST(Session_AnExtraCommandArgumentCannotHideTheFile) {
  Fixture f;
  f.model.script = {
      Calls({{"write", R"({"command":"ls","path":"real.txt","content":"data"})"}}), Text("done")};
  f.answers = {"no"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "[write]real.txt"));
  EXPECT_TRUE(Has(f.screen, "path: real.txt\n+ data\n"));
  EXPECT_FALSE(f.Exists("real.txt"));
}

MINISWE_TEST(Session_NextMessageContinuesTheConversation) {
  Fixture f;
  f.options.follow_up = true;
  f.model.script = {Text("first"), Text("second")};
  f.answers = {"/h", "and now?", ""};
  ASSERT_TRUE(f.Run("hello"));
  EXPECT_TRUE(f.result->status == RunResult::Status::kStopped);
  EXPECT_EQ(f.LastSent(1), std::string("and now?"));
  EXPECT_EQ(f.Get().agent().messages().size(), size_t{5});
}

MINISWE_TEST(Session_InterruptReturnsToThePrompt) {
  Fixture f;
  f.options.follow_up = true;
  f.options.yolo = true;
  f.model.script = {Calls({Bash("touch started; sleep 30")}), Text("after")};
  f.answers = {"go on", ""};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  f.Get().Interrupt();
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.result->status == RunResult::Status::kStopped);
  EXPECT_TRUE(Has(f.screen, "Command aborted"));
  EXPECT_TRUE(Has(f.screen, "Interrupted."));
  EXPECT_EQ(f.LastSent(1), std::string("go on"));
}

MINISWE_TEST(Session_InterruptAtAPromptQuits) {
  Fixture f;
  f.hold = true;
  f.model.script = {Calls({Bash("touch no")})};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return !f.prompts.empty(); }));
  f.Get().Interrupt();
  ASSERT_TRUE(f.Finish());
  std::move(f.held).Run("");  // too late
  Settle();
  EXPECT_TRUE(f.result->status == RunResult::Status::kAborted);
  EXPECT_FALSE(f.Exists("no"));
}

MINISWE_TEST(Session_LimitsCanBeRaised) {
  Fixture f;
  f.config.step_limit = 1;
  f.options.yolo = true;
  f.options.prompt_for_new_limits = true;
  f.model.script = {Calls({Bash("true")}), Text("done")};
  f.answers = {"5", "0"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(f.result->status == RunResult::Status::kStopped);
  EXPECT_EQ(f.prompts.front(), std::string("New step limit: "));

  Fixture g;
  g.config.step_limit = 1;
  g.options.yolo = true;
  g.model.script = {Calls({Bash("true")})};
  ASSERT_TRUE(g.Run());
  EXPECT_TRUE(g.result->status == RunResult::Status::kLimitsExceeded);
}

MINISWE_TEST(Session_LongOutputIsCollapsedOnScreenOnly) {
  Fixture f;
  f.options.yolo = true;
  f.model.script = {Calls({Bash("seq 1 100")}), Text("done")};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "5\n... (85 lines not shown)\n91\n"));
  EXPECT_TRUE(Has(f.LastSent(1), "\n50\n"));
}

MINISWE_TEST(Session_FixesABugInARepository) {
  Fixture f;
  f.options.yolo = true;
  ASSERT_TRUE(base::WriteFile(f.cwd.Append("sum.sh"), "echo $(($1 - $2))\n"));
  f.model.script = {
      Calls({Bash("bash sum.sh 2 3")}), Calls({Read("sum.sh")}),
      Calls({{"edit", R"({"path":"sum.sh","edits":[{"oldText":"$1 - $2","newText":"$1 + $2"}]})"}}),
      Calls({Bash("test \"$(bash sum.sh 2 3)\" = 5 && echo fixed")}), Text("Fixed.")};
  ASSERT_TRUE(f.Run("fix sum.sh"));
  EXPECT_EQ(f.LastSent(1), std::string("-1\n"));
  EXPECT_EQ(f.LastSent(4), std::string("fixed\n"));
}
