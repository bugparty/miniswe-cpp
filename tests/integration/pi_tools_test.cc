// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The tools of the pi port on real files and commands.

#include <sys/stat.h>
#include <unistd.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "miniswe/environment/local/local_environment.h"
#include "miniswe/harness/pi/tool.h"
#include "miniswe/harness/pi/tools/bash_tool.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

using namespace miniswe;
using namespace miniswe::pi;
using miniswe::testing::Poke;
using miniswe::testing::RunUntil;

namespace {

bool Has(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

struct Call {
  std::unique_ptr<ToolExecution> execution;
  std::optional<ToolResult> result;
  std::vector<std::string> updates;
};

struct Tools {
  Tools() {
    CHECK(dir.CreateUniqueTempDir());
    command.working_directory = dir.GetPath();
    tools = CreateCodingTools(&env, command, "/nonexistent-home");
  }

  Tool& Get(const std::string& name) {
    for (auto& tool : tools)
      if (tool->name() == name) return *tool;
    CHECK(false);
  }
  std::unique_ptr<Call> Start(Tool& tool, base::DictValue arguments) {
    auto call = std::make_unique<Call>();
    auto checked = CheckArguments(tool, *base::WriteJson(arguments));
    if (!checked.has_value()) {
      call->result = ErrorResult(checked.error());
      return call;
    }
    call->execution = tool.Execute(
        std::move(*checked),
        base::BindRepeating([](Call* c, const std::string& text) { c->updates.push_back(text); },
                            base::Unretained(call.get())),
        base::BindOnce(
            [](Call* c, ToolResult result) {
              c->result = std::move(result);
              Poke();
            },
            base::Unretained(call.get())));
    EXPECT_FALSE(call->result.has_value());  // never synchronously
    return call;
  }
  ToolResult Run(const std::string& name, base::DictValue arguments) {
    auto call = Start(Get(name), std::move(arguments));
    RunUntil([&] { return call->result.has_value(); });
    return call->result.value_or(ToolResult{"TEST TIMEOUT", true});
  }
  ToolResult Bash(const std::string& text) {
    return Run("bash", base::DictValue().Set("command", text));
  }
  ToolResult Edit(const std::string& path, const std::string& from, const std::string& to) {
    return Run("edit", base::DictValue().Set("path", path).Set(
                           "edits", base::ListValue().Append(
                                        base::DictValue().Set("oldText", from).Set("newText", to))));
  }
  ToolResult Read(const std::string& path) {
    return Run("read", base::DictValue().Set("path", path));
  }

  base::FilePath Path(const std::string& name) { return dir.GetPath().Append(name); }
  void Put(const std::string& name, const std::string& content) {
    CHECK(base::WriteFile(Path(name), content));
  }
  std::string Content(const std::string& name) {
    std::string content;
    return base::ReadFileToString(Path(name), &content) ? content : "UNREADABLE";
  }

  base::ScopedTempDir dir;
  environment::LocalEnvironment env;
  environment::CommandRequest command;
  std::vector<std::unique_ptr<Tool>> tools;
};

std::string NumberedLines(int count) {
  std::string out;
  for (int i = 1; i <= count; ++i) out += (i > 1 ? "\n" : "") + ("Line " + std::to_string(i));
  return out;
}

/// The path after |label| in a result that ends in "...: <path>]" or continues after "]".
std::string SavedPath(const std::string& text, const std::string& label) {
  const size_t start = text.find(label);
  if (start == std::string::npos) return "";
  const size_t from = start + label.size();
  return text.substr(from, text.find(']', from) - from);
}

}  // namespace

MINISWE_TEST(Tools_ReadWholeFileAndRanges) {
  Tools t;
  t.Put("a.txt", "Hello, world!\nLine 2\nLine 3");
  ToolResult whole = t.Read("a.txt");
  EXPECT_EQ(whole.text, std::string("Hello, world!\nLine 2\nLine 3"));
  EXPECT_FALSE(whole.is_error);

  t.Put("b.txt", NumberedLines(100));
  auto range = [&](int offset, int limit) {
    return t.Run("read", base::DictValue().Set("path", "b.txt").Set("offset", offset).Set("limit", limit))
        .text;
  };
  EXPECT_EQ(range(41, 2), std::string("Line 41\nLine 42\n\n[58 more lines in file. Use offset=43 to continue.]"));
  EXPECT_EQ(range(99, 2), std::string("Line 99\nLine 100"));
  ToolResult past = t.Run("read", base::DictValue().Set("path", "b.txt").Set("offset", 101));
  EXPECT_TRUE(past.is_error);
  EXPECT_EQ(past.text, std::string("Offset 101 is beyond end of file (100 lines total)"));
  EXPECT_EQ(t.Run("read", base::DictValue().Set("path", "b.txt").Set("offset", 1e300)).is_error, true);
}

MINISWE_TEST(Tools_ReadSaysHowToContinue) {
  Tools t;
  t.Put("lines.txt", NumberedLines(2500));
  ToolResult lines = t.Read("lines.txt");
  EXPECT_TRUE(Has(lines.text, "Line 2000\n\n[Showing lines 1-2000 of 2500. Use offset=2001 to continue.]"));
  EXPECT_FALSE(Has(lines.text, "Line 2001"));

  std::string wide;
  for (int i = 0; i < 500; ++i) wide += std::string(200, 'x') + "\n";
  t.Put("wide.txt", wide);
  ToolResult bytes = t.Read("wide.txt");
  EXPECT_TRUE(Has(bytes.text, "[Showing lines 1-254 of 501 (50.0KB limit). Use offset=255 to continue.]"));

  t.Put("one.txt", std::string(60 * 1024, 'x') + "\nnext");
  EXPECT_EQ(t.Read("one.txt").text,
            std::string("[Line 1 is 60.0KB, exceeds 50.0KB limit. Use bash: sed -n '1p' one.txt | "
                        "head -c 51200]"));
}

MINISWE_TEST(Tools_ReadUnusualFiles) {
  Tools t;
  EXPECT_TRUE(Has(t.Read("missing.txt").text, "ENOENT: no such file or directory, open '"));
  EXPECT_TRUE(Has(t.Read(".").text, "EISDIR"));
  t.Put("latin.txt", "caf\xE9\n");
  EXPECT_EQ(t.Read("latin.txt").text, std::string("caf\xEF\xBF\xBD\n"));
  t.Put("empty.txt", "");
  EXPECT_EQ(t.Read("empty.txt").text, std::string());
  t.Put("image.txt", std::string("\x89PNG\r\n\x1A\n\0\0", 10));
  EXPECT_TRUE(Has(t.Read("image.txt").text, "Read image file [image/png]"));
  t.Put("notes.bmp", "BMW drivers, a study of 26 bytes or more\n");
  EXPECT_TRUE(Has(t.Read("notes.bmp").text, "BMW drivers"));
  // A file that reports size 0 but has content.
  EXPECT_TRUE(Has(t.Read("/proc/self/status").text, "Name:"));
}

MINISWE_TEST(Tools_FilesThatCouldBlockAreRefused) {
  Tools t;
  ASSERT_TRUE(mkfifo(t.Path("fifo").value().c_str(), 0600) == 0);
  for (const char* path : {"fifo", "/dev/zero"}) {
    ToolResult read = t.Read(path);
    EXPECT_TRUE(read.is_error);
    EXPECT_TRUE(Has(read.text, "Not a regular file"));
  }
  EXPECT_TRUE(Has(t.Edit("fifo", "a", "b").text, "Not a regular file"));
  ToolResult write = t.Run("write", base::DictValue().Set("path", "fifo").Set("content", "x"));
  EXPECT_TRUE(write.is_error);
  EXPECT_TRUE(Has(write.text, "Not a regular file"));
}

MINISWE_TEST(Tools_WriteCreatesParentsAndReplaces) {
  Tools t;
  auto write = [&](const std::string& path, const std::string& content) {
    return t.Run("write", base::DictValue().Set("path", path).Set("content", content));
  };
  EXPECT_EQ(write("x/y/z.txt", "long content").text, std::string("Successfully wrote to x/y/z.txt"));
  EXPECT_EQ(write("x/y/z.txt", "short").is_error, false);
  EXPECT_EQ(t.Content("x/y/z.txt"), std::string("short"));
  EXPECT_TRUE(Has(write("x/y/z.txt/under", "x").text, "ENOTDIR"));
  // An existing file keeps its mode, and a link stays a link.
  t.Put("run.sh", "old");
  ASSERT_TRUE(chmod(t.Path("run.sh").value().c_str(), 0755) == 0);
  ASSERT_TRUE(symlink("run.sh", t.Path("link").value().c_str()) == 0);
  EXPECT_FALSE(write("link", "new").is_error);
  EXPECT_EQ(t.Content("run.sh"), std::string("new"));
  EXPECT_TRUE(base::IsLink(t.Path("link")));
  int mode = 0;
  ASSERT_TRUE(base::GetPosixFilePermissions(t.Path("run.sh"), &mode));
  EXPECT_EQ(mode, 0755);
}

MINISWE_TEST(Tools_PathsWithANulByteAreRefused) {
  Tools t;
  t.Put("a.txt", "keep\n");
  const std::string path("a.txt\0junk", 10);
  for (ToolResult result : {t.Read(path), t.Edit(path, "keep", "lost"),
                            t.Run("write", base::DictValue().Set("path", path).Set("content", "x"))}) {
    EXPECT_TRUE(result.is_error);
    EXPECT_TRUE(Has(result.text, "NUL byte"));
  }
  EXPECT_EQ(t.Content("a.txt"), std::string("keep\n"));
}

MINISWE_TEST(Tools_ReadSizesALongLineAsItWouldBeShown) {
  Tools t;
  // Every byte that is not UTF-8 is shown as U+FFFD, three bytes.
  t.Put("bad.txt", std::string(20000, '\xff') + "\nnext");
  EXPECT_TRUE(Has(t.Read("bad.txt").text, "[Line 1 is 58.6KB, exceeds 50.0KB limit."));
}

MINISWE_TEST(Tools_EditFile) {
  Tools t;
  t.Put("a.txt", "Hello, world!");
  EXPECT_EQ(t.Edit("a.txt", "world", "testing").text,
            std::string("Successfully replaced 1 block(s) in a.txt."));
  EXPECT_EQ(t.Content("a.txt"), std::string("Hello, testing!"));
  EXPECT_EQ(t.Edit("gone.txt", "a", "b").text,
            std::string("Could not edit file: gone.txt. Error code: ENOENT."));

  // If one of several edits fails, nothing is written.
  t.Put("b.txt", "alpha\nbeta\n");
  ToolResult partial = t.Run(
      "edit",
      base::DictValue().Set("path", "b.txt").Set(
          "edits",
          base::ListValue()
              .Append(base::DictValue().Set("oldText", "alpha").Set("newText", "ALPHA"))
              .Append(base::DictValue().Set("oldText", "missing").Set("newText", "x"))));
  EXPECT_TRUE(partial.is_error);
  EXPECT_EQ(t.Content("b.txt"), std::string("alpha\nbeta\n"));

  if (geteuid() != 0) {
    ASSERT_TRUE(chmod(t.Path("b.txt").value().c_str(), 0444) == 0);
    EXPECT_TRUE(Has(t.Edit("b.txt", "alpha", "x").text, "Error code: EACCES."));
  }
  ToolResult none = t.Run("edit", base::DictValue().Set("path", "a.txt").Set("edits", base::ListValue()));
  EXPECT_TRUE(Has(none.text, "edits must contain at least one replacement"));
}

MINISWE_TEST(Tools_EditKeepsBytesThatAreNotUtf8) {
  Tools t;
  t.Put("latin.txt", "caf\xE9 one\r\ntwo \xFF\r\n");
  EXPECT_FALSE(t.Edit("latin.txt", "one", "1").is_error);
  EXPECT_EQ(t.Content("latin.txt"), std::string("caf\xE9 1\r\ntwo \xFF\r\n"));
  // Also when the text is only found loosely.
  t.Put("quotes.txt", "keep \xE9\nsay \xE2\x80\x9Chi\xE2\x80\x9D\n");
  EXPECT_FALSE(t.Edit("quotes.txt", "say \"hi\"", "say bye").is_error);
  EXPECT_EQ(t.Content("quotes.txt"), std::string("keep \xE9\nsay bye\n"));
}

MINISWE_TEST(Tools_EditsOfOneFileRunInOrder) {
  Tools t;
  t.Put("n.txt", "0");
  std::vector<std::unique_ptr<Call>> calls;
  for (int i = 0; i < 50; ++i) {
    calls.push_back(t.Start(
        t.Get("edit"),
        base::DictValue()
            .Set("path", i % 2 ? "n.txt" : "./n.txt")
            .Set("edits", base::ListValue().Append(base::DictValue()
                                                       .Set("oldText", std::to_string(i))
                                                       .Set("newText", std::to_string(i + 1))))));
  }
  ASSERT_TRUE(RunUntil([&] {
    for (auto& call : calls)
      if (!call->result) return false;
    return true;
  }));
  EXPECT_EQ(t.Content("n.txt"), std::string("50"));
}

MINISWE_TEST(Tools_ArgumentsAreCheckedAndRepaired) {
  Tools t;
  auto check = [&](const std::string& tool, const std::string& json) {
    auto result = CheckArguments(t.Get(tool), json);
    return result.has_value() ? *base::WriteJson(*result) : result.error();
  };
  EXPECT_EQ(check("bash", R"({"command":"ls","timeout":"5"})"),
            std::string(R"({"command":"ls","timeout":5.0})"));
  EXPECT_EQ(check("bash", R"({"command":"ls","timeout":null})"), std::string(R"({"command":"ls"})"));
  EXPECT_TRUE(check("bash", "{}").starts_with(
      "Validation failed for tool \"bash\":\n  - command: missing\n\nReceived arguments:\n{"));
  EXPECT_TRUE(Has(check("bash", R"({"command":{}})"), "  - command: expected string, got object"));
  EXPECT_TRUE(Has(check("bash", R"({"command":null})"), "expected string, got null"));
  EXPECT_TRUE(Has(check("bash", ""), "command: missing"));
  EXPECT_TRUE(check("bash", "{\"command\": \"l").starts_with("Invalid arguments for tool \"bash\": "));
  EXPECT_TRUE(Has(check("bash", "[1]"), "Tool arguments must be a JSON object"));

  const std::string edit = R"({"edits":[{"newText":"b","oldText":"a"}],"path":"f"})";
  EXPECT_EQ(check("edit", edit), edit);
  EXPECT_EQ(check("edit", R"({"path":"f","oldText":"a","newText":"b"})"), edit);
  EXPECT_EQ(check("edit", R"({"path":"f","edits":{"oldText":"a","newText":"b"}})"), edit);
  EXPECT_EQ(check("edit", R"({"path":"f","edits":"[{\"oldText\":\"a\",\"newText\":\"b\"}]"})"), edit);
  EXPECT_TRUE(Has(check("edit", R"({"path":"f","edits":[{"oldText":"a"}]})"), "edits.0.newText: missing"));
  // One edit as an object and another at the top: neither is lost.
  const std::string both =
      R"({"edits":[{"newText":"b","oldText":"a"},{"newText":"d","oldText":"c"}],"path":"f"})";
  EXPECT_EQ(check("edit", R"({"path":"f","edits":{"oldText":"a","newText":"b"},"oldText":"c","newText":"d"})"), both);
  EXPECT_EQ(check("edit", R"({"path":"f","edits":"{\"oldText\":\"a\",\"newText\":\"b\"}","oldText":"c","newText":"d"})"), both);
}

MINISWE_TEST(Tools_BashReportsOutputAndExit) {
  Tools t;
  ToolResult ok = t.Bash("echo out; echo err >&2");
  EXPECT_EQ(ok.text, std::string("out\nerr\n"));
  EXPECT_FALSE(ok.is_error);
  EXPECT_EQ(t.Bash("true").text, std::string("(no output)"));
  ToolResult failed = t.Bash("echo hi; exit 3");
  EXPECT_TRUE(failed.is_error);
  EXPECT_EQ(failed.text, std::string("hi\n\n\nCommand exited with code 3"));
  EXPECT_TRUE(Has(t.Bash("kill -KILL $$").text, "Command exited with code 137"));
  EXPECT_EQ(t.Bash("printf 'caf\\xe9'").text, std::string("caf\xEF\xBF\xBD"));
  EXPECT_EQ(t.Bash("pwd").text, t.dir.GetPath().value() + "\n");
}

MINISWE_TEST(Tools_BashTimeoutAndCancel) {
  Tools t;
  ToolResult timeout =
      t.Run("bash", base::DictValue().Set("command", "echo before; sleep 30").Set("timeout", 0.3));
  EXPECT_TRUE(timeout.is_error);
  EXPECT_EQ(timeout.text, std::string("before\n\n\nCommand timed out after 0.3 seconds"));
  EXPECT_TRUE(Has(t.Run("bash", base::DictValue().Set("command", "true").Set("timeout", -1)).text,
                  "Invalid timeout"));

  auto call = t.Start(t.Get("bash"), base::DictValue().Set("command", "echo started; sleep 30"));
  ASSERT_TRUE(RunUntil([&] { return !call->updates.empty(); }));
  EXPECT_EQ(call->updates.back(), std::string("started\n"));
  call->execution->Cancel();
  ASSERT_TRUE(RunUntil([&] { return call->result.has_value(); }));
  EXPECT_TRUE(call->result->is_error);
  EXPECT_TRUE(Has(call->result->text, "Command aborted"));
}

MINISWE_TEST(Tools_BashTimeoutOfTheEnvironmentHasNoNumber) {
  Tools t;
  environment::LocalEnvironmentConfig config;
  config.default_timeout = base::Milliseconds(300);
  environment::LocalEnvironment env(config);
  t.tools = CreateCodingTools(&env, t.command, "/nonexistent-home");
  const ToolResult result = t.Bash("sleep 30");
  EXPECT_TRUE(result.is_error);
  EXPECT_EQ(result.text, std::string("Command timed out"));
}

MINISWE_TEST(Tools_BashMissingDirectory) {
  Tools t;
  t.command.working_directory = base::FilePath("/nonexistent-directory");
  auto tool = CreateBashTool(&t.env, t.command);
  auto call = t.Start(*tool, base::DictValue().Set("command", "true"));
  ASSERT_TRUE(RunUntil([&] { return call->result.has_value(); }));
  EXPECT_TRUE(Has(call->result->text, "Could not run the command: "));
}

MINISWE_TEST(Tools_BashSavesLongOutput) {
  Tools t;
  ToolResult result = t.Bash("seq 1 4000");
  EXPECT_TRUE(result.text.starts_with("2001\n"));
  EXPECT_TRUE(Has(result.text, "4000\n\n[Showing lines 2001-4000 of 4000. Full output: "));
  const base::FilePath path(SavedPath(result.text, "Full output: "));
  std::string saved;
  ASSERT_TRUE(base::ReadFileToString(path, &saved));
  EXPECT_TRUE(saved.starts_with("1\n2\n"));
  EXPECT_TRUE(saved.ends_with("\n4000\n"));
  int mode = 0;
  ASSERT_TRUE(base::GetPosixFilePermissions(path, &mode));
  EXPECT_EQ(mode, 0600);
  base::DeleteFile(path);

  // Far more than any buffer: the end arrives, and one line over the limit shows its end.
  ToolResult line = t.Bash("head -c 5000000 /dev/zero | tr '\\0' x; echo END");
  EXPECT_TRUE(Has(line.text, "xEND\n\n[Showing last 50.0KB of line 1. Full output: "));
  base::DeleteFile(base::FilePath(SavedPath(line.text, "Full output: ")));
}

MINISWE_TEST(Tools_BashEndlessOutputIsBounded) {
  Tools t;
  auto tool = CreateBashTool(&t.env, t.command, /*max_saved_bytes=*/1 << 20);
  auto call = t.Start(*tool, base::DictValue().Set("command", "yes").Set("timeout", 0.5));
  ASSERT_TRUE(RunUntil([&] { return call->result.has_value(); }));
  EXPECT_TRUE(Has(call->result->text, "First 1.0MB of the output: "));
  EXPECT_TRUE(Has(call->result->text, "Command timed out after 0.5 seconds"));
  const base::FilePath path(SavedPath(call->result->text, "of the output: "));
  EXPECT_EQ(base::GetFileSize(path), std::optional<int64_t>(1 << 20));
  base::DeleteFile(path);
}
