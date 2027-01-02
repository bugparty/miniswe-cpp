// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The conversation of the pi port end to end: a scripted model and a scripted user, the
/// real tools on real files. Only the scripted commands run.

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <sys/stat.h>

#include <utility>
#include <vector>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/run_loop.h"
#include "base/synchronization/waitable_event.h"
#include "base/threading/thread_restrictions.h"
#include "base/strings/string_split.h"
#include "base/task/single_thread_task_runner.h"
#include "miniswe/environment/local/local_environment.h"
#include "miniswe/harness/common/user_io.h"
#include "miniswe/harness/pi/commands.h"
#include "miniswe/harness/pi/session.h"
#include "miniswe/harness/pi/session_view.h"
#include "miniswe/harness/pi/session_store.h"
#include "miniswe/harness/pi/skills.h"
#include "tests/integration/mock_model.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

namespace miniswe::testing {
/// Lines of text in a failure message.
inline std::string Print(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& line : lines) out += "\n  " + line;
  return out;
}
}  // namespace miniswe::testing

using namespace miniswe;
using namespace miniswe::pi;
using miniswe::testing::Bash;
using miniswe::testing::Calls;
using miniswe::testing::MockModel;
using miniswe::testing::MockServer;
using miniswe::testing::Poke;
using miniswe::testing::RunUntil;
using miniswe::testing::Settle;
using miniswe::testing::Text;

namespace {

bool Has(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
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
    harness::UserIO io;
    io.ask = base::BindRepeating(
        [](Fixture* f, const std::string& prompt, harness::UserIO::Answer answer) {
          f->prompts.push_back(prompt);
          f->screen_at_ask.push_back(f->screen.size());
          f->asked_as.push_back(WaitingName(f->session->waiting()));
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
        [](std::string* screen, const harness::Display& display) {
          *screen += display.title + display.text;
        },
        &screen);
    openai::ChatCompletionRequest request;
    request.model = model_name;
    options.sessions = sessions;
    session = std::make_unique<Session>(client.get(), env.get(), std::move(request), command,
                                        config, options, std::vector<ContextFile>(),
                                        "/nonexistent-home", io, skills);
    if (store) session->SetStore(std::move(store));
    session->SetChangeCallback(base::BindRepeating(&Fixture::OnChange, base::Unretained(this)));
    return *session;
  }

  static const char* WaitingName(Session::Waiting waiting) {
    switch (waiting) {
      case Session::Waiting::kNothing: return "nothing";
      case Session::Waiting::kMessage: return "message";
      case Session::Waiting::kApproval: return "approval";
      case Session::Waiting::kLimit: return "limit";
    }
    return "?";
  }

  /// The change callback: records what the getters say, and runs the hooks. A hook is
  /// posted, not run here: the session must not be called from its callback.
  void OnChange() {
    const Session& s = *session;
    changes.push_back(std::string("w=") + WaitingName(s.waiting()) +
                      " busy=" + (s.busy() ? "1" : "0") + " compacting=" +
                      (s.compacting() ? "1" : "0") + " q=" +
                      std::to_string(s.agent().steering().size()) + "/" +
                      std::to_string(s.agent().follow_up().size()));
    if (s.agent().running()) {
      was_running = true;
    } else if (std::exchange(was_running, false)) {
      ++ends;
    }
    for (Hook& hook : hooks) {
      if (hook.fired || !hook.when()) continue;
      hook.fired = true;
      base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
          FROM_HERE, base::BindOnce([](std::function<void()> then) { then(); }, hook.then));
    }
    Poke();
  }
  /// Runs |then| as a task as soon as a change leaves |when| true.
  void After(std::function<bool()> when, std::function<void()> then) {
    hooks.push_back({std::move(when), std::move(then)});
  }
  /// The agent has stopped for the |n|th time and Session::OnRunDone() has not run yet.
  std::function<bool()> RunEnded(int n) {
    return [this, n] { return ends == n; };
  }
  std::string Changes() {
    std::string out;
    for (const std::string& change : changes) out += change + "\n";
    return out;
  }

  void Start(const std::string& task = "do it") {
    Get().Run(task, base::BindOnce(
                        [](Fixture* f, RunResult r) {
                          ++f->done_calls;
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

  /// The roles and contents that the model was sent in request |i|, one per line.
  std::vector<std::string> Sent(size_t i) {
    std::vector<std::string> out;
    if (i >= model.server.requests().size()) return {"NO REQUEST"};
    const auto body = base::JSONReader::ReadDict(model.server.requests()[i].body,
                                                 base::JSON_PARSE_RFC);
    for (const base::Value& m : *body->FindList("messages")) {
      const std::string* role = m.GetDict().FindString("role");
      const std::string* content = m.GetDict().FindString("content");
      if (*role != "system") out.push_back(*role + ":" + (content ? *content : ""));
    }
    return out;
  }
  /// A new session of |cwd| below |sessions|, to be saved.
  void Save() {
    sessions = dir.GetPath().Append("sessions");
    store = SessionStore::Create(sessions, cwd);
  }

  /// Answers GET requests with |body| and counts them in model.gets; chat requests go to the
  /// script.
  void ServeProps(const std::string& body, int status = 200) { model.ServeProps(body, status); }
  /// The body of the |i|th chat request, the others being left out.
  base::DictValue Chat(size_t i) {
    for (const MockServer::Request& request : model.server.requests()) {
      if (request.method != "POST") continue;
      if (i-- == 0) return *base::JSONReader::ReadDict(request.body, base::JSON_PARSE_RFC);
    }
    return base::DictValue();
  }
  size_t ChatRequests() {
    return static_cast<size_t>(std::ranges::count(model.server.requests(), "POST",
                                                  &MockServer::Request::method));
  }

  base::ScopedTempDir dir;
  base::FilePath cwd;
  std::string model_name = "mock";
  base::FilePath sessions;  ///< the root, for /new; empty: nothing is saved
  std::unique_ptr<SessionStore> store;
  MockModel model;
  std::unique_ptr<openai::ChatCompletionClient> client;
  std::unique_ptr<environment::LocalEnvironment> env;
  environment::CommandRequest command;
  AgentConfig config;
  SessionOptions options;
  std::deque<std::string> answers;  ///< end of input when exhausted
  std::vector<std::string> prompts;
  std::vector<size_t> screen_at_ask;  ///< what was on the screen as each question was asked
  std::vector<std::string> asked_as;  ///< waiting() while each question was asked
  std::string screen;
  bool hold = false;
  harness::UserIO::Answer held;
  struct Hook {
    std::function<bool()> when;
    std::function<void()> then;
    bool fired = false;
  };
  std::vector<Hook> hooks;
  std::vector<std::string> changes;
  bool was_running = false;
  int ends = 0;
  std::vector<Skill> skills;
  std::unique_ptr<Session> session;
  std::optional<RunResult> result;
  int done_calls = 0;
};

/// A window that is full at 900 tokens, and 2 tokens kept.
const CompactionSettings kTight = {true, 1000, 100, 2};

size_t CountOf(const std::string& text, const std::string& part) {
  size_t n = 0;
  for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++n;
  return n;
}

miniswe::testing::Reply Used(miniswe::testing::Reply reply, int64_t context) {
  reply.prompt_tokens = context;
  reply.completion_tokens = 0;
  return reply;
}

bool IsApproval(const std::string& prompt) { return prompt.starts_with("Run it?"); }

}  // namespace

MINISWE_TEST(Session_SkillPromptAndExpansion) {
  Fixture f;
  Skill skill;
  skill.name = "pdf-tools";
  skill.description = "Work with PDF files";
  skill.file_path = f.cwd.Append("pdf-tools/SKILL.md");
  skill.base_dir = f.cwd.Append("pdf-tools");
  skill.body = "Extract the text first.";
  f.skills.push_back(skill);
  f.model.script = {Text("ok")};
  ASSERT_TRUE(f.Run("/skill:pdf-tools do-this"));
  const base::DictValue chat = f.Chat(0);
  const base::ListValue* messages = chat.FindList("messages");
  ASSERT_TRUE(messages != nullptr && !messages->empty());
  const std::string* system = (*messages)[0].GetDict().FindString("content");
  ASSERT_TRUE(system != nullptr);
  EXPECT_TRUE(Has(*system, "<available_skills>"));
  EXPECT_TRUE(Has(*system, "<name>pdf-tools</name>"));
  EXPECT_TRUE(Has(*system, skill.file_path.value()));
  EXPECT_FALSE(Has(*system, "Extract the text first."));
  EXPECT_TRUE(Has(f.LastSent(0), "<skill name=\"pdf-tools\""));
  EXPECT_TRUE(Has(f.LastSent(0), "Extract the text first."));
  EXPECT_TRUE(Has(f.LastSent(0), "do-this"));

  Fixture unknown;
  unknown.model.script = {Text("ok")};
  ASSERT_TRUE(unknown.Run("/skill:missing please"));
  EXPECT_EQ(unknown.LastSent(0), std::string("/skill:missing please"));
}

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

MINISWE_TEST(Session_StreamedLinesAreShownAsSent) {
  Fixture f;
  f.model.script = {
      {.text = "one\n", .finish = "stop", .more_text = {"two\n", "\n", "three", " four\n"}}};
  ASSERT_TRUE(f.Run());
  EXPECT_EQ(f.screen, std::string("\none\ntwo\n\nthree four\n"));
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
  EXPECT_TRUE(Has(f.screen, "path: real.txt\nnew file\n+ data\n"));
  EXPECT_FALSE(f.Exists("real.txt"));
}

MINISWE_TEST(Session_AWriteOverAFileSaysSoBeforeTheQuestion) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.cwd.Append("old.txt"), "one\ntwo\n"));
  f.model.script = {Calls({{"write", R"({"path":"old.txt","content":"new"})"}}), Text("done")};
  f.answers = {"no"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "path: old.txt\noverwrites an existing file (2 lines)\n+ new\n"));
  EXPECT_FALSE(Has(f.screen, "new file"));
  std::string content;
  ASSERT_TRUE(base::ReadFileToString(f.cwd.Append("old.txt"), &content));
  EXPECT_EQ(content, std::string("one\ntwo\n"));  // it was rejected
}

MINISWE_TEST(Session_AWriteOverABigFileSaysSoWithoutCountingLines) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.cwd.Append("big.txt"), std::string(kMaxOverwriteBytes + 1, 'x')));
  f.model.script = {Calls({{"write", R"({"path":"big.txt","content":"new"})"}}), Text("done")};
  f.answers = {"no"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "overwrites an existing file\n"));
  EXPECT_FALSE(Has(f.screen, "lines)"));
}

MINISWE_TEST(Session_AWriteOverABinaryFileSaysSo) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.cwd.Append("bin"), std::string("a\0b", 3)));
  f.model.script = {Calls({{"write", R"({"path":"bin","content":"new"})"}}), Text("done")};
  f.answers = {"no"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "overwrites an existing file\n"));
}

// A path that the model chose is never opened unless it is a regular file: a FIFO without a
// writer would block, and a device or a descriptor of the program would be read from.
MINISWE_TEST(Session_AWriteOverAFifoIsAskedAboutWithoutOpeningIt) {
  Fixture f;
  ASSERT_TRUE(mkfifo(f.cwd.Append("pipe").value().c_str(), 0600) == 0);
  f.model.script = {Calls({{"write", R"({"path":"pipe","content":"new"})"}}), Text("done")};
  f.answers = {"no"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "path: pipe\noverwrites an existing file\n+ new\n"));
}

MINISWE_TEST(Session_AWriteToADirectorySaysSo) {
  Fixture f;
  ASSERT_TRUE(base::CreateDirectory(f.cwd.Append("sub")));
  f.model.script = {Calls({{"write", R"({"path":"sub","content":"new"})"}}), Text("done")};
  f.answers = {"no"};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "path: sub\nis a directory (the write will fail)\n"));
}

MINISWE_TEST(Session_AnEditHasNoNoteAboutTheFile) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.cwd.Append("a.txt"), "old\n"));
  f.model.script = {Calls({{"edit", R"({"path":"a.txt","oldText":"old","newText":"new"})"}}),
                    Text("done")};
  f.answers = {"no"};
  ASSERT_TRUE(f.Run());
  EXPECT_FALSE(Has(f.screen, "overwrites"));
  EXPECT_FALSE(Has(f.screen, "new file"));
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

