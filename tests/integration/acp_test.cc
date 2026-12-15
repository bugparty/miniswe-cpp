// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The pi harness as an ACP v2 agent, end to end: the real program runs on pipes, a test
/// client plays the other end, and a scripted model answers the program's requests. HOME is
/// a temporary directory, so nothing of the real one is touched.

#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/json/json_writer.h"
#include "base/time/time.h"
#include "base/values.h"
#include "tests/integration/mock_model.h"
#include "tests/integration/pipe_program.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

namespace {

using miniswe::testing::Calls;
using miniswe::testing::MockModel;
using miniswe::testing::PipeProgram;
using miniswe::testing::PtyProgram;
using miniswe::testing::Reply;
using miniswe::testing::Text;

constexpr char kProps[] =
    R"({"chat_template_caps":{"reasoning_effort_levels":["low","high","xhigh"]}})";

bool Contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

std::pair<std::string, std::string> Bash(const std::string& command) {
  return {"bash", *base::WriteJson(base::DictValue().Set("command", command))};
}

/// A reply that streams its text and then waits.
Reply Hang(const std::string& text) {
  Reply reply = Text(text);
  reply.hang = true;
  return reply;
}

using Message = base::DictValue;
using Predicate = std::function<bool(const Message&)>;

const base::DictValue* UpdateOf(const Message& message) {
  const std::string* method = message.FindString("method");
  if (!method || *method != "session/update") return nullptr;
  const base::DictValue* params = message.FindDict("params");
  return params ? params->FindDict("update") : nullptr;
}

/// A `session/update` of this kind.
Predicate Update(const std::string& kind) {
  return [kind](const Message& message) {
    const base::DictValue* update = UpdateOf(message);
    const std::string* found = update ? update->FindString("sessionUpdate") : nullptr;
    return found && *found == kind;
  };
}

/// A `session/update` of this kind with |key| equal to |value|.
Predicate Update(const std::string& kind, const std::string& key, const std::string& value) {
  return [=](const Message& message) {
    const base::DictValue* update = UpdateOf(message);
    if (!update) return false;
    const std::string* found = update->FindString("sessionUpdate");
    const std::string* actual = update->FindString(key);
    return found && *found == kind && actual && *actual == value;
  };
}

/// The state update to |state|, with its stop reason if given.
Predicate State(const std::string& state, const std::string& reason = "") {
  return [=](const Message& message) {
    const base::DictValue* update = UpdateOf(message);
    if (!update) return false;
    const std::string* kind = update->FindString("sessionUpdate");
    const std::string* actual = update->FindString("state");
    const std::string* stop = update->FindString("stopReason");
    return kind && *kind == "state_update" && actual && *actual == state &&
           (reason.empty() || (stop && *stop == reason));
  };
}

Predicate Request(const std::string& method) {
  return [method](const Message& message) {
    const std::string* found = message.FindString("method");
    return found && *found == method && message.Find("id");
  };
}

Predicate ResponseTo(int64_t id) {
  return [id](const Message& message) {
    return !message.Find("method") && message.FindInt("id") == id;
  };
}

std::string TextOfChunk(const Message& message) {
  const base::DictValue* update = UpdateOf(message);
  const base::DictValue* content = update ? update->FindDict("content") : nullptr;
  const std::string* text = content ? content->FindString("text") : nullptr;
  return text ? *text : std::string();
}

/// The text of the first content of a tool call update.
std::string ToolText(const Message& message) {
  const base::DictValue* update = UpdateOf(message);
  const base::ListValue* content = update ? update->FindList("content") : nullptr;
  if (!content || content->empty()) return "";
  const base::DictValue* inner = (*content)[0].GetDict().FindDict("content");
  const std::string* text = inner ? inner->FindString("text") : nullptr;
  return text ? *text : std::string();
}

/// The program and its scripted model.
struct Rig {
  Rig() {
    CHECK(dir.CreateUniqueTempDir());
    const base::FilePath root = base::MakeAbsoluteFilePath(dir.GetPath());
    home = root.Append("home");
    work = root.Append("work");
    CHECK(base::CreateDirectory(home));
    CHECK(base::CreateDirectory(work));
    model.ServeProps(kProps);
  }

  void Start(std::vector<std::string> extra = {}) {
    StartWith({"--harness=pi", "--acp"}, extra);
  }

  void StartWith(std::vector<std::string> first, std::vector<std::string> extra = {}) {
    PtyProgram::Options options;
    options.program = MINISWE_PROGRAM;
    options.args = first;
    for (const std::string& arg : {std::string("--model=mock"),
                                   "--base-url=" + model.server.base_url(),
                                   std::string("--no-auth")}) {
      options.args.push_back(arg);
    }
    if (!context_files) options.args.push_back("--no-context-files");
    options.args.insert(options.args.end(), extra.begin(), extra.end());
    options.cwd = work.value();
    options.env["HOME"] = home.value();
    program = std::make_unique<PipeProgram>(options);
  }

