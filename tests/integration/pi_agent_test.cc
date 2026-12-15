// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The agent loop of the pi port: the real client against a scripted model on a local
/// mock server, with tools that the test finishes by hand.

#include <sys/stat.h>

#include <cmath>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/task/single_thread_task_runner.h"
#include "miniswe/harness/pi/agent.h"
#include "miniswe/harness/pi/system_prompt.h"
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
      agent->SetEntryCallback(base::BindRepeating(
          [](Fixture* f, const base::DictValue& entry) {
            f->entries.push_back(entry.Clone());
            f->entry_events.push_back(f->events.size());
          },
          this));
    }
    return *agent;
  }

  void OnEvent(const Event& event) {
    static constexpr const char* kNames[] = {"agent_start", "agent_end",   "turn_start",
                                             "turn_end",    "start",       "update",
                                             "end",         "tool_start",  "tool_update",
                                             "tool_end",    "retry",
                                             "compaction_start", "compaction_end"};
    std::string name = kNames[static_cast<int>(event.type)];
    if (event.message && event.type != Event::Type::kMessageUpdate)
      name += ":" + *event.message->FindString("role");
    events.push_back(name);
    if (event.type == Event::Type::kCompactionEnd) {
      Event copy;
      copy.type = event.type;
      copy.is_error = event.is_error;
      copy.aborted = event.aborted;
      copy.text = event.text;
      copy.tokens_before = event.tokens_before;
      copy.tokens_after = event.tokens_after;
      compaction_ends.push_back(copy);
    }
    if (event.type == Event::Type::kCompactionStart) compaction_starts.push_back(event.text);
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
  /// A window of 1000 tokens that is full at 900; |keep| tokens are kept, and a few words fill
  /// that.
  void Tight(int64_t keep = 2) { config.compaction = {true, 1000, 100, keep}; }
  /// The body of request |i|.
  base::DictValue Body(size_t i) {
    return std::move(*base::JSONReader::ReadDict(model.server.requests()[i].body,
                                                 base::JSON_PARSE_RFC));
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
  std::vector<Event> compaction_ends;
  std::vector<std::string> compaction_starts;  ///< the reasons
  std::vector<base::DictValue> entries;  ///< what the entry callback was given
  std::vector<size_t> entry_events;      ///< how many events there were by then
  std::function<void(const Event&)> on_event;
};

using Lines = std::vector<std::string>;

/// |reply| with the provider's report that the context was |context| tokens.
Reply Used(Reply reply, int64_t context, std::optional<double> cost = std::nullopt) {
  reply.prompt_tokens = context;
  reply.completion_tokens = 0;
  reply.cost = cost;
  return reply;
}

std::string Wrapped(const std::string& summary) {
  return "user:The conversation history before this point was compacted into the following "
         "summary:\n\n<summary>\n" +
         summary + "\n</summary>";
}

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

MINISWE_TEST(Agent_ReasoningEffortCountsFromTheNextRequest) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  Fixture f;
  f.Tight();
  f.config.output_path = dir.GetPath().Append("run.json");
  f.model.script = {Calls({Wait("a")}), Text("beta"), Text("delta"), Text("SUMMARY"),
                    Text("epsilon")};
  f.Prompt("alpha");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.running.size() == 1; }));
  EXPECT_FALSE(f.Get().reasoning_effort().has_value());
  EXPECT_FALSE(f.Body(0).contains("reasoning_effort"));
  // Changed while a tool runs: the request that follows the tool has it.
  f.Get().SetReasoningEffort("high");
  EXPECT_EQ(f.Get().reasoning_effort(), std::optional<std::string>("high"));
  f.waiting.Finish("a", "A");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(*f.Body(1).FindString("reasoning_effort"), std::string("high"));
  std::string json;
  ASSERT_TRUE(base::ReadFileToString(f.config.output_path, &json));
  EXPECT_EQ(*base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC)
                 ->FindStringByDottedPath("info.config.model.reasoning_effort"),
            std::string("high"));
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(*f.Body(2).FindString("reasoning_effort"), std::string("high"));

  // A compaction asks for its summary with it too.
  f.Get().SetReasoningEffort("low");
  bool done = false;
  f.Get().Compact("", base::BindOnce([](bool* done) { *done = true; }, &done));
  ASSERT_TRUE(RunUntil([&] { return done; }));
  ASSERT_TRUE(f.model.server.requests().size() == 4);
  EXPECT_EQ(*f.Body(3).FindString("reasoning_effort"), std::string("low"));

  // Back to the server's default: the field is gone.
  f.Get().SetReasoningEffort(std::nullopt);
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  EXPECT_FALSE(f.Body(4).contains("reasoning_effort"));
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

MINISWE_TEST(Agent_ALimitOfNoParallelToolsMeansOne) {
  Fixture f;
  f.config.max_parallel_tools = 0;
  f.model.script = {Calls({Wait("a"), Wait("b")}), Text("done")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.started.size() == 1; }));
  f.waiting.Finish("a", "A");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.started.size() == 2; }));
  f.waiting.Finish("b", "B");
  ASSERT_TRUE(f.Finish());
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

// ---- Compaction ----

namespace {

/// Three exchanges, the last of which fills the context window. The next prompt compacts.
void TalkUntilFull(Fixture& f, const std::string& third_reply = "delta") {
  f.model.script = {Text("beta"), Used(Text(third_reply), 950)};
  f.Prompt("alpha");
  CHECK(f.Finish());
  f.Prompt("gamma");
  CHECK(f.Finish());
}

bool IndexOf(const Lines& lines, const std::string& item, size_t from, size_t* at) {
  for (size_t i = from; i < lines.size(); ++i) {
    if (lines[i] == item) {
      *at = i;
      return true;
    }
  }
  return false;
}

size_t Count(const Lines& lines, const std::string& item) {
  size_t n = 0;
  for (const std::string& line : lines) n += line == item;
  return n;
}

const base::DictValue* Record(Fixture& f) {
  const base::DictValue* found = nullptr;
  for (const base::Value& m : f.Get().messages()) {
    if (*m.GetDict().FindString("role") == "compaction") found = &m.GetDict();
  }
  return found;
}

size_t Records(Fixture& f) {
  size_t n = 0;
  for (const base::Value& m : f.Get().messages()) n += *m.GetDict().FindString("role") == "compaction";
  return n;
}

}  // namespace

