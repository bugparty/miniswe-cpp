// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The interactive terminal of the pi harness, end to end: the real program runs on a
/// pseudo-terminal, in the foreground of a process group of its own, against a scripted
/// model that runs in this program's event loop. What it writes goes into a model of a
/// terminal; what a user types is written to the pseudo-terminal. HOME is a temporary
/// directory, so nothing of the real one is touched.

#include <signal.h>
#include <sys/wait.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/json/json_writer.h"
#include "base/strings/string_util.h"
#include "base/time/time.h"
#include "tests/integration/mock_model.h"
#include "tests/integration/pty_program.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

namespace {

using miniswe::testing::Calls;
using miniswe::testing::MockModel;
using miniswe::testing::PtyProgram;
using miniswe::testing::Replies;
using miniswe::testing::Reply;
using miniswe::testing::RunUntil;
using miniswe::testing::SameAttributes;
using miniswe::testing::Settle;
using miniswe::testing::Text;

bool Contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

int Count(const std::string& text, const std::string& part) {
  int count = 0;
  for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1))
    ++count;
  return count;
}

std::pair<std::string, std::string> Bash(const std::string& command) {
  return {"bash", *base::WriteJson(base::DictValue().Set("command", command))};
}

/// A reply that streams its text and then waits; the test ends it with End().
Reply Hang(const std::string& text) {
  Reply reply = Text(text);
  reply.hang = true;
  return reply;
}

/// The program, its model and the scripted provider.
struct Rig {
  Rig() {
    CHECK(dir.CreateUniqueTempDir());
    const base::FilePath root = base::MakeAbsoluteFilePath(dir.GetPath());
    home = root.Append("home");
    work = root.Append("work");
    CHECK(base::CreateDirectory(home));
    CHECK(base::CreateDirectory(work));
  }

  void Start(std::vector<std::string> extra = {}, Replies replies = Replies::kKitty,
             std::map<std::string, std::string> env = {}, int columns = 100, int rows = 30) {
    PtyProgram::Options options;
    options.program = MINISWE_PROGRAM;
    options.args = {"--harness=pi", "--model=mock", "--base-url=" + model.server.base_url(),
                    "--no-auth", "--no-context-files", "--cwd=" + work.value()};
    options.args.insert(options.args.end(), extra.begin(), extra.end());
    options.cwd = work.value();
    options.columns = columns;
    options.rows = rows;
    options.replies = replies;
    options.env["HOME"] = home.value();
    options.env["TERM"] = "xterm-256color";
    options.env["NO_COLOR"] = "";
    // The sanitizers must not take the crash signals: the program's own handler is tested.
    for (const char* name : {"ASAN_OPTIONS", "UBSAN_OPTIONS"}) {
      const char* current = std::getenv(name);
      options.env[name] = std::string(current ? current : "") +
                          ":handle_segv=0:handle_sigbus=0:handle_sigfpe=0:handle_sigill=0";
    }
    for (const auto& [name, value] : env) options.env[name] = value;
    program = std::make_unique<PtyProgram>(options);
  }

  PtyProgram& tty() { return *program; }
  bool Has(const std::string& part) { return Contains(tty().Text(), part); }

  void Dump(const std::string& why) {
    std::fprintf(stderr, "---- %s; the screen:\n%s\n---- end\n", why.c_str(), tty().Text().c_str());
  }
  bool WaitFor(const std::string& part) {
    if (RunUntil([&] { return Has(part); })) return true;
    Dump("waiting for '" + part + "'");
    return false;
  }
  bool WaitGone(const std::string& part) {
    if (RunUntil([&] { return !Has(part); })) return true;
    Dump("waiting for '" + part + "' to go");
    return false;
  }
  bool WaitUntil(const std::function<bool()>& condition, const std::string& what) {
    if (RunUntil(condition)) return true;
    Dump("waiting for " + what);
    return false;
  }
  /// The agent has nothing to do: no working line of any kind.
  bool Idle() {
    const std::string text = tty().Text();
    return !Contains(text, "Working ") && !Contains(text, "Waiting for your") &&
           !Contains(text, "Approval needed") && !Contains(text, "Compacting ");
  }
  bool WaitIdle() { return WaitUntil([&] { return Idle(); }, "the agent to be idle"); }
  bool WaitRequests(size_t count) {
    return WaitUntil([&] { return model.server.requests().size() >= count; },
                     std::to_string(count) + " requests");
  }
  bool WaitExit() {
    return WaitUntil([&] { return tty().exited(); }, "the program to end");
  }
  /// Typing in separate reads of the program: the keys are not "alone" otherwise.
  void Type(const std::string& bytes) {
    tty().Type(bytes);
    Settle(base::Milliseconds(60));
  }

  // The reply that is held open.
  int Connection() { return model.server.requests().back().connection; }
  void More(const std::string& text) {
    model.Chunk(Connection(), base::DictValue().Set("content", text), "");
  }
  void End() {
    model.Chunk(Connection(), base::DictValue(), "stop");
    model.server.SendChunk(Connection(), "data: [DONE]\n\n");
    model.server.EndChunks(Connection());
  }
  /// The held reply ends with an error from the provider.
  void Fail(const std::string& message) {
    model.server.SendChunk(
        Connection(),
        "data: " + *base::WriteJson(base::DictValue().Set(
                       "error", base::DictValue().Set("message", message))) +
            "\n\n");
    model.server.EndChunks(Connection());
  }
  /// The text of the request |n| (from 0).
  std::string Request(size_t n) { return model.server.requests().at(n).body; }