MINISWE_TEST(Session_WindowsLineEndsAreHiddenInOutputButNotInACommand) {
  Fixture f;
  f.model.script = {Calls({Bash("printf 'one\\r\\n\\033[31mtwo\\033[0m\\r\\n' #\r")}), Text("done")};
  f.answers = {""};
  ASSERT_TRUE(f.Run());
  EXPECT_TRUE(Has(f.screen, "\none\ntwo\n"));
  EXPECT_TRUE(Has(f.screen, "#\\u000d"));  // the command, as it is approved
  EXPECT_TRUE(Has(f.LastSent(1), "one\r\n"));  // the model gets it as it is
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

MINISWE_TEST(Session_CompactSummarizesWithAFocus) {
  Fixture f;
  f.config.compaction = kTight;
  f.options.follow_up = true;
  f.model.script = {Text("beta"), Text("delta"), Text("SUMMARY"), Text("epsilon")};
  f.answers = {"gamma", "/compact  the parser ", "omega", ""};
  ASSERT_TRUE(f.Run("alpha"));
  EXPECT_TRUE(f.result->status == RunResult::Status::kStopped);
  EXPECT_TRUE(Has(f.LastSent(2), "\n\nAdditional focus: the parser"));
  EXPECT_TRUE(Has(f.screen, "Compacting the conversation...\nCompacted: about "));
  EXPECT_TRUE(Has(f.screen, " tokens.\n"));
  EXPECT_EQ(f.prompts.size(), size_t{4});  // back at the prompt afterwards
  EXPECT_EQ(f.LastSent(3), std::string("omega"));
  EXPECT_EQ(*f.Get().agent().messages().back().GetDict().FindString("content"),
            std::string("epsilon"));
  EXPECT_FALSE(Has(f.screen, "Interrupted"));
  EXPECT_EQ(f.done_calls, 1);
}

MINISWE_TEST(Session_CompactWithoutAFocusAndOtherWordsAreMessages) {
  Fixture f;
  f.config.compaction = kTight;
  f.options.follow_up = true;
  f.model.script = {Text("beta"), Text("delta"), Text("SUMMARY"), Text("epsilon")};
  f.answers = {"gamma", "/compact", "/compacting", ""};
  ASSERT_TRUE(f.Run("alpha"));
  EXPECT_FALSE(Has(f.LastSent(2), "Additional focus"));
  EXPECT_EQ(f.LastSent(3), std::string("/compacting"));  // an ordinary message
  EXPECT_EQ(CountOf(f.screen, "Compacting the conversation..."), size_t{1});
}

MINISWE_TEST(Session_CompactWithNothingToCompact) {
  Fixture f;
  f.options.follow_up = true;
  f.model.script = {Text("beta")};
  f.answers = {"/compact", ""};
  ASSERT_TRUE(f.Run("alpha"));
  EXPECT_TRUE(Has(f.screen, "Nothing to compact.\n"));
  EXPECT_FALSE(Has(f.screen, "Compacting the conversation"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  EXPECT_EQ(f.prompts.size(), size_t{2});
}

MINISWE_TEST(Session_CompactFailureIsShownAndTheProviderTextIsCleaned) {
  Fixture f;
  f.config.compaction = kTight;
  f.options.follow_up = true;
  f.model.script = {Text("beta"), Text("delta"),
                    {.status = 400, .error = "no \x1b[31mred\x1b[0m"}, Text("epsilon")};
  f.answers = {"gamma", "/compact", "again", ""};
  ASSERT_TRUE(f.Run("alpha"));
  EXPECT_TRUE(Has(f.screen, "Compaction failed: Summarization failed: http: HTTP 400: no "));
  EXPECT_FALSE(Has(f.screen, "\x1b"));
  EXPECT_EQ(f.LastSent(3), std::string("again"));  // the conversation goes on
  EXPECT_EQ(f.prompts.size(), size_t{4});
}

MINISWE_TEST(Session_CompactIsNotACommandAtTheApprovalPrompt) {
  Fixture f;
  f.config.compaction = kTight;
  f.model.script = {Calls({Bash("touch no")}), Text("done")};
  f.answers = {"/compact"};
  ASSERT_TRUE(f.Run());
  EXPECT_FALSE(f.Exists("no"));
  EXPECT_EQ(f.LastSent(1),
            std::string("The user rejected this call with the following message: /compact"));
  EXPECT_FALSE(Has(f.screen, "Compacting"));
}

MINISWE_TEST(Session_InterruptDuringACompactReturnsToThePrompt) {
  Fixture f;
  f.config.compaction = kTight;
  f.options.follow_up = true;
  f.model.script = {Text("beta"), Text("delta"), {.text = "part", .hang = true}, Text("epsilon")};
  f.answers = {"gamma", "/compact", "again", ""};
  f.Start("alpha");
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  f.Get().Interrupt();
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(CountOf(f.screen, "Interrupted."), size_t{1});
  EXPECT_FALSE(Has(f.screen, "Compaction failed"));
  EXPECT_EQ(f.LastSent(3), std::string("again"));
  EXPECT_EQ(f.prompts.size(), size_t{4});
  EXPECT_EQ(f.done_calls, 1);
}

MINISWE_TEST(Session_CancelDuringACompactEndsTheSessionOnce) {
  Fixture f;
  f.config.compaction = kTight;
  f.options.follow_up = true;
  f.model.script = {Text("beta"), Text("delta"), {.text = "part", .hang = true}};
  f.answers = {"gamma", "/compact", ""};
  f.Start("alpha");
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  f.Get().Cancel();
  ASSERT_TRUE(f.Finish());
  Settle();
  EXPECT_TRUE(f.result->status == RunResult::Status::kAborted);
  EXPECT_EQ(f.done_calls, 1);
  EXPECT_EQ(f.prompts.size(), size_t{2});  // no prompt afterwards
}

MINISWE_TEST(Session_InterruptDuringACompactionOfARunSaysInterruptedOnce) {
  Fixture f;
  f.config.compaction = kTight;
  f.options.follow_up = true;
  f.model.script = {Text("beta"), Used(Text("delta"), 950), {.text = "part", .hang = true},
                    Text("epsilon")};
  f.answers = {"gamma", "omega", ""};
  f.Start("alpha");
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  f.Get().Interrupt();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 3; }));
  EXPECT_EQ(CountOf(f.screen, "Interrupted."), size_t{1});
  EXPECT_FALSE(Has(f.screen, "Compaction failed"));
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_AnAutomaticCompactionAfterAnOverflowIsShown) {
  Fixture f;
  f.config.compaction = {true, 1000, 100, 1};
  f.model.script = {Text("beta"),
                    {.status = 400, .error = "maximum context length is 1000 tokens"},
                    Text("HISTORY"), Text("TURN"), Text("ok")};
  f.options.follow_up = true;
  f.answers = {"gamma", ""};
  ASSERT_TRUE(f.Run("alpha"));
  EXPECT_TRUE(f.result->status == RunResult::Status::kStopped);
  EXPECT_TRUE(Has(f.screen, "Compacting the conversation...\nCompacted: about "));
  EXPECT_FALSE(Has(f.screen, "Model error"));
  EXPECT_TRUE(Has(f.screen, "ok"));
}

// ---- Saved conversations ----

namespace {

using Lines = std::vector<std::string>;

/// The session files below |root|, oldest first.
std::vector<base::FilePath> Files(const base::FilePath& root) {
  std::vector<base::FilePath> found;
  base::FileEnumerator files(root, true, base::FileEnumerator::FILES);
  for (base::FilePath path = files.Next(); !path.empty(); path = files.Next())
    found.push_back(path);
  std::sort(found.begin(), found.end());
  return found;
}

/// The content of the messages of a file, one per line, as "role:content".
Lines Said(const base::FilePath& path) {
  Lines out;
  std::string text;
  CHECK(base::ReadFileToString(path, &text));
  bool header = true;
  for (const std::string& line : base::SplitString(text, "\n", base::KEEP_WHITESPACE,
                                                   base::SPLIT_WANT_NONEMPTY)) {
    if (std::exchange(header, false)) continue;
    const auto entry = base::JSONReader::ReadDict(line, base::JSON_PARSE_RFC);
    const base::DictValue* message = entry->FindDict("message");
    const std::string* content = message->FindString("content");
    out.push_back(*message->FindString("role") + ":" + (content ? *content : ""));
  }
  return out;
}

}  // namespace

MINISWE_TEST(Session_ASavedConversationGoesOnInAnotherSession) {
  Fixture first;
  first.Save();
  first.model.script = {Text("hi there")};
  ASSERT_TRUE(first.Run("hello"));
  EXPECT_FALSE(Has(first.screen, "Resumed"));
  const std::string id = first.Get().store()->id();
  first.session.reset();  // its file is let go
  const auto path = FindSession(first.sessions, id);
  ASSERT_TRUE(path.has_value());

  // With a task, it is the next message, after what was said.
  Fixture second;
  second.sessions = first.sessions;
  auto store = SessionStore::Open(*path);
  ASSERT_TRUE(store.has_value());
  second.store = std::move(*store);
  second.model.script = {Text("welcome back")};
  ASSERT_TRUE(second.Run("and now"));
  EXPECT_EQ(second.Sent(0), (Lines{"user:hello", "assistant:hi there", "user:and now"}));
  EXPECT_TRUE(Has(second.screen, "Resumed " + id.substr(0, 8) + " (2 messages) in " +
                                     second.cwd.value() + "\n"));
  EXPECT_TRUE(Has(second.screen, "You: hello\n"));
  EXPECT_TRUE(Has(second.screen, "hi there"));
  second.session.reset();
  EXPECT_EQ(Said(*path), (Lines{"user:hello", "assistant:hi there", "user:and now",
                                "assistant:welcome back"}));

  // Without one, the > prompt is next, and nothing is sent until something is typed.
  Fixture third;
  third.sessions = first.sessions;
  third.options.follow_up = true;
  auto again = SessionStore::Open(*path);
  ASSERT_TRUE(again.has_value());
  third.store = std::move(*again);
  third.answers = {"one more", ""};
  third.model.script = {Text("fine")};
  ASSERT_TRUE(third.Run(""));
  EXPECT_EQ(third.prompts.front(), std::string("\n> "));
  EXPECT_EQ(third.Sent(0).back(), std::string("user:one more"));
  EXPECT_EQ(third.model.server.requests().size(), size_t{1});
  EXPECT_TRUE(Has(third.screen, "(4 messages)"));
  EXPECT_TRUE(Has(third.screen, "You: and now\n"));
  EXPECT_TRUE(Has(third.screen, "welcome back"));
}

MINISWE_TEST(Session_TheLastExchangeIsSanitizedAndShortened) {
  Fixture first;
  first.Save();
  first.store->Append(base::DictValue().Set("role", "user").Set("content", "first"));
  first.store->Append(base::DictValue().Set("role", "assistant").Set("content", "old answer"));
  first.store->Append(
      base::DictValue().Set("role", "user").Set("content", "clear\x1b[2J screen\nsecond line"));
  std::string answer;
  for (int i = 1; i <= 40; ++i) answer += "line " + std::to_string(i) + "\n";
  answer += "bell\a";
  first.store->Append(base::DictValue().Set("role", "assistant").Set("content", answer));
  first.store->Append(base::DictValue().Set("role", "user").Set("content", "last"));
  first.store->Append(base::DictValue()
                          .Set("role", "assistant")
                          .Set("content", "failed")
                          .Set("extra", base::DictValue().Set("partial", true)));
  const std::string id = first.store->id();
  first.store.reset();
  Fixture f;
  f.sessions = first.sessions;
  auto store = SessionStore::Open(*FindSession(f.sessions, id));
  ASSERT_TRUE(store.has_value());
  f.store = std::move(*store);
  f.model.script = {Text("ok")};
  ASSERT_TRUE(f.Run("go"));
  // The last user message, and no answer to it: a failed reply is not one.
  EXPECT_TRUE(Has(f.screen, "You: last\n"));
  EXPECT_FALSE(Has(f.screen, "failed"));
  EXPECT_FALSE(Has(f.screen, "line 40"));

  Fixture g;
  g.sessions = first.sessions;
  g.store = SessionStore::Create(g.sessions, g.cwd);
  g.store->Append(base::DictValue().Set("role", "user").Set("content", "clear\x1b[2J\nsecond"));
  g.store->Append(base::DictValue().Set("role", "assistant").Set("content", answer));
  const std::string gid = g.store->id();
  g.store.reset();
  Fixture h;
  h.sessions = first.sessions;
  h.store = std::move(*SessionStore::Open(*FindSession(h.sessions, gid)));
  h.model.script = {Text("ok")};
  ASSERT_TRUE(h.Run("go"));
  EXPECT_FALSE(Has(h.screen, "\x1b"));
  EXPECT_FALSE(Has(h.screen, "\a"));
  EXPECT_TRUE(Has(h.screen, "You: clear\\u001b[2J\nsecond\n"));
  EXPECT_TRUE(Has(h.screen, "line 1\n"));
  EXPECT_TRUE(Has(h.screen, "lines not shown)"));  // shortened like a tool's output
  EXPECT_TRUE(Has(h.screen, "bell\\u0007"));
  EXPECT_FALSE(Has(h.screen, "line 20\n"));
}