MINISWE_TEST(Compaction_ThresholdBetweenTurnsAndWhatIsSentAfterwards) {
  Fixture f;
  f.Tight();
  TalkUntilFull(f);
  f.model.script = {Used(Text("SUMMARY ONE"), 100, 0.5), Text("epsilon")};
  f.events.clear();
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  ASSERT_TRUE(f.model.server.requests().size() == 4);

  // The summary request: pi's system prompt and one message, no tools.
  const base::DictValue summary_request = f.Body(2);
  EXPECT_EQ(*summary_request.FindList("messages")->front().GetDict().FindString("content"),
            std::string(kSummarySystemPrompt));
  EXPECT_TRUE(summary_request.FindList("tools") == nullptr ||
              summary_request.FindList("tools")->empty());
  EXPECT_TRUE(summary_request.Find("tool_choice") == nullptr);
  EXPECT_TRUE(summary_request.Find("parallel_tool_calls") == nullptr);
  ASSERT_TRUE(f.Sent(2).size() == 1);
  EXPECT_TRUE(f.Sent(2)[0].starts_with("user:<conversation>\n[User]: alpha\n\n[Assistant]: beta\n"
                                       "</conversation>\n\nThe messages above are a conversation"));
  // What the model is sent afterwards: the summary, what was kept, the new message.
  EXPECT_EQ(Join(f.Sent(3)), Join({Wrapped("SUMMARY ONE"), "user:gamma", "assistant:delta",
                                   "user:omega"}));
  EXPECT_TRUE(f.Body(3).FindList("tools") != nullptr);  // the tools came back

  // Before the turn and without message events; the summary request is not a step.
  size_t start = 0, end = 0, turn = 0;
  ASSERT_TRUE(IndexOf(f.events, "compaction_start", 0, &start));
  ASSERT_TRUE(IndexOf(f.events, "compaction_end", start, &end));
  ASSERT_TRUE(IndexOf(f.events, "turn_start", 0, &turn));
  EXPECT_TRUE(start < end && end < turn);
  EXPECT_EQ(Count(f.events, "start:compaction"), size_t{0});
  EXPECT_EQ(Join(f.compaction_starts), std::string("threshold\n"));
  ASSERT_TRUE(f.compaction_ends.size() == 1);
  EXPECT_FALSE(f.compaction_ends[0].is_error);
  EXPECT_EQ(f.compaction_ends[0].tokens_before, int64_t{950});
  EXPECT_TRUE(f.compaction_ends[0].tokens_after > 0 && f.compaction_ends[0].tokens_after < 950);
  EXPECT_EQ(f.Get().n_calls(), 3);
  EXPECT_EQ(f.Get().cost(), 0.5);
  EXPECT_TRUE(f.Get().cost_reported());

  const base::DictValue* record = Record(f);
  ASSERT_TRUE(record != nullptr);
  EXPECT_EQ(*record->FindString("content"), std::string("SUMMARY ONE"));
  const base::DictValue* extra = record->FindDict("extra");
  EXPECT_EQ(*extra->FindInt("first_kept"), 3);
  EXPECT_EQ(*extra->FindString("reason"), std::string("threshold"));
  EXPECT_EQ(*extra->FindDouble("cost"), 0.5);
  EXPECT_EQ(*extra->FindDouble("tokens_before"), 950.0);
  EXPECT_TRUE(extra->FindList("read_files") != nullptr && extra->FindList("modified_files"));
  // The record comes after the messages that it summarizes and before the new prompt.
  EXPECT_EQ(Join(f.History()),
            std::string("user:alpha\nassistant:beta\nuser:gamma\nassistant:delta\n"
                        "compaction:SUMMARY ONE\nuser:omega\nassistant:epsilon\n"));
}

MINISWE_TEST(Compaction_AReportFromBeforeItDoesNotTriggerTheNext) {
  Fixture f;
  f.Tight();
  TalkUntilFull(f);
  // epsilon reports nothing; the 950 of delta is stale though delta is still kept.
  f.model.script = {Text("SUMMARY ONE"), Text("epsilon"), Used(Text("zeta"), 950),
                    Text("SUMMARY TWO"), Text("eta")};
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  f.Prompt("sigma");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(f.model.server.requests().size(), size_t{5});  // no summary request
  EXPECT_EQ(Records(f), size_t{1});

  // Now zeta's report counts, and the old summary is updated.
  f.Prompt("theta");
  ASSERT_TRUE(f.Finish());
  ASSERT_TRUE(f.model.server.requests().size() == 7);
  ASSERT_TRUE(f.Sent(5).size() == 1);
  EXPECT_TRUE(f.Sent(5)[0].starts_with("user:<conversation>\n[User]: gamma\n\n[Assistant]: delta\n\n"
                                       "[User]: omega\n\n[Assistant]: epsilon\n</conversation>\n\n"
                                       "<previous-summary>\nSUMMARY ONE\n</previous-summary>\n\n"
                                       "The messages above are NEW conversation messages"));
  EXPECT_EQ(Join(f.Sent(6)), Join({Wrapped("SUMMARY TWO"), "user:sigma", "assistant:zeta",
                                   "user:theta"}));
  EXPECT_EQ(Records(f), size_t{2});
  EXPECT_EQ(*Record(f)->FindDict("extra")->FindInt("first_kept"), 8);
}

