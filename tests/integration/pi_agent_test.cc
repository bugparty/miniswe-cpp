// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The agent loop of the pi port: the real client against a scripted model on a local
/// mock server, with tools that the test finishes by hand.

#include <sys/stat.h>

#include <deque>
#include <map>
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
#include "miniswe/pi/agent.h"
#include "miniswe/pi/system_prompt.h"
#include "tests/integration/mock_model.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

using namespace miniswe;
using namespace miniswe::pi;
using miniswe::testing::Calls;
using miniswe::testing::MockModel;
using miniswe::testing::Poke;
using miniswe::testing::Reply;
using miniswe::testing::RunUntil;
using miniswe::testing::Settle;
using miniswe::testing::Text;

namespace {

bool Has(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

/// Calls of the "wait" tool, by their "name" argument; the test finishes them.
struct Waiting {
  std::map<std::string, Tool::ResultCallback> running;
  std::vector<std::string> started;
  std::vector<std::string> cancelled;

  void Finish(const std::string& name, const std::string& text) {
    auto node = running.extract(name);
    CHECK(!node.empty());
    std::move(node.mapped()).Run({text, false});
  }
};

class WaitTool : public Tool {
 public:
  explicit WaitTool(Waiting* waiting) : Tool(Definition()), waiting_(waiting) {}
  std::string PromptSnippet() const override { return "Wait"; }
  std::unique_ptr<ToolExecution> Execute(base::DictValue arguments, UpdateCallback,
                                         ResultCallback on_result) override {
    const std::string name = *arguments.FindString("name");
    waiting_->started.push_back(name);
    waiting_->running[name] = std::move(on_result);
    Poke();
    return std::make_unique<Execution>(waiting_, name);
  }

 private:
  struct Execution : ToolExecution {
    Execution(Waiting* waiting, std::string name) : waiting(waiting), name(std::move(name)) {}
    void Cancel() override {
      waiting->cancelled.push_back(name);
      auto node = waiting->running.extract(name);
      if (node.empty()) return;
      base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
          FROM_HERE,
          base::BindOnce(std::move(node.mapped()), ErrorResult("Operation aborted")));
    }
    raw_ptr<Waiting> waiting;
    std::string name;
  };

  static openai::ToolDefinition Definition() {
    openai::ToolDefinition tool;
    tool.name = "wait";
    tool.parameters =
        base::DictValue()
            .Set("type", "object")
            .Set("properties", base::DictValue().Set("name", base::DictValue().Set("type", "string")))
            .Set("required", base::ListValue().Append("name"));
    return tool;
  }

  const raw_ptr<Waiting> waiting_;
};

std::pair<std::string, std::string> Wait(const std::string& name) {
  return {"wait", *base::WriteJson(base::DictValue().Set("name", name))};
}

struct Fixture {
  Fixture() {
    openai::ClientConfig client_config;
    client_config.base_url = model.server.base_url();
    client_config.api_key = "test-key";
    client = std::make_unique<openai::ChatCompletionClient>(client_config);
    config.system_prompt = "system";
    config.retry_base_delay = base::Milliseconds(1);
    config.max_retry_delay = base::Milliseconds(5);
  }

  Agent& Get() {
    if (!agent) {
      std::vector<std::unique_ptr<Tool>> tools;
      tools.push_back(std::make_unique<WaitTool>(&waiting));
      openai::ChatCompletionRequest request;
      request.model = "mock";
      agent = std::make_unique<Agent>(
          client.get(), std::move(request), std::move(tools), config,
          approve_all ? base::BindRepeating(
                            [](const Tool&, const base::DictValue&,
                               base::OnceCallback<void(Approval)> reply) {
                              std::move(reply).Run({true, ""});
                            })
                      : approve,
          base::BindRepeating(&Fixture::OnEvent, base::Unretained(this)));
    }
    return *agent;
  }

  void OnEvent(const Event& event) {
    static constexpr const char* kNames[] = {"agent_start", "agent_end",   "turn_start",
                                             "turn_end",    "start",       "update",
                                             "end",         "tool_start",  "tool_update",
                                             "tool_end",    "retry"};
    std::string name = kNames[static_cast<int>(event.type)];
    if (event.message && event.type != Event::Type::kMessageUpdate)
      name += ":" + *event.message->FindString("role");
    events.push_back(name);
    if (on_event) on_event(event);
    Poke();
  }

  Agent::DoneCallback Done() {
    result.reset();
    return base::BindOnce(
        [](Fixture* f, RunResult r) {
          f->result = std::move(r);
          Poke();
        },
        this);
  }
  void Prompt(const std::string& text) { Get().Prompt(text, Done()); }
  bool Finish() {
    return RunUntil([this] { return result.has_value(); });
  }
  RunResult::Status Status() { return result ? result->status : RunResult::Status::kModelError; }