MINISWE_TEST(Session_NewStartsAnotherFileAndLeavesTheFirstAlone) {
  Fixture f;
  f.Save();
  f.options.follow_up = true;
  f.config.output_path = f.dir.GetPath().Append("run.json");
  f.model.script = {Text("a1"), Text("a2")};
  f.answers = {"/new", "two", ""};
  ASSERT_TRUE(f.Run("one"));
  // The trajectory holds the new conversation.
  std::string trajectory;
  ASSERT_TRUE(base::ReadFileToString(f.config.output_path, &trajectory));
  const auto saved = base::JSONReader::ReadDict(trajectory, base::JSON_PARSE_RFC);
  ASSERT_TRUE(saved.has_value() && saved->FindList("messages")->size() == 3);
  EXPECT_EQ(*(*saved->FindList("messages"))[1].GetDict().FindString("content"),
            std::string("two"));
  const std::string second_id = f.Get().store()->id();
  EXPECT_EQ(f.Sent(1), (Lines{"user:two"}));  // nothing of the first
  EXPECT_TRUE(Has(f.screen, "new conversation"));
  f.session.reset();
  const auto files = Files(f.sessions);
  ASSERT_TRUE(files.size() == 2);
  std::vector<Lines> said = {Said(files[0]), Said(files[1])};
  std::sort(said.begin(), said.end());
  EXPECT_EQ(said[0], (Lines{"user:one", "assistant:a1"}));
  EXPECT_EQ(said[1], (Lines{"user:two", "assistant:a2"}));
  EXPECT_TRUE(FindSession(f.sessions, second_id).has_value());
}

MINISWE_TEST(Session_NewWithoutARootStartsAfreshAndSavesNothing) {
  // A session that was opened, but no root to start another: /new does not go on writing.
  Fixture f;
  f.Save();
  f.sessions = base::FilePath();
  f.options.follow_up = true;
  f.model.script = {Text("a1"), Text("a2")};
  f.answers = {"/new", "two", ""};
  ASSERT_TRUE(f.Run("one"));
  EXPECT_EQ(f.Sent(1), (Lines{"user:two"}));
  EXPECT_TRUE(f.Get().store() == nullptr);
  const auto files = Files(f.dir.GetPath().Append("sessions"));
  ASSERT_TRUE(files.size() == 1);
  EXPECT_EQ(Said(files[0]), (Lines{"user:one", "assistant:a1"}));

  // And without any store at all.
  Fixture g;
  g.options.follow_up = true;
  g.model.script = {Text("a1"), Text("a2")};
  g.answers = {"/new", "two", ""};
  ASSERT_TRUE(g.Run("one"));
  EXPECT_EQ(g.Sent(1), (Lines{"user:two"}));
  EXPECT_TRUE(g.Get().store() == nullptr);
  EXPECT_EQ(g.Get().agent().messages().size(), size_t{3});  // the system message and two
}

MINISWE_TEST(Session_NewIsNotACommandAtTheApprovalPrompt) {
  Fixture f;
  f.Save();
  f.options.follow_up = true;
  f.model.script = {Calls({Bash("true")}), Text("a1"), Text("a2")};
  f.answers = {"/new", "two", ""};  // the first is a comment on the call
  ASSERT_TRUE(f.Run("one"));
  EXPECT_FALSE(Has(f.screen, "new conversation"));
  EXPECT_EQ(Said(Files(f.sessions)[0]).size(), size_t{6});
  EXPECT_EQ(f.Sent(1).back(), std::string("tool:The user rejected this call with the "
                                          "following message: /new"));
}

MINISWE_TEST(Session_AFailedWriteIsToldOnceAndTheConversationGoesOn) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.dir.GetPath().Append("file"), "x"));
  f.sessions = f.dir.GetPath().Append("file").Append("sessions");  // cannot be made
  f.store = SessionStore::Create(f.sessions, f.cwd);
  f.options.follow_up = true;
  f.model.script = {Text("a1"), Text("a2")};
  f.answers = {"two", ""};
  ASSERT_TRUE(f.Run("one"));
  EXPECT_EQ(f.Sent(1).back(), std::string("user:two"));
  EXPECT_TRUE(Has(f.screen, "Could not write"));
  EXPECT_EQ(CountOf(f.screen, "Could not write"), size_t{1});
  EXPECT_TRUE(Has(f.screen, "a2"));
  EXPECT_FALSE(f.Get().store()->saved());
}

MINISWE_TEST(Session_NewAfterAFailureHasAStoreOfItsOwn) {
  Fixture f;
  ASSERT_TRUE(base::WriteFile(f.dir.GetPath().Append("file"), "x"));
  f.sessions = f.dir.GetPath().Append("file").Append("sessions");
  f.store = SessionStore::Create(f.sessions, f.cwd);
  f.options.follow_up = true;
  f.model.script = {Text("a1"), Text("a2")};
  f.answers = {"/new", "two", ""};
  ASSERT_TRUE(f.Run("one"));
  // The new conversation has its own store, which fails on its own, and is told again.
  EXPECT_EQ(CountOf(f.screen, "Could not write"), size_t{2});
  EXPECT_TRUE(Files(f.dir.GetPath()).size() == 1);  // only the plain file
}

// ---- live input: typing while the agent works ----

namespace {

/// A session as the terminal UI uses it.
void Live(Fixture& f) {
  f.options.live_input = true;
  f.options.follow_up = true;
  f.options.yolo = true;
}

/// Lines of Fixture::Sent(), each ended by a newline.
std::string Join(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& line : lines) out += line + "\n";
  return out;
}

bool IsWaiting(Fixture& f, Session::Waiting waiting) { return f.Get().waiting() == waiting; }

}  // namespace

MINISWE_TEST(Session_LiveMessagesAreShownWhenTheAgentTakesThem) {
  Fixture f;
  Live(f);
  f.model.script = {Text("beta")};
  f.answers = {};
  ASSERT_TRUE(f.Run("line one\nline two\n\nx\x1b[2Jy"));
  // An empty line, "> " before the first line, two spaces before the others; the text of
  // the user goes through SanitizeForTerminal() as well.
  EXPECT_TRUE(Has(f.screen, "\n> line one\n  line two\n  \n  x\\u001b[2Jy\n"));
  EXPECT_FALSE(Has(f.screen, "\x1b"));
}

MINISWE_TEST(Session_WithoutLiveInputNothingIsEchoed) {
  Fixture f;
  f.options.follow_up = true;
  f.model.script = {Text("beta"), Text("delta")};
  f.answers = {"again", ""};
  ASSERT_TRUE(f.Run("hello"));
  EXPECT_EQ(f.screen, std::string("\nbeta\n\ndelta\n"));
  EXPECT_EQ(f.prompts, (std::vector<std::string>{"\n> ", "\n> "}));
}

MINISWE_TEST(Session_SteeringComesAfterTheToolsAndFollowUpAtTheEnd) {
  Fixture f;
  Live(f);
  f.model.script = {Calls({Bash("touch started; sleep 0.3")}), Text("one"), Text("two")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  EXPECT_TRUE(f.Get().busy());
  EXPECT_TRUE(f.Get().Send("later", Session::Delivery::kFollowUp));
  EXPECT_TRUE(f.Get().Send("now", Session::Delivery::kSteer));
  EXPECT_EQ(f.Get().agent().steering().size(), size_t{1});
  EXPECT_EQ(f.Get().agent().follow_up().size(), size_t{1});
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_EQ(Join(f.Sent(2)),
            std::string("user:do it\nassistant:\ntool:(no output)\nuser:now\nassistant:one\nuser:later\n"));
  // Shown when taken, in the order of delivery.
  const size_t now = f.screen.find("> now\n");
  const size_t later = f.screen.find("> later\n");
  ASSERT_TRUE(now != std::string::npos && later != std::string::npos);
  EXPECT_TRUE(now < later);
  EXPECT_TRUE(f.Get().agent().steering().empty());
  EXPECT_TRUE(f.Get().agent().follow_up().empty());
  EXPECT_EQ(f.prompts.size(), size_t{1});  // asked for a message once, at the very end
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_SteeringDoesNotBreakTheLineThatIsArriving) {
  Fixture f;
  Live(f);
  f.model.script = {{.text = "par", .hang = true}, Text("two")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return Has(f.screen, "par"); }));
  EXPECT_TRUE(f.Get().Send("now", Session::Delivery::kSteer));
  const int connection = f.model.server.requests().back().connection;
  f.model.Chunk(connection, base::DictValue().Set("content", "tial"), "stop");
  f.model.server.SendChunk(connection, "data: [DONE]\n\n");
  f.model.server.EndChunks(connection);
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_TRUE(Has(f.screen, "\npartial\n\n> now\n\ntwo\n"));
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_TakenMessagesAreGivenBackInOrderAndNeverSent) {
  Fixture f;
  Live(f);
  f.model.script = {Calls({Bash("touch started; sleep 0.3")}), Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  f.Get().Send("f1", Session::Delivery::kFollowUp);
  f.Get().Send("s1", Session::Delivery::kSteer);
  f.Get().Send("f2", Session::Delivery::kFollowUp);
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"s1", "f1", "f2"}));
  EXPECT_TRUE(f.Get().TakeQueued().empty());
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_EQ(f.model.server.requests().size(), size_t{2});
  EXPECT_FALSE(Has(f.screen, "> s1"));
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_UnqueueTakesOneMessageBackAndKeepsTheOrderOfTheRest) {
  Fixture f;
  Live(f);
  f.model.script = {Calls({Bash("touch started; sleep 0.3")}), Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  f.Get().Send("f1", Session::Delivery::kFollowUp);
  f.Get().Send("s1", Session::Delivery::kSteer);
  f.Get().Send("f2", Session::Delivery::kFollowUp);
  f.Get().Send("s2", Session::Delivery::kSteer);
  f.Get().Send("f1", Session::Delivery::kFollowUp);
  EXPECT_TRUE(f.Get().Unqueue(Session::Delivery::kFollowUp, "f1"));  // the first one
  EXPECT_TRUE(f.Get().Unqueue(Session::Delivery::kSteer, "s1"));
  // Not in that queue, nor anywhere else.
  EXPECT_FALSE(f.Get().Unqueue(Session::Delivery::kSteer, "f2"));
  EXPECT_FALSE(f.Get().Unqueue(Session::Delivery::kFollowUp, "nope"));
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"s2", "f2", "f1"}));
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_UnqueueFindsAFollowUpThatSendMadeSteeringDuringACompact) {
  Fixture f;
  Live(f);
  f.config.compaction = kTight;
  f.options.yolo = false;
  f.model.script = {Text("beta"), Text("delta"), {.text = "part", .hang = true}, Text("epsilon")};
  f.answers = {"gamma", "/compact"};
  f.Start("alpha");
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  f.hold = true;
  ASSERT_TRUE(f.Get().compacting());
  f.Get().Send("a", Session::Delivery::kFollowUp);
  f.Get().Send("b", Session::Delivery::kFollowUp);
  EXPECT_EQ(f.Get().agent().steering().size(), size_t{2});
  EXPECT_TRUE(f.Get().Unqueue(Session::Delivery::kFollowUp, "a"));
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"b"}));
  f.Get().Stop();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 3; }));
  std::move(f.held).Run(std::nullopt);
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_SendJustBeforeTheRunIsDoneIsDeliveredAfterANormalEnd) {
  Fixture f;
  Live(f);
  f.model.script = {Text("one"), Text("two"), Text("three")};
  // The agent has stopped and OnRunDone() has not run: the message must not wait for a
  // prompt that never looks at it.
  f.After(f.RunEnded(1), [&] { f.Get().Send("late", Session::Delivery::kSteer); });
  f.After(f.RunEnded(2), [&] { f.Get().Send("later", Session::Delivery::kFollowUp); });
  ASSERT_TRUE(f.Run("go"));
  EXPECT_EQ(Join(f.Sent(2)),
            std::string("user:go\nassistant:one\nuser:late\nassistant:two\nuser:later\n"));
  EXPECT_EQ(f.prompts.size(), size_t{1});
  EXPECT_TRUE(Has(f.screen, "\n> late\n"));
  EXPECT_TRUE(f.Get().TakeQueued().empty());
}

