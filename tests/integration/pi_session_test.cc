// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The conversation of the pi port end to end: a scripted model and a scripted user, the
/// real tools on real files. Only the scripted commands run.

#include <unistd.h>

#include <algorithm>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_split.h"
#include "base/task/single_thread_task_runner.h"
#include "miniswe/environment/local/local_environment.h"
#include "miniswe/pi/session.h"
#include "miniswe/pi/session_store.h"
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
    options.sessions = sessions;
    session = std::make_unique<Session>(client.get(), env.get(), std::move(request), command,
                                        config, options, std::vector<ContextFile>(),
                                        "/nonexistent-home", io);
    if (store) session->SetStore(std::move(store));
    return *session;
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

  base::ScopedTempDir dir;
  base::FilePath cwd;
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
  std::string screen;
  bool hold = false;
  agent::UserIO::Answer held;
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