  /// The history after the system message, as "role:content" lines.
  std::vector<std::string> History() {
    std::vector<std::string> out;
    for (const base::Value& m : Get().messages()) {
      const std::string* role = m.GetDict().FindString("role");
      const std::string* content = m.GetDict().FindString("content");
      if (*role != "system") out.push_back(*role + ":" + (content ? *content : ""));
    }
    return out;
  }
  /// The roles and contents that the model was sent in request |i|.
  std::vector<std::string> Sent(size_t i) {
    std::vector<std::string> out;
    if (i >= model.server.requests().size()) return out;
    const auto body = base::JSONReader::ReadDict(model.server.requests()[i].body,
                                                 base::JSON_PARSE_RFC);
    for (const base::Value& m : *body->FindList("messages")) {
      const std::string* role = m.GetDict().FindString("role");
      const std::string* content = m.GetDict().FindString("content");
      if (*role != "system") out.push_back(*role + ":" + (content ? *content : ""));
    }
    return out;
  }

  MockModel model;
  Waiting waiting;
  AgentConfig config;
  bool approve_all = true;
  ApproveCallback approve;
  std::unique_ptr<openai::ChatCompletionClient> client;
  std::unique_ptr<Agent> agent;
  std::optional<RunResult> result;
  std::vector<std::string> events;
  std::function<void(const Event&)> on_event;
};

using Lines = std::vector<std::string>;

std::string Join(const Lines& lines) {
  std::string out;
  for (const std::string& line : lines) out += line + "\n";
  return out;
}

}  // namespace

MINISWE_TEST(Agent_AnswerWithoutToolsEndsTheRun) {
  Fixture f;
  f.model.script = {Text("hello")};
  f.Prompt("hi");
  EXPECT_FALSE(f.result.has_value());
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  EXPECT_EQ(Join(f.History()), std::string("user:hi\nassistant:hello\n"));
  EXPECT_EQ(Join(f.events),
            std::string("agent_start\nstart:system\nend:system\nturn_start\nstart:user\nend:user\n"
                        "start:assistant\nupdate\nupdate\nend:assistant\nturn_end\nagent_end\n"));
  EXPECT_EQ(f.Get().n_calls(), 1);
}

MINISWE_TEST(Agent_ResultsKeepCallOrderWhateverFinishesFirst) {
  Fixture f;
  f.model.script = {Calls({Wait("a"), Wait("b")}), Text("done")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.running.size() == 2; }));  // both at once
  f.waiting.Finish("b", "B");
  Settle();
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  f.waiting.Finish("a", "A");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:go\nassistant:\ntool:A\ntool:B\n"));
  EXPECT_EQ(f.Get().n_calls(), 2);
}

MINISWE_TEST(Agent_BadCallsFailAloneAndTheOthersRun) {
  Fixture f;
  f.model.script = {Calls({{"nothing", "{}"}, {"wait", "{}"}, Wait("ok")}), Text("done")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.running.size() == 1; }));
  f.waiting.Finish("ok", "fine");
  ASSERT_TRUE(f.Finish());
  const Lines sent = f.Sent(1);
  ASSERT_TRUE(sent.size() == 5);
  EXPECT_EQ(sent[2], std::string("tool:Tool nothing not found"));
  EXPECT_TRUE(Has(sent[3], "Validation failed for tool \"wait\""));
  EXPECT_EQ(sent[4], std::string("tool:fine"));
}

MINISWE_TEST(Agent_TruncatedReplyRunsNothing) {
  Fixture f;
  f.model.script = {Calls({Wait("a")}, "length"), Text("done")};
  f.Prompt("go");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.waiting.started.empty());
  EXPECT_TRUE(Has(f.Sent(1).back(), "was not executed: the response hit the output token limit"));
}

MINISWE_TEST(Agent_WithoutApprovalEveryCallIsBlocked) {
  Fixture f;
  f.approve_all = false;
  f.model.script = {Calls({Wait("a")}), Text("done")};
  f.Prompt("go");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.waiting.started.empty());
  EXPECT_EQ(f.Sent(1).back(), std::string("tool:Tool execution was blocked"));
}