  /// For looking at what a test saw: TERMINAL_UI_DUMP=1 shows the screen at the end.
  ~Rig() {
    if (program && std::getenv("TERMINAL_UI_DUMP")) Dump("the end of a test");
  }

  base::ScopedTempDir dir;
  base::FilePath home;
  base::FilePath work;
  MockModel model;
  std::unique_ptr<PtyProgram> program;
};

/// The terminal is as the program found it, whatever the way out.
void ExpectRestored(Rig& rig) {
  PtyProgram& tty = rig.tty();
  EXPECT_TRUE(SameAttributes(tty.initial(), tty.Attributes()));
  EXPECT_FALSE(tty.screen().bracketed_paste());
  EXPECT_EQ(tty.screen().kitty_depth(), 0);
  EXPECT_EQ(tty.screen().modify_other_keys(), 0);
  EXPECT_TRUE(tty.screen().cursor_visible());
  EXPECT_TRUE(tty.screen().autowrap());
  for (const std::string& error : tty.screen().errors())
    miniswe::testing::Fail(__FILE__, __LINE__, "the screen model: " + error);
}

bool Started(Rig& rig) {
  return rig.WaitFor("| confirm") && rig.WaitFor("context ");
}

// ---------------------------------------------------------------------------------------
// 1. A conversation

MINISWE_TEST(TerminalUiConversation) {
  Rig rig;
  Reply first = Text("Hello there!\nSecond line.");
  first.prompt_tokens = 1234;
  first.completion_tokens = 56;
  first.cost = 0.012;
  rig.model.script = {first, Text("Reply two.")};
  rig.Start();
  ASSERT_TRUE(Started(rig));
  // No "What do you want to do?": the box is there, and the status lines.
  EXPECT_FALSE(rig.Has("What do you want to do?"));
  EXPECT_TRUE(rig.Has("| session "));
  EXPECT_TRUE(rig.Has("in 0  out 0  context "));
  EXPECT_TRUE(rig.Has("% of 128k  mock"));
  EXPECT_TRUE(Contains(rig.tty().output(), "\x1b[?2004h"));
  EXPECT_TRUE(rig.tty().screen().bracketed_paste());
  EXPECT_EQ(rig.tty().screen().kitty_depth(), 1);
  EXPECT_EQ(rig.tty().screen().modify_other_keys(), 0);  // it has the Kitty protocol

  rig.Type("hi there");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("Second line."));
  ASSERT_TRUE(rig.WaitFor("in 1.2k  out 56  $0.012"));
  ASSERT_TRUE(rig.WaitIdle());
  // The message is in the conversation once, marked, and the box is empty again.
  EXPECT_EQ(Count(rig.tty().Text(), "> hi there"), 1);
  EXPECT_TRUE(rig.Has("Hello there!"));

  rig.Type("again");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("Reply two."));
  ASSERT_TRUE(rig.WaitIdle());
  const std::string text = rig.tty().Text();
  EXPECT_TRUE(text.find("Hello there!") < text.find("> again"));
  EXPECT_TRUE(text.find("> again") < text.find("Reply two."));

  rig.Type("\x04");  // Ctrl+D in an empty box
  ASSERT_TRUE(rig.WaitExit());
  EXPECT_EQ(rig.tty().exit_code(), 0);
  ExpectRestored(rig);
  // The block is gone; the conversation and the lines of the program stay.
  EXPECT_FALSE(rig.Has("| confirm"));
  EXPECT_TRUE(rig.Has("Reply two."));
  EXPECT_TRUE(rig.Has("model calls"));
}

// A terminal that has no Kitty protocol gets modifyOtherKeys; one that says nothing, none.
MINISWE_TEST(TerminalUiKeyboardProtocolsFollowTheReplies) {
  {
    Rig rig;
    rig.Start({}, Replies::kDeviceAttributes);
    ASSERT_TRUE(Started(rig));
    ASSERT_TRUE(rig.WaitUntil([&] { return rig.tty().screen().modify_other_keys() == 2; },
                              "modifyOtherKeys"));
    // Shift+Enter in that protocol is a new line, not a message.
    rig.Type("a");
    rig.Type("\x1b[27;2;13~");
    rig.Type("b");
    ASSERT_TRUE(rig.WaitFor("  b"));
    rig.Type("\x04\x04");  // not empty: Ctrl+D deletes; clear it first
    rig.Type("\x03");
    rig.Type("\x04");
    ASSERT_TRUE(rig.WaitExit());
    ExpectRestored(rig);
  }
  {
    Rig rig;
    rig.Start({}, Replies::kNone);
    ASSERT_TRUE(Started(rig));
    Settle(base::Milliseconds(200));
    EXPECT_EQ(rig.tty().screen().modify_other_keys(), 0);
    EXPECT_EQ(rig.tty().screen().kitty_depth(), 1);
    rig.Type("\x04");
    ASSERT_TRUE(rig.WaitExit());
    ExpectRestored(rig);
  }
}

// ---------------------------------------------------------------------------------------
// 2. Steering, follow-ups, taking back

MINISWE_TEST(TerminalUiSteeringIsDeliveredAfterTheReply) {
  Rig rig;
  rig.model.script = {Hang("working"), Text("steered ok")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("working"));
  ASSERT_TRUE(rig.WaitFor("Working "));
  rig.Type("and update the changelog");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("Steering: and update the changelog"));
  EXPECT_TRUE(rig.Has("Alt+Up to edit the queued messages"));
  // It is shown in the conversation when the agent takes it, not before.
  EXPECT_FALSE(Contains(rig.tty().Text(), "> and update"));
  rig.End();
  ASSERT_TRUE(rig.WaitFor("steered ok"));
  ASSERT_TRUE(rig.WaitIdle());
  EXPECT_TRUE(Contains(rig.Request(1), "and update the changelog"));
  EXPECT_FALSE(rig.Has("Steering:"));
  EXPECT_EQ(Count(rig.tty().Text(), "> and update the changelog"), 1);
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  EXPECT_EQ(rig.tty().exit_code(), 0);
  ExpectRestored(rig);
}