  /// The text of the model's requests for a reply.
  std::vector<std::string> ChatBodies() {
    std::vector<std::string> bodies;
    for (const auto& request : model.server.requests()) {
      if (request.method == "POST") bodies.push_back(request.body);
    }
    return bodies;
  }

  bool context_files = false;  ///< read AGENTS.md and the like
  base::ScopedTempDir dir;
  base::FilePath home;
  base::FilePath work;
  MockModel model;
  std::unique_ptr<PipeProgram> program;
};

/// The client: sends requests with increasing ids and keeps what the program sends, in
/// order, until a test asks for it.
class Client {
 public:
  explicit Client(Rig& rig) : rig_(rig) {}

  int64_t Send(const std::string& method, base::DictValue params) {
    const int64_t id = next_id_++;
    Write(base::DictValue()
              .Set("jsonrpc", "2.0")
              .Set("id", static_cast<int>(id))
              .Set("method", method)
              .Set("params", std::move(params)));
    return id;
  }

  void Notify(const std::string& method, base::DictValue params) {
    Write(base::DictValue()
              .Set("jsonrpc", "2.0")
              .Set("method", method)
              .Set("params", std::move(params)));
  }

  /// The answer to a request of the program.
  void Respond(const Message& request, base::DictValue result) {
    Write(base::DictValue()
              .Set("jsonrpc", "2.0")
              .Set("id", request.Find("id")->Clone())
              .Set("result", std::move(result)));
  }

  void RespondError(const Message& request, int code, const std::string& message) {
    Write(base::DictValue()
              .Set("jsonrpc", "2.0")
              .Set("id", request.Find("id")->Clone())
              .Set("error", base::DictValue().Set("code", code).Set("message", message)));
  }

  /// The first message that |matches|, taken out of what was received; the others stay. nullopt,
  /// with a report, if it does not come in time.
  std::optional<Message> Wait(const Predicate& matches,
                              const std::string& what,
                              base::TimeDelta limit = base::Seconds(15)) {
    const base::TimeTicks deadline = base::TimeTicks::Now() + limit;
    for (;;) {
      for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (matches(*it)) {
          Message found = std::move(*it);
          queue_.erase(it);
          return found;
        }
      }
      if (base::TimeTicks::Now() >= deadline) break;
      std::optional<base::Value> message =
          rig_.program->ReadMessage(base::Milliseconds(100));
      if (message) {
        Log("< ", message->GetDict());
        queue_.push_back(std::move(message->GetDict()));
      }
    }
    std::string text = "---- waiting for " + what + "; received and not taken:\n";
    for (const Message& message : queue_) text += *base::WriteJson(message) + "\n";
    text += "---- stderr:\n" + rig_.program->stderr_text() + "---- end\n";
    std::fputs(text.c_str(), stderr);
    miniswe::testing::Fail(__FILE__, __LINE__, "timed out waiting for " + what);
    return std::nullopt;
  }

  /// Whether a message that |matches| was received and not taken. Reads what has arrived.
  bool Has(const Predicate& matches) {
    for (;;) {
      std::optional<base::Value> message = rig_.program->ReadMessage(base::Milliseconds(50));
      if (!message) break;
      Log("< ", message->GetDict());
      queue_.push_back(std::move(message->GetDict()));
    }
    for (const Message& message : queue_) {
      if (matches(message)) return true;
    }
    return false;
  }

  /// The response to |id|: its `result`, or nullopt if it is an error (see |error_code|).
  std::optional<base::DictValue> Result(int64_t id) {
    std::optional<Message> response = Wait(ResponseTo(id), "the response to " + std::to_string(id));
    error_code = 0;
    if (!response) return std::nullopt;
    if (const base::DictValue* error = response->FindDict("error")) {
      error_code = error->FindInt("code").value_or(-1);
      return std::nullopt;
    }
    const base::DictValue* result = response->FindDict("result");
    if (!result) {
      miniswe::testing::Fail(__FILE__, __LINE__, "the response has no result");
      return std::nullopt;
    }
    return result->Clone();
  }

  /// `initialize`, `session/new` for |cwd| and the idle update that tells it is ready.
  std::optional<std::string> Open(const base::FilePath& cwd) {
    const int64_t init = Send("initialize", base::DictValue().Set("protocolVersion", 2));
    const std::optional<base::DictValue> hello = Result(init);
    if (!hello) return std::nullopt;
    return NewSession(cwd);
  }

  std::optional<std::string> NewSession(const base::FilePath& cwd) {
    const int64_t id =
        Send("session/new", base::DictValue().Set("cwd", cwd.value()).Set("mcpServers",
                                                                            base::ListValue()));
    const std::optional<base::DictValue> result = Result(id);
    if (!result) return std::nullopt;
    const std::string* session = result->FindString("sessionId");
    if (!session) {
      miniswe::testing::Fail(__FILE__, __LINE__, "session/new gave no sessionId");
      return std::nullopt;
    }
    if (!Wait(State("idle", "end_turn"), "the first idle update")) return std::nullopt;
    return *session;
  }