MINISWE_TEST(Agent_ApprovalsComeOneAtATimeBeforeAnyCallRuns) {
  Fixture f;
  f.approve_all = false;
  std::vector<base::OnceCallback<void(Approval)>> asked;
  f.approve = base::BindRepeating(
      [](std::vector<base::OnceCallback<void(Approval)>>* asked, const Tool&,
         const base::DictValue&, base::OnceCallback<void(Approval)> reply) {
        asked->push_back(std::move(reply));
        Poke();
      },
      &asked);
  f.model.script = {Calls({Wait("a"), Wait("b")}), Text("done")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return asked.size() == 1; }));
  std::move(asked[0]).Run({true, ""});
  ASSERT_TRUE(RunUntil([&] { return asked.size() == 2; }));
  EXPECT_TRUE(f.waiting.started.empty());
  std::move(asked[1]).Run({false, "not that one"});
  ASSERT_TRUE(RunUntil([&] { return !f.waiting.running.empty(); }));
  f.waiting.Finish("a", "A");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:go\nassistant:\ntool:A\ntool:not that one\n"));
}

MINISWE_TEST(Agent_SteeringAfterTheBatchFollowUpAtTheEndOnePerTurn) {
  Fixture f;
  f.model.script = {Calls({Wait("a")}), Text("one"), Text("two"), Text("three"), Text("four")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return !f.waiting.running.empty(); }));
  f.Get().FollowUp("later1");
  f.Get().FollowUp("later2");
  f.Get().Steer("now1");
  f.Get().Steer("now2");
  f.waiting.Finish("a", "A");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.History()),
            std::string("user:go\nassistant:\ntool:A\nuser:now1\nassistant:one\nuser:now2\n"
                        "assistant:two\nuser:later1\nassistant:three\nuser:later2\n"
                        "assistant:four\n"));
}

MINISWE_TEST(Agent_AbortDuringAReplyKeepsItOutOfLaterRequests) {
  Fixture f;
  f.model.script = {{.text = "half", .hang = true}, Text("fresh")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return Has(Join(f.events), "update"); }));
  f.Get().Abort();
  f.Get().Abort();
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
  EXPECT_EQ(Join(f.History()), std::string("user:go\nassistant:half\n"));
  f.Prompt("again");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:go\nuser:again\n"));
}

MINISWE_TEST(Agent_AbortDuringToolsGivesEveryCallAResult) {
  Fixture f;
  f.config.max_parallel_tools = 2;
  f.model.script = {Calls({Wait("a"), Wait("b"), Wait("c")})};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.running.size() == 2; }));
  f.Get().Abort();
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
  EXPECT_EQ(f.waiting.started.size(), size_t{2});
  EXPECT_EQ(Join(f.History()),
            std::string("user:go\nassistant:\ntool:Operation aborted\ntool:Operation aborted\n"
                        "tool:Operation aborted\n"));
}

MINISWE_TEST(Agent_AbortAtAnApprovalIgnoresTheLateAnswer) {
  Fixture f;
  f.approve_all = false;
  base::OnceCallback<void(Approval)> held;
  f.approve = base::BindRepeating(
      [](base::OnceCallback<void(Approval)>* held, const Tool&, const base::DictValue&,
         base::OnceCallback<void(Approval)> reply) {
        *held = std::move(reply);
        Poke();
      },
      &held);
  f.model.script = {Calls({Wait("a"), Wait("b")})};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return !!held; }));
  f.Get().Abort();
  ASSERT_TRUE(f.Finish());
  std::move(held).Run({true, ""});
  Settle();
  EXPECT_TRUE(f.waiting.started.empty());
  EXPECT_EQ(f.History().size(), size_t{4});
  EXPECT_EQ(f.History().back(), std::string("tool:Operation aborted"));
}

MINISWE_TEST(Agent_AbortFromAnEvent) {
  for (const Event::Type at : {Event::Type::kTurnStart, Event::Type::kMessageEnd,
                               Event::Type::kToolExecutionStart, Event::Type::kTurnEnd}) {
    Fixture f;
    f.model.script = {Calls({Wait("a")}), Text("done")};
    f.on_event = [&f, at](const Event& event) {
      if (event.type != at) return;
      // The first reply, not the system or user message.
      if (at == Event::Type::kMessageEnd && *event.message->FindString("role") != "assistant")
        return;
      f.Get().Abort();
    };
    f.Prompt("go");
    ASSERT_TRUE(RunUntil([&] {
      if (!f.waiting.running.empty()) f.waiting.Finish("a", "A");
      return f.result.has_value();
    }));
    EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
    EXPECT_TRUE(f.model.server.requests().size() <= 1);
  }
}