MINISWE_TEST(TerminalUiFollowUpWithAltEnterAndAltUp) {
  Rig rig;
  rig.model.script = {Hang("working"), Text("followed up")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("Working "));
  rig.Type("then commit it");
  rig.Type("\x1b\r");  // Alt+Enter
  ASSERT_TRUE(rig.WaitFor("Follow-up: then commit it"));
  rig.End();
  ASSERT_TRUE(rig.WaitFor("followed up"));
  EXPECT_TRUE(Contains(rig.Request(1), "then commit it"));
  ASSERT_TRUE(rig.WaitIdle());

  // Alt+Up takes the queue back into the box; nothing more is sent.
  rig.model.script = {Hang("again")};
  rig.Type("next");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("again"));
  rig.Type("q1");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("Steering: q1"));
  rig.Type("\x1b[1;3A");
  ASSERT_TRUE(rig.WaitGone("Steering: q1"));
  ASSERT_TRUE(rig.WaitFor("> q1"));
  rig.End();
  ASSERT_TRUE(rig.WaitIdle());
  Settle(base::Milliseconds(200));
  EXPECT_EQ(rig.model.server.requests().size(), static_cast<size_t>(3));
  EXPECT_TRUE(rig.Has("> q1"));  // still in the box
  rig.Type("\x03");
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

MINISWE_TEST(TerminalUiEscStopsAndReturnsTheQueue) {
  Rig rig;
  rig.model.script = {Hang("working"), Text("got it")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("Working "));
  rig.Type("a");
  rig.Type("\r");
  rig.Type("b");
  rig.Type("\x1b\r");
  rig.Type("draft");
  ASSERT_TRUE(rig.WaitFor("Follow-up: b"));
  rig.Type("\x1b\x1b");  // Esc twice fast is Esc, not Alt+Esc
  ASSERT_TRUE(rig.WaitFor("Interrupted."));
  ASSERT_TRUE(rig.WaitGone("Steering: a"));
  ASSERT_TRUE(rig.WaitFor("> a"));
  EXPECT_TRUE(rig.Has("  draft"));
  ASSERT_TRUE(rig.WaitIdle());
  // The queue, steering first, then the text that was in the box, as blank-line separated
  // paragraphs of one message.
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("got it"));
  EXPECT_TRUE(Contains(rig.Request(1), "a\\n\\nb\\n\\ndraft"));
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// A message that is typed as the run ends is sent or given back, never lost.
MINISWE_TEST(TerminalUiMessageAtTheEndOfARun) {
  const int delays[] = {0, 1, 2, 4, 8, 15};
  for (int delay : delays) {
    Rig rig;
    rig.model.script = {Hang("working"), Text("late reply")};
    rig.Start({"--task=go"});
    ASSERT_TRUE(rig.WaitFor("working"));
    rig.End();
    Settle(base::Milliseconds(delay));
    rig.tty().Type("late message");
    rig.tty().Type("\r");
    // Either the agent took it as steering, or the run had ended and it was the next
    // message: in both cases the model gets it.
    ASSERT_TRUE(rig.WaitFor("late reply"));
    EXPECT_TRUE(Contains(rig.Request(1), "late message"));
    ASSERT_TRUE(rig.WaitIdle());
    rig.Type("\x04");
    ASSERT_TRUE(rig.WaitExit());
    EXPECT_EQ(rig.tty().exit_code(), 0);
    ExpectRestored(rig);
  }
}

// ---------------------------------------------------------------------------------------
// 3. Approval

/// A model that calls a command that would create |marker|; the command is the proof of
/// whether it ran.
struct ApprovalRig {
  ApprovalRig() {
    marker = rig.work.Append("ran.txt");
    rig.model.script = {Calls({Bash("touch " + marker.value())}), Text("all done"),
                        Text("next ok")};
  }
  void Start() { rig.Start({"--task=go"}); }
  bool Ran() { return base::PathExists(marker); }
  bool WaitRan() { return RunUntil([&] { return Ran(); }); }
  bool WaitQuestion() { return rig.WaitFor("Waiting for your approval"); }
  bool WaitBox() { return rig.WaitFor("Run it? Enter = yes, text = no and why"); }
  /// A command that did not run does not show later either.
  bool NeverRan() {
    Settle(base::Milliseconds(300));
    return !Ran();
  }
  Rig rig;
  base::FilePath marker;
};

MINISWE_TEST(TerminalUiEnterWhileTheQuestionAppearsSteers) {
  ApprovalRig a;
  // The user is typing when the model's request is still on its way.
  a.rig.model.script.front() = Calls({Bash("touch " + a.marker.value())});
  a.Start();
  ASSERT_TRUE(a.rig.WaitFor("Working "));
  a.rig.Type("hel");
  ASSERT_TRUE(a.rig.WaitFor("Approval needed"));
  // However long it is quiet, a box with text stays a message box.
  Settle(base::Milliseconds(1000));
  EXPECT_FALSE(a.rig.Has("Run it?"));
  EXPECT_TRUE(a.rig.Has("Approval needed"));
  a.rig.Type("lo");
  a.rig.Type("\r");  // meant for the message
  ASSERT_TRUE(a.rig.WaitFor("Steering: hello"));
  EXPECT_TRUE(a.NeverRan());
  // The box is the question again after 700 ms of quiet, with the message put in the queue.
  ASSERT_TRUE(a.WaitBox());
  EXPECT_TRUE(a.NeverRan());
  a.rig.Type("\x1b");  // Esc stops the run; the queue returns to the box
  ASSERT_TRUE(a.rig.WaitFor("> hello"));
  ASSERT_TRUE(a.rig.WaitIdle());
  EXPECT_TRUE(a.NeverRan());
  a.rig.Type("\x03");
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
  ExpectRestored(a.rig);
}

