// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The expected observation and format-error texts were rendered with Python Jinja from
/// mini-swe-agent's config/mini.yaml.

#include <map>
#include <string>

#include "miniswe/cli/dotenv.h"
#include "miniswe/cli/line_editor.h"
#include "miniswe/cli/view.h"
#include "miniswe/harness/common/sanitize.h"
#include "miniswe/harness/common/shell_command.h"
#include "miniswe/harness/common/user_io.h"
#include "miniswe/harness/mini/interactive_agent.h"
#include "miniswe/terminal/style.h"
#include "tests/test_util.h"

using namespace miniswe;
using namespace miniswe::harness;
using namespace miniswe::mini;

namespace {
CommandOutput Output(std::string text, int code, std::string info = "") {
  CommandOutput o;
  o.output = std::move(text);
  o.returncode = code;
  o.exception_info = std::move(info);
  return o;
}
openai::ToolCall Call(std::string name, std::string args, std::string id = "c1") {
  openai::ToolCall call;
  call.id = std::move(id);
  call.name = std::move(name);
  call.arguments = std::move(args);
  return call;
}
}  // namespace

MINISWE_TEST(ObservationMatchesUpstream) {
  EXPECT_EQ(FormatObservation(Output("a<b>&'c\"\\\n\t\xc3\xa9\xf0\x9f\x98\x80\x1b\x7f\n", 1)),
            std::string("{\n  \"returncode\": 1,\n  \"output\": \"a\\u003cb\\u003e\\u0026\\u0027c"
                        "\\\"\\\\\\n\\t\\u00e9\\ud83d\\ude00\\u001b\\u007f\\n\"\n}"));
  EXPECT_EQ(FormatObservation(Output("", -1, "action was not executed")),
            std::string("{\n  \"returncode\": -1,\n  \"output\": \"\", \"exception_info\": "
                        "\"action was not executed\"\n}"));
}

MINISWE_TEST(LongObservationKeepsHeadAndTailByCharacter) {
  std::string text;
  for (int i = 0; i < 5000; ++i) text += "\xc3\xa9";
  text += "mid" + std::string(5000, 'z');
  const std::string s = FormatObservation(Output(text, 0));
  EXPECT_EQ(s.size(), size_t{35117});  // the length Jinja produces
  EXPECT_TRUE(s.find("\"elided_chars\": 3,\n  \"warning\": \"Output too long.\"\n}") !=
              std::string::npos);
  EXPECT_TRUE(s.find("mid") == std::string::npos);
}

MINISWE_TEST(FormatErrorTexts) {
  const std::string general = FormatErrorMessage("Unknown tool 'x'.", true, "tool_calls");
  EXPECT_TRUE(general.starts_with("Tool call error:\n\n<error>\nUnknown tool 'x'.\n</error>\n\n"));
  EXPECT_TRUE(general.ends_with("`echo COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT`\nwithout any other command."));
  EXPECT_TRUE(FormatErrorMessage("e", false, "length").starts_with(
      "Your previous response reached the output token limit (finish_reason=length)"));
}

MINISWE_TEST(ToolCallsAreAllValidOrNoneRuns) {
  auto good = ParseToolcallActions({Call("bash", R"({"command":"ls"})")});
  ASSERT_TRUE(good.has_value());
  EXPECT_EQ(good->at(0).command, std::string("ls"));
  EXPECT_EQ(good->at(0).tool_call_id, std::optional<std::string>("c1"));
  EXPECT_FALSE(ParseToolcallActions({}).has_value());
  EXPECT_FALSE(ParseToolcallActions({Call("bash", "{\"command\":")}).has_value());
  EXPECT_FALSE(ParseToolcallActions({Call("python", R"({"command":"ls"})")}).has_value());
  EXPECT_FALSE(ParseToolcallActions({Call("bash", R"({"command":1})")}).has_value());
  EXPECT_FALSE(ParseToolcallActions({Call("bash", R"({"command":"ls"})", "")}).has_value());
  EXPECT_FALSE(ParseToolcallActions({Call("bash", R"({"command":"ls"})"),
                                     Call("bash", "{}", "c2")}).has_value());
}

MINISWE_TEST(SubmissionNeedsMarkerOnFirstLineAndSuccess) {
  const std::string marker = "COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT";
  EXPECT_EQ(SubmissionFrom(Output("\n  " + marker + " \npatch\nmore\n", 0)),
            std::optional<std::string>("patch\nmore\n"));
  EXPECT_EQ(SubmissionFrom(Output(marker, 0)), std::optional<std::string>(""));
  EXPECT_FALSE(SubmissionFrom(Output(marker + "\n", 1)).has_value());
  EXPECT_FALSE(SubmissionFrom(Output("x\n" + marker + "\n", 0)).has_value());
}

MINISWE_TEST(OutputBecomesValidUtf8WithUnixNewlines) {
  EXPECT_EQ(DecodeOutput("a\r\nb\rc\xff"), std::string("a\nb\nc\xef\xbf\xbd"));
}