MINISWE_TEST(Compaction_ASplitTurnNeedsTwoRequests) {
  Fixture f;
  f.Tight();
  f.model.script = {Text("beta"), Used(Calls({Wait("a")}), 950), Text("HISTORY"), Text("TURN"),
                    Text("done")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(RunUntil([&] {
    if (!f.waiting.running.empty()) f.waiting.Finish("a", "A");
    return f.result.has_value();
  }));
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  ASSERT_TRUE(f.model.server.requests().size() == 5);
  EXPECT_TRUE(f.Sent(2)[0].starts_with("user:<conversation>\n[User]: alpha\n\n[Assistant]: beta\n"));
  EXPECT_TRUE(f.Sent(3)[0].starts_with("user:# Conversation\n[User]: gamma\n\n# Instructions\n"));
  EXPECT_EQ(Join(f.Sent(4)),
            Join({Wrapped("HISTORY\n\n---\n\n**Turn Context (split turn):**\n\nTURN"),
                  "assistant:", "tool:A"}));
  EXPECT_EQ(f.Get().n_calls(), 3);
}

MINISWE_TEST(Compaction_OverflowAnswerIsCompactedAndAskedOnce) {
  Fixture f;
  f.Tight(1);
  f.model.script = {Text("beta"),
                    {.status = 400, .error = "prompt is too long: 213462 tokens > 200000 maximum"},
                    Text("HISTORY"), Text("TURN"), Text("ok")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  ASSERT_TRUE(f.model.server.requests().size() == 5);
  // What failed is not asked again: the user message is in the summary of the turn.
  EXPECT_EQ(Join(f.Sent(4)),
            Join({Wrapped("HISTORY\n\n---\n\n**Turn Context (split turn):**\n\nTURN")}));
  EXPECT_EQ(Join(f.compaction_starts), std::string("overflow\n"));
  EXPECT_EQ(Count(f.events, "retry"), size_t{0});
  EXPECT_EQ(f.Get().n_calls(), 2);  // the second request for gamma was not a step
  // The failed request was recorded and is never sent again.
  const base::DictValue& failed = f.Get().messages()[4].GetDict();
  EXPECT_TRUE(*failed.FindDict("extra")->FindBool("partial"));
  EXPECT_EQ(*Record(f)->FindDict("extra")->FindInt("first_kept"), 5);
  EXPECT_EQ(*Record(f)->FindDict("extra")->FindString("reason"), std::string("overflow"));
}

MINISWE_TEST(Compaction_TheOneRecoveryIsGivenAgainAfterAWholeReply) {
  Fixture f;
  f.Tight(1);
  const Reply overflow = {.status = 400, .error = "maximum context length is 1000 tokens"};
  f.model.script = {Text("beta"), overflow, Text("HISTORY"), Text("TURN"), Text("ok"),
                    Text("delta2"), overflow, Text("H2"), Text("T2"), Text("fine")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  f.Prompt("sigma");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  EXPECT_EQ(Records(f), size_t{2});
  EXPECT_EQ(f.History().back(), std::string("assistant:fine"));
}

MINISWE_TEST(Compaction_AnOverflowAfterTheRecoveryIsAModelError) {
  Fixture f;
  f.Tight(1);
  const Reply overflow = {.status = 400, .error = "maximum context length is 1000 tokens"};
  f.model.script = {Text("beta"), overflow, Text("HISTORY"), Text("TURN"), overflow, Text("no")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kModelError);
  EXPECT_TRUE(f.result->error.starts_with(
      "Context overflow recovery failed after one compact-and-retry attempt. Try reducing "
      "context or switching to a larger-context model.\n"));
  EXPECT_TRUE(Has(f.result->error, "maximum context length is 1000 tokens"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{5});
  EXPECT_EQ(Records(f), size_t{1});

  // Without compaction it is the plain error.
  Fixture g;
  g.Tight(1);
  g.config.compaction.enabled = false;
  g.model.script = {overflow, Text("no")};
  g.Prompt("alpha");
  ASSERT_TRUE(g.Finish());
  EXPECT_TRUE(g.Status() == RunResult::Status::kModelError);
  EXPECT_TRUE(g.result->error.starts_with("http: HTTP 400"));
  EXPECT_EQ(g.model.server.requests().size(), size_t{1});

  // Nothing to compact: the plain error too.
  Fixture h;
  h.config.compaction = {true, 1000, 100, 20000};
  h.model.script = {overflow, Text("no")};
  h.Prompt("alpha");
  ASSERT_TRUE(h.Finish());
  EXPECT_TRUE(h.Status() == RunResult::Status::kModelError);
  EXPECT_TRUE(h.result->error.starts_with("http: HTTP 400"));
}

MINISWE_TEST(Compaction_AnOverflowInsideAStreamIsNotRetried) {
  Fixture f;
  f.Tight(1);
  f.model.script = {Text("beta"),
                    {.text = "par", .stream_error = "This model's maximum context length is 1000 tokens"},
                    Text("HISTORY"), Text("TURN"), Text("ok")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  EXPECT_EQ(f.model.server.requests().size(), size_t{5});
  EXPECT_EQ(Count(f.events, "retry"), size_t{0});
  // What arrived of the reply is recorded as failed.
  const base::DictValue& partial = f.Get().messages()[4].GetDict();
  EXPECT_EQ(*partial.FindString("content"), std::string("par"));
  EXPECT_TRUE(*partial.FindDict("extra")->FindBool("partial"));

  // Other errors of that kind are still retried.
  Fixture g;
  g.model.script = {{.stream_error = "overloaded"}, Text("ok")};
  g.Prompt("alpha");
  ASSERT_TRUE(g.Finish());
  EXPECT_EQ(Count(g.events, "retry"), size_t{1});
}

MINISWE_TEST(Compaction_ACutShortReplyIsCompactedOnceAndAskedAgain) {
  Fixture f;
  f.Tight(1);
  Reply cut = Text("cut");
  cut.finish = "length";
  cut.completion_tokens = 5;
  f.model.script = {Text("beta"), cut, Text("HISTORY"), Text("TURN"), Text("ok")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  ASSERT_TRUE(f.model.server.requests().size() == 5);
  EXPECT_EQ(Join(f.Sent(4)),
            Join({Wrapped("HISTORY\n\n---\n\n**Turn Context (split turn):**\n\nTURN")}));
  const base::DictValue& partial = f.Get().messages()[4].GetDict();
  EXPECT_EQ(*partial.FindString("content"), std::string("cut"));
  EXPECT_TRUE(*partial.FindDict("extra")->FindBool("partial"));
  EXPECT_TRUE(partial.FindDict("extra")->FindDict("response") != nullptr);
  EXPECT_EQ(Join(f.compaction_starts), std::string("overflow\n"));

  // Cut short again: it stays a reply.
  Reply cut_again = cut;
  cut_again.text = "cut again";
  f.model.script = {cut_again, Text("H2"), Text("T2"), cut_again};
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  EXPECT_EQ(f.History().back(), std::string("assistant:cut again"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{9});
  EXPECT_EQ(Records(f), size_t{2});

  // Used up the output limit: not the context's fault.
  Fixture g;
  g.Tight(1);
  Reply long_reply = cut;
  long_reply.completion_tokens = 20000;
  g.model.script = {Text("beta"), long_reply, Text("no")};
  g.Prompt("alpha");
  ASSERT_TRUE(g.Finish());
  g.Prompt("gamma");
  ASSERT_TRUE(g.Finish());
  EXPECT_EQ(g.model.server.requests().size(), size_t{2});
  EXPECT_EQ(g.Get().n_calls(), 2);
  EXPECT_EQ(g.History().back(), std::string("assistant:cut"));

  // Too short a history to compact: the reply stays.
  Fixture h;
  h.config.compaction = {true, 1000, 100, 20000};
  h.model.script = {cut_again, Text("no")};
  h.Prompt("alpha");
  ASSERT_TRUE(h.Finish());
  EXPECT_TRUE(h.Status() == RunResult::Status::kStopped);
  EXPECT_EQ(h.History().back(), std::string("assistant:cut again"));
  EXPECT_EQ(h.model.server.requests().size(), size_t{1});
}

MINISWE_TEST(Compaction_ReachedCostLimitSendsNoSummaryRequest) {
  Fixture f;
  f.Tight();
  f.config.cost_limit = 1.0;
  f.model.script = {Used(Text("beta"), 950, 1.5), Text("never")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kLimitsExceeded);
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  EXPECT_EQ(Records(f), size_t{0});

  // The summary is paid for and counts, though the limit then ends the run.
  Fixture g;
  g.Tight();
  g.config.cost_limit = 0.5;
  g.model.script = {Text("beta"), Used(Text("delta"), 950, 0.1), Used(Text("SUMMARY"), 10, 0.6),
                    Text("never")};
  g.Prompt("alpha");
  ASSERT_TRUE(g.Finish());
  g.Prompt("gamma");
  ASSERT_TRUE(g.Finish());
  g.Prompt("omega");
  ASSERT_TRUE(g.Finish());
  EXPECT_TRUE(g.Status() == RunResult::Status::kLimitsExceeded);
  EXPECT_EQ(g.model.server.requests().size(), size_t{3});
  EXPECT_TRUE(std::abs(g.Get().cost() - 0.7) < 1e-9);
  EXPECT_EQ(g.History().back(), std::string("user:omega"));
  EXPECT_EQ(Records(g), size_t{1});
}

MINISWE_TEST(Compaction_AFailedSummaryChangesNothingAndTheRunGoesOn) {
  struct Case {
    Reply summary;
    std::string error;
  };
  const Case cases[] = {
      {{.status = 400, .error = "bad request"}, "Summarization failed: http: HTTP 400: bad request"},
      {{.text = "half", .finish = "length", .cost = 0.25},
       "Summarization failed: generation hit the token cap and the summary is incomplete"},
      {Calls({Wait("x")}), "Summarization attempted to call a tool"},
      {Text(""), "Summarization failed: the model sent no summary"},
      {Text("  \n"), "Summarization failed: the model sent no summary"},
  };
  for (const Case& c : cases) {
    Fixture f;
    f.Tight();
    TalkUntilFull(f);
    f.model.script = {c.summary, Text("epsilon")};
    f.Prompt("omega");
    ASSERT_TRUE(f.Finish());
    EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
    ASSERT_TRUE(f.model.server.requests().size() == 4);
    ASSERT_TRUE(f.compaction_ends.size() == 1);
    EXPECT_TRUE(f.compaction_ends[0].is_error);
    EXPECT_FALSE(f.compaction_ends[0].aborted);
    EXPECT_EQ(f.compaction_ends[0].text, c.error);
    // The history is as it was, and the message of the user is still sent.
    EXPECT_EQ(Records(f), size_t{0});
    EXPECT_EQ(Join(f.Sent(3)), Join({"user:alpha", "assistant:beta", "user:gamma",
                                     "assistant:delta", "user:omega"}));
    EXPECT_TRUE(f.waiting.started.empty());
    EXPECT_EQ(f.Get().n_calls(), 3);
    if (c.summary.cost) EXPECT_EQ(f.Get().cost(), 0.25);  // paid for, though not used
  }
}

MINISWE_TEST(Compaction_ASummaryRequestIsRetriedLikeOthers) {
  Fixture f;
  f.Tight();
  TalkUntilFull(f);
  f.model.script = {{.status = 500}, {.status = 429}, Text("SUMMARY"), Text("epsilon")};
  f.events.clear();
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  EXPECT_EQ(f.model.server.requests().size(), size_t{6});
  EXPECT_EQ(Records(f), size_t{1});
  size_t start = 0, retry = 0, end = 0;
  ASSERT_TRUE(IndexOf(f.events, "compaction_start", 0, &start));
  ASSERT_TRUE(IndexOf(f.events, "retry", start, &retry));
  ASSERT_TRUE(IndexOf(f.events, "compaction_end", retry, &end));
  EXPECT_EQ(Count(f.events, "retry"), size_t{2});
  // Each request has its own count: three failures in a row would end a request's retries.
  Fixture g;
  g.Tight();
  TalkUntilFull(g);
  g.model.script = {{.status = 500}, {.status = 500}, {.status = 500}, {.status = 500},
                    Text("epsilon")};
  g.Prompt("omega");
  ASSERT_TRUE(g.Finish());
  EXPECT_EQ(g.model.server.requests().size(), size_t{7});
  ASSERT_TRUE(g.compaction_ends.size() == 1);
  EXPECT_TRUE(g.compaction_ends[0].is_error);
  EXPECT_TRUE(Has(g.compaction_ends[0].text, "HTTP 500"));
  EXPECT_EQ(Records(g), size_t{0});
  EXPECT_TRUE(g.Status() == RunResult::Status::kStopped);

  // A summary request that is too large itself would only fail again.
  Fixture h;
  h.Tight();
  TalkUntilFull(h);
  h.model.script = {{.stream_error = "maximum context length is 1000 tokens"}, Text("epsilon")};
  h.Prompt("omega");
  ASSERT_TRUE(h.Finish());
  EXPECT_EQ(h.model.server.requests().size(), size_t{4});
  EXPECT_EQ(Records(h), size_t{0});
}

MINISWE_TEST(Compaction_AbortDuringTheSummaryChangesNothing) {
  Fixture f;
  f.Tight();
  TalkUntilFull(f);
  f.model.script = {{.text = "part", .hang = true}, Text("never")};
  f.Prompt("omega");
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  f.Get().Abort();
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
  EXPECT_EQ(Records(f), size_t{0});
  ASSERT_TRUE(f.compaction_ends.size() == 1);
  EXPECT_TRUE(f.compaction_ends[0].is_error);
  EXPECT_TRUE(f.compaction_ends[0].aborted);
  EXPECT_EQ(f.compaction_ends[0].text, std::string("Operation aborted"));
  // The message that came with the run was added, as when any run is aborted.
  EXPECT_EQ(f.History().back(), std::string("user:omega"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{3});
  EXPECT_FALSE(f.Get().running());
  // The next run starts afresh, and compacts.
  f.model.script = {Text("SUMMARY"), Text("epsilon")};
  f.Prompt("sigma");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Records(f), size_t{1});
}

MINISWE_TEST(Compaction_AbortWhileWaitingToRetryTheSummary) {
  Fixture f;
  f.Tight();
  f.config.retry_base_delay = base::Seconds(30);
  f.config.max_retry_delay = base::Seconds(30);
  TalkUntilFull(f);
  f.model.script = {{.status = 500}, Text("never")};
  f.Prompt("omega");
  ASSERT_TRUE(RunUntil([&] { return Count(f.events, "retry") == 1; }));
  f.Get().Abort();
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
  EXPECT_EQ(f.model.server.requests().size(), size_t{3});
  EXPECT_EQ(Records(f), size_t{0});
  ASSERT_TRUE(f.compaction_ends.size() == 1);
  EXPECT_TRUE(f.compaction_ends[0].aborted);
  EXPECT_EQ(Count(f.events, "turn_end"), size_t{3});  // the run did end its turn once
  Settle();
  EXPECT_EQ(f.model.server.requests().size(), size_t{3});
}

MINISWE_TEST(Compaction_AbortFromEvents) {
  for (const Event::Type at : {Event::Type::kCompactionStart, Event::Type::kRetry,
                               Event::Type::kCompactionEnd}) {
    Fixture f;
    f.Tight();
    TalkUntilFull(f);
    f.model.script = {{.status = 500}, Text("SUMMARY"), Text("never")};
    f.on_event = [&f, at](const Event& event) {
      if (event.type == at) f.Get().Abort();
    };
    f.Prompt("omega");
    ASSERT_TRUE(f.Finish());
    EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
    ASSERT_TRUE(f.compaction_ends.size() == 1);
    EXPECT_EQ(f.compaction_ends[0].aborted, at != Event::Type::kCompactionEnd);
    // The first request of the summary fails with 500 and so asks for a retry.
    const size_t requests = at == Event::Type::kCompactionStart ? 2
                            : at == Event::Type::kRetry         ? 3
                                                                : 4;
    EXPECT_EQ(f.model.server.requests().size(), requests);
    // The end of a compaction that worked is too late to be taken back.
    EXPECT_EQ(Records(f), at == Event::Type::kCompactionEnd ? size_t{1} : size_t{0});
    Settle();
  }
}

MINISWE_TEST(Compaction_QueuedMessagesAreDelivered) {
  Fixture f;
  f.Tight();
  TalkUntilFull(f);
  f.on_event = [&f](const Event& event) {
    if (event.type != Event::Type::kCompactionStart) return;
    f.Get().Steer("steer");
    f.Get().FollowUp("later");
  };
  f.model.script = {Text("SUMMARY"), Text("epsilon"), Text("zeta")};
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kStopped);
  ASSERT_TRUE(f.model.server.requests().size() == 5);
  EXPECT_EQ(Join(f.Sent(3)), Join({Wrapped("SUMMARY"), "user:gamma", "assistant:delta",
                                   "user:omega", "user:steer"}));
  EXPECT_EQ(Join(f.Sent(4)), Join({Wrapped("SUMMARY"), "user:gamma", "assistant:delta",
                                   "user:omega", "user:steer", "assistant:epsilon",
                                   "user:later"}));
}

MINISWE_TEST(Compaction_ManualWithAFocus) {
  Fixture f;
  f.Tight();
  f.config.compaction.enabled = false;  // /compact works anyway
  f.config.cost_limit = 0.01;           // and whatever the limits (the cost is over it)
  f.model.script = {Used(Text("beta"), 10, 0.005), Used(Text("delta"), 10, 0.005),
                    Used(Text("SUMMARY"), 10, 0.5), Text("epsilon")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  f.events.clear();
  bool done = false;
  f.Get().Compact("the parser", base::BindOnce([](bool* done) { *done = true; }, &done));
  EXPECT_TRUE(f.Get().running());
  EXPECT_FALSE(done);  // never from the call
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_FALSE(f.Get().running());
  EXPECT_EQ(Join(f.events), std::string("compaction_start\ncompaction_end\n"));  // no run
  EXPECT_EQ(Join(f.compaction_starts), std::string("manual\n"));
  ASSERT_TRUE(f.compaction_ends.size() == 1);
  EXPECT_FALSE(f.compaction_ends[0].is_error);
  EXPECT_TRUE(f.compaction_ends[0].tokens_before > 0);
  EXPECT_TRUE(Has(f.Sent(2)[0], "\n\nAdditional focus: the parser"));
  EXPECT_EQ(*Record(f)->FindDict("extra")->FindString("reason"), std::string("manual"));
  EXPECT_EQ(f.Get().n_calls(), 2);
  EXPECT_TRUE(f.Get().cost() > 0.5);

  // The next message is sent after the summary (if the cost limit lets it).
  f.Get().SetLimits(0, 0);
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.Sent(3)), Join({Wrapped("SUMMARY"), "user:gamma", "assistant:delta",
                                   "user:omega"}));
}

MINISWE_TEST(Compaction_ManualFindsNothingToCompact) {
  Fixture f;
  bool done = false;
  f.Get().Compact("", base::BindOnce([](bool* done) { *done = true; }, &done));
  EXPECT_FALSE(done);
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_EQ(Join(f.events), std::string("compaction_end\n"));  // no start
  ASSERT_TRUE(f.compaction_ends.size() == 1);
  EXPECT_TRUE(f.compaction_ends[0].is_error);
  EXPECT_FALSE(f.compaction_ends[0].aborted);
  EXPECT_EQ(f.compaction_ends[0].text, std::string("Nothing to compact"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{0});
  EXPECT_FALSE(f.Get().running());

  // A short conversation.
  f.model.script = {Text("beta")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  done = false;
  f.Get().Compact("", base::BindOnce([](bool* done) { *done = true; }, &done));
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_EQ(f.compaction_ends.size(), size_t{2});
  EXPECT_EQ(f.compaction_ends[1].text, std::string("Nothing to compact"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
}

MINISWE_TEST(Compaction_ManualAbortAndDestruction) {
  Fixture f;
  f.Tight();
  TalkUntilFull(f);
  f.model.script = {{.text = "part", .hang = true}};
  bool done = false;
  f.Get().Compact("", base::BindOnce([](bool* done) { *done = true; }, &done));
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  f.Get().Abort();
  ASSERT_TRUE(RunUntil([&] { return done; }));
  ASSERT_TRUE(f.compaction_ends.size() == 1);
  EXPECT_TRUE(f.compaction_ends[0].aborted);
  EXPECT_EQ(Records(f), size_t{0});
  EXPECT_FALSE(f.Get().running());

  // Destroyed meanwhile: |done| runs once, from the destructor.
  f.model.script = {{.text = "part", .hang = true}};
  int calls = 0;
  f.Get().Compact("", base::BindOnce([](int* calls) { ++*calls; }, &calls));
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 4; }));
  f.agent.reset();
  EXPECT_EQ(calls, 1);
  Settle();
  EXPECT_EQ(calls, 1);
}

MINISWE_TEST(Compaction_DestructionDuringASummaryOfARun) {
  Fixture f;
  f.Tight();
  TalkUntilFull(f);
  f.model.script = {{.text = "part", .hang = true}};
  f.Prompt("omega");
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  f.agent.reset();
  EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
  Settle();

  // And while it waits to try again.
  Fixture g;
  g.Tight();
  g.config.retry_base_delay = base::Seconds(30);
  TalkUntilFull(g);
  g.model.script = {{.status = 500}};
  g.Prompt("omega");
  ASSERT_TRUE(RunUntil([&] { return Count(g.events, "retry") == 1; }));
  g.agent.reset();
  EXPECT_TRUE(g.Status() == RunResult::Status::kAborted);
  Settle();
}

MINISWE_TEST(Compaction_TrajectoryHoldsEverything) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  Fixture f;
  f.Tight();
  f.config.output_path = dir.GetPath().Append("run.json");
  f.model.script = {Text("beta"), Used(Text("delta"), 950), Text("SUMMARY"), Text("epsilon"),
                    Text("SUMMARY TWO")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  f.Prompt("omega");
  ASSERT_TRUE(f.Finish());
  // A manual compaction saves too, and keeps how the last run ended.
  f.Get().Compact("", base::DoNothing());
  ASSERT_TRUE(RunUntil([&] { return !f.Get().running(); }));
  std::string json;
  ASSERT_TRUE(base::ReadFileToString(f.config.output_path, &json));
  const auto trajectory = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  ASSERT_TRUE(trajectory.has_value());
  EXPECT_EQ(*trajectory->FindStringByDottedPath("info.exit_status"), std::string("Stopped"));
  const base::DictValue* agent_config = trajectory->FindDictByDottedPath("info.config.agent");
  ASSERT_TRUE(agent_config != nullptr);
  const base::DictValue* compaction = agent_config->FindDict("compaction");
  ASSERT_TRUE(compaction != nullptr);
  EXPECT_EQ(*compaction->FindBool("enabled"), true);
  EXPECT_EQ(*compaction->FindDouble("context_window"), 1000.0);
  EXPECT_EQ(*compaction->FindDouble("reserve"), 100.0);
  EXPECT_EQ(*compaction->FindDouble("keep_recent"), 2.0);
  const base::ListValue* messages = trajectory->FindList("messages");
  ASSERT_TRUE(messages != nullptr);
  EXPECT_EQ(messages->size(), f.Get().messages().size());
  size_t records = 0;
  for (const base::Value& m : *messages) {
    if (*m.GetDict().FindString("role") != "compaction") continue;
    ++records;
    const base::DictValue* extra = m.GetDict().FindDict("extra");
    EXPECT_TRUE(extra->FindInt("first_kept").has_value());
    EXPECT_TRUE(extra->FindDouble("tokens_before").has_value());
    EXPECT_TRUE(*extra->FindDouble("tokens_after") > 0);
    EXPECT_TRUE(extra->FindString("reason") != nullptr);
    EXPECT_TRUE(extra->FindList("read_files") != nullptr);
    EXPECT_TRUE(extra->FindDouble("timestamp").has_value());
  }
  EXPECT_EQ(records, size_t{2});
  // What was summarized is still there.
  EXPECT_EQ(*(*messages)[1].GetDict().FindString("content"), std::string("alpha"));
}

// ---- Entries and SetHistory ----

namespace {

/// The history without the system message, as the entry callback should have seen it.
base::ListValue WithoutSystem(const base::ListValue& messages) {
  base::ListValue out;
  for (size_t i = 1; i < messages.size(); ++i) out.Append(messages[i].Clone());
  return out;
}

base::ListValue EntriesOf(Fixture& f) {
  base::ListValue out;
  for (const base::DictValue& entry : f.entries) out.Append(entry.Clone());
  return out;
}

/// The messages of request |i|, exactly as they were sent.
base::ListValue SentMessages(Fixture& f, size_t i) {
  return f.Body(i).FindList("messages")->Clone();
}

}  // namespace

MINISWE_TEST(Agent_EntriesAreTheHistoryWithoutTheSystemMessage) {
  Fixture f;
  f.Tight();
  f.model.script = {Calls({Wait("a"), Wait("b")}), Used(Text("beta"), 950), Text("SUMMARY"),
                    Text("epsilon")};
  f.Prompt("alpha");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.running.size() == 2; }));
  f.waiting.Finish("b", "B");
  f.waiting.Finish("a", "A");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");  // compacts first: the context is full
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Records(f), size_t{1});
  // Every message and the record, in order, once, and the record as it ended up (with
  // its tokens_after).
  EXPECT_TRUE(EntriesOf(f) == WithoutSystem(f.Get().messages()));
}

MINISWE_TEST(Agent_ARepliesEntryComesBeforeItsCallsAreApproved) {
  Fixture f;
  f.approve_all = false;
  std::vector<size_t> seen;  // entries there were when each call was asked about
  f.approve = base::BindRepeating(
      [](Fixture* f, std::vector<size_t>* seen, const Tool&, const base::DictValue&,
         base::OnceCallback<void(Approval)> reply) {
        seen->push_back(f->entries.size());
        std::move(reply).Run({true, ""});
      },
      &f, &seen);
  f.model.script = {Calls({Wait("a"), Wait("b")}), Text("done")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.running.size() == 2; }));
  ASSERT_TRUE(seen.size() == 2);
  EXPECT_EQ(seen[0], size_t{2});  // the user message and the reply
  EXPECT_EQ(seen[1], size_t{2});
  EXPECT_EQ(*f.entries[1].FindString("role"), std::string("assistant"));
  EXPECT_TRUE(f.entries[1].FindList("tool_calls") != nullptr);
  // And before the event that tells the calls started.
  size_t first_tool_start = 0;
  ASSERT_TRUE(IndexOf(f.events, "tool_start", 0, &first_tool_start));
  EXPECT_TRUE(f.entry_events[1] <= first_tool_start);  // it is the next event
  f.waiting.Finish("a", "A");
  f.waiting.Finish("b", "B");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(EntriesOf(f) == WithoutSystem(f.Get().messages()));
}