MINISWE_TEST(TerminalUiEnterSoonAfterTheQuestionDoesNothingLaterApproves) {
  ApprovalRig a;
  a.Start();
  ASSERT_TRUE(a.WaitQuestion());
  const base::TimeTicks seen = base::TimeTicks::Now();
  a.rig.tty().Type("\r");  // at once, in an empty box
  EXPECT_TRUE(a.NeverRan());
  EXPECT_TRUE(a.rig.Has("Waiting for your approval"));
  ASSERT_TRUE(a.WaitBox());
  // It took the time that the rule asks for, and Enter had moved it later.
  EXPECT_TRUE(base::TimeTicks::Now() - seen >= base::Milliseconds(600));
  EXPECT_FALSE(a.Ran());
  a.rig.tty().Type("\r");
  ASSERT_TRUE(a.WaitRan());
  ASSERT_TRUE(a.rig.WaitFor("all done"));
  ASSERT_TRUE(a.rig.WaitIdle());
  EXPECT_EQ(Count(a.rig.tty().Text(), "Run it?"), 0);
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
  ExpectRestored(a.rig);
}

MINISWE_TEST(TerminalUiTextRejectsAndTheModelGetsIt) {
  ApprovalRig a;
  a.Start();
  ASSERT_TRUE(a.WaitBox());
  a.rig.Type("no, use rm");
  a.rig.Type("\r");
  ASSERT_TRUE(a.rig.WaitFor("all done"));
  EXPECT_FALSE(a.Ran());
  EXPECT_TRUE(Contains(a.rig.Request(1),
                       "rejected this call with the following message: no, use rm"));
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
  ExpectRestored(a.rig);
}

MINISWE_TEST(TerminalUiPastesAndPlainKeysNeverApprove) {
  ApprovalRig a;
  a.Start();
  ASSERT_TRUE(a.WaitBox());
  // A paste is text, also when it is only a line end.
  a.rig.Type("\x1b[200~\n\x1b[201~");
  a.rig.Type("\r");  // blank text does not approve either
  EXPECT_TRUE(a.NeverRan());
  a.rig.Type("\x1b[200~line one\nline two\x1b[201~");
  EXPECT_TRUE(a.NeverRan());
  a.rig.Type("\x03");  // clears the answer
  a.rig.Type("\x03");  // stops
  ASSERT_TRUE(a.rig.WaitIdle());
  EXPECT_FALSE(a.Ran());
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
  ExpectRestored(a.rig);
}

MINISWE_TEST(TerminalUiEnterWithOtherBytesNeverApproves) {
  ApprovalRig a;
  a.Start();
  ASSERT_TRUE(a.WaitBox());
  a.rig.tty().Type("\r\r");  // two in one write
  EXPECT_TRUE(a.NeverRan());
  EXPECT_TRUE(a.rig.Has("Run it?"));
  a.rig.tty().Type("\r\x1b[C");  // and with a key after it
  EXPECT_TRUE(a.NeverRan());
  EXPECT_TRUE(a.rig.Has("Run it?"));
  a.rig.tty().Type("\x1b\r");  // Alt+Enter
  EXPECT_TRUE(a.NeverRan());
  Settle(base::Milliseconds(100));
  a.rig.tty().Type("\r");  // alone at last
  ASSERT_TRUE(a.WaitRan());
  ASSERT_TRUE(a.rig.WaitFor("all done"));
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
  ExpectRestored(a.rig);
}

MINISWE_TEST(TerminalUiTabPutsTheDraftAsideAndBringsItBack) {
  ApprovalRig a;
  a.Start();
  ASSERT_TRUE(a.WaitQuestion());
  a.rig.Type("my draft");
  ASSERT_TRUE(a.rig.WaitFor("Approval needed: send or clear your text, or press Tab"));
  a.rig.Type("\t");
  ASSERT_TRUE(a.WaitBox());  // at once, not after 700 ms
  EXPECT_FALSE(a.rig.Has("my draft"));
  a.rig.Type("because");
  a.rig.Type("\r");
  ASSERT_TRUE(a.rig.WaitFor("all done"));
  EXPECT_FALSE(a.Ran());
  EXPECT_TRUE(Contains(a.rig.Request(1), "following message: because"));
  ASSERT_TRUE(a.rig.WaitFor("> my draft"));
  a.rig.Type("\x03");
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
  ExpectRestored(a.rig);
}

// Tab and Enter typed for a word and a message, in the moment the question appears.
MINISWE_TEST(TerminalUiEnterRightAfterTabNeverApproves) {
  ApprovalRig a;
  a.Start();
  ASSERT_TRUE(a.WaitQuestion());
  a.rig.Type("\t");
  a.rig.Type("\r");
  EXPECT_TRUE(a.NeverRan());
  EXPECT_TRUE(a.rig.Has("Run it?"));
  Settle(base::Milliseconds(700));
  a.rig.Type("\r");  // seen by now
  ASSERT_TRUE(a.WaitRan());
  ASSERT_TRUE(a.rig.WaitFor("all done"));
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
}