MINISWE_TEST(Agent_TransientErrorsAreRetriedThreeTimes) {
  Fixture f;
  f.model.script = {{.status = 500}, {.status = 429}, Text("ok")};
  f.Prompt("go");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  EXPECT_EQ(f.model.server.requests().size(), size_t{3});
  EXPECT_EQ(f.Get().n_calls(), 1);
  EXPECT_EQ(Join(f.History()), std::string("user:go\nassistant:ok\n"));

  Fixture g;
  g.model.script = {{.status = 500}, {.status = 500}, {.status = 500}, {.status = 500}, Text("no")};
  g.Prompt("go");
  ASSERT_TRUE(g.Finish());
  EXPECT_TRUE(g.Status() == RunResult::Status::kModelError);
  EXPECT_EQ(g.model.server.requests().size(), size_t{4});
}

MINISWE_TEST(Agent_RejectedKeyIsNotRetriedAndContinueAsksAgain) {
  Fixture f;
  f.model.script = {{.status = 401}, Text("ok")};
  f.Prompt("go");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kModelError);
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  f.Get().Continue(f.Done());
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:go\n"));
}

MINISWE_TEST(Agent_LimitsStopBeforeTheRequestAndCanBeRaised) {
  Fixture f;
  f.config.step_limit = 1;
  f.model.script = {Calls({Wait("a")}), Text("done")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return !f.waiting.running.empty(); }));
  f.Get().FollowUp("later");
  f.waiting.Finish("a", "A");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kLimitsExceeded);
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  f.Get().SetLimits(2, 0);
  f.Get().Continue(f.Done());
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:go\nassistant:\ntool:A\n"));
}

MINISWE_TEST(Agent_DestructionStopsToolsAndReportsOnce) {
  Fixture f;
  f.model.script = {Calls({Wait("a")})};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return !f.waiting.running.empty(); }));
  f.agent.reset();
  EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
  EXPECT_EQ(f.waiting.cancelled.size(), size_t{1});
  Settle();
}

MINISWE_TEST(Agent_TrajectoryIsWritten) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  Fixture f;
  f.config.output_path = dir.GetPath().Append("out/run.json");
  f.model.script = {Text("ok")};
  f.Prompt("go");
  ASSERT_TRUE(f.Finish());
  std::string json;
  ASSERT_TRUE(base::ReadFileToString(f.config.output_path, &json));
  const auto trajectory = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  ASSERT_TRUE(trajectory.has_value());
  EXPECT_EQ(*trajectory->FindString("trajectory_format"), std::string("miniswe-pi-1"));
  EXPECT_EQ(*trajectory->FindStringByDottedPath("info.exit_status"), std::string("Stopped"));
  EXPECT_EQ(trajectory->FindList("messages")->size(), size_t{3});
}

MINISWE_TEST(Prompt_SectionsAndContextFiles) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath global = dir.GetPath().Append("global");
  const base::FilePath project = dir.GetPath().Append("project/sub");
  ASSERT_TRUE(base::CreateDirectory(global));
  ASSERT_TRUE(base::CreateDirectory(project));
  ASSERT_TRUE(base::WriteFile(global.Append("AGENTS.md"), "global rules"));
  ASSERT_TRUE(base::WriteFile(project.DirName().Append("CLAUDE.md"), "\xEF\xBB\xBFparent"));
  ASSERT_TRUE(base::WriteFile(project.Append("AGENTS.md"), "child"));
  ASSERT_TRUE(base::WriteFile(project.Append("CLAUDE.md"), "not read"));
  ASSERT_TRUE(mkfifo(global.Append("AGENTS.override.md").value().c_str(), 0600) == 0);

  const ContextFiles context = LoadContextFiles(project, global);
  ASSERT_TRUE(context.files.size() >= 3);
  EXPECT_EQ(context.files[0].content, std::string("global rules"));
  EXPECT_EQ(context.files[context.files.size() - 2].content, std::string("parent"));
  EXPECT_EQ(context.files.back().content, std::string("child"));
  EXPECT_EQ(context.warnings.size(), size_t{1});

  Waiting waiting;
  std::vector<std::unique_ptr<Tool>> tools;
  tools.push_back(std::make_unique<WaitTool>(&waiting));
  const std::string prompt = BuildSystemPrompt(tools, context.files, project);
  EXPECT_TRUE(prompt.starts_with("You are a coding assistant running inside MiniSWE++"));
  EXPECT_TRUE(Has(prompt, "<tools>\n- wait: Wait\n\nAdditional tools may be available.\n</tools>"));
  EXPECT_TRUE(Has(prompt, "<rules>\n- Be concise in your responses\n"));
  EXPECT_TRUE(Has(prompt, "<project_instructions path=\"" + project.value() +
                              "/AGENTS.md\">\nchild\n</project_instructions>"));
  EXPECT_TRUE(prompt.ends_with("<cwd>\n" + project.value() + "\n</cwd>"));
}