MINISWE_TEST(Session_SendJustBeforeTheRunIsDoneStaysQueuedAfterAnError) {
  Fixture f;
  Live(f);
  f.config.max_retries = 0;
  f.model.script = {{.status = 400, .error = "broken"}};
  f.After(f.RunEnded(1), [&] { f.Get().Send("late", Session::Delivery::kSteer); });
  ASSERT_TRUE(f.Run("go"));
  EXPECT_EQ(f.prompts.size(), size_t{1});  // it asked: the UI takes the queue back
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"late"}));
}

MINISWE_TEST(Session_SendJustBeforeTheRunIsDoneStaysQueuedAfterALimit) {
  Fixture f;
  Live(f);
  f.options.follow_up = false;  // without a question about limits the session ends
  f.config.step_limit = 1;
  f.model.script = {Calls({Bash("true")})};
  f.After(f.RunEnded(1), [&] { f.Get().Send("late", Session::Delivery::kFollowUp); });
  ASSERT_TRUE(f.Run("go"));
  EXPECT_TRUE(f.result->status == RunResult::Status::kLimitsExceeded);
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"late"}));
}

MINISWE_TEST(Session_AfterNewLimitsTheQueueGoesOnWorking) {
  Fixture f;
  Live(f);
  f.options.prompt_for_new_limits = true;
  f.config.step_limit = 1;
  f.model.script = {Calls({Bash("touch started; sleep 0.3")}), Text("one")};
  f.answers = {"5", "0"};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  f.Get().Send("steer", Session::Delivery::kSteer);
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_EQ(f.prompts[0], std::string("New step limit: "));
  EXPECT_EQ(f.asked_as[0], std::string("limit"));
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 3; }));
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:do it\nassistant:\ntool:(no output)\nuser:steer\n"));
  EXPECT_EQ(f.prompts[2], std::string("\n> "));
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_EnterWhileAQuestionIsOpenSteersAndDoesNotAnswerIt) {
  Fixture f;
  Live(f);
  f.options.yolo = false;
  f.hold = true;
  f.model.script = {Calls({Bash("touch yes")}), Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kApproval));
  EXPECT_TRUE(f.Get().Send("a message", Session::Delivery::kSteer));
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kApproval));
  Settle();
  EXPECT_FALSE(f.Exists("yes"));
  EXPECT_EQ(f.prompts.size(), size_t{1});
  std::move(f.held).Run("");
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 2; }));
  EXPECT_TRUE(f.Exists("yes"));
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:do it\nassistant:\ntool:(no output)\nuser:a message\n"));
}

MINISWE_TEST(Session_SendSwitchesModesAtOnceAndShowsTheLiveHelp) {
  Fixture f;
  Live(f);
  f.options.yolo = false;
  f.model.script = {Calls({Bash("touch a")}), Text("done")};
  f.hold = true;
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_FALSE(f.Get().yolo());
  EXPECT_TRUE(f.Get().Send("/h", Session::Delivery::kSteer));
  EXPECT_TRUE(Has(f.screen, "Esc"));
  EXPECT_FALSE(Has(f.screen, "an empty line quits"));
  EXPECT_TRUE(f.Get().Send("/y", Session::Delivery::kFollowUp));
  EXPECT_TRUE(f.Get().yolo());
  EXPECT_TRUE(Has(f.screen, "Switched to yolo mode."));
  EXPECT_TRUE(f.Get().Send("/c", Session::Delivery::kSteer));
  EXPECT_FALSE(f.Get().yolo());
  EXPECT_TRUE(f.Get().agent().steering().empty());  // commands are not queued
  EXPECT_TRUE(f.Get().agent().follow_up().empty());
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kApproval));
}

MINISWE_TEST(Session_CompactAndNewAreRefusedWhileBusy) {
  Fixture f;
  Live(f);
  f.model.script = {Calls({Bash("touch started; sleep 0.3")}), Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  EXPECT_FALSE(f.Get().Send("/compact the parser", Session::Delivery::kSteer));
  EXPECT_FALSE(f.Get().Send("/new", Session::Delivery::kFollowUp));
  EXPECT_TRUE(Has(f.screen, "only when the agent is idle"));
  EXPECT_TRUE(f.Get().agent().steering().empty());
  EXPECT_TRUE(f.Get().agent().follow_up().empty());
  EXPECT_TRUE(f.Get().Send("/compacting", Session::Delivery::kSteer));  // an ordinary message
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(Join(f.Sent(1)), std::string("user:do it\nassistant:\ntool:(no output)\nuser:/compacting\n"));
}

MINISWE_TEST(Session_SendIsRefusedAtThePromptAndAfterTheEnd) {
  Fixture f;
  Live(f);
  f.hold = true;
  f.model.script = {Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kMessage));
  EXPECT_FALSE(f.Get().busy());
  EXPECT_FALSE(f.Get().Send("typed", Session::Delivery::kSteer));  // that is an answer
  EXPECT_TRUE(f.Get().agent().steering().empty());
  std::move(f.held).Run(std::nullopt);
  ASSERT_TRUE(f.Finish());
  EXPECT_FALSE(f.Get().busy());
  EXPECT_FALSE(f.Get().Send("typed", Session::Delivery::kSteer));
  EXPECT_TRUE(f.Get().agent().steering().empty());
}

MINISWE_TEST(Session_StopWhileRequestingReturnsToThePrompt) {
  Fixture f;
  Live(f);
  f.hold = true;
  f.model.script = {{.text = "part", .hang = true}, Text("two")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return Has(f.screen, "part"); }));
  f.Get().Send("queued", Session::Delivery::kSteer);
  f.Get().Stop();
  f.Get().Stop();  // twice
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_EQ(CountOf(f.screen, "Interrupted."), size_t{1});
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});  // the queued message was not sent
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"queued"}));
  std::move(f.held).Run("again");
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 2; }));
  EXPECT_EQ(f.LastSent(1), std::string("again"));
  std::move(f.held).Run(std::nullopt);
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(CountOf(f.screen, "Interrupted."), size_t{1});
  EXPECT_EQ(f.done_calls, 1);
}

MINISWE_TEST(Session_StopInAToolKeepsTheQueueForTheUi) {
  Fixture f;
  Live(f);
  f.model.script = {Calls({Bash("touch started; sleep 30")}), Text("two")};
  f.hold = true;
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  f.Get().Send("queued", Session::Delivery::kFollowUp);
  f.Get().Stop();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_TRUE(Has(f.screen, "Interrupted."));
  EXPECT_EQ(f.prompts[0], std::string("\n> "));
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"queued"}));
  std::move(f.held).Run(std::nullopt);
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_StopAtAnApprovalWithdrawsItAndTheCallDoesNotRun) {
  Fixture f;
  Live(f);
  f.options.yolo = false;
  f.hold = true;
  f.model.script = {Calls({Bash("touch no")}), Text("two")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kApproval));
  EXPECT_EQ(f.asked_as[0], std::string("approval"));
  harness::UserIO::Answer old = std::move(f.held);
  f.Get().Stop();
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kNothing));
  f.Get().Stop();  // twice
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 2; }));
  EXPECT_EQ(f.prompts[1], std::string("\n> "));
  EXPECT_EQ(f.asked_as[1], std::string("message"));
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kMessage));
  EXPECT_EQ(CountOf(f.screen, "Interrupted."), size_t{1});
  // The answer of the withdrawn question arrives late. It is not consent, and when it
  // reaches the open prompt it must not read as the empty line that quits.
  std::move(old).Run("");
  Settle();
  EXPECT_FALSE(f.Exists("no"));
  EXPECT_FALSE(f.result.has_value());
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kMessage));
  EXPECT_EQ(f.prompts.size(), size_t{2});
  // The next message works.
  std::move(f.held).Run("next");
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 3; }));
  EXPECT_EQ(f.LastSent(1), std::string("next"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{2});
  std::move(f.held).Run(std::nullopt);
  ASSERT_TRUE(f.Finish());
  EXPECT_FALSE(f.Exists("no"));
}

MINISWE_TEST(Session_StopWhileTheReadCheckIsStillRunning) {
  Fixture f;
  Live(f);
  f.options.yolo = false;
  ASSERT_TRUE(base::WriteFile(f.cwd.DirName().Append("out.txt"), "outside"));
  f.model.script = {Calls({Read("../out.txt")}), Text("two")};
  f.answers = {""};
  // Posted from the event that announces the call: it runs before the answer of the
  // check, which is only started afterwards.
  f.After([&] { return Has(f.screen, "[read]"); }, [&] { f.Get().Stop(); });
  f.Start();
  ASSERT_TRUE(f.Finish());
  Settle();
  EXPECT_EQ(f.prompts, (std::vector<std::string>{"\n> "}));  // no question about the read
  EXPECT_FALSE(Has(f.screen, "outside the working directory"));
  EXPECT_EQ(CountOf(f.screen, "Interrupted."), size_t{1});
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
}

MINISWE_TEST(Session_StopAtAQuestionAboutLimitsWithdrawsItAndAsksForAMessage) {
  Fixture f;
  Live(f);
  f.options.prompt_for_new_limits = true;
  f.config.step_limit = 1;
  f.hold = true;
  f.model.script = {Calls({Bash("true")}), Text("two")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  EXPECT_EQ(f.prompts[0], std::string("New step limit: "));
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kLimit));
  harness::UserIO::Answer old = std::move(f.held);
  f.Get().Stop();
  ASSERT_TRUE(f.prompts.size() == 2);
  EXPECT_EQ(f.prompts[1], std::string("\n> "));
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kMessage));
  std::move(old).Run("5");  // late: must not start a question about the cost
  Settle();
  EXPECT_EQ(f.prompts.size(), size_t{2});
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kMessage));
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  std::move(f.held).Run(std::nullopt);
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_StopAtThePromptAndAfterTheEndDoesNothing) {
  Fixture f;
  Live(f);
  f.hold = true;
  f.model.script = {Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  const std::string screen = f.screen;
  const size_t changes = f.changes.size();
  f.Get().Stop();
  EXPECT_TRUE(IsWaiting(f, Session::Waiting::kMessage));
  EXPECT_EQ(f.screen, screen);
  EXPECT_EQ(f.changes.size(), changes);
  std::move(f.held).Run("");  // still the question that was open
  ASSERT_TRUE(f.Finish());
  f.Get().Stop();
  Settle();
  EXPECT_EQ(f.done_calls, 1);
  EXPECT_EQ(f.prompts.size(), size_t{1});
}

MINISWE_TEST(Session_StopJustBeforeTheRunIsDoneDoesNotDeliverTheQueue) {
  Fixture f;
  Live(f);
  f.model.script = {Text("one"), Text("two")};
  f.answers = {""};
  f.After(f.RunEnded(1), [&] {
    f.Get().Send("late", Session::Delivery::kSteer);
    f.Get().Stop();
  });
  ASSERT_TRUE(f.Run("go"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  EXPECT_EQ(f.prompts.size(), size_t{1});
  EXPECT_FALSE(Has(f.screen, "Interrupted."));
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"late"}));
}

MINISWE_TEST(Session_StopDuringACompactBehavesAsInterruptDoes) {
  Fixture f;
  Live(f);
  f.config.compaction = kTight;
  f.options.yolo = false;
  f.model.script = {Text("beta"), Text("delta"), {.text = "part", .hang = true}, Text("epsilon")};
  f.answers = {"gamma", "/compact"};
  f.Start("alpha");
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  f.hold = true;  // the next question is the one after the stop
  EXPECT_TRUE(f.Get().compacting());
  EXPECT_TRUE(f.Get().busy());
  f.Get().Send("while it runs", Session::Delivery::kFollowUp);
  EXPECT_EQ(f.Get().agent().steering().size(), size_t{1});  // both kinds steer
  EXPECT_TRUE(f.Get().agent().follow_up().empty());
  f.Get().Stop();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 3; }));
  EXPECT_EQ(CountOf(f.screen, "Interrupted."), size_t{1});
  EXPECT_FALSE(Has(f.screen, "Compaction failed"));
  EXPECT_FALSE(f.Get().compacting());
  // Stopped: the message waits for the UI.
  EXPECT_EQ(f.model.server.requests().size(), size_t{3});
  EXPECT_EQ(f.Get().TakeQueued(), (std::vector<std::string>{"while it runs"}));
  std::move(f.held).Run("again");
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 4; }));
  EXPECT_EQ(f.LastSent(3), std::string("again"));
  std::move(f.held).Run(std::nullopt);
  ASSERT_TRUE(f.Finish());
  EXPECT_EQ(f.done_calls, 1);
}