MINISWE_TEST(TerminalUiQuestionDoesNotBreakAPaste) {
  ApprovalRig a;
  a.rig.model.script.front() = Hang("thinking");
  a.Start();
  ASSERT_TRUE(a.rig.WaitFor("thinking"));
  a.rig.Type("\x1b[200~one\r");  // the first half of a paste
  base::DictValue call =
      base::DictValue()
          .Set("index", 0)
          .Set("id", "call_x")
          .Set("type", "function")
          .Set("function",
               base::DictValue().Set("name", "bash").Set(
                   "arguments", *base::WriteJson(base::DictValue().Set(
                                    "command", "touch " + a.marker.value()))));
  a.rig.model.Chunk(a.rig.Connection(),
                    base::DictValue().Set("tool_calls", base::ListValue().Append(std::move(call))),
                    "tool_calls");
  a.rig.model.server.SendChunk(a.rig.Connection(), "data: [DONE]\n\n");
  a.rig.model.server.EndChunks(a.rig.Connection());
  ASSERT_TRUE(a.WaitQuestion());
  a.rig.Type("two\rthree\x1b[201~");
  ASSERT_TRUE(a.rig.WaitFor("> one\n  two\n  three"));  // in the box, and nothing was sent
  EXPECT_FALSE(a.rig.Has("Steering:"));
  EXPECT_TRUE(a.NeverRan());
}

MINISWE_TEST(TerminalUiLongDirectoryLeavesTheModeOnTheScreen) {
  Rig rig;
  for (int i = 0; i < 6; ++i) rig.work = rig.work.Append("a-long-directory-name");
  CHECK(base::CreateDirectory(rig.work));
  rig.Start({"--yolo"}, Replies::kKitty, {}, 50, 20);
  ASSERT_TRUE(rig.WaitFor("| yolo"));
  EXPECT_TRUE(rig.Has("\n..."));
}

MINISWE_TEST(TerminalUiEscAtTheQuestionReturnsToTheBox) {
  ApprovalRig a;
  a.Start();
  ASSERT_TRUE(a.WaitBox());
  a.rig.Type("\x1b");
  ASSERT_TRUE(a.rig.WaitGone("Run it?"));
  ASSERT_TRUE(a.rig.WaitIdle());
  EXPECT_TRUE(a.NeverRan());
  // The next message works, and the answer to the old question is not taken for it.
  a.rig.model.script = {Text("fresh")};
  a.rig.Type("next");
  a.rig.Type("\r");
  ASSERT_TRUE(a.rig.WaitFor("fresh"));
  EXPECT_FALSE(a.Ran());
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
  ExpectRestored(a.rig);
}

MINISWE_TEST(TerminalUiYoloAnswersTheQuestion) {
  ApprovalRig a;
  a.Start();
  ASSERT_TRUE(a.WaitQuestion());
  a.rig.Type("/y");
  a.rig.Type("\r");
  ASSERT_TRUE(a.WaitRan());
  ASSERT_TRUE(a.rig.WaitFor("Switched to yolo mode."));
  ASSERT_TRUE(a.rig.WaitFor("all done"));
  ASSERT_TRUE(a.rig.WaitFor("| yolo"));
  a.rig.Type("\x04");
  ASSERT_TRUE(a.rig.WaitExit());
  ExpectRestored(a.rig);
}


// A message that was queued when the run ended with an error is in the box again.
MINISWE_TEST(TerminalUiQueueComesBackAfterAnError) {
  Rig rig;
  rig.model.script = {Hang("working")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("working"));
  rig.Type("keep me");
  rig.Type("\x1b\r");
  ASSERT_TRUE(rig.WaitFor("Follow-up: keep me"));
  rig.Fail("boom");  // the program asks again after 2 s, and the empty script refuses
  ASSERT_TRUE(rig.WaitFor("Model error:"));
  ASSERT_TRUE(rig.WaitGone("Follow-up: keep me"));
  ASSERT_TRUE(rig.WaitFor("> keep me"));
  EXPECT_EQ(rig.model.server.requests().size(), static_cast<size_t>(2));
  EXPECT_FALSE(Contains(rig.Request(1), "keep me"));
  // Enter now sends it as the answer to the question for the next message.
  rig.model.script = {Text("recovered")};
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("recovered"));
  EXPECT_TRUE(Contains(rig.Request(2), "keep me"));
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// The questions about new limits use the same gate as an approval.
MINISWE_TEST(TerminalUiLimitQuestionsNeedAQuietBox) {
  Rig rig;
  rig.model.script = {Calls({Bash("true")}), Text("continued")};
  rig.Start({"--task=go", "--yolo", "--step-limit=1"});
  ASSERT_TRUE(rig.WaitFor("Limits exceeded."));
  ASSERT_TRUE(rig.WaitFor("Waiting for your answer"));
  rig.tty().Type("\r");  // meant for nothing: the box is a message box
  Settle(base::Milliseconds(300));
  EXPECT_EQ(rig.model.server.requests().size(), static_cast<size_t>(1));
  ASSERT_TRUE(rig.WaitFor("New step limit:"));
  rig.Type("5");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("New cost limit:"));
  rig.Type("3");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("continued"));
  EXPECT_EQ(rig.model.server.requests().size(), static_cast<size_t>(2));
  EXPECT_TRUE(rig.Has("| yolo"));
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