  int64_t Prompt(const std::string& session, const std::string& text) {
    return Send("session/prompt",
                base::DictValue()
                    .Set("sessionId", session)
                    .Set("prompt", base::ListValue().Append(
                                       base::DictValue().Set("type", "text").Set("text", text))));
  }

  int error_code = 0;  ///< of the last Result() that was an error

 private:
  void Write(const base::DictValue& message) {
    Log("> ", message);
    rig_.program->Write(*base::WriteJson(message) + "\n");
  }

  /// For looking at what was said: ACP_TEST_TRANSCRIPT=FILE appends every message to FILE.
  static void Log(const char* direction, const base::DictValue& message) {
    const char* path = std::getenv("ACP_TEST_TRANSCRIPT");
    if (!path) return;
    const std::string line = direction + *base::WriteJson(message) + "\n";
    base::AppendToFile(base::FilePath(path), line);
  }

  Rig& rig_;
  int64_t next_id_ = 1;
  std::deque<Message> queue_;
};

base::DictValue Selected(const std::string& option) {
  return base::DictValue().Set(
      "outcome", base::DictValue().Set("outcome", "selected").Set("optionId", option));
}

const base::DictValue* ParamsOf(const Message& message) { return message.FindDict("params"); }

// ---------------------------------------------------------------------------------------

MINISWE_TEST(AcpUsageErrors) {
  for (const std::vector<std::string>& args :
       {std::vector<std::string>{"--harness=pi", "--acp", "--task=x"},
        std::vector<std::string>{"--harness=mini", "--acp"},
        std::vector<std::string>{"--acp"},
        std::vector<std::string>{"--harness=pi", "--acp", "--plain"},
        std::vector<std::string>{"--harness=pi", "--acp", "--continue"},
        std::vector<std::string>{"--harness=pi", "--acp", "--session=x"}}) {
    Rig rig;
    rig.StartWith(args);
    ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
    EXPECT_EQ(rig.program->exit_code(), 2);
    EXPECT_EQ(rig.program->unread_output(), std::string());
    EXPECT_TRUE(Contains(rig.program->stderr_text(), "--acp"));
  }
}

MINISWE_TEST(AcpInitialize) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const int64_t id = client.Send("initialize", base::DictValue().Set("protocolVersion", 2));
  const std::optional<base::DictValue> result = client.Result(id);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->FindInt("protocolVersion").value_or(0), 2);
  const base::DictValue* info = result->FindDict("info");
  ASSERT_TRUE(info != nullptr);
  EXPECT_EQ(*info->FindString("name"), std::string("miniswe"));
  EXPECT_TRUE(info->FindString("version") != nullptr);
  EXPECT_TRUE(result->Find("authMethods") == nullptr);
  const base::DictValue* session = result->FindDict("capabilities")->FindDict("session");
  ASSERT_TRUE(session != nullptr);
  for (const char* name : {"list", "resume", "close"}) EXPECT_TRUE(session->FindDict(name) != nullptr);
  const base::DictValue* delivery = session->FindDict("prompt")->FindDict("delivery");
  ASSERT_TRUE(delivery != nullptr);
  EXPECT_TRUE(delivery->FindDict("steer") != nullptr);
  EXPECT_TRUE(delivery->FindDict("queue") != nullptr);
  rig.program->CloseInput();
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
  EXPECT_EQ(rig.program->exit_code(), 0);
}

MINISWE_TEST(AcpNewSessionAnswers) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const int64_t init = client.Send("initialize", base::DictValue().Set("protocolVersion", 2));
  ASSERT_TRUE(client.Result(init).has_value());
  const int64_t id = client.Send(
      "session/new",
      base::DictValue().Set("cwd", rig.work.value()).Set("mcpServers", base::ListValue()));
  const std::optional<base::DictValue> result = client.Result(id);
  ASSERT_TRUE(result.has_value());
  EXPECT_FALSE(result->FindString("sessionId")->empty());
  // The mode and the thinking level, and the commands that the client may offer.
  const base::ListValue* options = result->FindList("configOptions");
  ASSERT_TRUE(options != nullptr);
  ASSERT_TRUE(options->size() == size_t{2});
  EXPECT_EQ(*(*options)[0].GetDict().FindString("configId"), std::string("mode"));
  EXPECT_EQ(*(*options)[0].GetDict().FindString("currentValue"), std::string("confirm"));
  EXPECT_EQ(*(*options)[1].GetDict().FindString("configId"), std::string("thinking"));
  const base::ListValue* commands = result->FindList("availableCommands");
  ASSERT_TRUE(commands != nullptr);
  ASSERT_TRUE(commands->size() == size_t{2});
  EXPECT_EQ(*(*commands)[0].GetDict().FindString("name"), std::string("compact"));
  EXPECT_EQ(*(*commands)[1].GetDict().FindString("name"), std::string("session"));
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "the idle update").has_value());
  // The levels that the server takes come as an update.
  const std::optional<Message> levels =
      client.Wait(Update("config_option_update"), "the config update with the levels");
  ASSERT_TRUE(levels.has_value());
  const base::ListValue* updated = UpdateOf(*levels)->FindList("configOptions");
  const base::ListValue* choices = (*updated)[1].GetDict().FindList("options");
  std::string names;
  for (const base::Value& choice : *choices) names += *choice.GetDict().FindString("value") + " ";
  EXPECT_EQ(names, std::string("default off low high xhigh "));
}

