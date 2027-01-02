// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The pi harness as an ACP v2 agent, end to end: the real program runs on pipes, a test
/// client plays the other end, and a scripted model answers the program's requests. HOME is
/// a temporary directory, so nothing of the real one is touched.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/files/file.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/json/json_reader.h"
#include "base/files/scoped_temp_dir.h"
#include "base/json/json_writer.h"
#include "base/time/time.h"
#include "base/values.h"
#include "tests/integration/mock_model.h"
#include "tests/integration/pipe_program.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

namespace {

using miniswe::testing::Bash;
using miniswe::testing::Calls;
using miniswe::testing::Hang;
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

  /// The answer to |request| and `session/cancel` in one write, so that the program reads
  /// both together.
  void RespondAndCancel(const Message& request, base::DictValue result,
                        const std::string& session) {
    const base::DictValue answer = base::DictValue()
                                       .Set("jsonrpc", "2.0")
                                       .Set("id", request.Find("id")->Clone())
                                       .Set("result", std::move(result));
    const base::DictValue cancel =
        base::DictValue()
            .Set("jsonrpc", "2.0")
            .Set("method", "session/cancel")
            .Set("params", base::DictValue().Set("sessionId", session));
    Log("> ", answer);
    Log("> ", cancel);
    rig_.program->Write(*base::WriteJson(answer) + "\n" + *base::WriteJson(cancel) + "\n");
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
                              base::TimeDelta limit = base::Seconds(15),
                              size_t* position = nullptr) {
    const base::TimeTicks deadline = base::TimeTicks::Now() + limit;
    for (;;) {
      for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (matches(*it)) {
          if (position) *position = static_cast<size_t>(it - queue_.begin());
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

  /// What was received before the response to |id|, in order, and the response last; all
  /// of it is taken out.
  std::vector<Message> Before(int64_t id) {
    size_t position = 0;
    std::vector<Message> before;
    std::optional<Message> response = Wait(
        ResponseTo(id), "the response to " + std::to_string(id), base::Seconds(15), &position);
    if (!response) return before;
    for (size_t i = 0; i < position; ++i) {
      before.push_back(std::move(queue_.front()));
      queue_.pop_front();
    }
    before.push_back(std::move(*response));
    return before;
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

  /// Everything received so far, in order, after waiting |quiet| for more; taken out.
  std::vector<Message> TakeAll(base::TimeDelta quiet = base::Milliseconds(300)) {
    Has([](const Message&) { return false; });
    const base::TimeTicks deadline = base::TimeTicks::Now() + quiet;
    while (base::TimeTicks::Now() < deadline) {
      std::optional<base::Value> message = rig_.program->ReadMessage(base::Milliseconds(50));
      if (!message) continue;
      Log("< ", message->GetDict());
      queue_.push_back(std::move(message->GetDict()));
    }
    std::vector<Message> all;
    for (Message& message : queue_) all.push_back(std::move(message));
    queue_.clear();
    return all;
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

  /// |delivery| is "steer" or "queue" (of the RFD that adds it), or empty for none.
  int64_t Prompt(const std::string& session,
                 const std::string& text,
                 const std::string& delivery = "") {
    base::DictValue params;
    params.Set("sessionId", session);
    params.Set("prompt", base::ListValue().Append(
                             base::DictValue().Set("type", "text").Set("text", text)));
    if (!delivery.empty()) params.Set("delivery", delivery);
    return Send("session/prompt", std::move(params));
  }

  /// `initialize` only.
  bool Initialize() {
    return Result(Send("initialize", base::DictValue().Set("protocolVersion", 2))).has_value();
  }

  /// `session/resume`; |replay| adds `replayFrom` `start`.
  int64_t Resume(const std::string& session, const base::FilePath& cwd, bool replay) {
    base::DictValue params;
    params.Set("sessionId", session);
    params.Set("cwd", cwd.value());
    if (replay) params.Set("replayFrom", base::DictValue().Set("type", "start"));
    return Send("session/resume", std::move(params));
  }

  /// `session/set_config_option` for the option |id|.
  int64_t SetOption(const std::string& session, const std::string& id, const std::string& value) {
    return Send("session/set_config_option", base::DictValue()
                                                 .Set("sessionId", session)
                                                 .Set("configId", id)
                                                 .Set("type", "id")
                                                 .Set("value", value));
  }

  /// `$/cancel_request` for the request |id|.
  void Withdraw(int64_t id) {
    Notify("$/cancel_request", base::DictValue().Set("requestId", static_cast<int>(id)));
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

/// The tool call that a `session/request_permission` is about.
const base::DictValue* ToolCallOf(const Message& permission) {
  return ParamsOf(permission)->FindDict("subject")->FindDict("toolCall");
}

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

// An Allow that the program reads together with `session/cancel` answers a question that
// the cancel withdrew: the call does not start, and nothing says it does.
MINISWE_TEST(AcpAllowReadWithCancelStartsNothing) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo a")}), Text("later")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> permission =
      client.Wait(Request("session/request_permission"), "request");
  ASSERT_TRUE(permission.has_value());
  // The state of the start of the run is behind us.
  ASSERT_TRUE(client.Wait(State("running"), "running").has_value());
  client.RespondAndCancel(*permission, Selected("allow_once"), *session);
  ASSERT_TRUE(client.Wait(State("idle", "cancelled"), "idle cancelled").has_value());
  EXPECT_FALSE(client.Has(Update("tool_call_update", "status", "in_progress")));
  EXPECT_FALSE(client.Has(State("running")));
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

// A write to a program that has exited fails quietly; it does not kill the test.
MINISWE_TEST(AcpWritingToAnExitedProgramIsHarmless) {
  Rig rig;
  rig.StartWith({"--acp"});  // a usage error: the program ends at once
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
  rig.program->Write("{}\n");
  rig.program->Write("{}\n");
  EXPECT_TRUE(true);
}

// Closing what is not open is a success: the client's aim is reached.
MINISWE_TEST(AcpCloseOfAnUnknownSessionSucceeds) {
  Rig rig;
  rig.Start();
  Client client(rig);
  ASSERT_TRUE(client.Initialize());
  const std::optional<base::DictValue> result = client.Result(
      client.Send("session/close", base::DictValue().Set("sessionId", "no-such-session")));
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->empty());
  // Without an id it is still a bad request.
  EXPECT_FALSE(client.Result(client.Send("session/close", base::DictValue())).has_value());
  EXPECT_EQ(client.error_code, -32602);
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
  const int64_t set = client.SetOption(*session, "thinking", "high");
  const std::optional<base::DictValue> result = client.Result(set);
  ASSERT_TRUE(result.has_value());
  const base::ListValue* options = result->FindList("configOptions");
  ASSERT_TRUE(options->size() == size_t{2});
  EXPECT_EQ(*(*options)[1].GetDict().FindString("currentValue"), std::string("high"));
  // Each level says what it does.
  std::set<std::string> descriptions;
  const base::ListValue* levels = (*options)[1].GetDict().FindList("options");
  ASSERT_TRUE(levels != nullptr && levels->size() > size_t{2});
  for (const base::Value& level : *levels) descriptions.insert(*level.GetDict().FindString("description"));
  EXPECT_EQ(descriptions.size(), levels->size());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  const std::vector<std::string> bodies = rig.ChatBodies();
  ASSERT_TRUE(bodies.size() == size_t{1});
  EXPECT_TRUE(Contains(bodies[0], "\"reasoning_effort\":\"high\""));

  // A value that is not on offer, and an option that does not exist.
  const int64_t bad = client.SetOption(*session, "thinking", "extreme");
  EXPECT_FALSE(client.Result(bad).has_value());
  EXPECT_EQ(client.error_code, -32602);
  const int64_t unknown = client.SetOption(*session, "nothing", "x");
  EXPECT_FALSE(client.Result(unknown).has_value());
  EXPECT_EQ(client.error_code, -32602);
  // The mode.
  const int64_t mode = client.SetOption(*session, "mode", "yolo");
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

/// The size of the window that the usage update tells, after one prompt.
int64_t UsageSize(Rig& rig, std::vector<std::string> extra) {
  Reply reply = Text("hello");
  reply.prompt_tokens = 10;
  rig.model.script = {reply};
  rig.Start(std::move(extra));
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  if (!session || !client.Result(client.Prompt(*session, "go")).has_value()) return -1;
  const std::optional<Message> usage = client.Wait(
      [](const Message& m) {
        const base::DictValue* update = UpdateOf(m);
        const std::string* kind = update ? update->FindString("sessionUpdate") : nullptr;
        return kind && *kind == "usage_update";
      },
      "the usage update");
  return usage ? UpdateOf(*usage)->FindInt("size").value_or(-1) : -1;
}

// Without --context-window the window is the one that the server says; one that does not
// say leaves the default; the option wins over the server.
MINISWE_TEST(AcpContextWindowComesFromTheServer) {
  {
    Rig rig;
    rig.model.ServeProps(R"({"default_generation_settings":{"n_ctx":262144}})");
    EXPECT_EQ(UsageSize(rig, {}), 262144);
  }
  {
    Rig rig;  // says nothing of a window
    EXPECT_EQ(UsageSize(rig, {}), 128000);
  }
  {
    Rig rig;
    rig.model.ServeProps(R"({"default_generation_settings":{"n_ctx":262144}})");
    EXPECT_EQ(UsageSize(rig, {"--context-window=10000"}), 10000);
  }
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

MINISWE_TEST(AcpPromptWhileWorkingRefusesWhatCannotWait) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  // What cannot wait is refused, with the session's reason.
  const int64_t refused = client.Prompt(*session, "/compact");
  const std::optional<Message> answer = client.Wait(ResponseTo(refused), "the refusal");
  ASSERT_TRUE(answer.has_value());
  EXPECT_EQ(answer->FindDict("error")->FindInt("code"), std::optional<int>(-32602));
  EXPECT_TRUE(Contains(*answer->FindDict("error")->FindString("message"), "idle"));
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

/// With nothing to compact there was no compaction: the client gets a notice, not a finished one.
MINISWE_TEST(AcpNothingToCompactIsANotice) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "/compact")).has_value());
  const std::optional<Message> notice = client.Wait(Update("notice"), "the notice");
  ASSERT_TRUE(notice.has_value());
  EXPECT_TRUE(Contains(*UpdateOf(*notice)->FindString("title"), "Nothing to compact"));
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  EXPECT_FALSE(client.Has(Update("compaction_update")));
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

/// The `diff` content of a tool call update or permission request, or null.
/// Whether a `content` block of |tool_call| has text that contains |part|.
bool HasText(const base::DictValue* tool_call, const std::string& part) {
  for (const base::Value& item : *tool_call->FindList("content")) {
    const base::DictValue* inner = item.GetDict().FindDict("content");
    const std::string* text = inner ? inner->FindString("text") : nullptr;
    if (text && Contains(*text, part)) return true;
  }
  return false;
}

const base::DictValue* DiffIn(const base::DictValue* holder) {
  const base::ListValue* content = holder ? holder->FindList("content") : nullptr;
  if (!content) return nullptr;
  for (const base::Value& item : *content) {
    const std::string* type = item.GetDict().FindString("type");
    if (type && *type == "diff") return &item.GetDict();
  }
  return nullptr;
}

std::string OperationOf(const base::DictValue& diff) {
  return *(*diff.FindList("changes"))[0].GetDict().FindString("operation");
}

std::string PatchOf(const base::DictValue& diff) {
  return *diff.FindDict("patch")->FindString("text");
}

/// A write that is asked about: the permission request that it gets.
std::optional<Message> AskedWrite(Rig& rig, Client& client, const std::string& path,
                                  const std::string& content) {
  rig.model.script = {Calls({{"write", *base::WriteJson(base::DictValue()
                                                             .Set("path", path)
                                                             .Set("content", content))}}),
                      Text("done")};
  rig.Start();
  const std::optional<std::string> session = client.Open(rig.work);
  if (!session) return std::nullopt;
  if (!client.Result(client.Prompt(*session, "go"))) return std::nullopt;
  return client.Wait(Request("session/request_permission"), "the permission request");
}

MINISWE_TEST(AcpWriteOverAFileShowsOldAndNew) {
  Rig rig;
  CHECK(base::WriteFile(rig.work.Append("a.txt"), "one\ntwo\n"));
  Client client(rig);
  const std::optional<Message> permission = AskedWrite(rig, client, "a.txt", "three\n");
  ASSERT_TRUE(permission.has_value());
  const base::DictValue* tool_call = ToolCallOf(*permission);
  const base::DictValue* diff = DiffIn(tool_call);
  ASSERT_TRUE(diff != nullptr);
  EXPECT_EQ(OperationOf(*diff), std::string("modify"));
  EXPECT_TRUE(Contains(PatchOf(*diff), "@@ -1,2 +1,1 @@\n-one\n-two\n+three\n"));
  // No update before the question shows the call as an addition of lines only.
  EXPECT_FALSE(client.Has([](const Message& message) {
    const base::DictValue* shown = DiffIn(UpdateOf(message));
    return shown && !Contains(PatchOf(*shown), "-one\n");
  }));
}

MINISWE_TEST(AcpWriteOfANewFileIsAnAddition) {
  Rig rig;
  Client client(rig);
  const std::optional<Message> permission = AskedWrite(rig, client, "fresh.txt", "x\ny\n");
  ASSERT_TRUE(permission.has_value());
  const base::DictValue* diff =
      DiffIn(ToolCallOf(*permission));
  ASSERT_TRUE(diff != nullptr);
  EXPECT_EQ(OperationOf(*diff), std::string("add"));
  EXPECT_TRUE(Contains(PatchOf(*diff), "@@ -0,0 +1,2 @@\n+x\n+y\n"));
  EXPECT_TRUE(Contains(PatchOf(*diff), "new file mode 100644\n--- /dev/null\n+++ "));
}

// The program's own input is not a file to look at: the question comes, nothing is read from
// the pipe, and the session goes on to take the next message.
MINISWE_TEST(AcpWriteToItsOwnInputDoesNotReadIt) {
  Rig rig;
  rig.model.script = {Calls({{"write", R"({"path":"/proc/self/fd/0","content":"x\n"})"}}),
                      Text("done"), Text("again")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> permission =
      client.Wait(Request("session/request_permission"), "the permission request");
  ASSERT_TRUE(permission.has_value());
  client.Respond(*permission, Selected("reject_once"));
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "second")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle again").has_value());
}

MINISWE_TEST(AcpWriteOverABigFileSaysSo) {
  Rig rig;
  CHECK(base::WriteFile(rig.work.Append("big.txt"), std::string(300 * 1024, 'x')));
  Client client(rig);
  const std::optional<Message> permission = AskedWrite(rig, client, "big.txt", "new\n");
  ASSERT_TRUE(permission.has_value());
  const base::DictValue* tool_call = ToolCallOf(*permission);
  const base::DictValue* diff = DiffIn(tool_call);
  ASSERT_TRUE(diff != nullptr);
  EXPECT_EQ(OperationOf(*diff), std::string("modify"));
  EXPECT_EQ(PatchOf(*diff).find("-x"), std::string::npos);
  EXPECT_TRUE(Contains(PatchOf(*diff), "+new\n"));
  EXPECT_TRUE(HasText(tool_call, "Overwrites an existing file (307200 bytes)"));
}

MINISWE_TEST(AcpWriteOverABinaryFileSaysSo) {
  Rig rig;
  CHECK(base::WriteFile(rig.work.Append("bin"), std::string("a\0b", 3)));
  Client client(rig);
  const std::optional<Message> permission = AskedWrite(rig, client, "bin", "new\n");
  ASSERT_TRUE(permission.has_value());
  const base::DictValue* tool_call = ToolCallOf(*permission);
  const base::DictValue* diff = DiffIn(tool_call);
  ASSERT_TRUE(diff != nullptr);
  EXPECT_EQ(OperationOf(*diff), std::string("modify"));
  EXPECT_EQ(PatchOf(*diff).find("-a"), std::string::npos);
  EXPECT_TRUE(HasText(tool_call, "Overwrites an existing file (3 bytes)"));
}

// In yolo mode nothing is asked, and the completed call still tells what it replaced.
MINISWE_TEST(AcpYoloWriteOverAFileShowsOldAndNew) {
  Rig rig;
  CHECK(base::WriteFile(rig.work.Append("a.txt"), "one\n"));
  rig.model.script = {Calls({{"write", R"({"path":"a.txt","content":"two\n"})"}}), Text("done")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> done =
      client.Wait(Update("tool_call_update", "status", "completed"), "the completed write");
  ASSERT_TRUE(done.has_value());
  const base::DictValue* diff = DiffIn(UpdateOf(*done));
  ASSERT_TRUE(diff != nullptr);
  EXPECT_EQ(OperationOf(*diff), std::string("modify"));
  EXPECT_TRUE(Contains(PatchOf(*diff), "-one\n+two\n"));
  // The call never goes back from running to pending.
  std::string last;
  bool backwards = false;
  for (const Message& message : client.TakeAll()) {
    const base::DictValue* update = UpdateOf(message);
    const std::string* kind = update ? update->FindString("sessionUpdate") : nullptr;
    const std::string* status = update ? update->FindString("status") : nullptr;
    if (!kind || *kind != "tool_call_update" || !status) continue;
    if (last == "in_progress" && *status == "pending") backwards = true;
    last = *status;
  }
  EXPECT_FALSE(backwards);
}

/// The file of the (only) saved session below HOME.
base::FilePath SessionFileOf(Rig& rig) {
  // No pattern: it would also be applied to the directories, which are then not entered.
  base::FileEnumerator files(rig.home, true, base::FileEnumerator::FILES);
  for (base::FilePath path = files.Next(); !path.empty(); path = files.Next()) {
    if (path.MatchesExtension(".jsonl")) return path;
  }
  return base::FilePath();
}

/// Whether another process holds the lock on the session file, as the program does while it
/// has the session open: a lock that was let go of is the bug that this looks for.
bool LockedByTheProgram(Rig& rig) {
  const base::FilePath path = SessionFileOf(rig);
  if (path.empty()) return false;
  const int fd = open(path.value().c_str(), O_RDWR);
  if (fd < 0) return false;
  struct flock lock = {};
  lock.l_type = F_WRLCK;
  lock.l_whence = SEEK_SET;
  const bool held = fcntl(fd, F_SETLK, &lock) != 0;  // the program's lock is in the way
  close(fd);
  return held;
}

bool AnyOf(const std::vector<Message>& messages, const Predicate& matches) {
  for (const Message& message : messages) {
    if (matches(message)) return true;
  }
  return false;
}

/// The kinds of the updates of |messages| that tell the conversation, in order.
std::string ReplayKinds(const std::vector<Message>& messages) {
  std::string kinds;
  for (const Message& message : messages) {
    const base::DictValue* update = UpdateOf(message);
    const std::string* kind = update ? update->FindString("sessionUpdate") : nullptr;
    if (!kind) continue;
    if (*kind == "user_message" || *kind == "agent_message" || *kind == "agent_thought" ||
        *kind == "replay_complete") {
      kinds += *kind + " ";
    } else if (*kind == "tool_call_update") {
      kinds += "tool_call_update:" + *update->FindString("status") + " ";
    }
  }
  return kinds;
}

/// A conversation saved by a process that has ended: "first" answered after a `bash` call.
void SaveAConversation(Rig& rig, std::string* session) {
  rig.model.script = {Calls({Bash("echo hi")}), Text("one")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> opened = client.Open(rig.work);
  ASSERT_TRUE(opened.has_value());
  *session = *opened;
  ASSERT_TRUE(client.Result(client.Prompt(*session, "first")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  rig.program->CloseInput();
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
}

MINISWE_TEST(AcpListAndResumeWithReplay) {
  Rig rig;
  std::string saved;
  SaveAConversation(rig, &saved);
  ASSERT_TRUE(!saved.empty());
  rig.model.script = {Text("two")};
  rig.Start({"--yolo"});
  Client client(rig);
  ASSERT_TRUE(client.Initialize());
  const std::optional<base::DictValue> listed = client.Result(client.Send(
      "session/list", base::DictValue().Set("cwd", rig.work.value())));
  ASSERT_TRUE(listed.has_value());
  const base::ListValue* sessions = listed->FindList("sessions");
  ASSERT_TRUE(sessions != nullptr);
  ASSERT_TRUE(sessions->size() == size_t{1});
  const base::DictValue& info = (*sessions)[0].GetDict();
  EXPECT_EQ(*info.FindString("sessionId"), saved);
  EXPECT_EQ(*info.FindString("cwd"), rig.work.value());
  EXPECT_EQ(*info.FindString("title"), std::string("first"));
  const std::string* updated = info.FindString("updatedAt");
  ASSERT_TRUE(updated != nullptr);
  EXPECT_TRUE(updated->size() >= size_t{20} && updated->back() == 'Z' && (*updated)[10] == 'T');
  EXPECT_TRUE(listed->Find("nextCursor") == nullptr);
  // Without a directory, all of them: the one saved here.
  const std::optional<base::DictValue> own = client.Result(client.Send("session/list", base::DictValue()));
  ASSERT_TRUE(own.has_value());
  EXPECT_EQ(own->FindList("sessions")->size(), size_t{1});
  // Another directory has none.
  const std::optional<base::DictValue> other = client.Result(client.Send(
      "session/list", base::DictValue().Set("cwd", rig.home.value())));
  ASSERT_TRUE(other.has_value());
  EXPECT_TRUE(other->FindList("sessions")->empty());

  const int64_t resume = client.Resume(saved, rig.work, /*replay=*/true);
  const std::vector<Message> before = client.Before(resume);
  EXPECT_EQ(ReplayKinds(before),
            std::string("user_message tool_call_update:completed agent_message replay_complete "));
  // The messages carry the ids of their entries in the file, and the text.
  for (const Message& message : before) {
    const base::DictValue* update = UpdateOf(message);
    const std::string* kind = update ? update->FindString("sessionUpdate") : nullptr;
    if (!kind) continue;
    if (*kind == "user_message") {
      EXPECT_EQ(update->FindString("messageId")->size(), size_t{8});
      EXPECT_EQ(*(*update->FindList("content"))[0].GetDict().FindString("text"),
                std::string("first"));
    } else if (*kind == "agent_message") {
      EXPECT_EQ(update->FindString("messageId")->size(), size_t{8});
      EXPECT_EQ(*(*update->FindList("content"))[0].GetDict().FindString("text"),
                std::string("one"));
    } else if (*kind == "tool_call_update") {
      EXPECT_TRUE(Contains(ToolText(message), "hi"));
      EXPECT_EQ(*update->FindString("kind"), std::string("execute"));
    }
  }
  // The state comes before the response, after the replay.
  EXPECT_TRUE(AnyOf(before, State("idle", "end_turn")));
  // The conversation goes on from where it was.
  ASSERT_TRUE(client.Result(client.Prompt(saved, "second")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle after the prompt").has_value());
  const std::vector<std::string> bodies = rig.ChatBodies();
  ASSERT_TRUE(!bodies.empty());
  EXPECT_TRUE(Contains(bodies.back(), "first"));
  EXPECT_TRUE(Contains(bodies.back(), "one"));
  EXPECT_TRUE(Contains(bodies.back(), "second"));
}

MINISWE_TEST(AcpResumeWithoutReplay) {
  Rig rig;
  std::string saved;
  SaveAConversation(rig, &saved);
  ASSERT_TRUE(!saved.empty());
  rig.model.script = {Text("two")};
  rig.Start({"--yolo"});
  Client client(rig);
  ASSERT_TRUE(client.Initialize());
  const int64_t resume = client.Resume(saved, rig.work, /*replay=*/false);
  const std::vector<Message> before = client.Before(resume);
  EXPECT_EQ(ReplayKinds(before), std::string());
  EXPECT_TRUE(AnyOf(before, State("idle", "end_turn")));
  EXPECT_FALSE(AnyOf(before, Update("replay_complete")));
  EXPECT_FALSE(AnyOf(before, Update("user_message")));
  ASSERT_TRUE(client.Result(client.Prompt(saved, "second")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle after the prompt").has_value());
  EXPECT_TRUE(Contains(rig.ChatBodies().back(), "one"));
}

MINISWE_TEST(AcpResumeAnswersWithTheOptions) {
  Rig rig;
  std::string saved;
  SaveAConversation(rig, &saved);
  ASSERT_TRUE(!saved.empty());
  rig.Start();
  Client client(rig);
  ASSERT_TRUE(client.Initialize());
  const std::optional<base::DictValue> result =
      client.Result(client.Resume(saved, rig.work, false));
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->FindList("configOptions")->size(), size_t{2});
  EXPECT_EQ(result->FindList("availableCommands")->size(), size_t{2});
  // Resuming the session that is open replays what it has, without reopening the file.
  const int64_t again = client.Resume(saved, rig.work, true);
  const std::vector<Message> before = client.Before(again);
  EXPECT_EQ(ReplayKinds(before),
            std::string("user_message tool_call_update:completed agent_message replay_complete "));
  // The open session is listed from memory (and so is not read from its file, which would
  // let go of its lock).
  const std::optional<base::DictValue> listed =
      client.Result(client.Send("session/list", base::DictValue()));
  ASSERT_TRUE(listed.has_value());
  const base::ListValue* sessions = listed->FindList("sessions");
  ASSERT_TRUE(sessions->size() == size_t{1});
  EXPECT_EQ(*(*sessions)[0].GetDict().FindString("sessionId"), saved);
  EXPECT_EQ(*(*sessions)[0].GetDict().FindString("title"), std::string("first"));
  EXPECT_EQ(*(*sessions)[0].GetDict().FindString("cwd"), rig.work.value());
  EXPECT_TRUE(LockedByTheProgram(rig));
}

MINISWE_TEST(AcpResumeErrors) {
  Rig rig;
  std::string saved;
  SaveAConversation(rig, &saved);
  ASSERT_TRUE(!saved.empty());
  rig.Start();
  Client client(rig);
  ASSERT_TRUE(client.Initialize());
  EXPECT_FALSE(client.Result(client.Resume("no-such-session", rig.work, false)).has_value());
  EXPECT_EQ(client.error_code, -32002);
  // A prefix of an id is not an id.
  EXPECT_FALSE(client.Result(client.Resume(saved.substr(0, 8), rig.work, false)).has_value());
  EXPECT_EQ(client.error_code, -32002);
  const int64_t odd = client.Send(
      "session/resume", base::DictValue()
                            .Set("sessionId", saved)
                            .Set("cwd", rig.work.value())
                            .Set("replayFrom", base::DictValue().Set("type", "later")));
  EXPECT_FALSE(client.Result(odd).has_value());
  EXPECT_EQ(client.error_code, -32602);
  EXPECT_FALSE(client.Result(client.Resume(saved, rig.home, false)).has_value());
  EXPECT_EQ(client.error_code, -32602);
  // None of that opened the session.
  EXPECT_TRUE(client.Result(client.Resume(saved, rig.work, false)).has_value());
}

MINISWE_TEST(AcpSteerAndQueue) {
  Rig rig;
  rig.model.script = {Hang("working"), Text("after the steer"), Text("after the queue")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t steer = client.Prompt(*session, "steer me", "steer");
  const int64_t queued = client.Prompt(*session, "later", "queue");
  // The requests stay open while the messages wait.
  EXPECT_FALSE(client.Has(ResponseTo(steer)));
  EXPECT_FALSE(client.Has(ResponseTo(queued)));
  rig.model.FinishHung(Calls({Bash("echo hi")}));
  const std::optional<base::DictValue> steered = client.Result(steer);
  ASSERT_TRUE(steered.has_value());
  const std::string steer_id = *steered->FindString("messageId");
  const std::optional<Message> shown =
      client.Wait(Update("user_message", "messageId", steer_id), "the steering message");
  ASSERT_TRUE(shown.has_value());
  EXPECT_EQ(*(*UpdateOf(*shown)->FindList("content"))[0].GetDict().FindString("text"),
            std::string("steer me"));
  // "later" is answered after the reply that the steering produced, and not before.
  const std::vector<Message> before_queued = client.Before(queued);
  bool replied = false;
  for (const Message& message : before_queued) {
    replied = replied || TextOfChunk(message) == "after the steer";
  }
  EXPECT_TRUE(replied);
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  const std::vector<std::string> bodies = rig.ChatBodies();
  ASSERT_TRUE(bodies.size() == size_t{3});
  EXPECT_TRUE(Contains(bodies[1], "steer me"));
  EXPECT_FALSE(Contains(bodies[1], "later"));
  EXPECT_TRUE(Contains(bodies[2], "later"));
}

MINISWE_TEST(AcpWithdrawQueuedPrompt) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  const int64_t go = client.Prompt(*session, "go");
  ASSERT_TRUE(client.Result(go).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t queued = client.Prompt(*session, "withdrawn", "queue");
  EXPECT_FALSE(client.Has(ResponseTo(queued)));
  // The prompt that was taken long ago cannot be withdrawn; nothing happens to it.
  client.Withdraw(go);
  client.Withdraw(queued);
  EXPECT_FALSE(client.Result(queued).has_value());
  EXPECT_EQ(client.error_code, -32800);
  EXPECT_FALSE(client.Has(State("idle")));
  client.Notify("session/cancel", base::DictValue().Set("sessionId", *session));
  ASSERT_TRUE(client.Wait(State("idle", "cancelled"), "idle cancelled").has_value());
  EXPECT_EQ(rig.ChatBodies().size(), size_t{1});
  EXPECT_FALSE(Contains(rig.ChatBodies()[0], "withdrawn"));
}

MINISWE_TEST(AcpPromptDuringApprovalIsQueued) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo hi")}), Text("one"), Text("two")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  const std::optional<Message> ask =
      client.Wait(Request("session/request_permission"), "the permission request");
  ASSERT_TRUE(ask.has_value());
  const int64_t queued = client.Prompt(*session, "next");
  // It is neither an answer to the question nor a way past it.
  EXPECT_FALSE(client.Has(ResponseTo(queued)));
  EXPECT_FALSE(client.Has(Update("tool_call_update", "status", "in_progress")));
  client.Respond(*ask, Selected("allow_once"));
  ASSERT_TRUE(client.Wait(Update("tool_call_update", "status", "completed"), "the call").has_value());
  // It is delivered after the turn's reply.
  const std::vector<Message> before = client.Before(queued);
  bool replied = false;
  for (const Message& message : before) replied = replied || TextOfChunk(message) == "one";
  EXPECT_TRUE(replied);
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  const std::vector<std::string> bodies = rig.ChatBodies();
  ASSERT_TRUE(bodies.size() == size_t{3});
  EXPECT_FALSE(Contains(bodies[1], "next"));
  EXPECT_TRUE(Contains(bodies[2], "next"));
}

MINISWE_TEST(AcpSameTextQueuedTwice) {
  Rig rig;
  rig.model.script = {Hang("working"), Text("a"), Text("b")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t first = client.Prompt(*session, "again", "queue");
  const int64_t second = client.Prompt(*session, "again", "queue");
  EXPECT_FALSE(client.Has(ResponseTo(first)));
  rig.model.FinishHung(Text(""));
  // In the order they were sent, each with its own id and its own user_message.
  const std::vector<Message> before_second = client.Before(second);
  std::string first_id;
  for (size_t i = 0; i + 1 < before_second.size(); ++i) {
    if (ResponseTo(first)(before_second[i])) {
      first_id = *before_second[i].FindDict("result")->FindString("messageId");
    }
  }
  ASSERT_TRUE(!first_id.empty());
  const std::string second_id = *before_second.back().FindDict("result")->FindString("messageId");
  EXPECT_NE(first_id, second_id);
  EXPECT_TRUE(AnyOf(before_second, Update("user_message", "messageId", first_id)));
  EXPECT_TRUE(client.Wait(Update("user_message", "messageId", second_id), "the second").has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  EXPECT_EQ(rig.ChatBodies().size(), size_t{3});
}

MINISWE_TEST(AcpResourceLink) {
  Rig rig;
  rig.model.script = {Text("ok")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  const int64_t bad = client.Send(
      "session/prompt",
      base::DictValue()
          .Set("sessionId", *session)
          .Set("prompt", base::ListValue()
                             .Append(base::DictValue().Set("type", "text").Set("text", "no"))
                             .Append(base::DictValue().Set("type", "image").Set("data", "x"))));
  EXPECT_FALSE(client.Result(bad).has_value());
  EXPECT_EQ(client.error_code, -32602);
  const int64_t id = client.Send(
      "session/prompt",
      base::DictValue()
          .Set("sessionId", *session)
          .Set("prompt",
               base::ListValue()
                   .Append(base::DictValue().Set("type", "text").Set("text", "look at"))
                   .Append(base::DictValue()
                               .Set("type", "resource_link")
                               .Set("name", "a.c")
                               .Set("uri", "file:///w/a.c"))));
  ASSERT_TRUE(client.Result(id).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  ASSERT_TRUE(rig.ChatBodies().size() == size_t{1});
  EXPECT_TRUE(Contains(rig.ChatBodies()[0], "look at\\n[a.c](file:///w/a.c)"));
  EXPECT_FALSE(Contains(rig.ChatBodies()[0], "\"no\""));
}

/// Adds |count| messages to the end of the saved conversation, so that opening it takes a
/// while: the time in which the file is locked and the session is not yet the open one.
void MakeTheConversationLong(Rig& rig, int count, size_t bytes = 0) {
  const base::FilePath path = SessionFileOf(rig);
  std::string text;
  ASSERT_TRUE(base::ReadFileToString(path, &text));
  size_t start = text.rfind('\n', text.size() - 2) + 1;
  std::string parent = *base::JSONReader::ReadDict(text.substr(start), base::JSON_PARSE_RFC)->FindString("id");
  std::string more;
  for (int i = 0; i < count; ++i) {
    const std::string id = "pad" + std::to_string(1000000 + i);
    more += *base::WriteJson(
                base::DictValue()
                    .Set("type", "message")
                    .Set("id", id)
                    .Set("parentId", parent)
                    .Set("timestamp", "2026-01-01T00:00:00.000Z")
                    .Set("message", base::DictValue()
                                        .Set("role", i % 2 == 0 ? "user" : "assistant")
                                        .Set("content", "padding of the conversation" + std::string(bytes, 'x')))) +
            "\n";
    parent = id;
  }
  ASSERT_TRUE(base::AppendToFile(path, more));
}

MINISWE_TEST(AcpListDuringAResumeKeepsTheLock) {
  Rig rig;
  std::string saved;
  SaveAConversation(rig, &saved);
  ASSERT_TRUE(!saved.empty());
  MakeTheConversationLong(rig, 20000);
  rig.Start();
  Client client(rig);
  ASSERT_TRUE(client.Initialize());
  const int64_t resume = client.Resume(saved, rig.work, false);
  // The file is locked and being read when the list comes: it must not be read as well.
  miniswe::testing::Settle(base::Milliseconds(10));
  const int64_t list = client.Send("session/list", base::DictValue());
  ASSERT_TRUE(client.Result(resume).has_value());
  ASSERT_TRUE(client.Result(list).has_value());
  EXPECT_TRUE(LockedByTheProgram(rig));
}

MINISWE_TEST(AcpLiveIdsAreTheSavedIds) {
  Rig rig;
  rig.model.script = {Text("one")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  const std::optional<base::DictValue> accepted = client.Result(client.Prompt(*session, "first"));
  ASSERT_TRUE(accepted.has_value());
  const std::string user_id = *accepted->FindString("messageId");
  const std::optional<Message> chunk = client.Wait(Update("agent_message_chunk"), "the reply");
  ASSERT_TRUE(chunk.has_value());
  const std::string reply_id = *UpdateOf(*chunk)->FindString("messageId");
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  rig.program->CloseInput();
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));

  rig.Start();
  Client second(rig);
  ASSERT_TRUE(second.Initialize());
  const std::vector<Message> replay = second.Before(second.Resume(*session, rig.work, true));
  std::string replayed_user;
  std::string replayed_reply;
  for (const Message& message : replay) {
    if (Update("user_message")(message)) replayed_user = *UpdateOf(message)->FindString("messageId");
    if (Update("agent_message")(message)) replayed_reply = *UpdateOf(message)->FindString("messageId");
  }
  EXPECT_EQ(replayed_user, user_id);
  EXPECT_EQ(replayed_reply, reply_id);
}

MINISWE_TEST(AcpCancelAnswersQueuedAndSteeredPrompts) {
  Rig rig;
  rig.model.script = {Hang("busy"), Text("fine")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t queued = client.Prompt(*session, "queued text", "queue");
  const int64_t steered = client.Prompt(*session, "steered text", "steer");
  EXPECT_FALSE(client.Has(ResponseTo(queued)));
  client.Notify("session/cancel", base::DictValue().Set("sessionId", *session));
  EXPECT_FALSE(client.Result(queued).has_value());
  EXPECT_EQ(client.error_code, -32800);
  EXPECT_FALSE(client.Result(steered).has_value());
  EXPECT_EQ(client.error_code, -32800);
  ASSERT_TRUE(client.Wait(State("idle", "cancelled"), "idle cancelled").has_value());
  // Neither is sent with the next message.
  ASSERT_TRUE(client.Result(client.Prompt(*session, "after")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  const std::vector<std::string> bodies = rig.ChatBodies();
  ASSERT_TRUE(bodies.size() == size_t{2});
  EXPECT_FALSE(Contains(bodies[1], "queued text"));
  EXPECT_FALSE(Contains(bodies[1], "steered text"));
  EXPECT_TRUE(Contains(bodies[1], "after"));
}

MINISWE_TEST(AcpCloseAnswersAQueuedPrompt) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t queued = client.Prompt(*session, "queued text", "queue");
  const int64_t close = client.Send("session/close", base::DictValue().Set("sessionId", *session));
  EXPECT_FALSE(client.Result(queued).has_value());
  EXPECT_EQ(client.error_code, -32800);
  EXPECT_TRUE(client.Result(close).has_value());
}

MINISWE_TEST(AcpWithdrawOfATakenPromptIsIgnored) {
  Rig rig;
  rig.model.script = {Hang("working"), Text("done")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  const int64_t steer = client.Prompt(*session, "steer me", "steer");
  rig.model.FinishHung(Calls({Bash("echo hi")}));
  // Taken by the agent after the tool: answered once, with an id.
  ASSERT_TRUE(client.Result(steer).has_value());
  client.Withdraw(steer);
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  EXPECT_FALSE(client.Has(ResponseTo(steer)));
  EXPECT_TRUE(Contains(rig.ChatBodies()[1], "steer me"));
}

MINISWE_TEST(AcpResumeOfAnUnknownSessionKeepsTheOpenOne) {
  Rig rig;
  rig.model.script = {Text("fine")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  EXPECT_FALSE(client.Result(client.Resume("no-such-session", rig.work, false)).has_value());
  EXPECT_EQ(client.error_code, -32002);
  ASSERT_TRUE(client.Result(client.Prompt(*session, "still here")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
}

MINISWE_TEST(AcpResumingTheOpenSessionChecksTheDirectory) {
  Rig rig;
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  EXPECT_FALSE(client.Result(client.Resume(*session, rig.home, false)).has_value());
  EXPECT_EQ(client.error_code, -32602);
  EXPECT_TRUE(client.Result(client.Resume(*session, rig.work, false)).has_value());
}

MINISWE_TEST(AcpResumingTheOpenSessionRepeatsHowItStopped) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "go")).has_value());
  ASSERT_TRUE(client.Wait(Update("agent_message_chunk"), "the chunk").has_value());
  client.Notify("session/cancel", base::DictValue().Set("sessionId", *session));
  ASSERT_TRUE(client.Wait(State("idle", "cancelled"), "idle cancelled").has_value());
  const std::vector<Message> before = client.Before(client.Resume(*session, rig.work, false));
  EXPECT_TRUE(AnyOf(before, State("idle", "cancelled")));
}

// `cwd` is optional (omitted or null): then every saved session is listed, whatever its
// directory; with one, only that directory's.
MINISWE_TEST(AcpListWithoutCwdListsAllDirectories) {
  Rig rig;
  std::string saved;
  SaveAConversation(rig, &saved);
  ASSERT_TRUE(!saved.empty());
  rig.model.script = {Text("elsewhere")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> other = client.Open(rig.home);
  ASSERT_TRUE(other.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*other, "in the home")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  for (const bool null_cwd : {false, true}) {
    base::DictValue params;
    if (null_cwd) params.Set("cwd", base::Value());
    const std::optional<base::DictValue> all = client.Result(client.Send("session/list", std::move(params)));
    ASSERT_TRUE(all.has_value());
    const base::ListValue* sessions = all->FindList("sessions");
    ASSERT_TRUE(sessions != nullptr);
    std::string ids;
    for (const base::Value& entry : *sessions) ids += *entry.GetDict().FindString("sessionId") + " ";
    EXPECT_EQ(sessions->size(), size_t{2});
    EXPECT_TRUE(Contains(ids, saved));
    EXPECT_TRUE(Contains(ids, *other));
  }
  const std::optional<base::DictValue> only = client.Result(client.Send(
      "session/list", base::DictValue().Set("cwd", rig.work.value())));
  ASSERT_TRUE(only.has_value());
  ASSERT_TRUE(only->FindList("sessions")->size() == size_t{1});
  EXPECT_EQ(*(*only->FindList("sessions"))[0].GetDict().FindString("sessionId"), saved);
}

MINISWE_TEST(AcpListIncludesTheOpenSession) {
  Rig rig;
  rig.model.script = {Text("one")};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "hello there")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  const std::optional<base::DictValue> listed =
      client.Result(client.Send("session/list", base::DictValue()));
  ASSERT_TRUE(listed.has_value());
  const base::ListValue* sessions = listed->FindList("sessions");
  ASSERT_TRUE(sessions->size() == size_t{1});
  const base::DictValue& info = (*sessions)[0].GetDict();
  EXPECT_EQ(*info.FindString("sessionId"), *session);
  EXPECT_EQ(*info.FindString("title"), std::string("hello there"));
  EXPECT_TRUE(info.FindString("updatedAt") != nullptr);
}

// One assistant message with two calls: each gets its own updates, in order, with its own
// output.
MINISWE_TEST(AcpParallelToolCallsEachGetTheirUpdates) {
  Rig rig;
  rig.model.script = {Calls({Bash("echo first-output"), Bash("echo second-output")}),
                      Text("done")};
  rig.Start({"--yolo"});
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  const int64_t prompt = client.Prompt(*session, "run both");
  ASSERT_TRUE(client.Result(prompt).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());

  std::vector<Message> updates;
  bool reply_seen = false;
  for (Message& message : client.TakeAll()) {
    if (Update("tool_call_update")(message)) updates.push_back(std::move(message));
    if (Update("agent_message_chunk")(message) && TextOfChunk(message) == "done") {
      reply_seen = true;
    }
  }
  EXPECT_TRUE(reply_seen);
  std::vector<std::string> ids;
  for (const Message& message : updates) {
    const std::string id = *UpdateOf(message)->FindString("toolCallId");
    if (std::ranges::find(ids, id) == ids.end()) ids.push_back(id);
  }
  ASSERT_TRUE(ids.size() == size_t{2});
  EXPECT_TRUE(ids[0] != ids[1]);
  const char* const outputs[] = {"first-output", "second-output"};
  for (size_t call = 0; call < 2; ++call) {
    int pending = -1, in_progress = -1, completed = -1, count = 0;
    for (size_t i = 0; i < updates.size(); ++i) {
      const base::DictValue* update = UpdateOf(updates[i]);
      if (*update->FindString("toolCallId") != ids[call]) continue;
      const std::string& status = *update->FindString("status");
      if (status == "pending") pending = static_cast<int>(i);
      if (status == "in_progress") in_progress = static_cast<int>(i);
      if (status == "completed") {
        completed = static_cast<int>(i);
        EXPECT_TRUE(Contains(ToolText(updates[i]), outputs[call]));
        EXPECT_FALSE(Contains(ToolText(updates[i]), outputs[1 - call]));
      }
      ++count;
    }
    EXPECT_TRUE(pending >= 0);
    EXPECT_TRUE(in_progress > pending);
    EXPECT_TRUE(completed > in_progress);
    EXPECT_EQ(count, 3);
  }
}

// A reply that is streamed in deltas is sent once, as those deltas, under one message id;
// nothing repeats it afterwards. The same for the thinking.
MINISWE_TEST(AcpStreamedReplyIsNotRepeated) {
  Rig rig;
  Reply reply = Text("Hel");
  reply.more_text = {"lo ", "world"};
  reply.thinking = {"Let me ", "think"};
  rig.model.script = {reply};
  rig.Start();
  Client client(rig);
  const std::optional<std::string> session = client.Open(rig.work);
  ASSERT_TRUE(session.has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "hi")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());

  std::string text, thought;
  std::vector<std::string> message_ids, thought_ids;
  int chunks = 0, thoughts = 0;
  for (const Message& message : client.TakeAll()) {
    const base::DictValue* update = UpdateOf(message);
    if (!update) continue;
    const std::string* kind = update->FindString("sessionUpdate");
    if (!kind) continue;
    if (*kind == "agent_message_chunk") {
      text += TextOfChunk(message);
      message_ids.push_back(*update->FindString("messageId"));
      ++chunks;
    } else if (*kind == "agent_thought_chunk") {
      thought += TextOfChunk(message);
      thought_ids.push_back(*update->FindString("messageId"));
      ++thoughts;
    }
  }
  EXPECT_EQ(text, std::string("Hello world"));
  EXPECT_EQ(thought, std::string("Let me think"));
  EXPECT_EQ(chunks, 3);
  EXPECT_EQ(thoughts, 2);
  for (const std::string& id : message_ids) EXPECT_EQ(id, message_ids[0]);
  for (const std::string& id : thought_ids) EXPECT_EQ(id, thought_ids[0]);
  EXPECT_TRUE(message_ids[0] != thought_ids[0]);
}

MINISWE_TEST(AcpSkillCommandIsAdvertisedAndExpanded) {
  Rig rig;
  const base::FilePath skill = rig.work.Append(".pi/skills/pdf-tools/SKILL.md");
  ASSERT_TRUE(base::CreateDirectory(skill.DirName()));
  ASSERT_TRUE(base::WriteFile(skill, "---\nname: pdf-tools\ndescription: Work with PDF files\n---\n"
                                    "Extract the text first.\n"));
  rig.model.script = {Text("ok")};
  rig.Start();
  Client client(rig);
  const int64_t init = client.Send("initialize", base::DictValue().Set("protocolVersion", 2));
  ASSERT_TRUE(client.Result(init).has_value());
  const int64_t id = client.Send(
      "session/new",
      base::DictValue().Set("cwd", rig.work.value()).Set("mcpServers", base::ListValue()));
  const std::optional<base::DictValue> result = client.Result(id);
  ASSERT_TRUE(result.has_value());
  const base::ListValue* commands = result->FindList("availableCommands");
  ASSERT_TRUE(commands != nullptr);
  ASSERT_TRUE(commands->size() == size_t{3});
  EXPECT_EQ(*(*commands)[2].GetDict().FindString("name"), std::string("skill:pdf-tools"));
  EXPECT_EQ(*(*commands)[2].GetDict().FindString("description"),
            std::string("Work with PDF files"));
  const std::string* session = result->FindString("sessionId");
  ASSERT_TRUE(session != nullptr);
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "the idle update").has_value());
  ASSERT_TRUE(client.Result(client.Prompt(*session, "/skill:pdf-tools do-this")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle after the skill").has_value());
  ASSERT_TRUE(rig.ChatBodies().size() == size_t{1});
  EXPECT_TRUE(Contains(rig.ChatBodies()[0], "available_skills"));
  EXPECT_TRUE(Contains(rig.ChatBodies()[0], "skill name="));
  EXPECT_TRUE(Contains(rig.ChatBodies()[0], "Extract the text first."));
  EXPECT_TRUE(Contains(rig.ChatBodies()[0], "do-this"));
  rig.program->CloseInput();
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
  EXPECT_EQ(rig.program->exit_code(), 0);
}

/// The text of |message| if it is a `user_message`, or empty.
std::string UserText(const Message& message) {
  const base::DictValue* update = UpdateOf(message);
  const std::string* kind = update ? update->FindString("sessionUpdate") : nullptr;
  if (!kind || *kind != "user_message") return std::string();
  return *(*update->FindList("content"))[0].GetDict().FindString("text");
}

MINISWE_TEST(AcpSkillIsToldAsTheCommand) {
  Rig rig;
  const base::FilePath skill = rig.work.Append(".pi/skills/pdf-tools/SKILL.md");
  ASSERT_TRUE(base::CreateDirectory(skill.DirName()));
  ASSERT_TRUE(base::WriteFile(skill, "---\nname: pdf-tools\ndescription: Work with PDF files\n---\n"
                                    "Extract the text first.\n"));
  const std::string typed = "/skill:pdf-tools do-this";
  const auto title = [](Client& client) {
    const std::optional<base::DictValue> listed =
        client.Result(client.Send("session/list", base::DictValue()));
    const base::ListValue* sessions = listed ? listed->FindList("sessions") : nullptr;
    if (!sessions || sessions->size() != 1) return std::string("no single session");
    return *(*sessions)[0].GetDict().FindString("title");
  };
  rig.model.script = {Text("ok"), Text("again")};
  std::string saved;
  {
    rig.Start();
    Client client(rig);
    const std::optional<std::string> session = client.Open(rig.work);
    ASSERT_TRUE(session.has_value());
    saved = *session;
    ASSERT_TRUE(client.Result(client.Prompt(saved, typed)).has_value());
    const std::optional<Message> told = client.Wait(Update("user_message"), "the message");
    ASSERT_TRUE(told.has_value());
    EXPECT_EQ(UserText(*told), typed);
    ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
    EXPECT_EQ(title(client), typed);  // from memory
    rig.program->CloseInput();
    ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
  }
  rig.Start();
  Client client(rig);
  ASSERT_TRUE(client.Initialize());
  EXPECT_EQ(title(client), typed);  // from the file
  const int64_t resume = client.Resume(saved, rig.work, /*replay=*/true);
  std::string replayed;
  for (const Message& message : client.Before(resume)) replayed += UserText(message);
  EXPECT_EQ(replayed, typed);
  // The model still has the whole text.
  ASSERT_TRUE(client.Result(client.Prompt(saved, "more")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle").has_value());
  EXPECT_TRUE(Contains(rig.ChatBodies().back(), "Extract the text first."));
}

MINISWE_TEST(AcpPathsOnStderrAreSanitized) {
  Rig rig;
  rig.context_files = true;
  const base::FilePath work = rig.work.Append("w\x1b[2J");
  for (const char* name : {"good\x1b[31m", "bad\x1b[32m"})
    ASSERT_TRUE(base::CreateDirectory(work.Append(".pi/skills").Append(name)));
  ASSERT_TRUE(base::WriteFile(work.Append("AGENTS.md"), "Be brief."));
  ASSERT_TRUE(base::WriteFile(work.Append(".pi/skills/good\x1b[31m/SKILL.md"),
                              "---\nname: good\ndescription: d\n---\nbody\n"));
  ASSERT_TRUE(base::WriteFile(work.Append(".pi/skills/bad\x1b[32m/SKILL.md"), "no description\n"));
  rig.Start();
  Client client(rig);
  ASSERT_TRUE(client.Open(work).has_value());
  rig.program->CloseInput();
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
  const std::string text = rig.program->stderr_text();
  EXPECT_TRUE(Contains(text, "Context: "));
  EXPECT_TRUE(Contains(text, "Skill: "));
  EXPECT_TRUE(Contains(text, "description is required"));
  EXPECT_FALSE(Contains(text, "\x1b"));
}

MINISWE_TEST(AcpSkillWithInvalidUtf8) {
  Rig rig;
  const base::FilePath skill = rig.work.Append(".pi/skills/dir\xff/SKILL.md");
  ASSERT_TRUE(base::CreateDirectory(skill.DirName()));
  ASSERT_TRUE(base::WriteFile(skill, "---\nname: b\xff\ndescription: d\xff\n---\nThe body \xff.\n"));
  rig.model.script = {Text("ok")};
  rig.Start();
  Client client(rig);
  const int64_t init = client.Send("initialize", base::DictValue().Set("protocolVersion", 2));
  ASSERT_TRUE(client.Result(init).has_value());
  const std::optional<base::DictValue> result = client.Result(client.Send(
      "session/new",
      base::DictValue().Set("cwd", rig.work.value()).Set("mcpServers", base::ListValue())));
  ASSERT_TRUE(result.has_value());
  const base::ListValue* commands = result->FindList("availableCommands");
  ASSERT_TRUE(commands != nullptr && commands->size() == size_t{3});
  EXPECT_EQ(*(*commands)[2].GetDict().FindString("name"), std::string("skill:b\xef\xbf\xbd"));
  const std::string* session = result->FindString("sessionId");
  ASSERT_TRUE(session != nullptr);
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "the idle update").has_value());
  // It is answered when the session tells the same text that was sent.
  ASSERT_TRUE(client.Result(client.Prompt(*session, "/skill:b\xef\xbf\xbd go")).has_value());
  ASSERT_TRUE(client.Wait(State("idle", "end_turn"), "idle after the skill").has_value());
  ASSERT_TRUE(rig.ChatBodies().size() == size_t{1});
  EXPECT_TRUE(Contains(rig.ChatBodies()[0], "The body"));
  rig.program->CloseInput();
  ASSERT_TRUE(rig.program->WaitExit(base::Seconds(10)));
  EXPECT_EQ(rig.program->exit_code(), 0);
}

}  // namespace