MINISWE_TEST(Agent_FailedAndAbortedMessagesAreEntriesToo) {
  Fixture f;
  // A reply cut short by an error, kept as a partial one; then a reply that is aborted
  // while its call runs, so that the call gets its result from the abort.
  f.config.max_retries = 0;
  f.model.script = {{.status = 400}, Calls({Wait("a")}), Text("unreached")};
  f.Prompt("one");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kModelError);
  f.Prompt("two");
  ASSERT_TRUE(RunUntil([&] { return f.waiting.running.size() == 1; }));
  f.Get().Abort();
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Status() == RunResult::Status::kAborted);
  EXPECT_TRUE(EntriesOf(f) == WithoutSystem(f.Get().messages()));
  const base::DictValue& last = f.entries.back();
  EXPECT_EQ(*last.FindString("role"), std::string("tool"));
  EXPECT_EQ(*last.FindString("content"), std::string("Operation aborted"));
  bool partial = false;
  for (const base::DictValue& entry : f.entries)
    partial |= entry.FindDict("extra") && entry.FindDict("extra")->FindBool("partial") == true;
  EXPECT_TRUE(partial);
}

MINISWE_TEST(Agent_SetHistoryContinuesAnEarlierConversation) {
  // With and without a compaction in it, a second agent sends what the first would have.
  for (const bool compacted : {false, true}) {
    Fixture first;
    first.Tight();
    if (compacted) {
      TalkUntilFull(first);
      first.model.script = {Text("SUMMARY"), Text("epsilon")};
      first.Prompt("omega");
    } else {
      first.model.script = {Text("beta"), Text("delta")};
      first.Prompt("alpha");
      ASSERT_TRUE(first.Finish());
      first.Prompt("gamma");
    }
    ASSERT_TRUE(first.Finish());
    EXPECT_EQ(Records(first), static_cast<size_t>(compacted));
    base::ListValue history = first.Get().messages().Clone();
    first.model.script = {Text("eta")};
    first.Prompt("zeta");
    ASSERT_TRUE(first.Finish());

    Fixture second;
    second.Tight();
    second.Get().SetHistory(std::move(history));
    EXPECT_TRUE(second.entries.empty());  // what was there is not news
    second.model.script = {Text("eta")};
    second.Prompt("zeta");
    ASSERT_TRUE(second.Finish());
    const size_t last = first.model.server.requests().size() - 1;
    EXPECT_TRUE(SentMessages(first, last) == SentMessages(second, 0));
    EXPECT_EQ(second.entries.size(), size_t{2});  // zeta and eta only
  }
}