MINISWE_TEST(AcpApprovedAndRejectedCalls) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo hi")}), Text("ok")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());

  int64_t prompt = client.Prompt(*session, "run it");
  const std::optional<base::DictValue> accepted = client.Result(prompt);
  ASSERT_TRUE(accepted.has_value());
  EXPECT_FALSE(accepted->FindString("messageId")->empty());
  const std::optional<Message> user = client.Wait(Update("user_message"), "the user message");
  ASSERT_TRUE(user.has_value());
  EXPECT_EQ(*UpdateOf(*user)->FindString("messageId"), *accepted->FindString("messageId"));
  ASSERT_TRUE(client.Wait(State("running"), "running").has_value());

  const std::optional<Message> pending =
      client.Wait(Update("tool_call_update", "status", "pending"), "the pending call");
  ASSERT_TRUE(pending.has_value());
  EXPECT_EQ(*UpdateOf(*pending)->FindString("kind"), std::string("execute"));
  EXPECT_EQ(*UpdateOf(*pending)->FindString("title"), std::string("bash: echo hi"));
  EXPECT_EQ(*UpdateOf(*pending)->FindDict("rawInput")->FindString("command"),
            std::string("echo hi"));
  const std::optional<Message> permission =
      client.Wait(Request("session/request_permission"), "the permission request");
  ASSERT_TRUE(permission.has_value());
  const base::DictValue* params = ParamsOf(*permission);
  EXPECT_EQ(*params->FindString("sessionId"), *session);
  EXPECT_FALSE(params->FindString("title")->empty());
  const base::DictValue* subject = params->FindDict("subject");
  EXPECT_EQ(*subject->FindString("type"), std::string("tool_call"));
  EXPECT_EQ(*subject->FindDict("toolCall")->FindString("toolCallId"),
            *UpdateOf(*pending)->FindString("toolCallId"));
  const base::ListValue* options = params->FindList("options");
  ASSERT_TRUE(options->size() == size_t{3});
  EXPECT_EQ(*(*options)[0].GetDict().FindString("kind"), std::string("allow_once"));
  EXPECT_EQ(*(*options)[1].GetDict().FindString("kind"), std::string("allow_always"));
  EXPECT_EQ(*(*options)[2].GetDict().FindString("kind"), std::string("reject_once"));
  ASSERT_TRUE(client.Wait(State("requires_action"), "requires_action").has_value());
  client.Respond(*permission, Selected("allow_once"));

  ASSERT_TRUE(client.Wait(Update("tool_call_update", "status", "in_progress"), "in progress")
                  .has_value());
  const std::optional<Message> done =
      client.Wait(Update("tool_call_update", "status", "completed"), "the completed call");
  ASSERT_TRUE(done.has_value());
  EXPECT_TRUE(Contains(ToolText(*done), "hi"));
  const std::optional<Message> chunk =
      client.Wait(Update("agent_message_chunk"), "the reply");
  ASSERT_TRUE(chunk.has_value());
  EXPECT_EQ(TextOfChunk(*chunk), std::string("ok"));
  EXPECT_FALSE(UpdateOf(*chunk)->FindString("messageId")->empty());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());

  // A second prompt, whose call is rejected.
  rig.model.script = {Calls({Bash("echo no")}), Text("fine")};
  prompt = client.Prompt(*session, "again");
  ASSERT_TRUE(client.Result(prompt).has_value());
  const std::optional<Message> second =
      client.Wait(Request("session/request_permission"), "the second permission request");
  ASSERT_TRUE(second.has_value());
  client.Respond(*second, Selected("reject_once"));
  ASSERT_TRUE(client.Wait(Update("tool_call_update", "status", "failed"), "the failed call")
                  .has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle again").has_value());
  const std::vector<std::string> bodies = rig.ChatBodies();
  ASSERT_TRUE(bodies.size() == size_t{4});
  EXPECT_TRUE(Contains(bodies.back(), "rejected"));
  EXPECT_FALSE(Contains(bodies[1], "rejected"));
}

MINISWE_TEST(AcpCancelledOrBrokenPermissionIsARejection) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo a")}), Text("one"), Calls({Bash("echo b")}), Text("two")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  std::optional<Message> permission = client.Wait(Request("session/request_permission"), "request");
  ASSERT_TRUE(permission.has_value());
  client.Respond(*permission,
                 base::DictValue().Set("outcome", base::DictValue().Set("outcome", "cancelled")));
  ASSERT_TRUE(client.Wait(Update("tool_call_update", "status", "failed"), "failed").has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());

  ASSERT_TRUE(client.Result(client.Prompt(*session, "again")).has_value());
  permission = client.Wait(Request("session/request_permission"), "second request");
  ASSERT_TRUE(permission.has_value());
  client.RespondError(*permission, -32603, "no");
  ASSERT_TRUE(client.Wait(Update("tool_call_update", "status", "failed"), "failed again")
                  .has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle again").has_value());
}