MINISWE_TEST(TerminalUiEscAtTheLimitQuestionReturnsTheQueue) {
  Rig rig;
  rig.model.script = {Calls({Bash("true")})};
  rig.Start({"--task=go", "--yolo", "--step-limit=1"});
  ASSERT_TRUE(rig.WaitFor("Waiting for your answer"));
  rig.Type("note");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("Steering: note"));
  rig.Type("\x1b");
  ASSERT_TRUE(rig.WaitGone("Steering: note"));
  ASSERT_TRUE(rig.WaitFor("> note"));
  ASSERT_TRUE(rig.WaitGone("Waiting for your answer"));
  rig.Type("\x03");
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// ---------------------------------------------------------------------------------------
// The history of a resumed session, wide characters, bursts and idleness

MINISWE_TEST(TerminalUiResumedSessionSuppliesTheHistory) {
  Rig rig;
  rig.model.script = {Text("first answer"), Text("second answer")};
  rig.Start();
  ASSERT_TRUE(Started(rig));
  rig.Type("remember me");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("first answer"));
  ASSERT_TRUE(rig.WaitIdle());
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());

  rig.Start({"--continue"});
  ASSERT_TRUE(rig.WaitFor("Resumed "));
  ASSERT_TRUE(Started(rig));
  rig.Type("\x1b[A");  // Up in an empty box: the earlier message
  ASSERT_TRUE(rig.WaitFor("> remember me"));
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("second answer"));
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