MINISWE_TEST(Session_MessagesSentDuringACompactGoOutWhenItEnds) {
  Fixture f;
  Live(f);
  f.config.compaction = kTight;
  f.model.script = {Text("beta"), Text("delta"), Text("SUMMARY"), Text("epsilon")};
  f.answers = {"gamma", "/compact", ""};
  f.After([&] { return f.Get().compacting(); },
          [&] { EXPECT_TRUE(f.Get().Send("meanwhile", Session::Delivery::kFollowUp)); });
  ASSERT_TRUE(f.Run("alpha"));
  EXPECT_EQ(f.model.server.requests().size(), size_t{4});
  EXPECT_EQ(f.LastSent(3), std::string("meanwhile"));
  EXPECT_EQ(f.prompts.size(), size_t{3});  // no prompt between the compaction and the message
  EXPECT_FALSE(f.Get().compacting());
}

MINISWE_TEST(Session_AnAutomaticCompactionCountsAsCompacting) {
  Fixture f;
  Live(f);
  f.config.compaction = kTight;
  f.model.script = {Text("beta"), Used(Text("delta"), 950), {.text = "part", .hang = true},
                    Text("epsilon")};
  f.answers = {"gamma", "omega", ""};
  f.Start("alpha");
  ASSERT_TRUE(RunUntil([&] { return f.model.server.requests().size() == 3; }));
  EXPECT_TRUE(f.Get().compacting());
  f.Get().Stop();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 3; }));
  EXPECT_FALSE(f.Get().compacting());
  EXPECT_EQ(CountOf(f.screen, "Interrupted."), size_t{1});
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_TheChangeCallbackSeesConsistentStateAtEveryStep) {
  Fixture f;
  Live(f);
  f.options.yolo = false;
  f.hold = true;
  f.model.script = {Calls({Bash("touch yes")}), Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 1; }));
  // Already set when io.ask ran; the callback came after the question was handed out.
  EXPECT_EQ(f.asked_as[0], std::string("approval"));
  EXPECT_TRUE(Has(f.Changes(), "w=approval busy=1"));
  f.Get().Send("steer", Session::Delivery::kSteer);
  EXPECT_TRUE(Has(f.Changes(), "w=approval busy=1 compacting=0 q=1/0\n"));
  std::move(f.held).Run("");
  ASSERT_TRUE(RunUntil([&] { return f.prompts.size() == 2; }));
  EXPECT_EQ(f.asked_as[1], std::string("message"));
  // Answered: nothing is waited for until the next question; the queue was taken.
  EXPECT_TRUE(Has(f.Changes(), "w=nothing busy=1 compacting=0 q=1/0\n"));
  EXPECT_TRUE(Has(f.Changes(), "w=nothing busy=1 compacting=0 q=0/0\n"));
  EXPECT_TRUE(Has(f.Changes(), "w=message busy=0 compacting=0 q=0/0\n"));
  f.Get().TakeQueued();
  std::move(f.held).Run(std::nullopt);
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(Has(f.Changes(), "w=nothing busy=0"));
}

// ---- /resume, /session and /thinking ----