MINISWE_TEST(TemplatesAreJinjaAndStrict) {
  auto ok = RenderTemplate("do {{task}}{% if system == \"Linux\" %} on {{ system }}{% endif %}!\n",
                           {{"task", "{{x}} {% y %}"}, {"system", "Linux"}});
  ASSERT_TRUE(ok.has_value());
  EXPECT_EQ(*ok, std::string("do {{x}} {% y %} on Linux!"));  // values are not re-rendered
  auto unknown = RenderTemplate("{{nope}}", {});
  ASSERT_TRUE(!unknown.has_value());
  EXPECT_TRUE(unknown.error().find("nope") != std::string::npos);
  EXPECT_FALSE(RenderTemplate("{% for x in [1] %}{{ nope }}{% endfor %}", {}).has_value());
  EXPECT_FALSE(RenderTemplate("{% if %}", {}).has_value());
}

MINISWE_TEST(UpstreamPromptsRender) {
  std::map<std::string, std::string> variables = {
      {"task", "fix it"}, {"system", "Linux"}, {"release", "r"},
      {"version", "v"},   {"machine", "m"}};
  auto linux_prompt = RenderTemplate(kDefaultInstanceTemplate, variables);
  ASSERT_TRUE(linux_prompt.has_value());
  EXPECT_TRUE(linux_prompt->find("Please solve this issue: fix it\n") == 0);
  EXPECT_TRUE(linux_prompt->find("{%") == std::string::npos);
  variables["system"] = "Darwin";
  auto mac_prompt = RenderTemplate(kDefaultInstanceTemplate, variables);
  ASSERT_TRUE(mac_prompt.has_value());
  EXPECT_TRUE(mac_prompt->size() > linux_prompt->size());
  EXPECT_TRUE(RenderTemplate(kDefaultSystemTemplate, {}).has_value());
}

MINISWE_TEST(TerminalOutputCannotHideCharacters) {
  EXPECT_EQ(SanitizeForTerminal("rm -rf x\rls\x1b[2K\n\tok \xe2\x80\xae"),
            std::string("rm -rf x\\u000dls\\u001b[2K\n\tok \\u202e"));
  EXPECT_EQ(SanitizeForTerminal("ls\r\n"), std::string("ls\\u000d\n"));
}

MINISWE_TEST(CommandOutputLosesOnlyLineEndsAndColors) {
  EXPECT_EQ(SanitizeOutput("a\r\n\r\nb\r\r\nc\r"), std::string("a\n\nb\nc"));
  EXPECT_EQ(SanitizeOutput("\x1b[01;31m\x1b[Kerror\x1b[m\x1b[K: \x1b[38:5:1mx\x1b[0m\n"),
            std::string("error: x\n"));
  // What could cover or hide text stays visible, and so does a sequence without an end.
  EXPECT_EQ(SanitizeOutput("10%\r20%\n"), std::string("10%\\u000d20%\n"));
  EXPECT_EQ(SanitizeOutput("\x1b[2J\x1b[1A\x1b[?25l\x1b]0;t\x07"),
            std::string("\\u001b[2J\\u001b[1A\\u001b[?25l\\u001b]0;t\\u0007"));
  EXPECT_EQ(SanitizeOutput("x\x1b[31"), std::string("x\\u001b[31"));
  EXPECT_EQ(SanitizeOutput("\r\x1b[31mred"), std::string("\\u000dred"));
  EXPECT_EQ(SanitizeOutput(""), std::string(""));
}

MINISWE_TEST(DotenvLines) {
  std::map<std::string, std::string> v = {{"KEPT", "first"}};
  cli::ParseDotenv(
      "# c\r\nexport A=1\r\n B = two words  # note\nC=\"q # x\" # note\nD='s'\nE=\n"
      "F=\"open\nnoequals\nG=a#b\nKEPT=second\nA=again",
      v);
  const std::map<std::string, std::string> expected = {
      {"A", "1"}, {"B", "two words"}, {"C", "q # x"}, {"D", "s"},
      {"E", ""},  {"G", "a#b"},       {"KEPT", "first"}};
  EXPECT_TRUE(v == expected);
}

namespace {
/// Feeds |keys| and returns what was written to the terminal.
std::string Type(cli::LineEditor& editor, const std::string& keys) {
  std::string echo;
  for (unsigned char c : keys) editor.Feed(c, echo);
  return echo;
}
}  // namespace

MINISWE_TEST(LineEditorErasesWideCharacters) {
  cli::LineEditor editor(2, 80);
  Type(editor, "给我讲个");
  // Back to the start of the input, clear, rewrite, cursor after the third character.
  EXPECT_EQ(Type(editor, "\x7f"), std::string("\r\x1b[2C\x1b[J给我讲\r\x1b[8C"));
  Type(editor, "笑话");
  EXPECT_EQ(editor.line(), std::string("给我讲笑话"));
}