MINISWE_TEST(AcpCancelEndsTheTurn) {
  Rig rig;
  rig.model.script = {Hang("thinking...")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  const int64_t prompt = client.Prompt(*session, "think");
  ASSERT_TRUE(client.Result(prompt).has_value());
  const std::optional<Message> chunk = client.Wait(Update("agent_message_chunk"), "the chunk");
  ASSERT_TRUE(chunk.has_value());
  EXPECT_EQ(TextOfChunk(*chunk), std::string("thinking..."));
  client.Notify("session/cancel", base::DictValue().Set("sessionId", *session));
  ASSERT_TRUE(client.Wait(State("idle", "cancelled"), "idle cancelled").has_value());
}

MINISWE_TEST(AcpCancelWithAPermissionRequestOpen) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo a")}), Text("later")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Request("session/request_permission"), "request").has_value());
  client.Notify("session/cancel", base::DictValue().Set("sessionId", *session));
  EXPECT_TRUE(client.Wait([](const Message& m) {
                const std::string* method = m.FindString("method");
                return method && *method == "$/cancel_request";
              }, "the cancelled request").has_value());
  ASSERT_TRUE(client.Wait(State("idle", "cancelled"), "idle cancelled").has_value());
  // The model was not asked again.
  EXPECT_EQ(rig.ChatBodies().size(), size_t{1});
}

MINISWE_TEST(AcpAllowAlwaysSwitchesToYolo) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo one")}), Text("a"), Calls({Bash("echo two")}), Text("b")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> permission =
      client.Wait(Request("session/request_permission"), "request");
  ASSERT_TRUE(permission.has_value());
  client.Respond(*permission, Selected("allow_always"));
  const std::optional<Message> mode = client.Wait(
      [](const Message& m) {
        const base::DictValue* update = UpdateOf(m);
        const std::string* kind = update ? update->FindString("sessionUpdate") : nullptr;
        if (!kind || *kind != "config_option_update") return false;
        const base::DictValue& first = (*update->FindList("configOptions"))[0].GetDict();
        return *first.FindString("configId") == "mode" &&
               *first.FindString("currentValue") == "yolo";
      },
      "the mode update");
  ASSERT_TRUE(mode.has_value());
  ASSERT_TRUE(client.Wait(Update("tool_call_update", "status", "completed"), "done").has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  // The client chose the mode itself; it is not told by a notice as well.
  EXPECT_FALSE(client.Has(Update("notice")));

  ASSERT_TRUE(client.Result(client.Prompt(*session, "again")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle again").has_value());
  EXPECT_FALSE(client.Has(Request("session/request_permission")));
  EXPECT_EQ(rig.ChatBodies().size(), size_t{4});
}

MINISWE_TEST(AcpCloseThenUnknownSession) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  const int64_t close = client.Send("session/close", base::DictValue().Set("sessionId", *session));
  const std::optional<base::DictValue> result = client.Result(close);
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->empty());
  const int64_t prompt = client.Prompt(*session, "hello");
  EXPECT_FALSE(client.Result(prompt).has_value());
  EXPECT_EQ(client.error_code, -32002);
}

MINISWE_TEST(AcpCloseWhileWorkingEndsTheTurnFirst) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t close = client.Send("session/close", base::DictValue().Set("sessionId", *session));
  // The idle update comes before the response.
  ASSERT_TRUE(client.Wait(State("idle", "cancelled"), "idle cancelled").has_value());
  ASSERT_TRUE(client.Result(close).has_value());
}

MINISWE_TEST(AcpNewSessionRejectsBadCwd) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const int64_t init = client.Send("initialize", base::DictValue().Set("protocolVersion", 2));
  ASSERT_TRUE(client.Result(init).has_value());
  for (const char* cwd : {"rel", "/no/such/dir"}) {
    const int64_t id = client.Send("session/new", base::DictValue().Set("cwd", cwd));
    EXPECT_FALSE(client.Result(id).has_value());
    EXPECT_EQ(client.error_code, -32602);
  }
  EXPECT_TRUE(client.NewSession(rig.work).has_value());
}

MINISWE_TEST(AcpNewSessionClosesTheOldOne) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const std::optional<std::string> first = client.Open(rig.work);
  ASSERT_TRUE(first.has_value());
  const std::optional<std::string> second = client.NewSession(rig.work);
  ASSERT_TRUE(second.has_value());
  EXPECT_NE(*first, *second);
  const int64_t prompt = client.Prompt(*first, "hello");
  EXPECT_FALSE(client.Result(prompt).has_value());
  EXPECT_EQ(client.error_code, -32002);
}