namespace {

/// What llama-server tells of a model that takes three levels.
constexpr char kProps[] =
    R"({"chat_template_caps":{"reasoning_effort_levels":["low","high","xhigh"]}})";

/// A saved conversation of |cwd| below |root|: a question and its answer. Returns its id.
std::string SaveOther(const base::FilePath& root,
                      const base::FilePath& cwd,
                      const std::string& question) {
  auto store = SessionStore::Create(root, cwd);
  store->Append(base::DictValue().Set("role", "user").Set("content", question));
  store->Append(
      base::DictValue().Set("role", "assistant").Set("content", "answer to " + question));
  return store->id();
}

base::FilePath FileOf(const base::FilePath& root, const std::string& id) {
  const auto path = FindSession(root, id);
  CHECK(path.has_value());
  return *path;
}

/// Whether another process can lock |path|; a lock of this process proves nothing, as it
/// is lost when any descriptor of the file is closed. The child makes only calls that are
/// safe after fork() in a program with threads.
bool CanLock(const base::FilePath& path) {
  const std::string file = path.value();
  const pid_t child = fork();
  if (child == 0) {
    const int fd = open(file.c_str(), O_RDWR);
    struct flock lock = {};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    _exit(fd >= 0 && fcntl(fd, F_SETLK, &lock) == 0 ? 0 : 3);
  }
  int status = 0;
  waitpid(child, &status, 0);
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/// Another process that holds the lock on a file for as long as this lives.
class LockHolder {
 public:
  explicit LockHolder(const base::FilePath& path) {
    const std::string file = path.value();
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_ = fork();
    if (pid_ == 0) {
      const int fd = open(file.c_str(), O_RDWR);
      struct flock lock = {};
      lock.l_type = F_WRLCK;
      lock.l_whence = SEEK_SET;
      const char result = fd >= 0 && fcntl(fd, F_SETLK, &lock) == 0 ? 'y' : 'n';
      const ssize_t ignored = write(ready[1], &result, 1);
      (void)ignored;
      pause();
      _exit(0);
    }
    char result = 0;
    holding_ = read(ready[0], &result, 1) == 1 && result == 'y';
    close(ready[0]);
    close(ready[1]);
  }
  ~LockHolder() {
    kill(pid_, SIGKILL);
    waitpid(pid_, nullptr, 0);
  }
  bool holding() const { return holding_; }

 private:
  pid_t pid_ = -1;
  bool holding_ = false;
};

/// With Fixture::hold: waits for the question that is open.
bool WaitAsk(Fixture& f) {
  return RunUntil([&] { return !f.held.is_null(); });
}
/// ...and answers it.
bool Say(Fixture& f, std::optional<std::string> line) {
  if (!WaitAsk(f)) return false;
  std::move(f.held).Run(std::move(line));
  return true;
}

/// What ListOthers() answered, and the screen at that time.
struct Listed {
  bool done = false;
  std::vector<SessionInfo> sessions;
  std::string screen;
  base::OnceCallback<void(std::vector<SessionInfo>)> Callback(const Fixture* f) {
    return base::BindOnce(
        [](Listed* self, const Fixture* f, std::vector<SessionInfo> found) {
          self->done = true;
          self->sessions = std::move(found);
          self->screen = f->screen;
          Poke();
        },
        base::Unretained(this), f);
  }
  /// The first 8 characters of each id, as one text.
  std::string Ids() const {
    std::string out;
    for (const SessionInfo& info : sessions) out += info.id.substr(0, 8) + " ";
    return out;
  }
};

/// What ThinkingLevels() answered, in order.
struct Levels {
  std::vector<std::vector<std::string>> answers;
  base::OnceCallback<void(std::vector<std::string>)> Callback() {
    return base::BindOnce(
        [](Levels* self, std::vector<std::string> levels) {
          self->answers.push_back(std::move(levels));
          Poke();
        },
        base::Unretained(this));
  }
};

std::string Since(const Fixture& f, size_t mark) { return f.screen.substr(mark); }

const std::string* EffortOf(const base::DictValue& body) {
  return body.FindString("reasoning_effort");
}

}  // namespace

MINISWE_TEST(Session_ResumeSwitchesAndGoesOn) {
  Fixture f;
  f.Save();
  f.options.follow_up = true;
  f.hold = true;
  f.model.script = {Text("a1"), Text("a2"), Text("a3"), Text("a4")};
  const std::string first = f.store->id();
  f.Start("one");
  ASSERT_TRUE(Say(f, "/new"));
  ASSERT_TRUE(Say(f, "two"));
  const std::string second = f.Get().store()->id();
  EXPECT_FALSE(second == first);

  // Back to the first, by the start of its id.
  ASSERT_TRUE(Say(f, "/resume " + first.substr(0, 8)));
  EXPECT_TRUE(f.Get().resuming());
  EXPECT_TRUE(f.Get().busy());
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_FALSE(f.Get().resuming());
  EXPECT_EQ(f.Get().store()->id(), first);
  EXPECT_TRUE(Has(f.screen, "Resumed " + first.substr(0, 8) + " (2 messages) in " +
                                f.cwd.value() + "\n"));
  EXPECT_TRUE(Has(f.screen, "You: one\n"));
  EXPECT_TRUE(Has(f.screen, "a1"));
  ASSERT_TRUE(Say(f, "three"));
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_EQ(f.Sent(2), (Lines{"user:one", "assistant:a1", "user:three"}));

  // And forward again, by the whole id.
  ASSERT_TRUE(Say(f, "/resume " + second));
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_EQ(f.Get().store()->id(), second);
  ASSERT_TRUE(Say(f, "four"));
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_EQ(f.Sent(3), (Lines{"user:two", "assistant:a2", "user:four"}));
  ASSERT_TRUE(Say(f, std::nullopt));
  ASSERT_TRUE(f.Finish());
  f.session.reset();
  EXPECT_EQ(Said(FileOf(f.sessions, first)),
            (Lines{"user:one", "assistant:a1", "user:three", "assistant:a3"}));
  EXPECT_EQ(Said(FileOf(f.sessions, second)),
            (Lines{"user:two", "assistant:a2", "user:four", "assistant:a4"}));
}

MINISWE_TEST(Session_ResumeFailures) {
  Fixture f;
  f.Save();
  f.options.follow_up = true;
  f.hold = true;
  f.model.script = {Text("a1"), Text("a2")};
  const std::string present = f.store->id();
  const base::FilePath elsewhere = f.dir.GetPath().Append("elsewhere");
  ASSERT_TRUE(base::CreateDirectory(elsewhere));
  const std::string damaged = SaveOther(f.sessions, f.cwd, "damaged");
  const std::string locked = SaveOther(f.sessions, f.cwd, "locked");
  const std::string foreign = SaveOther(f.sessions, elsewhere, "foreign");
  {
    const base::FilePath path = FileOf(f.sessions, damaged);
    std::string text;
    ASSERT_TRUE(base::ReadFileToString(path, &text));
    const size_t header = text.find('\n') + 1;
    ASSERT_TRUE(base::WriteFile(path, text.substr(0, header) + "not json\n" + text.substr(header)));
  }
  LockHolder holder(FileOf(f.sessions, locked));
  ASSERT_TRUE(holder.holding());

  f.Start("one");
  ASSERT_TRUE(WaitAsk(f));
  const base::FilePath file = f.Get().store()->path();
  ASSERT_TRUE(base::PathExists(file));
  EXPECT_FALSE(CanLock(file));
  struct Case {
    std::string id;
    std::string told;
  };
  for (const Case& c : std::vector<Case>{{damaged, "line 2: not valid JSON"},
                                         {locked, "cannot be locked"},
                                         {present, "present conversation"},
                                         {foreign, "--session=" + foreign},
                                         {"nosuchid", "nosuchid"}}) {
    const size_t before = f.screen.size();
    ASSERT_TRUE(Say(f, "/resume " + c.id));
    ASSERT_TRUE(WaitAsk(f));
    EXPECT_TRUE(Has(Since(f, before), c.told));
    EXPECT_FALSE(Has(Since(f, before), "Resumed"));
    EXPECT_FALSE(f.Get().resuming());
    EXPECT_EQ(f.Get().store()->id(), present);
    // Still held by this process: the file was not opened and closed to refuse it.
    EXPECT_FALSE(CanLock(file));
  }

  // The conversation goes on as if nothing had been asked.
  ASSERT_TRUE(Say(f, "go on"));
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_EQ(f.Sent(1), (Lines{"user:one", "assistant:a1", "user:go on"}));
  EXPECT_EQ(f.model.server.requests().size(), size_t{2});
  EXPECT_FALSE(CanLock(file));
  ASSERT_TRUE(Say(f, std::nullopt));
  ASSERT_TRUE(f.Finish());
  f.session.reset();
  EXPECT_EQ(Said(file), (Lines{"user:one", "assistant:a1", "user:go on", "assistant:a2"}));
  // Nothing of the others was written.
  EXPECT_EQ(Said(FileOf(f.sessions, foreign)), (Lines{"user:foreign", "assistant:answer to foreign"}));
  EXPECT_EQ(Said(FileOf(f.sessions, locked)), (Lines{"user:locked", "assistant:answer to locked"}));

  // Nothing is saved: there is nothing to look in.
  Fixture g;
  g.options.follow_up = true;
  g.hold = true;
  g.model.script = {Text("a1"), Text("a2")};
  g.Start("one");
  ASSERT_TRUE(Say(g, "/resume abc"));
  ASSERT_TRUE(WaitAsk(g));
  EXPECT_TRUE(Has(g.screen, "not saved"));
  ASSERT_TRUE(Say(g, "two"));
  ASSERT_TRUE(WaitAsk(g));
  EXPECT_EQ(g.Sent(1), (Lines{"user:one", "assistant:a1", "user:two"}));
  EXPECT_FALSE(g.Get().resuming());
  ASSERT_TRUE(Say(g, std::nullopt));
  ASSERT_TRUE(g.Finish());
}

MINISWE_TEST(Session_ListingKeepsTheLock) {
  Fixture f;
  f.Save();
  f.options.follow_up = true;
  f.hold = true;
  f.model.script = {Text("a1"), Text("a2")};
  const std::string older = SaveOther(f.sessions, f.cwd, "older");
  const std::string newer = SaveOther(f.sessions, f.cwd, "newer");
  const base::FilePath older_file = FileOf(f.sessions, older);
  ASSERT_TRUE(base::TouchFile(older_file, base::Time::Now(), base::Time::Now() - base::Hours(2)));
  f.Start("one");
  ASSERT_TRUE(WaitAsk(f));
  const base::FilePath file = f.Get().store()->path();
  ASSERT_TRUE(base::PathExists(file));
  const std::string present = f.Get().store()->id();
  ASSERT_TRUE(!CanLock(file));

  Listed listed;
  f.Get().ListOthers(listed.Callback(&f));
  EXPECT_FALSE(listed.done);  // not inside the call
  ASSERT_TRUE(RunUntil([&] { return listed.done; }));
  EXPECT_EQ(listed.Ids(), newer.substr(0, 8) + " " + older.substr(0, 8) + " ");
  EXPECT_FALSE(Has(listed.Ids(), present.substr(0, 8)));
  // The list read the others and closed them; it did not touch this one.
  EXPECT_FALSE(CanLock(file));
  EXPECT_TRUE(CanLock(FileOf(f.sessions, newer)));

  // A list that was asked for before an opening is answered before it is done, and one that
  // is asked for during it, empty, whatever there is.
  Listed before;
  f.Get().ListOthers(before.Callback(&f));
  ASSERT_TRUE(Say(f, "/resume " + older));
  ASSERT_TRUE(f.Get().resuming());
  Listed during;
  f.Get().ListOthers(during.Callback(&f));
  EXPECT_FALSE(during.done);
  ASSERT_TRUE(RunUntil([&] { return before.done && during.done; }));
  EXPECT_EQ(before.sessions.size(), size_t{2});
  EXPECT_FALSE(Has(before.screen, "Resumed"));
  EXPECT_TRUE(during.sessions.empty());
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_EQ(f.Get().store()->id(), older);
  // The conversation that is open now holds its lock, and the one left behind let go of its.
  EXPECT_FALSE(CanLock(older_file));
  EXPECT_TRUE(CanLock(file));

  Listed after;
  f.Get().ListOthers(after.Callback(&f));
  ASSERT_TRUE(RunUntil([&] { return after.done; }));
  EXPECT_EQ(after.sessions.size(), size_t{2});
  EXPECT_TRUE(Has(after.Ids(), newer.substr(0, 8)) && Has(after.Ids(), present.substr(0, 8)));
  EXPECT_FALSE(Has(after.Ids(), older.substr(0, 8)));
  EXPECT_FALSE(CanLock(older_file));
  ASSERT_TRUE(Say(f, std::nullopt));
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_ListOthersIsLimitedAndWithoutARootEmpty) {
  Fixture f;
  f.Save();
  for (int i = 0; i < 25; ++i) {
    const std::string id = SaveOther(f.sessions, f.cwd, "q" + std::to_string(i));
    ASSERT_TRUE(base::TouchFile(FileOf(f.sessions, id), base::Time::Now(),
                                base::Time::Now() - base::Minutes(i)));
  }
  SaveOther(f.sessions, f.dir.GetPath(), "elsewhere");
  Listed listed;
  f.Get().ListOthers(listed.Callback(&f));
  ASSERT_TRUE(RunUntil([&] { return listed.done; }));
  EXPECT_EQ(listed.sessions.size(), size_t{20});
  EXPECT_EQ(listed.sessions[0].title, std::string("q0"));

  Fixture g;
  Listed none;
  g.Get().ListOthers(none.Callback(&g));
  EXPECT_FALSE(none.done);
  ASSERT_TRUE(RunUntil([&] { return none.done; }));
  EXPECT_TRUE(none.sessions.empty());
}

MINISWE_TEST(Session_AnswersSurviveTheSession) {
  Fixture f;
  f.Save();
  SaveOther(f.sessions, f.cwd, "other");
  f.ServeProps(kProps);
  Listed listed;
  Levels levels;
  f.Get().ListOthers(listed.Callback(&f));
  f.Get().ThinkingLevels(levels.Callback());
  f.session.reset();
  Settle();
  EXPECT_FALSE(listed.done);
  EXPECT_TRUE(levels.answers.empty());
}

MINISWE_TEST(Session_StopWhileResuming) {
  Fixture f;
  Live(f);
  f.Save();
  f.hold = true;
  const std::string other = SaveOther(f.sessions, f.cwd, "other");
  f.model.script = {Text("a1"), Text("a2"), Text("a3")};
  // The run after the opening ends, and what is sent just then goes out by itself: unless
  // the Stop() left a mark that the next run was stopped.
  f.After(f.RunEnded(2), [&] { f.Get().Send("later", Session::Delivery::kFollowUp); });
  f.Start("one");
  ASSERT_TRUE(Say(f, "/resume " + other));
  ASSERT_TRUE(f.Get().resuming());
  f.Get().Stop();  // the file is being read: nothing to stop
  EXPECT_TRUE(f.Get().resuming());
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_FALSE(f.Get().resuming());
  EXPECT_TRUE(Has(f.screen, "Resumed " + other.substr(0, 8)));
  ASSERT_TRUE(Say(f, "go"));
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_EQ(f.model.server.requests().size(), size_t{3});
  EXPECT_EQ(f.Sent(2), (Lines{"user:other", "assistant:answer to other", "user:go",
                              "assistant:a2", "user:later"}));
  ASSERT_TRUE(Say(f, std::nullopt));
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_CancelWhileResumingEndsOnceAndDropsTheLateResult) {
  for (const char* how : {"interrupt", "cancel", "destroy"}) {
    Fixture f;
    f.Save();
    f.options.follow_up = true;
    f.hold = true;
    const std::string other = SaveOther(f.sessions, f.cwd, "other");
    const base::FilePath other_file = FileOf(f.sessions, other);
    f.model.script = {Text("a1")};
    f.Start("one");
    ASSERT_TRUE(Say(f, "/resume " + other));
    ASSERT_TRUE(f.Get().resuming());
    const std::string present = f.Get().store()->id();
    const size_t prompts = f.prompts.size();
    if (std::string(how) == "interrupt") f.Get().Interrupt();
    else if (std::string(how) == "cancel") f.Get().Cancel();
    else f.session.reset();
    ASSERT_TRUE(f.Finish());
    EXPECT_TRUE(f.result->status == RunResult::Status::kAborted);
    Settle();
    EXPECT_EQ(f.done_calls, 1);
    EXPECT_EQ(f.prompts.size(), prompts);  // no new question
    EXPECT_FALSE(Has(f.screen, "Resumed"));
    // The result of the opening was dropped and its file let go.
    EXPECT_TRUE(CanLock(other_file));
    if (f.session) {
      EXPECT_EQ(f.Get().store()->id(), present);
      EXPECT_FALSE(f.Get().resuming());
    }
  }
}

MINISWE_TEST(Session_MessagesWhileResumingComeBack) {
  Fixture f;
  Live(f);
  f.Save();
  f.hold = true;
  const std::string other = SaveOther(f.sessions, f.cwd, "other");
  f.model.script = {Text("a1"), Text("unexpected")};
  f.Start("one");
  ASSERT_TRUE(Say(f, "/resume " + other));
  ASSERT_TRUE(f.Get().resuming());
  EXPECT_TRUE(f.Get().Send("typed meanwhile", Session::Delivery::kSteer));
  EXPECT_TRUE(f.Get().Send("and this", Session::Delivery::kFollowUp));
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_EQ(f.Get().store()->id(), other);
  EXPECT_FALSE(f.Get().agent().running());
  // They were not sent by themselves; the user gets them back, in order.
  Settle();
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  EXPECT_EQ(f.Get().TakeQueued(), (Lines{"typed meanwhile", "and this"}));

  // The same when the opening fails.
  ASSERT_TRUE(Say(f, "/resume nosuchid"));
  EXPECT_TRUE(f.Get().Send("one more", Session::Delivery::kSteer));
  ASSERT_TRUE(WaitAsk(f));
  EXPECT_EQ(f.Get().store()->id(), other);
  Settle();
  EXPECT_EQ(f.model.server.requests().size(), size_t{1});
  EXPECT_EQ(f.Get().TakeQueued(), (Lines{"one more"}));
  ASSERT_TRUE(Say(f, std::nullopt));
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_PlainResumeLists) {
  Fixture f;
  f.Save();
  f.options.follow_up = true;
  const std::string older = SaveOther(f.sessions, f.cwd, "the older question");
  const std::string newer = SaveOther(f.sessions, f.cwd, "clear\x1b[2J it\nsecond line");
  ASSERT_TRUE(base::TouchFile(FileOf(f.sessions, older), base::Time::Now(),
                              base::Time::Now() - base::Hours(2)));
  const std::string present = f.store->id();
  f.model.script = {Text("a1"), Text("a2")};
  f.answers = {"/resume", "/resume " + older.substr(0, 8), "next", ""};
  ASSERT_TRUE(f.Run("one"));
  // Newest first, each with its id and the first line, cleaned; not the present one.
  const size_t at_newer = f.screen.find(newer.substr(0, 8));
  const size_t at_older = f.screen.find(older.substr(0, 8));
  ASSERT_TRUE(at_newer != std::string::npos && at_older != std::string::npos);
  EXPECT_TRUE(at_newer < at_older);
  EXPECT_TRUE(Has(f.screen, "clear\\u001b[2J it\n"));
  EXPECT_FALSE(Has(f.screen, "second line"));
  EXPECT_FALSE(Has(f.screen, "\x1b"));
  EXPECT_TRUE(Has(f.screen, "the older question"));
  EXPECT_FALSE(Has(f.screen, present.substr(0, 8)));
  EXPECT_TRUE(Has(f.screen, "/resume ID"));
  // The prompt came after the list, not before it.
  ASSERT_TRUE(f.screen_at_ask.size() >= 2);
  EXPECT_TRUE(f.screen_at_ask[1] > at_older);
  // And one is continued by the start of its id.
  EXPECT_EQ(f.Get().store()->id(), older);
  EXPECT_EQ(f.Sent(1), (Lines{"user:the older question", "assistant:answer to the older question",
                              "user:next"}));
  EXPECT_TRUE(Has(f.screen, "Resumed " + older.substr(0, 8)));

  // Nothing else here.
  Fixture g;
  g.Save();
  g.options.follow_up = true;
  g.model.script = {Text("a1")};
  g.answers = {"/resume", ""};
  ASSERT_TRUE(g.Run("one"));
  EXPECT_TRUE(Has(g.screen, "No other conversation"));
}

MINISWE_TEST(Session_InfoBeforeAnythingIsSaid) {
  Fixture f;
  f.Save();
  f.options.follow_up = true;
  f.answers = {"/session", ""};
  ASSERT_TRUE(f.Run(""));  // the prompt comes first
  const std::string id = f.Get().store()->id();
  EXPECT_TRUE(Has(f.screen, "Session " + id + "\nFile: not saved yet\nMessages: 0 (0 of yours"));
  EXPECT_TRUE(f.model.server.requests().empty());
}

MINISWE_TEST(Session_InfoNamesTheFileAndTheTotals) {
  Fixture f;
  f.Save();
  f.options.follow_up = true;
  f.options.yolo = true;
  f.model_name = "mo\x1b[2Jdel";
  miniswe::testing::Reply call = Calls({Bash("true")});
  call.prompt_tokens = 1000;
  call.completion_tokens = 100;
  call.cost = 0.01;
  miniswe::testing::Reply done = Text("done");
  done.prompt_tokens = 500;
  done.completion_tokens = 150;
  done.cost = 0.021;
  f.model.script = {call, done};
  f.answers = {"/thinking low", "/session", ""};
  ASSERT_TRUE(f.Run("go"));
  const std::string id = f.Get().store()->id();
  const std::string file = f.Get().store()->path().value();
  EXPECT_TRUE(Has(f.screen, "Session " + id + "\nFile: " + file + "\n"));
  EXPECT_TRUE(Has(f.screen, "Messages: 4 (1 of yours, 2 replies, 1 tool results)\n"));
  EXPECT_TRUE(Has(f.screen, "Context: "));
  EXPECT_TRUE(Has(f.screen, "% of 128k\n"));
  EXPECT_TRUE(Has(f.screen,
                  "Since the program started: 2 requests, in 1.5k, out 250, $0.031\n"));
  EXPECT_TRUE(Has(f.screen, "Model: mo\\u001b[2Jdel, thinking low\n"));
  EXPECT_FALSE(Has(f.screen, "\x1b"));

  // No file, no cost reported, and a compaction record is not a message.
  Fixture g;
  g.options.follow_up = true;
  g.model.script = {Text("hi")};
  g.answers = {"/session", ""};
  ASSERT_TRUE(g.Run("go"));
  EXPECT_TRUE(Has(g.screen, "Session\nFile: not saved\n"));
  EXPECT_TRUE(Has(g.screen, "Messages: 2 (1 of yours, 1 replies, 0 tool results)\n"));
  EXPECT_TRUE(Has(g.screen, "Since the program started: 1 requests, in 0, out 0\n"));
  EXPECT_TRUE(Has(g.screen, "Model: mock, thinking default\n"));

  Fixture h;
  h.Save();
  h.options.follow_up = true;
  h.hold = true;
  h.model.script = {Text("a1")};
  std::string held_id;
  {
    auto store = SessionStore::Create(h.sessions, h.cwd);
    store->Append(base::DictValue().Set("role", "user").Set("content", "q"));
    store->Append(base::DictValue().Set("role", "assistant").Set("content", "a"));
    store->Append(base::DictValue()
                      .Set("role", "compaction")
                      .Set("content", "summary")
                      .Set("extra", base::DictValue().Set("first_kept", 1)));
    held_id = store->id();
  }
  h.store = std::move(*SessionStore::Open(FileOf(h.sessions, held_id)));
  h.Start("");
  ASSERT_TRUE(Say(h, "/session"));
  ASSERT_TRUE(Say(h, std::nullopt));
  ASSERT_TRUE(h.Finish());
  EXPECT_TRUE(Has(h.screen, "Messages: 2 (1 of yours, 1 replies, 0 tool results)\n"));
}

MINISWE_TEST(Session_ThinkingChangesTheNextRequest) {
  // In the middle of a run, through Send().
  Fixture f;
  Live(f);
  f.model.script = {Calls({Bash("touch started; sleep 0.3")}), Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  EXPECT_EQ(f.Get().thinking(), std::string("default"));
  EXPECT_TRUE(f.Get().Send("/thinking high", Session::Delivery::kSteer));
  EXPECT_EQ(f.Get().thinking(), std::string("high"));
  EXPECT_TRUE(Has(f.screen, "Thinking: high.\n"));
  EXPECT_TRUE(f.Get().agent().steering().empty());  // a command is not queued
  ASSERT_TRUE(f.Finish());
  EXPECT_TRUE(EffortOf(f.Chat(0)) == nullptr);
  ASSERT_TRUE(EffortOf(f.Chat(1)) != nullptr);
  EXPECT_EQ(*EffortOf(f.Chat(1)), std::string("high"));

  // At the prompt: off is none, and default sends nothing.
  Fixture g;
  g.options.follow_up = true;
  g.model.script = {Text("a1"), Text("a2"), Text("a3")};
  g.answers = {"/thinking off", "two", "/thinking default", "three", ""};
  ASSERT_TRUE(g.Run("one"));
  EXPECT_TRUE(EffortOf(g.Chat(0)) == nullptr);
  ASSERT_TRUE(EffortOf(g.Chat(1)) != nullptr);
  EXPECT_EQ(*EffortOf(g.Chat(1)), std::string("none"));
  EXPECT_TRUE(EffortOf(g.Chat(2)) == nullptr);
  EXPECT_EQ(g.Get().thinking(), std::string("default"));
  EXPECT_FALSE(g.Get().agent().reasoning_effort().has_value());
}

MINISWE_TEST(Session_ThinkingRefusesWhatTheServerLacks) {
  Fixture f;
  f.options.follow_up = true;
  f.ServeProps(kProps);
  Levels levels;
  f.Get().ThinkingLevels(levels.Callback());
  f.Get().ThinkingLevels(levels.Callback());  // while the first is being asked
  EXPECT_TRUE(levels.answers.empty());
  ASSERT_TRUE(RunUntil([&] { return levels.answers.size() == 2; }));
  const std::vector<std::string> known = {"default", "off", "low", "high", "xhigh"};
  EXPECT_EQ(levels.answers[0], known);
  EXPECT_EQ(levels.answers[1], known);
  EXPECT_EQ(f.model.gets, 1);
  // Once known, the answer is cached, and still not given inside the call.
  f.Get().ThinkingLevels(levels.Callback());
  EXPECT_EQ(levels.answers.size(), size_t{2});
  ASSERT_TRUE(RunUntil([&] { return levels.answers.size() == 3; }));
  EXPECT_EQ(levels.answers[2], known);
  EXPECT_EQ(f.model.gets, 1);

  f.model.script = {Text("a1"), Text("a2")};
  f.answers = {"/thinking medium", "/thinking high", "/thinking nonsense", "next", ""};
  ASSERT_TRUE(f.Run("go"));
  EXPECT_TRUE(Has(f.screen,
                  "No level \"medium\". Choose one of: default, off, low, high, xhigh.\n"));
  EXPECT_TRUE(Has(f.screen, "No level \"nonsense\". Choose one of: default, off, low, high, xhigh.\n"));
  EXPECT_TRUE(Has(f.screen, "Thinking: high.\n"));
  EXPECT_EQ(f.Get().thinking(), std::string("high"));  // the refusals changed nothing
  EXPECT_TRUE(EffortOf(f.Chat(0)) == nullptr);
  ASSERT_TRUE(EffortOf(f.Chat(1)) != nullptr);
  EXPECT_EQ(*EffortOf(f.Chat(1)), std::string("high"));

  // Before the levels are known, any of pi's is accepted, and nothing else.
  Fixture g;
  g.options.follow_up = true;
  g.ServeProps(kProps);
  g.model.script = {Text("a1")};
  g.answers = {"/thinking minimal", "/thinking foo", "/thinking Medium", "/thinking none", ""};
  ASSERT_TRUE(g.Run("go"));
  EXPECT_EQ(g.Get().thinking(), std::string("minimal"));
  EXPECT_TRUE(Has(g.screen, "Thinking: minimal.\n"));
  const std::string all = "Choose one of: default, off, minimal, low, medium, high, xhigh, max.\n";
  EXPECT_TRUE(Has(g.screen, "No level \"foo\". " + all));
  EXPECT_TRUE(Has(g.screen, "No level \"Medium\". " + all));
  EXPECT_TRUE(Has(g.screen, "No level \"none\". " + all));
  EXPECT_EQ(g.model.gets, 0);

  // A server that does not tell, or has nothing but off.
  for (const auto& [status, body, expected] :
       std::vector<std::tuple<int, std::string, std::vector<std::string>>>{
           {500, "{}", {"default", "off", "minimal", "low", "medium", "high", "xhigh", "max"}},
           {200, R"({"chat_template_caps":{}})",
            {"default", "off", "minimal", "low", "medium", "high", "xhigh", "max"}},
           {200, R"({"chat_template_caps":{"reasoning_effort_levels":[]}})", {"default", "off"}}}) {
    Fixture h;
    h.ServeProps(body, status);
    Levels answered;
    h.Get().ThinkingLevels(answered.Callback());
    ASSERT_TRUE(RunUntil([&] { return answered.answers.size() == 1; }));
    EXPECT_EQ(answered.answers[0], expected);
  }
  Fixture only_default;
  only_default.options.follow_up = true;
  only_default.ServeProps(R"({"chat_template_caps":{"reasoning_effort_levels":[]}})");
  Levels asked;
  only_default.Get().ThinkingLevels(asked.Callback());
  ASSERT_TRUE(RunUntil([&] { return !asked.answers.empty(); }));
  only_default.model.script = {Text("a1")};
  only_default.answers = {"/thinking high", ""};
  ASSERT_TRUE(only_default.Run("go"));
  EXPECT_TRUE(Has(only_default.screen, "No level \"high\". Choose one of: default, off.\n"));
}

MINISWE_TEST(Session_ThinkingIsNotAskedForAtTheStart) {
  Fixture f;
  f.options.follow_up = true;
  f.options.thinking = "xhigh";
  f.ServeProps(kProps);
  f.model.script = {Text("a1"), Text("a2")};
  f.answers = {"/session", "/thinking low", "two", ""};
  ASSERT_TRUE(f.Run("go"));
  Settle();
  EXPECT_EQ(f.model.gets, 0);  // no GET: not at the start, not by any of the commands
  EXPECT_EQ(f.model.server.requests().size(), size_t{2});
  ASSERT_TRUE(EffortOf(f.Chat(0)) != nullptr);
  EXPECT_EQ(*EffortOf(f.Chat(0)), std::string("xhigh"));  // from the start on
  EXPECT_EQ(*EffortOf(f.Chat(1)), std::string("low"));

  // Nothing is sent that was not sent before without it.
  Fixture g;
  g.model.script = {Text("a1")};
  ASSERT_TRUE(g.Run("go"));
  EXPECT_EQ(g.model.gets, 0);
  EXPECT_EQ(g.Get().thinking(), std::string("default"));
  EXPECT_TRUE(EffortOf(g.Chat(0)) == nullptr);
  for (const char* level : {"off", "default"}) {
    Fixture h;
    h.options.thinking = level;
    h.model.script = {Text("a1")};
    ASSERT_TRUE(h.Run("go"));
    EXPECT_EQ(h.Get().thinking(), std::string(level));
    EXPECT_EQ(EffortOf(h.Chat(0)) != nullptr, std::string(level) == "off");
  }
}

MINISWE_TEST(Session_ThinkingAloneShowsTheLevelAndTheChoices) {
  Fixture f;
  f.options.follow_up = true;
  f.ServeProps(kProps);
  f.model.script = {Text("a1")};
  f.answers = {"/thinking", ""};
  ASSERT_TRUE(f.Run("go"));
  EXPECT_EQ(f.model.gets, 1);
  EXPECT_TRUE(Has(f.screen, "Thinking: default (the server decides).\n"));
  const size_t levels = f.screen.find("Levels: default, off, low, high, xhigh.\n");
  ASSERT_TRUE(levels != std::string::npos);
  ASSERT_TRUE(f.screen_at_ask.size() >= 2);
  EXPECT_TRUE(f.screen_at_ask[1] > levels);  // the next question waited for the answer
  EXPECT_EQ(f.prompts.size(), size_t{2});
}

MINISWE_TEST(Session_IdleCommandsAreRefusedWhileBusyAndNameTheCommand) {
  Fixture f;
  Live(f);
  f.ServeProps(kProps);  // a bare /thinking asks
  f.model.script = {Calls({Bash("touch started; sleep 0.3")}), Text("one")};
  f.Start();
  ASSERT_TRUE(RunUntil([&] { return f.Exists("started"); }));
  size_t mark = f.screen.size();
  EXPECT_FALSE(f.Get().Send("/resume", Session::Delivery::kSteer));
  EXPECT_TRUE(Has(Since(f, mark), "/resume works only when the agent is idle.\n"));
  mark = f.screen.size();
  EXPECT_FALSE(f.Get().Send("/resume 3f2a", Session::Delivery::kFollowUp));
  EXPECT_TRUE(Has(Since(f, mark), "/resume works only when the agent is idle.\n"));
  mark = f.screen.size();
  EXPECT_FALSE(f.Get().Send("/compact", Session::Delivery::kSteer));
  EXPECT_TRUE(Has(Since(f, mark), "/compact"));
  mark = f.screen.size();
  EXPECT_FALSE(f.Get().Send("/new", Session::Delivery::kSteer));
  EXPECT_TRUE(Has(Since(f, mark), "/new"));
  EXPECT_TRUE(f.Get().agent().steering().empty());
  EXPECT_TRUE(f.Get().agent().follow_up().empty());

  // Not commands as they are written: messages.
  for (const char* text : {"/session x", "/h x", "/y x", "/new x", "/resumed", "/tmp is full"})
    EXPECT_TRUE(f.Get().Send(text, Session::Delivery::kFollowUp));
  EXPECT_EQ(f.Get().agent().follow_up().size(), size_t{6});
  EXPECT_EQ(f.Get().yolo(), true);

  // At any time.
  mark = f.screen.size();
  EXPECT_TRUE(f.Get().Send("/session", Session::Delivery::kSteer));
  EXPECT_TRUE(Has(Since(f, mark), "File: not saved\n"));
  EXPECT_TRUE(f.Get().Send("/thinking", Session::Delivery::kSteer));
  EXPECT_TRUE(Has(Since(f, mark), "Thinking: default"));
  EXPECT_TRUE(f.Get().Send("/thinking max", Session::Delivery::kSteer));
  EXPECT_EQ(f.Get().thinking(), std::string("max"));
  EXPECT_EQ(f.Get().agent().steering().size(), size_t{0});
  EXPECT_EQ(f.Get().agent().follow_up().size(), size_t{6});
  f.Get().TakeQueued();
  ASSERT_TRUE(f.Finish());
}

MINISWE_TEST(Session_HelpListsTheCommands) {
  Fixture f;
  f.options.follow_up = true;
  f.model.script = {Text("a1")};
  f.answers = {"/h", ""};
  ASSERT_TRUE(f.Run("go"));
  EXPECT_TRUE(Has(f.screen, "Current mode: confirm"));
  EXPECT_TRUE(Has(f.screen, "an empty line quits"));
  for (const CommandInfo& command : Commands()) {
    if (command.live_only) {
      EXPECT_FALSE(Has(f.screen, std::string("/") + command.name));
      continue;
    }
    EXPECT_TRUE(Has(f.screen, std::string("/") + command.name));
    EXPECT_TRUE(Has(f.screen, command.description));
    if (*command.hint) EXPECT_TRUE(Has(f.screen, std::string("/") + command.name + " " + command.hint));
  }

  Fixture g;
  Live(g);
  g.hold = true;
  g.model.script = {Text("a1")};
  g.Start();
  ASSERT_TRUE(WaitAsk(g));
  // At the prompt the line is the answer to the question.
  ASSERT_TRUE(Say(g, "/h"));
  ASSERT_TRUE(Say(g, std::nullopt));
  ASSERT_TRUE(g.Finish());
  EXPECT_TRUE(Has(g.screen, "Esc"));
  EXPECT_TRUE(Has(g.screen, "/quit"));
  EXPECT_FALSE(Has(g.screen, "an empty line quits"));
  for (const CommandInfo& command : Commands()) {
    EXPECT_TRUE(Has(g.screen, std::string("/") + command.name));
    EXPECT_TRUE(Has(g.screen, command.description));
  }
}

namespace {

/// What a view was told, one line per call, and what it answers.
struct ViewLog {
  std::vector<std::string> lines;
  std::deque<ApprovalAnswer> approvals;  ///< the answers; kCancel when exhausted
  std::deque<std::optional<std::string>> messages;  ///< nullopt when exhausted
  std::vector<Notice> notices;
  base::RepeatingClosure on_tool_start;  ///< runs in OnToolStart(), if set
};

const char* KindName(WriteTarget::Kind kind) {
  switch (kind) {
    case WriteTarget::Kind::kUnknown: return "unknown";
    case WriteTarget::Kind::kNew: return "new";
    case WriteTarget::Kind::kText: return "text";
    case WriteTarget::Kind::kOpaque: return "opaque";
    case WriteTarget::Kind::kDirectory: return "directory";
  }
  return "";
}

class RecordingView : public SessionView {
 public:
  explicit RecordingView(ViewLog* log) : log_(log) {}

  void OnUserMessage(const std::string& text) override { Log("user " + text); }
  void OnReplyDelta(const std::string& text, bool thinking) override {
    Log(std::string(thinking ? "thought " : "delta ") + text);
  }
  void OnReplyEnd() override { Log("reply_end"); }
  void OnToolStart(const std::string& id, const std::string& name,
                   const std::string& arguments) override {
    Log("tool_start " + name);
    if (log_->on_tool_start) log_->on_tool_start.Run();
  }
  void OnWriteTarget(const std::string& id, const WriteTarget& target) override {
    Log(std::string("write_target ") + KindName(target.kind));
  }
  void OnToolEnd(const std::string& id, bool is_error, const std::string& output) override {
    Log(std::string("tool_end ") + (is_error ? "1" : "0"));
  }
  void OnNotice(const Notice& notice) override {
    log_->notices.push_back(notice);
    Log("notice " + notice.text);
  }
  void OnResumed(const std::string& session_id, const base::FilePath& cwd,
                 const base::ListValue& messages) override {
    Log("resumed");
  }
  void RequestApproval(const ApprovalRequest& request,
                       base::OnceCallback<void(ApprovalAnswer)> answer) override {
    Log("approval " + request.tool_name +
        (request.target.kind == WriteTarget::Kind::kUnknown
             ? std::string()
             : std::string(" ") + KindName(request.target.kind) + " " +
                   request.target.old_text));
    ApprovalAnswer given;
    if (!log_->approvals.empty()) {
      given = log_->approvals.front();
      log_->approvals.pop_front();
    }
    Later(std::move(answer), std::move(given));
  }
  void AskMessage(Input answer) override {
    Log("ask_message");
    std::optional<std::string> line;
    if (!log_->messages.empty()) {
      line = log_->messages.front();
      log_->messages.pop_front();
    }
    Later(std::move(answer), std::move(line));
  }
  void AskLine(const std::string& prompt, Input answer) override {
    Log("ask_line " + prompt);
    Later(std::move(answer), std::nullopt);
  }

 private:
  void Log(const std::string& line) {
    log_->lines.push_back(line);
    Poke();
  }
  template <typename Callback, typename Value>
  static void Later(Callback callback, Value value) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(std::move(callback), std::move(value)));
  }

  ViewLog* const log_;
};

/// A session of |f| that reports to a RecordingView.
void UseView(Fixture& f, ViewLog* log) {
  openai::ChatCompletionRequest request;
  request.model = f.model_name;
  f.session = std::make_unique<Session>(
      f.client.get(), f.env.get(), std::move(request), f.command, f.config, f.options,
      std::vector<ContextFile>(), "/nonexistent-home", std::make_unique<RecordingView>(log));
}

/// Whether |lines| holds |wanted| in this order, not necessarily next to each other.
bool HasInOrder(const std::vector<std::string>& lines, const std::vector<std::string>& wanted) {
  size_t next = 0;
  for (const std::string& line : lines) {
    if (next < wanted.size() && line == wanted[next]) ++next;
  }
  return next == wanted.size();
}

}  // namespace