MINISWE_TEST(LineEditorCursorMovement) {
  cli::LineEditor editor(2, 80);
  Type(editor, "中文ab");
  EXPECT_EQ(Type(editor, "\x1b[D\x1b[D\x1b[D"), std::string("\r\x1b[7C\r\x1b[6C\r\x1b[4C"));
  Type(editor, "X");  // before 文
  EXPECT_EQ(editor.line(), std::string("中X文ab"));
  Type(editor, "\x1b[3~");  // Delete
  EXPECT_EQ(editor.line(), std::string("中Xab"));
  Type(editor, "\x1b[H<\x1b[F>");
  EXPECT_EQ(editor.line(), std::string("<中Xab>"));
  Type(editor, "\x01\x1b[C\x06" "1\x02\x04\x05" "2\x1bOD\x1bOD\x0b");
  EXPECT_EQ(editor.line(), std::string("<中Xab"));
  Type(editor, "\x1b[D\x15");  // Ctrl+U removes what is before the cursor
  EXPECT_EQ(editor.line(), std::string("b"));
}

MINISWE_TEST(LineEditorKeys) {
  cli::LineEditor editor(0, 80);
  Type(editor, "one two  \x17");
  EXPECT_EQ(editor.line(), std::string("one "));
  Type(editor, "\x1b[A\x1b[B\x1b[5~\x07x\ty");  // Up, Down, PageUp, BEL are not text
  EXPECT_EQ(editor.line(), std::string("one x y"));
  Type(editor, "\x15" "ok\xff\xc3z");  // invalid and truncated UTF-8 is dropped
  EXPECT_EQ(editor.line(), std::string("okz"));
  std::string echo;
  EXPECT_TRUE(editor.Feed(0x04, echo) == cli::LineEditor::State::kEditing);
  EXPECT_TRUE(editor.Feed('\n', echo) == cli::LineEditor::State::kDone);
  cli::LineEditor empty(0, 80);
  EXPECT_TRUE(empty.Feed(0x04, echo) == cli::LineEditor::State::kEndOfInput);
}

MINISWE_TEST(LineEditorAcrossWrappedRows) {
  cli::LineEditor editor(2, 7);  // "> " then 5 columns: two wide characters fit
  EXPECT_EQ(Type(editor, "中文字"), std::string("中文\r\n字"));
  EXPECT_EQ(Type(editor, "\x1b[D\x1b[D"), std::string("\r\x1b[1A\r\x1b[4C"));
  Type(editor, "\x05\x7f");
  EXPECT_EQ(editor.line(), std::string("中文"));
}

MINISWE_TEST(Terminal_ColorOnlyWhereItCanShow) {
  EXPECT_TRUE(terminal::UseColor(true, nullptr, "xterm"));
  EXPECT_TRUE(terminal::UseColor(true, "", nullptr));
  EXPECT_FALSE(terminal::UseColor(false, nullptr, "xterm"));
  EXPECT_FALSE(terminal::UseColor(true, "1", "xterm"));
  EXPECT_FALSE(terminal::UseColor(true, nullptr, "dumb"));
}

MINISWE_TEST(Terminal_StylesAndRule) {
  const terminal::Style on(true);
  const terminal::Style off(false);
  EXPECT_EQ(on.Paint("a", terminal::Color::kGreen), std::string("\x1b[32ma\x1b[0m"));
  EXPECT_EQ(on.Bold("a", terminal::Color::kRed), std::string("\x1b[1;31ma\x1b[0m"));
  EXPECT_EQ(on.Rule(2), std::string("\x1b[2m\u2500\u2500\x1b[0m\n"));
  EXPECT_EQ(off.Bold("a", terminal::Color::kRed), std::string("a"));
  EXPECT_EQ(off.Rule(80), std::string());
}

/// Without color the screen is exactly what it was before there were styles.
MINISWE_TEST(View_PlainAndColored) {
  const terminal::Style off(false);
  const terminal::Style on(true);
  Display step{Display::Kind::kStep, "step:", "body"};
  EXPECT_EQ(cli::View(step, off, 80), std::string("\nstep:\nbody\n"));
  EXPECT_EQ(cli::View(step, on, 1),
            std::string("\n\x1b[2m\u2500\x1b[0m\n\x1b[1;31mstep:\x1b[0m\nbody\n"));
  Display message{Display::Kind::kMessage, "Tool:", "out"};
  EXPECT_EQ(cli::View(message, on, 80), std::string("\n\x1b[1;32mTool:\x1b[0m\nout\n"));
  Display notice{Display::Kind::kNotice, "", "Switched.\n"};
  EXPECT_EQ(cli::View(notice, on, 80), std::string("Switched.\n"));
  for (const char* prompt : {"> ", "Run it?\n> ", "\n\nInterrupted.\n> ", "New step limit: "})
    EXPECT_EQ(cli::ViewPrompt(prompt, off), std::string(prompt));
  EXPECT_EQ(cli::ViewPrompt("Run?\n> ", on),
            std::string("\x1b[33mRun?\x1b[0m\n\x1b[1;33m> \x1b[0m"));
}