MINISWE_TEST(AcpEndOfInputDuringApproval) {
  Rig rig;
  const base::FilePath created = rig.work.Append("created");
  rig.model.script = {Calls({Bash("touch " + created.value())}), Text("never")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Request("session/request_permission"), "request").has_value());
  rig.program->CloseInput();
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
  EXPECT_EQ(rig.program->exit_code(), 0);
  miniswe::testing::Settle();
  EXPECT_EQ(rig.ChatBodies().size(), size_t{1});
  EXPECT_FALSE(base::PathExists(created));
}

MINISWE_TEST(AcpEndOfInputStopsARunningCommand) {
  Rig rig;
  const base::FilePath started = rig.work.Append("started");
  const base::FilePath finished = rig.work.Append("finished");
  rig.model.script = {Calls({Bash("touch " + started.value() + "; sleep 5; touch " +
                                  finished.value())})};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(miniswe::testing::RunUntil([&] { return base::PathExists(started); }));
  rig.program->CloseInput();
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
  EXPECT_EQ(rig.program->exit_code(), 0);
  miniswe::testing::Settle(base::Milliseconds(500));
  EXPECT_FALSE(base::PathExists(finished));
  EXPECT_EQ(rig.ChatBodies().size(), size_t{1});
}

MINISWE_TEST(AcpYoloRunsWithoutAsking) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo hi")}), Text("ok")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> done =
      client.Wait(Update("tool_call_update", "status", "completed"), "done");
  ASSERT_TRUE(done.has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  EXPECT_FALSE(client.Has(Request("session/request_permission")));
  EXPECT_TRUE(rig.program->stderr_text().find("yolo") != std::string::npos);
}