MINISWE_TEST(PiSessionViewReportsATurn) {
  Fixture f;
  f.options.follow_up = true;
  ViewLog log;
  log.messages = {"do it", std::nullopt};
  log.approvals = {{ApprovalAnswer::Kind::kAllow, ""}};
  UseView(f, &log);
  f.model.script = {Calls({Bash("echo hi")}), Text("done")};
  ASSERT_TRUE(f.Run(""));
  EXPECT_TRUE(f.result->status == RunResult::Status::kStopped);
  const bool in_order =
      HasInOrder(log.lines, {"ask_message", "tool_start bash", "approval bash", "tool_end 0",
                             "delta done", "reply_end", "ask_message"});
  if (!in_order) std::fprintf(stderr, "the view was told:\n%s", Join(log.lines).c_str());
  EXPECT_TRUE(in_order);
}

MINISWE_TEST(PiSessionViewGetsWhatAWriteOverwrites) {
  {
    Fixture f;
    ASSERT_TRUE(base::WriteFile(f.cwd.Append("old.txt"), "one\n"));
    ViewLog log;
    log.approvals = {{ApprovalAnswer::Kind::kReject, ""}, {ApprovalAnswer::Kind::kReject, ""}};
    UseView(f, &log);
    f.model.script = {Calls({{"write", R"({"path":"old.txt","content":"x"})"},
                             {"write", R"({"path":"new.txt","content":"x"})"}}),
                      Text("done")};
    ASSERT_TRUE(f.Run());
    EXPECT_TRUE(HasInOrder(log.lines, {"approval write text one\n", "approval write new "}));
  }
  {
    // In yolo mode nobody is asked, and the view is told before the file is written.
    Fixture f;
    f.options.yolo = true;
    ASSERT_TRUE(base::WriteFile(f.cwd.Append("old.txt"), "one\n"));
    ViewLog log;
    UseView(f, &log);
    f.model.script = {Calls({{"write", R"({"path":"old.txt","content":"x"})"}}), Text("done")};
    ASSERT_TRUE(f.Run());
    EXPECT_TRUE(HasInOrder(log.lines, {"tool_start write", "write_target text", "tool_end 0"}));
    EXPECT_EQ(CountOf(Join(log.lines), "approval"), size_t{0});
  }
}