MINISWE_TEST(Agent_SetHistoryReplacesThePromptAndDropsWhatWaits) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  Fixture f;
  f.config.output_path = dir.GetPath().Append("run.json");
  f.model.script = {Text("beta"), Text("delta")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Get().Steer("queued");
  f.Get().FollowUp("also queued");
  const int calls = f.Get().n_calls();
  f.entries.clear();
  f.Get().SetHistory({});
  EXPECT_EQ(f.Get().messages().size(), size_t{0});
  EXPECT_TRUE(f.entries.empty());
  f.Prompt("new");
  ASSERT_TRUE(f.Finish());
  // Only the new message; the totals go on.
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:new\n"));
  EXPECT_EQ(*f.Body(1).FindList("messages")->front().GetDict().FindString("content"),
            std::string("system"));
  EXPECT_EQ(f.Get().n_calls(), calls + 1);
  EXPECT_EQ(f.entries.size(), size_t{2});
  // The trajectory holds the new conversation, not the old one.
  std::string json;
  ASSERT_TRUE(base::ReadFileToString(f.config.output_path, &json));
  const auto trajectory = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
  ASSERT_TRUE(trajectory.has_value());
  const base::ListValue* messages = trajectory->FindList("messages");
  ASSERT_TRUE(messages != nullptr && messages->size() == 3);
  EXPECT_EQ(*(*messages)[1].GetDict().FindString("content"), std::string("new"));

  // A history from elsewhere gets this agent's prompt.
  base::ListValue other;
  other.Append(base::DictValue().Set("role", "system").Set("content", ""));
  other.Append(base::DictValue().Set("role", "user").Set("content", "old question"));
  f.Get().SetHistory(std::move(other));
  EXPECT_EQ(*f.Get().messages()[0].GetDict().FindString("content"), std::string("system"));
}