MINISWE_TEST(TerminalUiWideCharactersAndLongPastes) {
  Rig rig;
  rig.model.script = {Hang("")};
  rig.Start({}, Replies::kKitty, {}, 50, 20);
  ASSERT_TRUE(rig.WaitFor("% of 128k"));
  rig.Type("\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xf0\x9f\x98\x80 wide");  // 日本語😀
  ASSERT_TRUE(rig.WaitFor("> \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xf0\x9f\x98\x80 wide"));
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitRequests(1));
  // Text that wraps in wide characters while it arrives.
  for (int i = 0; i < 6; ++i)
    rig.More("\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xf0\x9f\x98\x80 "
             "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xf0\x9f\x98\x80 "
             "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xf0\x9f\x98\x80 "
             "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xf0\x9f\x98\x80 "
             "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xf0\x9f\x98\x80\n");
  rig.End();
  ASSERT_TRUE(rig.WaitIdle());
  Settle(base::Milliseconds(200));
  int status = 0;
  for (const std::string& line : rig.tty().Lines())
    if (Contains(line, "| confirm") || Contains(line, rig.work.value())) ++status;
  EXPECT_EQ(status, 1);
  // A long paste in many reads.
  rig.model.script = {Text("long ok")};
  const std::string big(30000, 'x');
  rig.Type("\x1b[200~" + big + "\x1b[201~");
  ASSERT_TRUE(rig.WaitFor("[paste #1 30000 chars]"));
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("long ok"));
  EXPECT_TRUE(Contains(rig.Request(1), big));
  for (const std::string& error : rig.tty().screen().errors())
    miniswe::testing::Fail(__FILE__, __LINE__, "the screen model: " + error);
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// However fast the text arrives, it is drawn at most once in 30 ms; idle, nothing at all.
MINISWE_TEST(TerminalUiDrawsAtMostEvery30MillisecondsAndIdlesQuietly) {
  Rig rig;
  rig.model.script = {Hang("start")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("start"));
  Settle(base::Milliseconds(100));
  const auto draws = [&] { return Count(rig.tty().output(), "\x1b[?2026h"); };
  const int before = draws();
  const base::TimeTicks begin = base::TimeTicks::Now();
  for (int i = 0; i < 400; ++i) rig.More("burst " + std::to_string(i) + "\n");
  ASSERT_TRUE(rig.WaitFor("burst 399"));
  const int64_t ms = (base::TimeTicks::Now() - begin).InMilliseconds();
  EXPECT_TRUE(draws() - before <= ms / 30 + 3);
  rig.End();
  ASSERT_TRUE(rig.WaitIdle());
  Settle(base::Milliseconds(200));
  // Nothing ticks when idle.
  const size_t size = rig.tty().output().size();
  Settle(base::Milliseconds(1500));
  EXPECT_EQ(rig.tty().output().size(), size);
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// While it works the line counts the seconds.
MINISWE_TEST(TerminalUiWorkingLineCountsSeconds) {
  Rig rig;
  rig.model.script = {Hang("busy")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("Working 0 s (Esc to stop)"));
  ASSERT_TRUE(rig.WaitFor("Working 1 s (Esc to stop)"));
  rig.Type("\x1b");
  ASSERT_TRUE(rig.WaitIdle());
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// The terminal goes away: the program ends instead of waiting or spinning.
MINISWE_TEST(TerminalUiEndOfInputCancels) {
  Rig rig;
  rig.model.script = {Hang("working")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("working"));
  rig.tty().HangUp();
  ASSERT_TRUE(rig.WaitExit());
  EXPECT_EQ(rig.tty().exit_code(), 130);
}

// ---------------------------------------------------------------------------------------
// 4. Pastes

MINISWE_TEST(TerminalUiLongPasteIsAMarkAndSentInFull) {
  Rig rig;
  rig.model.script = {Text("pasted ok")};
  rig.Start();
  ASSERT_TRUE(Started(rig));
  std::string paste;
  for (int i = 1; i <= 12; ++i) paste += "paste line " + std::to_string(i) + (i < 12 ? "\n" : "");
  rig.Type("\x1b[200~" + paste + "\x1b[201~");
  ASSERT_TRUE(rig.WaitFor("[paste #1 +12 lines]"));
  EXPECT_FALSE(rig.Has("paste line 5"));
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("pasted ok"));
  for (int i = 1; i <= 12; ++i)
    EXPECT_TRUE(Contains(rig.Request(0), "paste line " + std::to_string(i)));
  // A short paste shows as it is, and never sends.
  rig.Type("\x1b[200~one\ntwo\x1b[201~");
  ASSERT_TRUE(rig.WaitFor("  two"));
  EXPECT_EQ(rig.model.server.requests().size(), static_cast<size_t>(1));
  rig.Type("\x03");
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// ---------------------------------------------------------------------------------------
// 5. Ways out

MINISWE_TEST(TerminalUiWaysOut) {
  struct Way {
    const char* name;
    std::function<void(Rig&)> act;
    int expect_code;    ///< -1: ended by a signal
    int expect_signal;
  };
  const Way ways[] = {
      {"SIGTERM", [](Rig& r) { r.tty().Signal(SIGTERM); }, 130, 0},
      {"SIGHUP", [](Rig& r) { r.tty().Signal(SIGHUP); }, 130, 0},
      {"Ctrl+backslash", [](Rig& r) { r.tty().Type("\x1c"); }, 130, 0},
      {"Ctrl+C twice",
       [](Rig& r) {
         r.tty().Type("\x03");
         Settle(base::Milliseconds(60));
         r.tty().Type("\x03");
       },
       0, 0},
      {"SIGINT when idle", [](Rig& r) { r.tty().Signal(SIGINT); }, 0, 0},
      {"a crash", [](Rig& r) { r.tty().Signal(SIGSEGV); }, -1, SIGSEGV},
      {"an abort", [](Rig& r) { r.tty().Signal(SIGABRT); }, -1, SIGABRT},
  };
  for (const Way& way : ways) {
    std::fprintf(stderr, "  way out: %s\n", way.name);
    Rig rig;
    rig.Start();
    ASSERT_TRUE(Started(rig));
    Settle(base::Milliseconds(100));
    way.act(rig);
    ASSERT_TRUE(rig.WaitExit());
    if (way.expect_code >= 0) {
      EXPECT_EQ(rig.tty().exit_code(), way.expect_code);
    } else {
      EXPECT_TRUE(WIFSIGNALED(rig.tty().status()));
      EXPECT_EQ(WTERMSIG(rig.tty().status()), way.expect_signal);
    }
    ExpectRestored(rig);
  }
}

// Also while the agent works: the first Ctrl+C stops it, the second quits.
MINISWE_TEST(TerminalUiControlCStopsThenQuits) {
  Rig rig;
  rig.model.script = {Hang("working")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("Working "));
  rig.tty().Type("\x03");
  ASSERT_TRUE(rig.WaitFor("Interrupted."));
  ASSERT_TRUE(rig.WaitIdle());
  EXPECT_FALSE(rig.tty().exited());
  Settle(base::Milliseconds(600));  // too late for a quit
  rig.tty().Type("\x03");
  ASSERT_TRUE(rig.WaitFor("Press Ctrl+C again to quit"));
  rig.tty().Type("\x03");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// SIGINT from outside while the agent works stops it; the program goes on.
MINISWE_TEST(TerminalUiSigintWhileBusyStops) {
  Rig rig;
  rig.model.script = {Hang("working")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("Working "));
  rig.tty().Signal(SIGINT);
  ASSERT_TRUE(rig.WaitFor("Interrupted."));
  ASSERT_TRUE(rig.WaitIdle());
  EXPECT_FALSE(rig.tty().exited());
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// ---------------------------------------------------------------------------------------
// 6. Ctrl+Z

MINISWE_TEST(TerminalUiSuspendAndContinue) {
  Rig rig;
  rig.model.script = {Text("after fg")};
  rig.Start();
  ASSERT_TRUE(Started(rig));
  Settle(base::Milliseconds(100));
  rig.tty().Type("\x1a");  // Ctrl+Z
  ASSERT_TRUE(rig.WaitUntil([&] { return rig.tty().stopped(); }, "the program to stop"));
  // The shell has a normal terminal while it is stopped.
  EXPECT_TRUE(SameAttributes(rig.tty().initial(), rig.tty().Attributes()));
  ASSERT_TRUE(rig.WaitUntil([&] { return !rig.tty().screen().bracketed_paste(); },
                            "the modes to be undone"));
  EXPECT_EQ(rig.tty().screen().kitty_depth(), 0);
  EXPECT_FALSE(rig.Has("| confirm"));
  rig.tty().Continue();
  ASSERT_TRUE(rig.WaitUntil([&] { return rig.tty().screen().bracketed_paste(); },
                            "the modes to be set again"));
  ASSERT_TRUE(rig.WaitFor("| confirm"));
  EXPECT_FALSE(SameAttributes(rig.tty().initial(), rig.tty().Attributes()));
  rig.Type("work please");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("after fg"));
  ASSERT_TRUE(rig.WaitIdle());
  // And once more, with SIGTSTP from outside.
  rig.tty().Signal(SIGTSTP);
  ASSERT_TRUE(rig.WaitUntil([&] { return rig.tty().stopped(); }, "the second stop"));
  EXPECT_TRUE(SameAttributes(rig.tty().initial(), rig.tty().Attributes()));
  rig.tty().Continue();
  ASSERT_TRUE(rig.WaitUntil([&] { return rig.tty().screen().bracketed_paste(); },
                            "the modes again"));
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  EXPECT_EQ(rig.tty().exit_code(), 0);
  ExpectRestored(rig);
}

// ---------------------------------------------------------------------------------------
// 7. Resize while text arrives

MINISWE_TEST(TerminalUiResizeWhileTextArrives) {
  Rig rig;
  rig.model.script = {Hang("")};
  rig.Start({}, Replies::kKitty, {}, 100, 30);
  ASSERT_TRUE(Started(rig));
  rig.Type("go");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitRequests(1));
  struct Size {
    int columns;
    int rows;
  };
  const Size sizes[] = {{70, 24}, {50, 30}, {90, 20}, {45, 26}, {120, 30}, {60, 12}};
  const int lines = 48;
  for (int i = 1; i <= lines; ++i) {
    char line[200];
    std::snprintf(line, sizeof(line),
                  "line %02d: the quick brown fox jumps over the lazy dog, again and again\n", i);
    rig.More(line);
    if (i % 6 == 0) {
      Settle(base::Milliseconds(40));
      const Size& size = sizes[(i / 6 - 1) % 6];
      rig.tty().Resize(size.columns, size.rows);
    }
    Settle(base::Milliseconds(12));
  }
  rig.End();
  ASSERT_TRUE(rig.WaitIdle());
  Settle(base::Milliseconds(300));
  // Each line of the conversation is there once, in order.
  const std::vector<std::string> shown = rig.tty().Lines();
  int next = 1;
  for (const std::string& line : shown) {
    char expected[16];
    std::snprintf(expected, sizeof(expected), "line %02d:", next);
    if (line.rfind(expected, 0) == 0) ++next;
    else if (line.rfind("line ", 0) == 0) {
      miniswe::testing::Fail(__FILE__, __LINE__, "out of order or doubled: " + line);
    }
  }
  EXPECT_EQ(next, lines + 1);
  // The block is whole: one box, one pair of status lines.
  int boxes = 0;
  int status1 = 0;
  int status2 = 0;
  for (const std::string& line : shown) {
    if (line == ">") ++boxes;
    if (Contains(line, "| confirm")) ++status1;
    if (Contains(line, "out 0  context ")) ++status2;
  }
  EXPECT_EQ(boxes, 1);
  EXPECT_EQ(status1, 1);
  EXPECT_EQ(status2, 1);
  for (const std::string& error : rig.tty().screen().errors())
    miniswe::testing::Fail(__FILE__, __LINE__, "the screen model: " + error);
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

// ---------------------------------------------------------------------------------------
// 8. The plain mode

MINISWE_TEST(TerminalUiPlainModeIsAsBefore) {
  struct Case {
    const char* name;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    int columns;
    int rows;
  };
  const Case cases[] = {
      {"--plain", {"--plain", "--task=hello"}, {}, 100, 30},
      {"TERM=dumb", {"--task=hello"}, {{"TERM", "dumb"}}, 100, 30},
      {"a small window", {"--task=hello"}, {}, 30, 8},
  };
  for (const Case& c : cases) {
    std::fprintf(stderr, "  plain: %s\n", c.name);
    Rig rig;
    rig.model.script = {Text("plain reply")};
    rig.Start(c.args, Replies::kKitty, c.env, c.columns, c.rows);
    ASSERT_TRUE(rig.WaitFor("plain reply"));
    ASSERT_TRUE(rig.WaitFor("\n>"));  // the old prompt, a line at a time
    rig.Type("\r");                   // an empty line ends it
    ASSERT_TRUE(rig.WaitExit());
    EXPECT_EQ(rig.tty().exit_code(), 0);
    EXPECT_FALSE(Contains(rig.tty().output(), "\x1b[?2004h"));
    EXPECT_FALSE(Contains(rig.tty().output(), "\x1b[>1u"));
    EXPECT_FALSE(Contains(rig.tty().output(), "\x1b[c"));
    EXPECT_FALSE(Contains(rig.tty().output(), "\x1b[?2026h"));
    ExpectRestored(rig);
  }
  {
    // Without a task the old question is asked.
    Rig rig;
    rig.Start({"--plain"});
    ASSERT_TRUE(rig.WaitFor("What do you want to do?"));
    rig.Type("\r");
    ASSERT_TRUE(rig.WaitExit());
    EXPECT_EQ(rig.tty().exit_code(), 2);
  }
  {
    // --exit-immediately: no questions at all.
    Rig rig;
    rig.model.script = {Text("only reply")};
    rig.Start({"--exit-immediately", "--task=hello"});
    ASSERT_TRUE(rig.WaitExit());
    EXPECT_EQ(rig.tty().exit_code(), 0);
    EXPECT_TRUE(rig.Has("only reply"));
    EXPECT_FALSE(Contains(rig.tty().output(), "\x1b[?2004h"));
    ExpectRestored(rig);
  }
}

// ---------------------------------------------------------------------------------------
// 9. Commands that need an idle agent

MINISWE_TEST(TerminalUiCompactIsRefusedWhileBusy) {
  Rig rig;
  rig.model.script = {Hang("working"), Text("fine")};
  rig.Start({"--task=go"});
  ASSERT_TRUE(rig.WaitFor("Working "));
  rig.Type("/compact");
  rig.Type("\r");
  ASSERT_TRUE(rig.WaitFor("/compact and /new work only when the agent is idle."));
  EXPECT_TRUE(rig.Has("> /compact"));  // still in the box
  rig.End();
  ASSERT_TRUE(rig.WaitIdle());
  rig.Type("\x03");
  rig.Type("\x04");
  ASSERT_TRUE(rig.WaitExit());
  ExpectRestored(rig);
}

}  // namespace