// Whatever the model or a command writes, a message is one line of JSON: line ends and
// escape sequences are escaped, and a byte that is not UTF-8 is replaced. (The model's own
// JSON must be valid UTF-8 for the client to read it, so the byte comes from a command.)
MINISWE_TEST(AcpOutputIsOneMessagePerLine) {
  Rig rig;
  rig.model.script = {Calls({Bash("printf 'a\\377b\\nc'")}), Text("x\ny \x1b[31m z")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> done =
      client.Wait(Update("tool_call_update", "status", "completed"), "the completed call");
  ASSERT_TRUE(done.has_value());
  EXPECT_EQ(ToolText(*done), std::string("a\xef\xbf\xbd") + "b\nc");
  const std::optional<Message> chunk = client.Wait(Update("agent_message_chunk"), "the chunk");
  ASSERT_TRUE(chunk.has_value());
  EXPECT_EQ(TextOfChunk(*chunk), std::string("x\ny \x1b[31m z"));
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  EXPECT_EQ(rig.program->unread_output(), std::string());
}

MINISWE_TEST(AcpSetConfigOption) {
  Rig rig;
  rig.model.script = {Text("x")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  // Until the update with the levels, only the default is on offer.
  ASSERT_TRUE(client.Wait(Update("config_option_update"), "the levels").has_value());
  const int64_t set = client.Send("session/set_config_option",
                                  base::DictValue()
                                      .Set("sessionId", *session)
                                      .Set("configId", "thinking")
                                      .Set("type", "id")
                                      .Set("value", "high"));
  const std::optional<base::DictValue> result = client.Result(set);
  ASSERT_TRUE(result.has_value());
  const base::ListValue* options = result->FindList("configOptions");
  ASSERT_TRUE(options->size() == size_t{2});
  EXPECT_EQ(*(*options)[1].GetDict().FindString("currentValue"), std::string("high"));
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  const std::vector<std::string> bodies = rig.ChatBodies();
  ASSERT_TRUE(bodies.size() == size_t{1});
  EXPECT_TRUE(Contains(bodies[0], "\"reasoning_effort\":\"high\""));

  // A value that is not on offer, and an option that does not exist.
  const int64_t bad = client.Send("session/set_config_option",
                                  base::DictValue()
                                      .Set("sessionId", *session)
                                      .Set("configId", "thinking")
                                      .Set("type", "id")
                                      .Set("value", "extreme"));
  EXPECT_FALSE(client.Result(bad).has_value());
  EXPECT_EQ(client.error_code, -32602);
  const int64_t unknown = client.Send("session/set_config_option",
                                      base::DictValue()
                                          .Set("sessionId", *session)
                                          .Set("configId", "nothing")
                                          .Set("type", "id")
                                          .Set("value", "x"));
  EXPECT_FALSE(client.Result(unknown).has_value());
  EXPECT_EQ(client.error_code, -32602);
  // The mode.
  const int64_t mode = client.Send("session/set_config_option",
                                   base::DictValue()
                                       .Set("sessionId", *session)
                                       .Set("configId", "mode")
                                       .Set("type", "id")
                                       .Set("value", "yolo"));
  const std::optional<base::DictValue> after = client.Result(mode);
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(*(*after->FindList("configOptions"))[0].GetDict().FindString("currentValue"),
            std::string("yolo"));
}

MINISWE_TEST(AcpUsageAndCost) {
  Rig rig;
  Reply reply = Text("hello");
  reply.prompt_tokens = 1234;
  reply.completion_tokens = 5;
  reply.cost = 0.25;
  rig.model.script = {reply};
  rig.Start({"--context-window=10000"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> usage = client.Wait(
      [](const Message& m) {
        const base::DictValue* update = UpdateOf(m);
        const std::string* kind = update ? update->FindString("sessionUpdate") : nullptr;
        return kind && *kind == "usage_update" && update->FindDict("cost");
      },
      "the usage update");
  ASSERT_TRUE(usage.has_value());
  const base::DictValue* update = UpdateOf(*usage);
  EXPECT_EQ(update->FindInt("size").value_or(0), 10000);
  EXPECT_TRUE(update->FindInt("used").value_or(0) > 0);
  EXPECT_EQ(*update->FindDict("cost")->FindString("currency"), std::string("USD"));
  EXPECT_EQ(update->FindDict("cost")->FindDouble("amount").value_or(0), 0.25);
}

MINISWE_TEST(AcpModelErrorIsANoticeAndAnErrorStop) {
  Rig rig;
  Reply failure;
  failure.status = 400;
  failure.error = "the model is sick";
  rig.model.script = {failure};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> notice = client.Wait(Update("notice"), "the notice");
  ASSERT_TRUE(notice.has_value());
  EXPECT_EQ(*UpdateOf(*notice)->FindString("severity"), std::string("error"));
  EXPECT_TRUE(Contains(*UpdateOf(*notice)->FindString("title"), "the model is sick"));
  const std::optional<Message> idle = client.Wait(State("idle", "error"), "idle with an error");
  ASSERT_TRUE(idle.has_value());
}

MINISWE_TEST(AcpContextFilesOfTheSessionsDirectoryAreRead) {
  Rig rig;
  rig.context_files = true;
  CHECK(base::WriteFile(rig.work.Append("AGENTS.md"), "Use the marker zebra-quartz-42."));
  rig.model.script = {Text("ok")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  ASSERT_TRUE(rig.ChatBodies().size() == size_t{1});
  EXPECT_TRUE(Contains(rig.ChatBodies()[0], "zebra-quartz-42"));
  EXPECT_TRUE(Contains(rig.program->stderr_text(), "Context:"));
}

MINISWE_TEST(AcpPromptErrors) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  // Anything but text, and nothing at all.
  int64_t id = client.Send(
      "session/prompt",
      base::DictValue().Set("sessionId", *session)
          .Set("prompt", base::ListValue().Append(base::DictValue().Set("type", "image"))));
  EXPECT_FALSE(client.Result(id).has_value());
  EXPECT_EQ(client.error_code, -32602);
  id = client.Prompt(*session, "   ");
  EXPECT_FALSE(client.Result(id).has_value());
  EXPECT_EQ(client.error_code, -32602);
  id = client.Prompt(*session, "/new");
  EXPECT_FALSE(client.Result(id).has_value());
  EXPECT_EQ(client.error_code, -32602);
  // The session still takes a prompt.
  rig.model.script = {Text("fine")};
  EXPECT_TRUE(client.Result(client.Prompt(*session, "hello")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
}

MINISWE_TEST(AcpPromptWhileWorkingIsRefused) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  EXPECT_FALSE(client.Result(client.Prompt(*session, "more")).has_value());
  EXPECT_EQ(client.error_code, -32603);
  client.Notify("session/cancel", base::DictValue().Set("sessionId", *session));
  ASSERT_TRUE(client.Wait(State("idle", "cancelled"), "idle cancelled").has_value());
}

/// A step limit ends the turn with a notice and `max_turn_requests`; the session stays usable.
MINISWE_TEST(AcpALimitEndsTheTurnNotTheSession) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo hi")}), Text("never")};
  rig.Start({"--yolo", "--step-limit=1"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> notice = client.Wait(Update("notice"), "the notice");
  ASSERT_TRUE(notice.has_value());
  EXPECT_EQ(*UpdateOf(*notice)->FindString("severity"), std::string("warning"));
  EXPECT_TRUE(Contains(*UpdateOf(*notice)->FindString("title"), "Limits exceeded"));
  EXPECT_TRUE(Contains(*UpdateOf(*notice)->FindString("description"), "1 steps"));
  ASSERT_TRUE(client.Wait(State("idle", "max_turn_requests"), "idle at the limit").has_value());
  // The client is not asked for new limits; the next prompt is taken, and ends the same way.
  const std::optional<base::DictValue> accepted = client.Result(client.Prompt(*session, "more"));
  ASSERT_TRUE(accepted.has_value());
  ASSERT_TRUE(client.Wait(Update("notice"), "the second notice").has_value());
  ASSERT_TRUE(client.Wait(State("idle", "max_turn_requests"), "idle at the limit again")
                  .has_value());
  EXPECT_FALSE(client.Has(Request("session/request_permission")));
  EXPECT_EQ(rig.ChatBodies().size(), size_t{1});
  const int64_t close = client.Send("session/close", base::DictValue().Set("sessionId", *session));
  EXPECT_TRUE(client.Result(close).has_value());
}

MINISWE_TEST(AcpTheTimeLimitEndsTheTurnNotTheSession) {
  Rig rig;
  rig.Start({"--wall-time-limit=1"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  miniswe::testing::Settle(base::Milliseconds(1500));
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
    const std::optional<Message> notice = client.Wait(Update("notice"), "the notice");
    ASSERT_TRUE(notice.has_value());
    EXPECT_TRUE(Contains(*UpdateOf(*notice)->FindString("title"), "Time limit exceeded"));
    ASSERT_TRUE(client.Wait(State("idle", "max_turn_requests"), "idle at the limit").has_value());
  }
  EXPECT_EQ(rig.ChatBodies().size(), size_t{0});
}

// The program ignores SIGPIPE to survive a client that went away; the commands that the
// model runs must not inherit that.
MINISWE_TEST(AcpCommandsGetTheDefaultSigpipe) {
  Rig rig;
  rig.model.script = {Calls({Bash("yes | head -n 1; echo \"rc=${PIPESTATUS[0]}\"")}), Text("ok")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> done =
      client.Wait(Update("tool_call_update", "status", "completed"), "the completed call");
  ASSERT_TRUE(done.has_value());
  EXPECT_TRUE(Contains(ToolText(*done), "rc=141"));
  EXPECT_FALSE(Contains(ToolText(*done), "Broken pipe"));
}

// A close that waits for the run to stop, and a second request meanwhile: both are answered.
MINISWE_TEST(AcpCloseThenCloseAgainWhileStopping) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t first = client.Send("session/close", base::DictValue().Set("sessionId", *session));
  const int64_t second = client.Send("session/close", base::DictValue().Set("sessionId", *session));
  EXPECT_TRUE(client.Result(first).has_value());
  // The second finds the session gone or closes it as well; either way it is answered.
  const std::optional<Message> answer = client.Wait(ResponseTo(second), "the second response");
  EXPECT_TRUE(answer.has_value());
}

MINISWE_TEST(AcpCloseThenNewWhileStopping) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t close = client.Send("session/close", base::DictValue().Set("sessionId", *session));
  const int64_t created = client.Send(
      "session/new", base::DictValue().Set("cwd", rig.work.value()));
  EXPECT_TRUE(client.Result(close).has_value());
  const std::optional<base::DictValue> result = client.Result(created);
  ASSERT_TRUE(result.has_value());
  EXPECT_NE(*result->FindString("sessionId"), *session);
}

MINISWE_TEST(AcpSlashCommandsAreAnsweredAtOnce) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  const int64_t id = client.Prompt(*session, "/y");
  const std::optional<base::DictValue> accepted = client.Result(id);
  ASSERT_TRUE(accepted.has_value());
  EXPECT_FALSE(accepted->FindString("messageId")->empty());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  // The mode changed behind the client's back, so it is told.
  const std::optional<Message> mode = client.Wait(
      [](const Message& m) {
        const base::DictValue* update = UpdateOf(m);
        const std::string* kind = update ? update->FindString("sessionUpdate") : nullptr;
        if (!kind || *kind != "config_option_update") return false;
        const base::DictValue& first = (*update->FindList("configOptions"))[0].GetDict();
        return *first.FindString("currentValue") == "yolo";
      },
      "the mode update");
  EXPECT_TRUE(mode.has_value());
  EXPECT_EQ(rig.ChatBodies().size(), size_t{0});
}

MINISWE_TEST(AcpEditShowsADiff) {
  Rig rig;
  const base::FilePath file = rig.work.Append("a.txt");
  CHECK(base::WriteFile(file, "one\ntwo\n"));
  const std::string edit = *base::WriteJson(
      base::DictValue()
          .Set("path", "a.txt")
          .Set("edits", base::ListValue().Append(
                            base::DictValue().Set("oldText", "two").Set("newText", "2"))));
  rig.model.script = {Calls({{"edit", edit}}), Text("done")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> pending =
      client.Wait(Update("tool_call_update", "status", "pending"), "the pending edit");
  ASSERT_TRUE(pending.has_value());
  EXPECT_EQ(*UpdateOf(*pending)->FindString("kind"), std::string("edit"));
  const std::optional<Message> done =
      client.Wait(Update("tool_call_update", "status", "completed"), "the completed edit");
  ASSERT_TRUE(done.has_value());
  const base::ListValue* content = UpdateOf(*done)->FindList("content");
  ASSERT_TRUE(content->size() == size_t{2});
  const base::DictValue& diff = (*content)[1].GetDict();
  EXPECT_EQ(*diff.FindString("type"), std::string("diff"));
  const base::DictValue& change = (*diff.FindList("changes"))[0].GetDict();
  EXPECT_EQ(*change.FindString("path"), file.value());
  EXPECT_EQ(*change.FindString("operation"), std::string("modify"));
  const std::string* patch = diff.FindDict("patch")->FindString("text");
  ASSERT_TRUE(patch != nullptr);
  EXPECT_TRUE(Contains(*patch, "-two\n+2\n"));
  std::string written;
  ASSERT_TRUE(base::ReadFileToString(file, &written));
  EXPECT_EQ(written, std::string("one\n2\n"));
}

}  // namespace