MINISWE_TEST(Agent_QueuesAreReadableAndTakenInOrder) {
  Fixture f;
  f.model.script = {Text("beta")};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(f.Get().steering().empty());
  EXPECT_TRUE(f.Get().follow_up().empty());
  EXPECT_TRUE(f.Get().TakeQueued().empty());
  f.Get().FollowUp("f1");
  f.Get().Steer("s1");
  f.Get().FollowUp("f2");
  f.Get().Steer("s2");
  EXPECT_EQ(f.Get().steering().size(), size_t{2});
  EXPECT_EQ(f.Get().follow_up().size(), size_t{2});
  EXPECT_EQ(f.Get().steering().front(), std::string("s1"));
  EXPECT_EQ(f.Get().follow_up().back(), std::string("f2"));
  // Steering first, each queue in its own order; both are empty afterwards.
  const std::vector<std::string> taken = f.Get().TakeQueued();
  EXPECT_EQ(Join(taken), std::string("s1\ns2\nf1\nf2\n"));
  EXPECT_TRUE(f.Get().steering().empty());
  EXPECT_TRUE(f.Get().follow_up().empty());
  EXPECT_TRUE(f.Get().TakeQueued().empty());
}

MINISWE_TEST(Agent_TakenMessagesAreNotSent) {
  Fixture f;
  f.model.script = {Calls({Wait("a")}), Text("one")};
  f.Prompt("go");
  ASSERT_TRUE(RunUntil([&] { return !f.waiting.running.empty(); }));
  f.Get().Steer("take me back");
  f.Get().FollowUp("and me");
  EXPECT_EQ(f.Get().TakeQueued().size(), size_t{2});
  f.waiting.Finish("a", "A");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.History()), std::string("user:go\nassistant:\ntool:A\nassistant:one\n"));
}

MINISWE_TEST(Agent_TokenTotalsAndContextEstimateAreReadable) {
  Fixture f;
  EXPECT_EQ(f.Get().prompt_tokens(), int64_t{0});
  EXPECT_EQ(f.Get().completion_tokens(), int64_t{0});
  const int64_t empty = f.Get().ContextTokens();
  Reply first = Text("beta");
  first.prompt_tokens = 120;
  first.completion_tokens = 7;
  Reply second = Text("delta");
  second.prompt_tokens = 200;
  second.completion_tokens = 5;
  f.model.script = {first, second};
  f.Prompt("alpha");
  ASSERT_TRUE(f.Finish());
  f.Prompt("gamma");
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(f.Get().prompt_tokens(), int64_t{320});
  EXPECT_EQ(f.Get().completion_tokens(), int64_t{12});
  // What the last reply reported, prompt and completion, as the compaction counts it.
  EXPECT_EQ(f.Get().ContextTokens(), int64_t{205});
  EXPECT_TRUE(empty < 205);
}