// The look at the file is held open until the cancel has run, so that the cancel comes
// while the session waits for it.
MINISWE_TEST(PiSessionViewACancelWhileAWriteIsLookedAtAsksNothing) {
  Fixture f;
  f.options.follow_up = true;
  ASSERT_TRUE(base::WriteFile(f.cwd.Append("old.txt"), "one\n"));
  ViewLog log;
  log.messages = {"go", std::nullopt};
  base::WaitableEvent cancelled;
  Session::SetWriteLookHookForTesting(
      base::BindRepeating(
          [](base::WaitableEvent* event) {
            base::ScopedAllowBaseSyncPrimitivesForTesting allow;
            event->Wait();
          },
          &cancelled));
  log.on_tool_start = base::BindRepeating(
      [](Fixture* f, base::WaitableEvent* event) {
        base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
            FROM_HERE, base::BindOnce(
                           [](Fixture* f, base::WaitableEvent* event) {
                             f->Get().Cancel();
                             event->Signal();
                           },
                           f, event));
      },
      &f, &cancelled);
  UseView(f, &log);
  f.model.script = {Calls({{"write", R"({"path":"old.txt","content":"x"})"}}), Text("done")};
  f.Run("");
  // The look ends after the run did; what its reply does shows only afterwards.
  base::RunLoop settle;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE, settle.QuitClosure(), base::Milliseconds(300));
  settle.Run();
  Session::SetWriteLookHookForTesting(base::RepeatingClosure());
  EXPECT_EQ(CountOf(Join(log.lines), "approval"), size_t{0});
  EXPECT_EQ(CountOf(Join(log.lines), "write_target"), size_t{0});
  std::string content;
  ASSERT_TRUE(base::ReadFileToString(f.cwd.Append("old.txt"), &content));
  EXPECT_EQ(content, std::string("one\n"));
}

MINISWE_TEST(PiSessionViewRejectAndCommand) {
  {
    Fixture f;
    ViewLog log;
    log.approvals = {{ApprovalAnswer::Kind::kCommand, "/y"}};
    UseView(f, &log);
    f.model.script = {Calls({Bash("touch ran")}), Text("done")};
    ASSERT_TRUE(f.Run());
    EXPECT_TRUE(f.Exists("ran"));
    EXPECT_TRUE(f.session->yolo());
    bool told = false;
    for (const Notice& notice : log.notices)
      told |= notice.kind == Notice::Kind::kInfo && Has(notice.text, "yolo");
    EXPECT_TRUE(told);
    // Asked once: after the command the session is in yolo mode.
    EXPECT_EQ(CountOf(Join(log.lines), "approval bash"), size_t{1});
  }
  {
    Fixture f;
    ViewLog log;
    log.approvals = {{ApprovalAnswer::Kind::kReject, "not now"}};
    UseView(f, &log);
    f.model.script = {Calls({Bash("touch no")}), Text("done")};
    ASSERT_TRUE(f.Run());
    EXPECT_FALSE(f.Exists("no"));
    EXPECT_TRUE(Has(f.LastSent(1),
                    "The user rejected this call with the following message: not now"));
  }
  {
    // A rejection without a message (as an ACP client gives) is no dangling sentence.
    Fixture f;
    ViewLog log;
    log.approvals = {{ApprovalAnswer::Kind::kReject, ""}};
    UseView(f, &log);
    f.model.script = {Calls({Bash("touch no")}), Text("done")};
    ASSERT_TRUE(f.Run());
    EXPECT_FALSE(f.Exists("no"));
    EXPECT_EQ(f.LastSent(1), std::string("The user rejected this call."));
  }
}
