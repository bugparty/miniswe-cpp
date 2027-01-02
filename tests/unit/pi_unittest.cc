// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The text functions of the pi port. Cases marked "upstream" are from pi's tools.test.ts.

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/values.h"
#include "miniswe/harness/pi/commands.h"
#include "miniswe/harness/pi/compaction.h"
#include "miniswe/harness/pi/session_store.h"
#include "miniswe/harness/pi/skills.h"
#include "miniswe/harness/pi/tools/edit_diff.h"
#include "miniswe/harness/pi/tools/output_accumulator.h"
#include "miniswe/harness/pi/tools/path_utils.h"
#include "miniswe/harness/pi/tools/truncate.h"
#include "miniswe/model/openai/chat_completion_result.h"
#include "tests/test_util.h"

using namespace miniswe::pi;

namespace {

std::string Repeat(const std::string& text, size_t times) {
  std::string out;
  for (size_t i = 0; i < times; ++i) out += text;
  return out;
}

/// The edited text, or "error: " and the message.
std::string Apply(const std::string& content, const std::vector<Edit>& edits) {
  auto result = ApplyEdits(content, edits, "f.txt");
  return result.has_value() ? *result : "error: " + result.error();
}

bool Has(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

}  // namespace

MINISWE_TEST(TruncateHeadKeepsWholeLines) {
  EXPECT_EQ(TruncateHead("a\nb\n").content, std::string("a\nb\n"));
  EXPECT_FALSE(TruncateHead("a\nb\n").truncated());
  EXPECT_FALSE(TruncateHead("").truncated());
  const Truncation lines = TruncateHead("a\nb\nc\n", 2, 100);
  EXPECT_EQ(lines.content, std::string("a\nb"));
  EXPECT_TRUE(lines.by == Truncation::By::kLines);
  EXPECT_EQ(lines.output_lines, size_t{2});
  const Truncation bytes = TruncateHead("aaaa\nbbbb\ncccc", 10, 9);
  EXPECT_EQ(bytes.content, std::string("aaaa\nbbbb"));
  EXPECT_TRUE(bytes.by == Truncation::By::kBytes);
  const Truncation first = TruncateHead("aaaaaaaaaa\nb", 10, 5);
  EXPECT_TRUE(first.first_line_too_long);
  EXPECT_EQ(first.content, std::string());
}

MINISWE_TEST(TruncateTailKeepsTheEnd) {
  EXPECT_FALSE(TruncateTail("a\nb").truncated());
  // A trailing newline is not another line (upstream).
  EXPECT_FALSE(TruncateTail("a\nb\n", 2, 100).truncated());
  const Truncation lines = TruncateTail("a\nb\nc\n", 2, 100);
  EXPECT_EQ(lines.content, std::string("b\nc"));
  EXPECT_EQ(lines.output_lines, size_t{2});
  // The end of an over-long last line, cut at a character (upstream).
  const Truncation partial = TruncateTail("short\n" + Repeat("\xC3\xA9", 10), 10, 5);
  EXPECT_EQ(partial.content, Repeat("\xC3\xA9", 2));
  EXPECT_TRUE(partial.partial_line);
  // Blank lines after it do not hide it.
  const Truncation blank = TruncateTail(Repeat("x", 20) + "\n\n", 10, 8);
  EXPECT_TRUE(blank.partial_line);
  EXPECT_TRUE(Has(blank.content, "xxxx"));
}

MINISWE_TEST(FormatSizeLikeUpstream) {
  EXPECT_EQ(FormatSize(12), std::string("12B"));
  EXPECT_EQ(FormatSize(50 * 1024), std::string("50.0KB"));
  EXPECT_EQ(FormatSize(3 << 19), std::string("1.5MB"));
}

MINISWE_TEST(InvalidUtf8IsReplaced) {
  EXPECT_EQ(ToValidUtf8("a\xFFz\r\n"), std::string("a\xEF\xBF\xBDz\r\n"));
  EXPECT_EQ(ToValidUtf8("\xE4\xB8\x96"), std::string("\xE4\xB8\x96"));
}

MINISWE_TEST(AccumulatorKeepsTheEndInBoundedMemory) {
  OutputAccumulator output(10, 100);
  for (int i = 0; i < 10000; ++i) output.Append("line " + std::to_string(i) + "\n");
  EXPECT_TRUE(output.exceeded());
  EXPECT_EQ(output.total_lines(), uint64_t{10000});
  EXPECT_TRUE(output.retained_bytes() <= 400);
  const Truncation tail = output.Tail();
  EXPECT_TRUE(tail.content.ends_with("line 9999"));
  EXPECT_TRUE(tail.content.starts_with("line 99"));
  EXPECT_EQ(tail.output_lines, size_t{10});
}

MINISWE_TEST(AccumulatorJoinsCharactersSplitAcrossChunks) {
  OutputAccumulator output;
  for (char c : std::string("\xE4\xB8\x96\xF0\x9F\x98\x80")) output.Append(std::string(1, c));
  EXPECT_EQ(output.Tail().content, std::string("\xE4\xB8\x96\xF0\x9F\x98\x80"));
  EXPECT_FALSE(output.exceeded());
}

MINISWE_TEST(AccumulatorShowsTheEndOfOneEndlessLine) {
  OutputAccumulator output(10, 100);
  for (int i = 0; i < 1000; ++i) output.Append("xxxxxxxxxx");
  output.Append("END\n");
  const Truncation tail = output.Tail();
  EXPECT_TRUE(tail.partial_line);
  EXPECT_TRUE(Has(tail.content, "xxxEND"));
}

MINISWE_TEST(PathsResolveAgainstTheWorkingDirectory) {
  const base::FilePath cwd("/work/repo");
  auto resolve = [&](const std::string& p) { return ResolveToCwd(p, cwd, "/home/u").value(); };
  EXPECT_EQ(resolve("a.txt"), std::string("/work/repo/a.txt"));
  EXPECT_EQ(resolve("./x/../a.txt"), std::string("/work/repo/a.txt"));
  EXPECT_EQ(resolve("../../../etc/passwd"), std::string("/etc/passwd"));
  EXPECT_EQ(resolve("/abs//b/"), std::string("/abs/b"));
  EXPECT_EQ(resolve("~/c"), std::string("/home/u/c"));
  EXPECT_EQ(resolve("~"), std::string("/home/u"));
  EXPECT_EQ(resolve("@src/d"), std::string("/work/repo/src/d"));
  EXPECT_EQ(resolve("my\xC2\xA0" "file"), std::string("/work/repo/my file"));
  EXPECT_EQ(resolve("/.."), std::string("/"));
  EXPECT_TRUE(IsWithin(base::FilePath("/work/repo/a"), cwd));
  EXPECT_TRUE(IsWithin(cwd, cwd));
  EXPECT_FALSE(IsWithin(base::FilePath("/work/repository"), cwd));
}

MINISWE_TEST(EditReplacesUniqueText) {
  EXPECT_EQ(Apply("Hello, world!", {{"world", "testing"}}), std::string("Hello, testing!"));
  EXPECT_EQ(Apply("alpha\nbeta\ngamma\ndelta\n", {{"alpha\n", "ALPHA\n"}, {"gamma\n", "GAMMA\n"}}),
            std::string("ALPHA\nbeta\nGAMMA\ndelta\n"));
  // Matched against the original, not one after another (upstream).
  EXPECT_EQ(Apply("foo\nbar\nbaz\n", {{"foo\n", "foo bar\n"}, {"bar\n", "BAR\n"}}),
            std::string("foo bar\nBAR\nbaz\n"));
}

MINISWE_TEST(EditErrorsAreUpstreams) {
  EXPECT_TRUE(Has(Apply("abc", {{"nonexistent", "x"}}), "Could not find the exact text in f.txt"));
  EXPECT_TRUE(Has(Apply("foo foo foo", {{"foo", "bar"}}), "Found 3 occurrences of the text in f.txt"));
  EXPECT_TRUE(Has(Apply("a\nb\n", {{"a", "A"}, {"zz", "x"}}), "Could not find edits[1] in f.txt"));
  EXPECT_TRUE(Has(Apply("one\ntwo\nthree\n", {{"one\ntwo\n", "x"}, {"two\nthree\n", "y"}}),
                  "edits[0] and edits[1] overlap in f.txt"));
  EXPECT_TRUE(Has(Apply("abc", {{"", "x"}}), "oldText must not be empty in f.txt."));
  EXPECT_TRUE(Has(Apply("abc", {{"b", "b"}}), "No changes made to f.txt."));
}

MINISWE_TEST(EditMatchesLoosely) {
  EXPECT_EQ(Apply("line one   \nline two  \nline three\n", {{"line one\nline two\n", "replaced\n"}}),
            std::string("replaced\nline three\n"));
  // Fullwidth punctuation in Chinese text.
  EXPECT_EQ(Apply("你好，世界\n你好（世界）\n", {{"你好,世界\n你好(世界)\n", "你好，pi\n你好(pi)\n"}}),
            std::string("你好，pi\n你好(pi)\n"));
  EXPECT_EQ(Apply("console.log(‘hello’);\n", {{"console.log('hello');", "console.log('world');"}}),
            std::string("console.log('world');\n"));
  EXPECT_EQ(Apply("const msg = “Hello World”;\n",
                  {{"const msg = \"Hello World\";", "const msg = \"Goodbye\";"}}),
            std::string("const msg = \"Goodbye\";\n"));
  EXPECT_EQ(Apply("range: 1–5\nbreak—here\n", {{"range: 1-5\nbreak-here", "range: 10-50\nbreak--here"}}),
            std::string("range: 10-50\nbreak--here\n"));
  EXPECT_EQ(Apply("hello\xC2\xA0world\n", {{"hello world", "hello universe"}}),
            std::string("hello universe\n"));
  EXPECT_TRUE(Has(Apply("hello world   \nhello world\n", {{"hello world", "replaced"}}),
                  "Found 2 occurrences"));
  EXPECT_EQ(Apply("console.log(‘hello’);\nhello\xC2\xA0world\n",
                  {{"console.log('hello');\n", "console.log('world');\n"},
                   {"hello world\n", "hello universe\n"}}),
            std::string("console.log('world');\nhello universe\n"));
}

// pi compares text in Unicode NFKC.
MINISWE_TEST(EditMatchesCompatibleCharacters) {
  // Composed and decomposed: "e" with U+0301, and Hangul.
  EXPECT_EQ(Apply("cafe\xCC\x81 one\n", {{"caf\xC3\xA9 one", "tea"}}), std::string("tea\n"));
  EXPECT_EQ(Apply("caf\xC3\xA9 one\n", {{"cafe\xCC\x81 one", "tea"}}), std::string("tea\n"));
  EXPECT_EQ(Apply("\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB\n", {{"한", "x"}}), std::string("x\n"));
  // Ligatures, circled and superscript digits, units, halfwidth katakana, the ellipsis.
  EXPECT_EQ(Apply("the ﬁrst ①\n", {{"the first 1", "x"}}), std::string("x\n"));
  EXPECT_EQ(Apply("5 ㎏, 3 m²\n", {{"5 kg, 3 m2", "x"}}), std::string("x\n"));
  EXPECT_EQ(Apply("ｶﾞｲﾄﾞ\n", {{"ガイド", "x"}}), std::string("x\n"));
  EXPECT_EQ(Apply("wait…\n", {{"wait...", "x"}}), std::string("x\n"));
  // An exact match changes nothing else, and lines that no edit touches keep their form.
  EXPECT_EQ(Apply("ﬁ a\nﬁ b\n", {{"a", "c"}}), std::string("ﬁ c\nﬁ b\n"));
  EXPECT_EQ(Apply("ﬁ a\nﬁ b\n", {{"fi a", "c"}}), std::string("c\nﬁ b\n"));
  // The same text in two forms is not unique.
  EXPECT_TRUE(Has(Apply("ﬁle\nfile\n", {{"file", "x"}}), "Found 2 occurrences"));
}

MINISWE_TEST(FuzzyNormalizationKeepsInvalidBytesAndLines) {
  EXPECT_EQ(NormalizeForFuzzyMatch("ﬁ\xFF\xE4\xB8\nﬁ \xC3"), std::string("fi\xFF\xE4\xB8\nfi \xC3"));
  // A mark at the start of a line does not join the line end before it.
  EXPECT_EQ(NormalizeForFuzzyMatch("a \n\xCC\x81" "b\n"), std::string("a\n\xCC\x81" "b\n"));
  EXPECT_EQ(NormalizeForFuzzyMatch(""), std::string());
}

MINISWE_TEST(LooseEditKeepsUntouchedLines) {
  EXPECT_EQ(Apply("replace me   \nafter   \n", {{"replace me\n", "after\n"}}),
            std::string("after\nafter   \n"));
  EXPECT_EQ(Apply("keep before  \nfirst target  \nfirst after\nkeep middle   \nsecond target  \n"
                  "second after\nkeep after  \n",
                  {{"first target\nfirst after", "FIRST\nFIRST2"},
                   {"second target\nsecond after", "SECOND\nSECOND2"}}),
            std::string("keep before  \nFIRST\nFIRST2\nkeep middle   \nSECOND\nSECOND2\n"
                        "keep after  \n"));
}

MINISWE_TEST(EditOfBlanksOnly) {
  EXPECT_EQ(Apply("a\tb", {{"\t", " "}}), std::string("a b"));
  EXPECT_TRUE(Has(Apply("a\tb\tc", {{"\t", " "}}), "Found 2 occurrences"));
  EXPECT_TRUE(Has(Apply("abc", {{"  ", "x"}}), "Could not find"));
}

MINISWE_TEST(EditKeepsLineEnds) {
  EXPECT_EQ(Apply("first\r\nsecond\r\nthird\r\n", {{"second\n", "REPLACED\n"}}),
            std::string("first\r\nREPLACED\r\nthird\r\n"));
  EXPECT_EQ(Apply("first\nsecond\nthird\n", {{"second\n", "REPLACED\n"}}),
            std::string("first\nREPLACED\nthird\n"));
  EXPECT_TRUE(Has(Apply("hello\r\nworld\r\n---\r\nhello\nworld\n", {{"hello\nworld\n", "x\n"}}),
                  "Found 2 occurrences"));
  EXPECT_EQ(Apply("\xEF\xBB\xBF" "first\r\nsecond\r\nthird\r\nfourth\r\n",
                  {{"second\n", "SECOND\n"}, {"fourth\n", "FOURTH\n"}}),
            std::string("\xEF\xBB\xBF" "first\r\nSECOND\r\nthird\r\nFOURTH\r\n"));
  EXPECT_EQ(Apply("first\r\nsecond\r\nthird", {{"second\nthird", "2a\r\n2b\nthird!"}}),
            std::string("first\r\n2a\r\n2b\r\nthird!"));
  EXPECT_EQ(Apply("first\nsecond\nthird", {{"second\nthird", "2a\r\n2b\nthird!"}}),
            std::string("first\n2a\n2b\nthird!"));
  EXPECT_EQ(Apply("a\nb\r\nX = 1\r\n", {{"X = 1", "X = 2"}}), std::string("a\nb\r\nX = 2\r\n"));
  EXPECT_EQ(Apply("a\r\nb\nc", {{"c", "C"}}), std::string("a\r\nb\nC"));
  EXPECT_EQ(Apply("a\rb\nX = 1\n", {{"X = 1", "X = 2"}}), std::string("a\rb\nX = 2\n"));
  EXPECT_EQ(Apply("lf1\nlf2\ncr1\r\ncr2\r\n", {{"lf1\n", "A\nB\n"}, {"cr1\n", "C\nD\n"}}),
            std::string("A\nB\nlf2\nC\r\nD\r\ncr2\r\n"));
  EXPECT_EQ(Apply("a\r\nfoo   \r\nb\n", {{"foo\n", "FOO\n"}}), std::string("a\r\nFOO\r\nb\n"));
}

MINISWE_TEST(EditDoesNotMergeLineEndsAtSeams) {
  EXPECT_EQ(Apply("a\rb\nc", {{"b", "\nB"}}), std::string("a\r\n\nB\nc"));
  EXPECT_EQ(Apply("a\rb\nc", {{"b", ""}}), std::string("a\r\n\nc"));
  EXPECT_EQ(NormalizeToLF(ApplyReplacementsToOriginal("a\rb\nc", {{2, 1, "\r"}})),
            std::string("a\n\n\nc"));
}

MINISWE_TEST(EditOfRandomLineEndsMatchesTheNormalizedResult) {
  // Upstream's generator and property.
  uint32_t seed = 1;
  auto random = [&seed](size_t n) {
    seed = (seed * 1103515245u + 12345u) & 0x7fffffffu;
    return static_cast<size_t>(static_cast<double>(seed) / 0x80000000u * static_cast<double>(n));
  };
  const std::vector<std::string> ends = {"\n", "\r\n", "\r", ""};
  const std::vector<std::string> texts = {"", "\n", "X\n", "\nY", "\r", "Z"};
  int applied_count = 0;
  for (int run = 0; run < 3000; ++run) {
    std::string original;
    for (size_t line = random(12) + 1; line > 0; --line) {
      original += "w" + std::to_string(random(100));
      if (random(5) == 0) original += "  ";
      original += ends[random(4)];
    }
    const std::string normalized = NormalizeToLF(original);
    const size_t start = random(normalized.size());
    const std::string old_text = normalized.substr(start, 1 + random(12));
    const std::string new_text = texts[random(6)];
    auto applied = ApplyEditsToNormalizedContent(normalized, {{old_text, new_text}}, "f.txt");
    if (!applied.has_value()) continue;
    ++applied_count;
    const std::string written = ApplyReplacementsToOriginal(original, applied->replacements);
    if (NormalizeToLF(written) != applied->content) {
      EXPECT_EQ(NormalizeToLF(written), applied->content);
      return;
    }
  }
  EXPECT_TRUE(applied_count > 500);
}

MINISWE_TEST(EditKeepsBytesThatAreNotUtf8) {
  EXPECT_EQ(Apply("\xFF\xFE caf\xE9\nX = 1\n", {{"X = 1", "X = 2"}}),
            std::string("\xFF\xFE caf\xE9\nX = 2\n"));
  // Also when loose matching rewrites another line.
  EXPECT_EQ(Apply("caf\xE9  \nX = 1  \ny\n", {{"X = 1\ny", "X = 2\ny"}}),
            std::string("caf\xE9  \nX = 2\ny\n"));
}

// ---- Compaction ----

namespace {

using miniswe::openai::ChatError;
using miniswe::openai::ErrorCategory;

/// Lets a braced list hold dictionaries, which cannot be copied.
struct Movable {
  Movable(base::DictValue value) : value(std::move(value)) {}  // NOLINT: implicit on purpose
  mutable base::DictValue value;
};

/// A text that is estimated at |tokens| tokens.
std::string Words(size_t tokens) { return std::string(tokens * 7, 'a'); }

base::DictValue Sys() { return base::DictValue().Set("role", "system").Set("content", "system"); }
base::DictValue User(const std::string& text) {
  return base::DictValue().Set("role", "user").Set("content", text);
}
base::DictValue ToolResult(const std::string& text) {
  return base::DictValue().Set("role", "tool").Set("tool_call_id", "c").Set("content", text);
}
base::DictValue Call(const std::string& name, const std::string& arguments) {
  return base::DictValue()
      .Set("id", "c")
      .Set("type", "function")
      .Set("function", base::DictValue().Set("name", name).Set("arguments", arguments));
}
/// A reply with |total| tokens reported (none if 0) and the given calls.
base::DictValue Reply(const std::string& text, double total = 0,
                      std::initializer_list<Movable> calls = {}) {
  base::DictValue reply = base::DictValue().Set("role", "assistant").Set("content", text);
  if (calls.size() > 0) {
    base::ListValue list;
    for (const Movable& call : calls) list.Append(std::move(call.value));
    reply.Set("tool_calls", std::move(list));
  }
  base::DictValue usage;
  if (total > 0) usage.Set("total_tokens", total);
  reply.Set("extra", base::DictValue().Set("response", base::DictValue().Set("usage", std::move(usage))));
  return reply;
}
base::DictValue Partial(const std::string& text = "") {
  base::DictValue reply = Reply(text, 99999);
  reply.FindDict("extra")->Set("partial", true);
  return reply;
}
base::DictValue Record(const std::string& summary, int first_kept,
                       const std::vector<std::string>& read = {},
                       const std::vector<std::string>& modified = {}) {
  base::ListValue read_list;
  for (const std::string& path : read) read_list.Append(path);
  base::ListValue modified_list;
  for (const std::string& path : modified) modified_list.Append(path);
  return base::DictValue()
      .Set("role", "compaction")
      .Set("content", summary)
      .Set("extra", base::DictValue()
                        .Set("first_kept", first_kept)
                        .Set("read_files", std::move(read_list))
                        .Set("modified_files", std::move(modified_list)));
}

base::ListValue History(std::initializer_list<Movable> messages) {
  base::ListValue list;
  for (const Movable& message : messages) list.Append(std::move(message.value));
  return list;
}

std::string Join(const std::vector<std::string>& items) {
  std::string out;
  for (const std::string& item : items) out += item + "|";
  return out;
}

ChatError Error(const std::string& message, ErrorCategory category = ErrorCategory::kProviderApi,
                int status = 0) {
  ChatError error;
  error.category = category;
  error.message = message;
  if (status) error.http_status = status;
  return error;
}

constexpr char kWrapStart[] =
    "The conversation history before this point was compacted into the following summary:"
    "\n\n<summary>\n";

}  // namespace

MINISWE_TEST(EstimateTokensByRuns) {
  EXPECT_EQ(EstimateTokens(""), int64_t{0});
  // The example of the design.
  EXPECT_EQ(EstimateTokens("return count(12345); // \xE4\xBF\xAE\xE5\xA4\x8D\xE6\xBA\xA2\xE5\x87\xBA"),
            int64_t{11});
  EXPECT_EQ(EstimateTokens("abcdefg"), int64_t{1});
  EXPECT_EQ(EstimateTokens("abcdefgh"), int64_t{2});
  EXPECT_EQ(EstimateTokens("caf\xC3\xA9"), int64_t{2});  // a letter of another alphabet: 1 per 3
  EXPECT_EQ(EstimateTokens("1234"), int64_t{2});
  EXPECT_EQ(EstimateTokens("a b"), int64_t{2});     // one space is free
  EXPECT_EQ(EstimateTokens("a  b"), int64_t{3});    // several are one token
  EXPECT_EQ(EstimateTokens("a\n    b"), int64_t{3});  // a line break with its indentation
  EXPECT_EQ(EstimateTokens("a\t \n b"), int64_t{3});
  EXPECT_EQ(EstimateTokens("a_b"), int64_t{3});
  EXPECT_EQ(EstimateTokens("!!!!"), int64_t{2});
  EXPECT_EQ(EstimateTokens("\xF0\x9F\x98\x80\xF0\x9F\x98\x80"), int64_t{2});  // emoji
  EXPECT_EQ(EstimateTokens("\xE3\x81\x82\xE3\x82\xA2\xEA\xB0\x80"), int64_t{3});  // kana, hangul
  EXPECT_EQ(EstimateTokens("\xFF"), int64_t{1});  // not UTF-8
}

MINISWE_TEST(EstimateMessagesCountCallsAndReasoning) {
  base::DictValue reply = Reply(Words(2), 0, {});
  reply.Set("reasoning_content", Words(1));
  base::ListValue calls;
  calls.Append(Call("read", R"({"path":"x"})"));
  reply.Set("tool_calls", std::move(calls));
  const int64_t expected = 5 + 1 + 2 + 1 + EstimateTokens("read") + EstimateTokens(R"({"path":"x"})");
  EXPECT_EQ(EstimateContext(History({User(Words(1)), reply.Clone()}), 5), expected);
  // `reasoning` is used when there is no `reasoning_content`.
  reply.Remove("reasoning_content");
  reply.Set("reasoning", Words(1));
  EXPECT_EQ(EstimateContext(History({User(Words(1)), reply.Clone()}), 5), expected);
}

MINISWE_TEST(EstimateContextUsesTheReportOfTheLastReply) {
  // The report, and a guess for what came after it.
  EXPECT_EQ(EstimateContext(History({Sys(), User(Words(1)), Reply("r", 1000), ToolResult(Words(50))}), 7),
            int64_t{1050});
  // Without total_tokens: prompt and completion.
  base::DictValue reply = Reply("r");
  base::DictValue* usage = reply.FindDict("extra")->FindDict("response")->FindDict("usage");
  usage->Set("prompt_tokens", 900.0);
  usage->Set("completion_tokens", 100.0);
  EXPECT_EQ(EstimateContext(History({Sys(), User("u"), reply.Clone()}), 7), int64_t{1000});
  // A partial reply and a reply without a report are not used.
  EXPECT_EQ(EstimateContext(History({User("u"), Reply("r", 800), Reply("s"), Partial()}), 0),
            int64_t{800} + EstimateTokens("s"));
  // Nothing reported: all of it, with the tools.
  EXPECT_EQ(EstimateContext(History({Sys(), User("u"), Reply("r")}), 7),
            7 + EstimateTokens("system") + EstimateTokens("u") + EstimateTokens("r"));
}

MINISWE_TEST(EstimateContextIgnoresReportsFromBeforeTheLastCompaction) {
  // The reply at 3 is kept but was sent with the context before the compaction.
  base::ListValue history = History({Sys(), User("u1"), Reply("r1", 9000), User("u2"),
                                     Reply("r2", 9100), Record("S", 3), User("u3")});
  const int64_t guess = 3 + EstimateTokens("system") +
                        EstimateTokens(std::string(kWrapStart) + "S\n</summary>") +
                        EstimateTokens("u2") + EstimateTokens("r2") + EstimateTokens("u3");
  EXPECT_EQ(EstimateContext(history, 3), guess);
  // A reply after the compaction counts.
  history.Append(Reply("r3", 500));
  history.Append(User("u4"));
  EXPECT_EQ(EstimateContext(history, 3), 500 + EstimateTokens("u4"));
}

MINISWE_TEST(MessagesToSendUsesTheLastCompaction) {
  base::ListValue history = History({Sys(), User("u1"), Partial("p"), Reply("r1"), User("u2")});
  auto sent = MessagesToSend(history);
  ASSERT_TRUE(sent.size() == 4);  // all but the partial reply
  EXPECT_EQ(sent[2].Text(), std::string("r1"));

  history = History({Sys(), User("u1"), Reply("r1"), User("u2"), Record("OLD", 2), Reply("r2"),
                     Partial("p"), User("u3"), Record("NEW", 5), User("u4")});
  sent = MessagesToSend(history);
  ASSERT_TRUE(sent.size() == 5);
  EXPECT_EQ(sent[0].Text(), std::string("system"));
  EXPECT_EQ(sent[1].Text(), std::string(kWrapStart) + "NEW\n</summary>");
  EXPECT_EQ(sent[2].Text(), std::string("r2"));  // from first_kept, the old record and the partial reply skipped
  EXPECT_EQ(sent[3].Text(), std::string("u3"));
  EXPECT_EQ(sent[4].Text(), std::string("u4"));
}

MINISWE_TEST(PlanCutsAtAUserMessage) {
  const base::ListValue history =
      History({Sys(), User("one"), Reply("two"), User("three"), Reply("four")});
  const auto plan = PlanCompaction(history, 2, 0);
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan->first_kept, size_t{3});
  ASSERT_TRUE(plan->history.has_value());
  EXPECT_EQ(*plan->history, std::string("[User]: one\n\n[Assistant]: two"));
  EXPECT_FALSE(plan->turn_prefix.has_value());
  EXPECT_EQ(plan->previous_summary, std::string());
  EXPECT_EQ(plan->tokens_before, EstimateContext(history, 0));
  // The budget is never reached: cut at the first message that can start the kept part.
  EXPECT_FALSE(PlanCompaction(history, 1000, 0).has_value());
}

MINISWE_TEST(PlanNeverCutsAtAToolResult) {
  // The last result alone is larger than the budget: keep the call before it.
  const base::ListValue history =
      History({Sys(), User("q"), Reply("", 0, {Call("read", R"({"path":"f"})")}),
               ToolResult(Words(100))});
  const auto plan = PlanCompaction(history, 5, 0);
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan->first_kept, size_t{2});
  EXPECT_FALSE(plan->history.has_value());  // the turn is split: only its beginning is left
  ASSERT_TRUE(plan->turn_prefix.has_value());
  EXPECT_EQ(*plan->turn_prefix, std::string("[User]: q"));
  EXPECT_EQ(Join(plan->read_files), std::string());  // the call is kept, not summarized

  // A result in the middle: the cut lands on a message that is not a result.
  const base::ListValue middle =
      History({Sys(), User("q1"), Reply("", 0, {Call("bash", "{}")}), ToolResult(Words(50)),
               Reply("a1"), User("q2"), Reply("a2")});
  for (const int64_t keep : {1, 2, 3, 50, 52, 53, 60}) {
    const auto p = PlanCompaction(middle, keep, 0);
    if (!p) continue;
    const base::DictValue& first = middle[p->first_kept].GetDict();
    EXPECT_NE(*first.FindString("role"), std::string("tool"));
  }
}

MINISWE_TEST(PlanSplitsATurn) {
  const base::ListValue history = History(
      {Sys(), User("q1"), Reply("r1"), User("q2"),
       Reply("r2", 0, {Call("read", R"({"path":"a.txt"})")}), ToolResult(Words(50)), Reply("r3")});
  // The reply with the call is the cut: "r3" is 2, the result 50, and 1 more is missing.
  const auto plan = PlanCompaction(history, 53, 0);
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan->first_kept, size_t{4});
  EXPECT_EQ(*plan->history, std::string("[User]: q1\n\n[Assistant]: r1"));
  EXPECT_EQ(*plan->turn_prefix, std::string("[User]: q2"));
  const auto prompts = SummaryPrompts(*plan, "the parser");
  ASSERT_TRUE(prompts.size() == 2);
  EXPECT_TRUE(prompts[0].starts_with("<conversation>\n[User]: q1\n\n[Assistant]: r1\n</conversation>\n\n"
                                     "The messages above are a conversation to summarize."));
  EXPECT_TRUE(prompts[0].ends_with("\n\nAdditional focus: the parser"));
  EXPECT_TRUE(prompts[1].starts_with("# Conversation\n[User]: q2\n\n# Instructions\n"
                                     "The messages above are earlier context"));
  EXPECT_TRUE(prompts[1].ends_with("\n\nAdditional focus: the parser"));
  EXPECT_EQ(JoinSummaries(*plan, {"H", "T"}),
            std::string("H\n\n---\n\n**Turn Context (split turn):**\n\nT"));

  // Only the beginning of the turn is old: no request for a history, and no prior summary.
  const base::ListValue turn_only =
      History({Sys(), User("q"), Reply("", 0, {Call("bash", "{}")}), ToolResult(Words(50))});
  const auto only = PlanCompaction(turn_only, 5, 0);
  ASSERT_TRUE(only.has_value());
  EXPECT_FALSE(only->history.has_value());
  EXPECT_EQ(SummaryPrompts(*only, "").size(), size_t{1});
  EXPECT_EQ(JoinSummaries(*only, {"T"}),
            std::string("No prior history.\n\n---\n\n**Turn Context (split turn):**\n\nT"));
  // ... with a previous summary, which stands in for the history.
  base::ListValue after = History({Sys(), User("q0"), Reply("r0"), Record("PREV", 3)});
  after.Append(User("q"));
  after.Append(Reply("", 0, {Call("bash", "{}")}));
  after.Append(ToolResult(Words(50)));
  const auto with_previous = PlanCompaction(after, 5, 0);
  ASSERT_TRUE(with_previous.has_value());
  EXPECT_FALSE(with_previous->history.has_value());
  EXPECT_EQ(JoinSummaries(*with_previous, {"T"}),
            std::string("PREV\n\n---\n\n**Turn Context (split turn):**\n\nT"));
}

MINISWE_TEST(PlanOfASecondCompactionUpdatesTheSummaryAndCarriesFiles) {
  base::ListValue history = History(
      {Sys(), User("q1"), Reply("r1"), User("q2"),
       Reply("r2", 0, {Call("read", R"({"path":"c.txt"})"), Call("edit", R"({"path":"a.txt"})"),
                       Call("bash", R"({"path":"ignored"})"), Call("read", R"({"path":"c.txt"})")}),
       Record("S1", 3, {"a.txt", "d.txt"}, {"b.txt"}), User(Words(1)), Reply(Words(1))});
  const auto plan = PlanCompaction(history, 2, 0);
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan->first_kept, size_t{6});
  EXPECT_EQ(plan->previous_summary, std::string("S1"));
  // Only what came after the first record's first_kept is summarized again.
  EXPECT_EQ(*plan->history,
            std::string("[User]: q2\n\n[Assistant]: r2\n\n[Assistant tool calls]: "
                        "read(path=\"c.txt\"); edit(path=\"a.txt\"); bash(path=\"ignored\"); "
                        "read(path=\"c.txt\")"));
  EXPECT_EQ(Join(plan->read_files), std::string("c.txt|d.txt|"));
  EXPECT_EQ(Join(plan->modified_files), std::string("a.txt|b.txt|"));
  const auto prompts = SummaryPrompts(*plan, "");
  ASSERT_TRUE(prompts.size() == 1);
  EXPECT_TRUE(prompts[0].starts_with("<conversation>\n"));
  EXPECT_NE(prompts[0].find("</conversation>\n\n<previous-summary>\nS1\n</previous-summary>\n\n"
                            "The messages above are NEW conversation messages"),
            std::string::npos);
  EXPECT_NE(prompts[0].find("Update the existing structured summary with new information. RULES:"),
            std::string::npos);
  EXPECT_EQ(JoinSummaries(*plan, {"S2"}),
            std::string("S2\n\n<read-files>\nc.txt\nd.txt\n</read-files>\n\n<modified-files>\n"
                        "a.txt\nb.txt\n</modified-files>"));
}

MINISWE_TEST(PlanAfterAFailedReply) {
  const base::ListValue asked =
      History({Sys(), User("q1"), Reply("r1"), User("q2")});
  // The budget is reached at the last message, which a reply was asked for: keep nothing.
  auto plan = PlanCompaction(asked, 1, 0, true);
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan->first_kept, size_t{4});
  EXPECT_EQ(*plan->history, std::string("[User]: q1\n\n[Assistant]: r1"));
  EXPECT_EQ(*plan->turn_prefix, std::string("[User]: q2"));
  // Not told, and no partial reply: the last message is kept.
  plan = PlanCompaction(asked, 1, 0, false);
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan->first_kept, size_t{3});
  // A partial reply that follows says the same.
  base::ListValue with_partial = asked.Clone();
  with_partial.Append(Partial("half"));
  plan = PlanCompaction(with_partial, 1, 0, false);
  ASSERT_TRUE(plan.has_value());
  EXPECT_EQ(plan->first_kept, size_t{5});
  EXPECT_EQ(*plan->turn_prefix, std::string("[User]: q2"));
  EXPECT_EQ(plan->tokens_before, EstimateContext(with_partial, 0));
  // The budget not reached: the usual cut.
  plan = PlanCompaction(with_partial, 1000, 0, true);
  EXPECT_FALSE(plan.has_value());
}

MINISWE_TEST(PlanFindsNothingToCompact) {
  EXPECT_FALSE(PlanCompaction(base::ListValue(), 1, 0).has_value());
  EXPECT_FALSE(PlanCompaction(History({Sys()}), 1, 0).has_value());
  EXPECT_FALSE(PlanCompaction(History({Sys(), User("q")}), 1000, 0).has_value());
  // The last entry is a compaction.
  EXPECT_FALSE(PlanCompaction(History({Sys(), User("q"), Reply("r"), Record("S", 2)}), 1, 0)
                   .has_value());
  // Nothing new since the compaction.
  EXPECT_FALSE(PlanCompaction(History({Sys(), User("q"), Reply("r"), Record("S", 2), User("n")}),
                              1000, 0)
                   .has_value());
}

MINISWE_TEST(SerializationFollowsPi) {
  std::string long_result = std::string(2001, 'x');
  std::string wide_result;
  for (int i = 0; i < 2005; ++i) wide_result += "\xE4\xBF\xAE";
  base::ListValue history = History(
      {Sys(), User("go"),
       Reply("text", 0,
             {Call("read", R"({"path":"a<b","n":1,"flag":true})"), Call("bash", "not json"),
              Call("noargs", "{}")}),
       Reply("", 0, {Call("x", "{}")}), Reply(""), ToolResult(long_result), ToolResult(""),
       ToolResult(wide_result), ToolResult(std::string(2000, 'y')),
       User(R"(a < b < c)"), Reply("end"), User("last")});
  history.Append(User("final"));
  const auto plan = PlanCompaction(history, 1, 0);
  ASSERT_TRUE(plan.has_value());
  const std::string& text = *plan->history;
  EXPECT_NE(text.find("[Assistant]: text\n\n[Assistant tool calls]: read(flag=true, n=1, path=\"a<b\"); "
                      "bash(not json); noargs()\n\n[Assistant tool calls]: x()\n\n[Tool result]: " +
                      std::string(2000, 'x') + "\n\n[... 1 more characters truncated]\n\n"),
            std::string::npos);
  // An empty reply and an empty result are left out.
  EXPECT_EQ(text.find("[Assistant]: \n"), std::string::npos);
  EXPECT_EQ(text.find("[Tool result]: \n"), std::string::npos);
  EXPECT_NE(text.find("[... 5 more characters truncated]"), std::string::npos);
  EXPECT_NE(text.find("[Tool result]: " + std::string(2000, 'y') + "\n\n[User]:"), std::string::npos);
  // `<` comes out as it went in; a backslash before `u003C` stays a backslash.
  base::ListValue bs = History({Sys(), User("q"),
                                Reply("", 0, {Call("w", R"({"s":"a\\u003Cb<"})")}), User("z")});
  const auto p2 = PlanCompaction(bs, 1, 0);
  ASSERT_TRUE(p2.has_value());
  EXPECT_NE(p2->history->find(R"(w(s="a\\u003Cb<"))"), std::string::npos);
  EXPECT_NE(text.find(R"([User]: a < b < c)"), std::string::npos);  // text is not JSON
  // No reasoning in the summary.
  base::DictValue thinking = Reply("shown");
  thinking.Set("reasoning_content", "secret thoughts");
  const auto p3 = PlanCompaction(History({User("q"), thinking.Clone(), User("z")}), 1, 0);
  ASSERT_TRUE(p3.has_value());
  EXPECT_EQ(p3->history->find("secret"), std::string::npos);
}

MINISWE_TEST(SummaryTextsAreThoseOfPi) {
  EXPECT_TRUE(std::string(kSummarySystemPrompt).starts_with("You are a context summarization assistant."));
  CompactionPlan plan;
  plan.history = "H";
  const auto first = SummaryPrompts(plan, "");
  ASSERT_TRUE(first.size() == 1);
  EXPECT_TRUE(first[0].ends_with("Keep each section concise. Preserve exact file paths, function names, and error messages."));
  EXPECT_NE(first[0].find("## Goal\n[What is the user trying to accomplish?"), std::string::npos);
  EXPECT_EQ(first[0].find("previous-summary"), std::string::npos);
  EXPECT_EQ(JoinSummaries(plan, {"S"}), std::string("S"));
  plan.read_files = {"r"};
  EXPECT_EQ(JoinSummaries(plan, {"S"}), std::string("S\n\n<read-files>\nr\n</read-files>"));
  plan.read_files.clear();
  plan.modified_files = {"m"};
  EXPECT_EQ(JoinSummaries(plan, {"S"}), std::string("S\n\n<modified-files>\nm\n</modified-files>"));
}

MINISWE_TEST(OverflowExamplesOfPi) {
  const char* const kExamples[] = {
      "prompt is too long: 213462 tokens > 200000 maximum",
      "413 {\"error\":{\"type\":\"request_too_large\",\"message\":\"Request exceeds the maximum size\"}}",
      "Your input exceeds the context window of this model",
      "Requested token count exceeds the model's maximum context length of 131072 tokens",
      "litellm.ContextWindowExceededError: ... Context Window exceeded for given call.",
      "Input length (265330) exceeds model's maximum context length (262144).",
      "Requested token count exceeds the maximum context length (131,072)",
      "The input token count (1196265) exceeds the maximum number of tokens allowed (1048575)",
      "This model's maximum prompt length is 131072 but the request contains 537812 tokens",
      "Please reduce the length of the messages or completion",
      "This endpoint's maximum context length is 4096 tokens. However, you requested about 5000 tokens",
      "Input length 5000 exceeds the maximum allowed input length of 4,096 tokens.",
      "The input (5000 tokens) is longer than the model's context length (4096 tokens).",
      "the request exceeds the available context size, try increasing it",
      "tokens to keep from the initial prompt is greater than the context length",
      "prompt token count of 5000 exceeds the limit of 4096",
      "invalid params, context window exceeds limit",
      "Your request exceeded model token limit: 8192 (requested: 9000)",
      "Prompt has 5000 tokens, but the configured context size is 4096 tokens",
      "400: {\"error\":{\"message\":\"Upstream request failed: [invalid_request_error] decoded body "
      "exceeds 50331648 bytes ...\"}}",
      "Prompt contains 5000 tokens ... too large for model with 4096 maximum context length",
      "{\"code\":\"1261\",\"message\":\"Prompt too long\"}",
      "Prompt exceeds max length",
      "Range of input length should be [1, 4096]",
      "prompt too long; exceeded max context length by 100 tokens",
      "prompt too long; exceeded context length by 100 tokens",
      "Input is too long for requested model",
      "model_context_window_exceeded",
      "context_length_exceeded",
      "Context length exceeded",
      "Too many tokens in the request",
      "Token limit exceeded",
      "request_too_large",
      "request body exceeds max_request_bytes",
  };
  for (const char* example : kExamples) {
    if (!IsContextOverflow(Error(example))) {
      EXPECT_EQ(std::string("overflow: ") + example, std::string("not recognized"));
    }
  }
  // The text may be in any of the provider's fields, and in either case.
  ChatError by_code = Error("provider error");
  by_code.provider_code = "context_length_exceeded";
  EXPECT_TRUE(IsContextOverflow(by_code));
  ChatError by_message = Error("HTTP 400", ErrorCategory::kHttp, 400);
  by_message.provider_message = "THIS MODEL'S MAXIMUM CONTEXT LENGTH IS 8192 TOKENS";
  EXPECT_TRUE(IsContextOverflow(by_message));
  // 413 is always a size error.
  EXPECT_TRUE(IsContextOverflow(Error("HTTP 413", ErrorCategory::kHttp, 413)));
  EXPECT_TRUE(IsContextOverflow(Error("HTTP 413: failed to parse request", ErrorCategory::kHttp, 413)));
}

MINISWE_TEST(OverflowExclusionsAndLimits) {
  for (const char* text : {
           "Throttling error: Too many tokens, please wait before trying again.",
           "Service unavailable: prompt is too long",
           "Rate limit reached: too many tokens per minute",
           "rate_limit_exceeded: prompt too long",
           "Too Many Requests: token limit exceeded",
       }) {
    EXPECT_FALSE(IsContextOverflow(Error(text)));
  }
  EXPECT_FALSE(IsContextOverflow(Error("prompt is too long", ErrorCategory::kRateLimited, 429)));
  EXPECT_FALSE(IsContextOverflow(Error("prompt is too long", ErrorCategory::kCancelled)));
  EXPECT_FALSE(IsContextOverflow(Error("HTTP 500: internal error", ErrorCategory::kHttp, 500)));
  EXPECT_FALSE(IsContextOverflow(Error("connection reset", ErrorCategory::kNetwork)));
  EXPECT_FALSE(IsContextOverflow(Error("invalid api key", ErrorCategory::kAuthentication, 401)));
  // request_too_large inside a longer identifier is not the error code.
  EXPECT_FALSE(IsContextOverflow(Error("my_request_too_large_thing")));
  EXPECT_TRUE(IsContextOverflow(Error("error: \"request_too_large\".")));
  // Only the first 10000 characters are looked at.
  EXPECT_TRUE(IsContextOverflow(Error("prompt too long" + std::string(20000, 'x'))));
  EXPECT_FALSE(IsContextOverflow(Error(std::string(20000, 'x') + "prompt too long")));
}

// ---- Session store ----

namespace {

/// A directory of sessions and a working directory, in a temporary place.
struct Dirs {
  Dirs() {
    CHECK(dir.CreateUniqueTempDir());
    const base::FilePath base = base::MakeAbsoluteFilePath(dir.GetPath());
    root = base.Append("sessions");
    cwd = base.Append("work");
    other = base.Append("x.jsonl");
  }
  base::ScopedTempDir dir;
  base::FilePath root;
  base::FilePath cwd;
  base::FilePath other;  ///< a file that is not under |root|, for damaged ones
};

std::string Read(const base::FilePath& path) {
  std::string text;
  CHECK(base::ReadFileToString(path, &text));
  return text;
}

std::vector<std::string> LinesOf(const base::FilePath& path) {
  std::vector<std::string> lines;
  const std::string text = Read(path);
  for (size_t at = 0; at < text.size();) {
    const size_t end = text.find('\n', at);
    lines.push_back(text.substr(at, end - at));
    at = end == std::string::npos ? text.size() : end + 1;
  }
  return lines;
}

base::DictValue Parsed(const std::string& json) {
  return std::move(*base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC));
}

base::FilePath PathOf(const Dirs& d, const SessionStore& store) {
  auto path = FindSession(d.root, store.id());
  CHECK(path.has_value());
  return *path;
}

int Mode(const base::FilePath& path) {
  int mode = 0;
  CHECK(base::GetPosixFilePermissions(path, &mode));
  return mode;
}

base::DictValue SystemMessage() {
  return base::DictValue().Set("role", "system").Set("content", "");
}

base::DictValue CallWithId(const std::string& id) {
  return base::DictValue()
      .Set("id", id)
      .Set("type", "function")
      .Set("function", base::DictValue().Set("name", "bash").Set("arguments", "{}"));
}
base::DictValue ResultOf(const std::string& id, const std::string& text = "ok") {
  return base::DictValue().Set("role", "tool").Set("tool_call_id", id).Set("content", text);
}
/// A reply with calls of the given ids.
base::DictValue Asking(std::initializer_list<const char*> ids) {
  base::ListValue calls;
  for (const char* id : ids) calls.Append(CallWithId(id));
  return base::DictValue()
      .Set("role", "assistant")
      .Set("content", base::Value())
      .Set("tool_calls", std::move(calls));
}

std::string Head(const std::string& version = "1") {
  return R"({"type":"session","format":"miniswe-pi-session","version":)" + version +
         R"(,"id":"0123abcd-0000-4000-8000-000000000000","timestamp":"t","cwd":"/work"})";
}
/// An entry line; |parent| empty means null.
std::string Msg(const std::string& id, const std::string& parent, const std::string& message,
                const std::string& type = "message") {
  return R"({"type":")" + type + R"(","id":")" + id + R"(","parentId":)" +
         (parent.empty() ? "null" : "\"" + parent + "\"") + R"(,"timestamp":"t","message":)" +
         message + "}";
}
const char kUserJson[] = R"({"role":"user","content":"hi"})";
const char kCallJson[] =
    R"({"role":"assistant","content":null,"tool_calls":[{"id":"c","type":"function",)"
    R"("function":{"name":"bash","arguments":"{}"}}]})";
const char kResultJson[] = R"({"role":"tool","tool_call_id":"c","content":"ok"})";

void WriteLines(const base::FilePath& path, const std::vector<std::string>& lines,
                bool final_newline = true) {
  std::string text;
  for (size_t i = 0; i < lines.size(); ++i)
    text += lines[i] + (i + 1 < lines.size() || final_newline ? "\n" : "");
  CHECK(base::WriteFile(path, text));
}

/// The error of opening a file with |lines|; the file must stay as it was.
std::string OpenFailure(const Dirs& d, const std::vector<std::string>& lines,
                        bool final_newline = true) {
  WriteLines(d.other, lines, final_newline);
  const std::string before = Read(d.other);
  auto store = SessionStore::Open(d.other);
  EXPECT_FALSE(store.has_value());
  EXPECT_EQ(Read(d.other), before);
  return store.has_value() ? "" : store.error();
}

}  // namespace

MINISWE_TEST(Store_EveryKindOfMessageComesBack) {
  Dirs d;
  base::ListValue expected = History({SystemMessage(), User("fix it"),
                                      Reply("", 0, {Call("read", R"({"path":"f"})")}),
                                      ToolResult("done"), Partial("cut"), Reply("ok", 1000),
                                      User("more"), Record("S", 5, {"a"}, {"b"}), User("next")});
  auto store = SessionStore::Create(d.root, d.cwd);
  EXPECT_FALSE(store->saved());
  EXPECT_FALSE(base::PathExists(d.root));  // nothing before the first message
  for (size_t i = 1; i < expected.size(); ++i) store->Append(expected[i].GetDict());
  EXPECT_EQ(store->error(), std::string());
  EXPECT_TRUE(store->saved());
  const std::string id = store->id();
  store.reset();

  const std::vector<std::string> lines = LinesOf(*FindSession(d.root, id));
  ASSERT_TRUE(lines.size() == 9);
  const base::DictValue header = Parsed(lines[0]);
  EXPECT_EQ(*header.FindString("type"), std::string("session"));
  EXPECT_EQ(*header.FindString("format"), std::string("miniswe-pi-session"));
  EXPECT_EQ(*header.FindInt("version"), 1);
  EXPECT_EQ(*header.FindString("id"), id);
  EXPECT_EQ(*header.FindString("cwd"), d.cwd.value());
  const base::DictValue first = Parsed(lines[1]);
  EXPECT_TRUE(first.Find("parentId")->is_none());
  EXPECT_EQ(*Parsed(lines[2]).FindString("parentId"), *first.FindString("id"));
  // The record names the first message that it keeps; the index is not stored.
  const base::DictValue record = Parsed(lines[7]);
  EXPECT_EQ(*record.FindString("type"), std::string("compaction"));
  EXPECT_EQ(*record.FindString("firstKeptEntryId"), *Parsed(lines[5]).FindString("id"));
  EXPECT_EQ(record.FindDict("message")->FindDict("extra")->Find("first_kept"), nullptr);
  EXPECT_EQ(*record.FindDict("message")->FindString("role"), std::string("compaction"));

  auto reopened = SessionStore::Open(*FindSession(d.root, id));
  ASSERT_TRUE(reopened.has_value());
  EXPECT_EQ((*reopened)->id(), id);
  EXPECT_EQ((*reopened)->cwd(), d.cwd);
  const base::ListValue history = (*reopened)->TakeHistory();
  EXPECT_TRUE(history == expected);
  EXPECT_EQ(*history[7].GetDict().FindDict("extra")->FindInt("first_kept"), 5);
}

MINISWE_TEST(Store_EntryIdsFollowTheHistory) {
  Dirs d;
  const base::ListValue messages = History({SystemMessage(), User("q"), Reply("a", 10), User("r")});
  auto store = SessionStore::Create(d.root, d.cwd);
  EXPECT_EQ(store->entry_ids().size(), size_t{1});
  for (size_t i = 1; i < messages.size(); ++i) store->Append(messages[i].GetDict());
  const base::FilePath path = PathOf(d, *store);
  const std::vector<std::string> written = store->entry_ids();
  store.reset();
  // The system message has no id; the others are the ids of the lines of the file, which
  // come after the header.
  const std::vector<std::string> lines = LinesOf(path);
  ASSERT_TRUE(lines.size() == messages.size());
  ASSERT_TRUE(written.size() == messages.size());
  auto reopened = SessionStore::Open(path);
  ASSERT_TRUE(reopened.has_value());
  EXPECT_TRUE((*reopened)->entry_ids() == written);
  EXPECT_EQ((*reopened)->entry_ids()[0], std::string());
  for (size_t i = 1; i < lines.size(); ++i)
    EXPECT_EQ((*reopened)->entry_ids()[i], *Parsed(lines[i]).FindString("id"));
  EXPECT_EQ((*reopened)->TakeHistory().size(), messages.size());
}

MINISWE_TEST(Store_TheNextEntryIdIsTheOneAppendGives) {
  Dirs d;
  auto store = SessionStore::Create(d.root, d.cwd);
  const std::string first = store->next_entry_id();
  EXPECT_EQ(store->next_entry_id(), first);  // stays until it is used
  store->Append(User("q"));
  EXPECT_EQ(store->entry_ids().back(), first);
  const std::string second = store->next_entry_id();
  EXPECT_NE(second, first);
  store->Append(Reply("a", 1));
  EXPECT_EQ(store->entry_ids().back(), second);
}

MINISWE_TEST(Store_AFirstKeptPastTheLastMessageIsTheRecordItself) {
  // A reply failed after the cut: the record keeps nothing, and its index is its own.
  Dirs d;
  const base::ListValue expected =
      History({SystemMessage(), User("q"), Partial("failed"), Record("S", 3), User("again")});
  auto store = SessionStore::Create(d.root, d.cwd);
  for (size_t i = 1; i < expected.size(); ++i) store->Append(expected[i].GetDict());
  EXPECT_EQ(store->error(), std::string());
  const base::FilePath path = PathOf(d, *store);
  store.reset();
  const std::vector<std::string> lines = LinesOf(path);
  const base::DictValue record = Parsed(lines[3]);
  EXPECT_EQ(*record.FindString("firstKeptEntryId"), *record.FindString("id"));
  auto reopened = SessionStore::Open(path);
  ASSERT_TRUE(reopened.has_value());
  EXPECT_TRUE((*reopened)->TakeHistory() == expected);
}

MINISWE_TEST(Store_ARecordThatCannotBeStoredIsAFailure) {
  Dirs d;
  for (int first_kept : {0, 3, -1}) {
    auto store = SessionStore::Create(d.root, d.cwd);
    store->Append(User("q"));
    store->Append(Record("S", first_kept));  // the record is at 2: 1 and 2 would do
    EXPECT_NE(store->error(), std::string());
  }
  auto store = SessionStore::Create(d.root, d.cwd);
  store->Append(User("q"));
  store->Append(base::DictValue().Set("role", "compaction").Set("content", "no extra"));
  EXPECT_NE(store->error(), std::string());
}

MINISWE_TEST(Store_FilesAndDirectoriesArePrivate) {
  Dirs d;
  ASSERT_TRUE(base::CreateDirectory(d.root));
  ASSERT_TRUE(base::SetPosixFilePermissions(d.root, 0755));
  auto store = SessionStore::Create(d.root, d.cwd);
  store->Append(User("q"));
  const base::FilePath path = PathOf(d, *store);
  EXPECT_EQ(Mode(path), 0600);
  EXPECT_EQ(Mode(path.DirName()), 0700);
  EXPECT_EQ(Mode(d.root), 0755);  // not ours to change
  // Missing parents are private too.
  Dirs fresh;
  auto deep = SessionStore::Create(fresh.root.Append("a").Append("b"), fresh.cwd);
  deep->Append(User("q"));
  EXPECT_EQ(Mode(fresh.root), 0700);
  EXPECT_EQ(Mode(fresh.root.Append("a").Append("b")), 0700);
}

MINISWE_TEST(Store_AnIncompleteLastLineIsRemovedAndACompleteOneKept) {
  Dirs d;
  const std::string good = Msg("e1", "", kUserJson);
  // Cut off in the middle.
  WriteLines(d.other, {Head(), good, Msg("e2", "e1", kUserJson).substr(0, 40)}, false);
  {
    auto store = SessionStore::Open(d.other);
    ASSERT_TRUE(store.has_value());
    EXPECT_EQ((*store)->TakeHistory().size(), size_t{2});
  }
  EXPECT_EQ(Read(d.other), Head() + "\n" + good + "\n");
  // Whole, but without its newline: kept, and the next line starts on a line of its own.
  WriteLines(d.other, {Head(), good, Msg("e2", "e1", kUserJson)}, false);
  {
    auto store = SessionStore::Open(d.other);
    ASSERT_TRUE(store.has_value());
    EXPECT_EQ((*store)->TakeHistory().size(), size_t{3});
    (*store)->Append(User("next"));
  }
  const std::vector<std::string> lines = LinesOf(d.other);
  ASSERT_TRUE(lines.size() == 4);
  EXPECT_EQ(lines[2], Msg("e2", "e1", kUserJson));
  EXPECT_EQ(*Parsed(lines[3]).FindString("parentId"), std::string("e2"));
  // A line cut off at the header leaves nothing to resume.
  WriteLines(d.other, {Head().substr(0, 30)}, false);
  EXPECT_FALSE(SessionStore::Open(d.other).has_value());
  EXPECT_EQ(Read(d.other), Head().substr(0, 30));
}

MINISWE_TEST(Store_DamageIsAnErrorThatNamesTheLineAndChangesNothing) {
  Dirs d;
  struct Case {
    const char* name;
    std::vector<std::string> lines;
    const char* line;  ///< the line that the error names
  };
  const std::string tool_calls_of_partial =
      R"({"role":"assistant","content":"","extra":{"partial":true},"tool_calls":[{"id":"c","type":)"
      R"("function","function":{"name":"bash","arguments":"{}"}}]})";
  const Case cases[] = {
      {"not JSON", {Head(), Msg("e1", "", kUserJson), "this is not json", Msg("e3", "e2", kUserJson)}, "line 3"},
      {"wrong parent", {Head(), Msg("e1", "", kUserJson), Msg("e2", "zzz", kUserJson)}, "line 3"},
      {"a parent for the first", {Head(), Msg("e1", "e0", kUserJson)}, "line 2"},
      {"a branch", {Head(), Msg("e1", "", kUserJson), Msg("e2", "e1", kUserJson), Msg("e3", "e1", kUserJson)}, "line 4"},
      {"a newer version", {Head("2"), Msg("e1", "", kUserJson)}, "line 1"},
      {"a result without its call", {Head(), Msg("e1", "", kUserJson), Msg("e2", "e1", kResultJson)}, "line 3"},
      {"a result of another call",
       {Head(), Msg("e1", "", kCallJson), Msg("e2", "e1", R"({"role":"tool","tool_call_id":"x","content":""})")}, "line 3"},
      {"a result of a partial reply",
       {Head(), Msg("e1", "", tool_calls_of_partial), Msg("e2", "e1", kResultJson)}, "line 3"},
      {"a call without a result, then a user message",
       {Head(), Msg("e1", "", kCallJson), Msg("e2", "e1", kUserJson)}, "line 3"},
      {"a call without a result, then a partial reply",
       {Head(), Msg("e1", "", kCallJson), Msg("e2", "e1", tool_calls_of_partial)}, "line 3"},
      {"results out of order",
       {Head(), Msg("e1", "", R"({"role":"assistant","tool_calls":[{"id":"a","function":{"name":"n","arguments":""}},{"id":"b","function":{"name":"n","arguments":""}}]})"),
        Msg("e2", "e1", R"({"role":"tool","tool_call_id":"b","content":""})")}, "line 3"},
      {"an unknown first kept message",
       {Head(), Msg("e1", "", kUserJson),
        R"({"type":"compaction","id":"e2","parentId":"e1","timestamp":"t","firstKeptEntryId":"nope","message":{"role":"compaction","content":"S"}})"}, "line 3"},
      {"a record without a first kept message",
       {Head(), Msg("e1", "", kUserJson), Msg("e2", "e1", R"({"role":"compaction","content":"S"})", "compaction")}, "line 3"},
      {"a record that is a message", {Head(), Msg("e1", "", R"({"role":"compaction","content":"S"})")}, "line 2"},
      {"a message that is a record",
       {Head(), R"({"type":"compaction","id":"e1","parentId":null,"timestamp":"t","firstKeptEntryId":"e1","message":{"role":"user","content":""}})"}, "line 2"},
      {"not a session", {Msg("e1", "", kUserJson)}, "line 1"},
      {"another format", {R"({"type":"session","format":"pi","version":1,"id":"x","cwd":"/"})"}, "line 1"},
      {"a header without id", {R"({"type":"session","format":"miniswe-pi-session","version":1,"cwd":"/work"})"}, "line 1"},
      {"a header without a directory", {R"({"type":"session","format":"miniswe-pi-session","version":1,"id":"x"})"}, "line 1"},
      {"text", {"hello"}, "line 1"},
      {"an empty line", {Head(), "", Msg("e1", "", kUserJson)}, "line 2"},
      {"no id", {Head(), R"({"type":"message","parentId":null,"message":{"role":"user","content":""}})"}, "line 2"},
      {"an id that is not text", {Head(), R"({"type":"message","id":5,"parentId":null,"message":{"role":"user","content":""}})"}, "line 2"},
      {"an empty id", {Head(), Msg("", "", kUserJson)}, "line 2"},
      {"the same id twice", {Head(), Msg("e1", "", kUserJson), Msg("e1", "e1", kUserJson)}, "line 3"},
      {"a parent that is not text", {Head(), R"({"type":"message","id":"e1","parentId":5,"message":{"role":"user","content":""}})"}, "line 2"},
      {"an unknown type", {Head(), Msg("e1", "", kUserJson, "label")}, "line 2"},
      {"no message", {Head(), R"({"type":"message","id":"e1","parentId":null})"}, "line 2"},
      {"a message that is a list", {Head(), Msg("e1", "", "[1]")}, "line 2"},
      {"no role", {Head(), Msg("e1", "", R"({"content":"hi"})")}, "line 2"},
      {"a role that is a number", {Head(), Msg("e1", "", R"({"role":5,"content":"hi"})")}, "line 2"},
      {"a system message", {Head(), Msg("e1", "", R"({"role":"system","content":"hi"})")}, "line 2"},
      {"content that is a number", {Head(), Msg("e1", "", R"({"role":"user","content":5})")}, "line 2"},
      {"content that is a list", {Head(), Msg("e1", "", R"({"role":"user","content":[{"type":"text"}]})")}, "line 2"},
      {"calls that are no list", {Head(), Msg("e1", "", R"({"role":"assistant","content":"","tool_calls":"x"})")}, "line 2"},
      {"calls that are a dictionary", {Head(), Msg("e1", "", R"({"role":"assistant","content":"","tool_calls":{}})")}, "line 2"},
      {"a call that is a number", {Head(), Msg("e1", "", R"({"role":"assistant","content":"","tool_calls":[5]})")}, "line 2"},
      {"a call without a function", {Head(), Msg("e1", "", R"({"role":"assistant","content":"","tool_calls":[{"id":"c"}]})")}, "line 2"},
      {"a call without an id", {Head(), Msg("e1", "", R"({"role":"assistant","content":"","tool_calls":[{"function":{"name":"n","arguments":""}}]})")}, "line 2"},
      {"a call with an empty id", {Head(), Msg("e1", "", R"({"role":"assistant","content":"","tool_calls":[{"id":"","function":{"name":"n","arguments":""}}]})")}, "line 2"},
      {"a call whose name is a number", {Head(), Msg("e1", "", R"({"role":"assistant","content":"","tool_calls":[{"id":"c","function":{"name":5,"arguments":""}}]})")}, "line 2"},
      {"a call without arguments", {Head(), Msg("e1", "", R"({"role":"assistant","content":"","tool_calls":[{"id":"c","function":{"name":"n"}}]})")}, "line 2"},
      {"calls of a user", {Head(), Msg("e1", "", R"({"role":"user","content":"","tool_calls":[]})")}, "line 2"},
      {"a result without an id", {Head(), Msg("e1", "", R"({"role":"tool","content":"x"})")}, "line 2"},
      {"extra that is a list", {Head(), Msg("e1", "", R"({"role":"user","content":"","extra":[]})")}, "line 2"},
      {"a huge token count",
       {Head(), Msg("e1", "", R"({"role":"assistant","content":"","extra":{"response":{"usage":{"total_tokens":1e300}}}})")}, "line 2"},
  };
  for (const Case& c : cases) {
    const std::string error = OpenFailure(d, c.lines);
    if (!Has(error, "x.jsonl") || !Has(error, c.line))
      EXPECT_EQ(std::string(c.name) + ": " + error, std::string("an error that names the file and ") + c.line);
  }
  // The last line is incomplete, but an earlier one is damaged: nothing is removed.
  const std::string error =
      OpenFailure(d, {Head(), Msg("e1", "", kUserJson), Msg("e2", "zzz", kUserJson), "{\"type\""}, false);
  EXPECT_TRUE(Has(error, "line 3"));
  // The file is not there.
  EXPECT_FALSE(SessionStore::Open(d.dir.GetPath().Append("missing.jsonl")).has_value());
  EXPECT_NE(OpenFailure(d, {}), std::string());  // an empty file
  // What a provider may report must not make its session unreadable.
  WriteLines(d.other, {Head(), Msg("e1", "", R"({"role":"assistant","content":"","extra":{"response":{"usage":{"prompt_tokens":-5}}}})")});
  EXPECT_TRUE(SessionStore::Open(d.other).has_value());
  // Valid, however odd: nothing but nulls and unknown members.
  WriteLines(d.other, {Head(), Msg("e1", "", R"({"role":"assistant","content":null,"reasoning":5,"extra":{"x":[1]},"tool_calls":null})")});
  EXPECT_TRUE(SessionStore::Open(d.other).has_value());
}

MINISWE_TEST(Store_CallsWithoutAResultGetOneThatSaysSo) {
  Dirs d;
  const std::string three =
      R"({"role":"assistant","content":null,"tool_calls":[{"id":"a","function":{"name":"n","arguments":""}},{"id":"b","function":{"name":"n","arguments":""}},{"id":"c","function":{"name":"n","arguments":""}}]})";
  // The program died while writing the results: the first is there.
  WriteLines(d.other, {Head(), Msg("e1", "", kUserJson), Msg("e2", "e1", three),
                       Msg("e3", "e2", R"({"role":"tool","tool_call_id":"a","content":"first"})")});
  {
    auto store = SessionStore::Open(d.other);
    ASSERT_TRUE(store.has_value());
    const base::ListValue history = (*store)->TakeHistory();
    ASSERT_TRUE(history.size() == 6);
    EXPECT_EQ(*history[3].GetDict().FindString("content"), std::string("first"));
    for (size_t i : {4u, 5u}) {
      const base::DictValue& result = history[i].GetDict();
      EXPECT_EQ(*result.FindString("role"), std::string("tool"));
      EXPECT_EQ(*result.FindString("tool_call_id"), std::string(i == 4 ? "b" : "c"));
      EXPECT_EQ(*result.FindString("content"), std::string(kInterruptedCall));
      EXPECT_EQ(result.FindDict("extra")->FindBool("is_error"), std::optional<bool>(true));
      EXPECT_TRUE(result.FindDict("extra")->FindDouble("timestamp").has_value());
    }
  }
  // They are on disk now, once.
  std::vector<std::string> lines = LinesOf(d.other);
  ASSERT_TRUE(lines.size() == 6);
  EXPECT_EQ(*Parsed(lines[5]).FindString("parentId"), *Parsed(lines[4]).FindString("id"));
  const std::string after_first = Read(d.other);
  {
    auto store = SessionStore::Open(d.other);
    ASSERT_TRUE(store.has_value());
    EXPECT_EQ((*store)->TakeHistory().size(), size_t{6});
  }
  EXPECT_EQ(Read(d.other), after_first);

  // None of them has one, and the file does not end with a newline after the call.
  WriteLines(d.other, {Head(), Msg("e1", "", three)}, false);
  {
    auto store = SessionStore::Open(d.other);
    ASSERT_TRUE(store.has_value());
    EXPECT_EQ((*store)->TakeHistory().size(), size_t{5});
  }
  EXPECT_EQ(LinesOf(d.other).size(), size_t{5});

  // A reply that did not arrive whole is never sent, so its calls need nothing.
  const std::string partial =
      R"({"role":"assistant","content":"","extra":{"partial":true},"tool_calls":[{"id":"c","function":{"name":"n","arguments":""}}]})";
  WriteLines(d.other, {Head(), Msg("e1", "", kUserJson), Msg("e2", "e1", partial)});
  const std::string before = Read(d.other);
  {
    auto store = SessionStore::Open(d.other);
    ASSERT_TRUE(store.has_value());
    EXPECT_EQ((*store)->TakeHistory().size(), size_t{3});
  }
  EXPECT_EQ(Read(d.other), before);
}

MINISWE_TEST(Store_WhatIsAppendedAfterRepairsFollowsTheLastEntry) {
  Dirs d;
  auto store = SessionStore::Create(d.root, d.cwd);
  store->Append(User("q"));
  store->Append(Asking({"a", "b"}));
  store->Append(ResultOf("a"));
  const base::FilePath path = PathOf(d, *store);
  store.reset();
  {
    auto reopened = SessionStore::Open(path);
    ASSERT_TRUE(reopened.has_value());
    (*reopened)->Append(User("after"));
    EXPECT_EQ((*reopened)->error(), std::string());
    EXPECT_FALSE((*reopened)->TakeHistory().empty());
  }
  auto again = SessionStore::Open(path);
  ASSERT_TRUE(again.has_value());
  const base::ListValue history = (*again)->TakeHistory();
  ASSERT_TRUE(history.size() == 6);
  EXPECT_EQ(*history[4].GetDict().FindString("content"), std::string(kInterruptedCall));
  EXPECT_EQ(*history[5].GetDict().FindString("content"), std::string("after"));
}

MINISWE_TEST(Store_ADirectoryNameCanBeShared) {
  Dirs d;
  const base::FilePath slash = d.dir.GetPath().Append("a").Append("b");
  const base::FilePath dash = d.dir.GetPath().Append("a-b");
  for (const auto& [cwd, text] : {std::pair(slash, "in a/b"), std::pair(dash, "in a-b")}) {
    auto store = SessionStore::Create(d.root, cwd);
    store->Append(User(text));
  }
  for (const auto& [cwd, text] : {std::pair(slash, "in a/b"), std::pair(dash, "in a-b")}) {
    const auto found = ListSessions(d.root, cwd, 10);
    ASSERT_TRUE(found.size() == 1);
    EXPECT_EQ(found[0].title, std::string(text));
    EXPECT_EQ(found[0].cwd, cwd);
  }
  EXPECT_TRUE(ListSessions(d.root, d.dir.GetPath().Append("c"), 10).empty());
}

MINISWE_TEST(Store_TheTitleIsFoundBeyondTheFirstChunkOfTheFile) {
  Dirs d;
  auto store = SessionStore::Create(d.root, d.cwd);
  // Replies fill more than the first 16 KiB before the first message of the user.
  for (int i = 0; i < 8; ++i) store->Append(Reply(std::string(4000, 'x')));
  store->Append(User("late title\nsecond line"));
  const auto found = ListSessions(d.root, d.cwd, 10);
  ASSERT_TRUE(found.size() == 1);
  EXPECT_EQ(found[0].title, std::string("late title"));
  EXPECT_EQ(found[0].id, store->id());
}

MINISWE_TEST(Store_TheTitleOfASkillIsTheCommand) {
  Dirs d;
  auto store = SessionStore::Create(d.root, d.cwd);
  store->Append(User("<skill name=\"pdf\" location=\"/s/SKILL.md\">\nThe body.\n</skill>\n\n"
                     "do this\nand that"));
  const auto found = ListSessions(d.root, d.cwd, 10);
  ASSERT_TRUE(found.size() == 1);
  EXPECT_EQ(found[0].title, std::string("/skill:pdf do this"));
}

MINISWE_TEST(Store_ListIsNewestFirstAndSkipsWhatIsNoSession) {
  Dirs d;
  std::vector<std::string> ids;
  for (const char* text : {"old\nsecond line", "middle", "new", ""}) {
    auto store = SessionStore::Create(d.root, d.cwd);
    if (*text) store->Append(User(text));
    else store->Append(Reply("no user message yet"));
    ids.push_back(store->id());
  }
  const base::Time now = base::Time::Now();
  for (size_t i = 0; i < ids.size(); ++i) {
    const base::Time when = now - base::Hours(10 - static_cast<int>(i));
    ASSERT_TRUE(base::TouchFile(*FindSession(d.root, ids[i]), when, when));
  }
  const base::FilePath dir = FindSession(d.root, ids[0])->DirName();
  ASSERT_TRUE(base::WriteFile(dir.Append("junk.jsonl"), "not json\n"));
  ASSERT_TRUE(base::WriteFile(dir.Append("notes.txt"), "hello"));
  const auto all = ListSessions(d.root, d.cwd, 20);
  ASSERT_TRUE(all.size() == 4);
  EXPECT_EQ(all[0].id, ids[3]);
  EXPECT_EQ(all[1].id, ids[2]);
  EXPECT_EQ(all[3].id, ids[0]);
  EXPECT_EQ(all[3].title, std::string("old"));  // the first line only
  EXPECT_EQ(all[2].title, std::string("middle"));
  EXPECT_EQ(all[0].title, std::string());
  EXPECT_EQ(all[1].cwd, d.cwd);
  EXPECT_EQ(all[1].path, *FindSession(d.root, ids[2]));
  EXPECT_TRUE(all[1].modified > all[2].modified);
  EXPECT_EQ(ListSessions(d.root, d.cwd, 2).size(), size_t{2});
  EXPECT_TRUE(ListSessions(d.root.Append("nothing"), d.cwd, 20).empty());
}

MINISWE_TEST(Store_ADirectoryIsTheSameHoweverItIsWritten) {
  Dirs d;
  ASSERT_TRUE(base::CreateDirectory(d.cwd));
  const base::FilePath link = d.cwd.DirName().Append("link");
  ASSERT_TRUE(base::CreateSymbolicLink(d.cwd, link));
  auto store = SessionStore::Create(d.root, link.Append("."));
  EXPECT_EQ(store->cwd(), d.cwd);
  store->Append(User("q"));
  EXPECT_EQ(ListSessions(d.root, d.cwd, 20).size(), size_t{1});
  EXPECT_EQ(ListSessions(d.root, link, 20).size(), size_t{1});
}

MINISWE_TEST(Store_ADamagedSessionIsListedSoThatOpeningItTells) {
  Dirs d;
  auto store = SessionStore::Create(d.root, d.cwd);
  store->Append(User("q"));
  const base::FilePath path = PathOf(d, *store);
  store.reset();
  WriteLines(path, {LinesOf(path)[0], "garbage", Msg("e1", "", kUserJson)});
  EXPECT_EQ(ListSessions(d.root, d.cwd, 20).size(), size_t{1});
  EXPECT_FALSE(SessionStore::Open(path).has_value());
}

MINISWE_TEST(Store_FindSessionByIdOrPrefix) {
  Dirs d;
  for (const char* dir : {"--a--", "--b--"}) ASSERT_TRUE(base::CreateDirectory(d.root.Append(dir)));
  for (const auto& [dir, name] :
       {std::pair("--a--", "2026-12-01T10-00-00-000Z_abc1.jsonl"),
        std::pair("--b--", "2026-12-02T10-00-00-000Z_abc2.jsonl"),
        std::pair("--b--", "2026-12-02T10-00-00-000Z_ab.jsonl"),
        std::pair("--b--", "2026-12-03T10-00-00-000Z_xyz.jsonl")})
    ASSERT_TRUE(base::WriteFile(d.root.Append(dir).Append(name), ""));
  const auto found = FindSession(d.root, "abc1");
  ASSERT_TRUE(found.has_value());  // exact, in any directory
  EXPECT_EQ(found->BaseName().value(), std::string("2026-12-01T10-00-00-000Z_abc1.jsonl"));
  EXPECT_EQ(FindSession(d.root, "xy")->BaseName().value(),
            std::string("2026-12-03T10-00-00-000Z_xyz.jsonl"));
  EXPECT_EQ(FindSession(d.root, "ab")->BaseName().value(),
            std::string("2026-12-02T10-00-00-000Z_ab.jsonl"));  // exact wins over a prefix
  const auto ambiguous = FindSession(d.root, "abc");
  ASSERT_TRUE(!ambiguous.has_value());
  EXPECT_TRUE(Has(ambiguous.error(), "abc"));
  EXPECT_TRUE(Has(ambiguous.error(), "more than one"));
  EXPECT_TRUE(Has(FindSession(d.root, "nope").error(), "nope"));
  EXPECT_FALSE(FindSession(d.root, "").has_value());
  EXPECT_FALSE(FindSession(d.root, "../x").has_value());
  EXPECT_FALSE(FindSession(d.root.Append("nothing"), "abc1").has_value());
}

MINISWE_TEST(Store_TheFileStaysLockedAgainstOtherProcesses) {
  Dirs d;
  auto store = SessionStore::Create(d.root, d.cwd);
  store->Append(User("q"));
  const base::FilePath file = PathOf(d, *store);
  const std::string path = file.value();
  // A child process, which holds no lock of ours: can it lock the file?
  const auto can_lock = [&] {
    const pid_t child = fork();
    if (child == 0) {
      const int fd = open(path.c_str(), O_RDWR);
      struct flock lock = {};
      lock.l_type = F_WRLCK;
      lock.l_whence = SEEK_SET;
      _exit(fd >= 0 && fcntl(fd, F_SETLK, &lock) == 0 ? 0 : 3);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
  };
  EXPECT_FALSE(can_lock());
  store.reset();
  EXPECT_TRUE(can_lock());  // and it is let go

  // A child that holds the lock: Open() is refused and changes nothing.
  int ready[2];
  ASSERT_TRUE(pipe(ready) == 0);
  const pid_t holder = fork();
  if (holder == 0) {
    const int fd = open(path.c_str(), O_RDWR);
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
  EXPECT_EQ(read(ready[0], &result, 1), ssize_t{1});
  EXPECT_EQ(result, 'y');
  const std::string before = Read(file);
  auto refused = SessionStore::Open(file);
  EXPECT_FALSE(refused.has_value());
  if (!refused.has_value()) EXPECT_TRUE(Has(refused.error(), path));
  kill(holder, SIGKILL);
  waitpid(holder, nullptr, 0);
  close(ready[0]);
  close(ready[1]);
  EXPECT_EQ(Read(file), before);
  EXPECT_TRUE(SessionStore::Open(file).has_value());
}

MINISWE_TEST(Store_AFailedWriteIsReportedAndNothingMoreIsWritten) {
  Dirs d;
  // No directory can be made below a file.
  ASSERT_TRUE(base::WriteFile(d.other, "x"));
  auto blocked = SessionStore::Create(d.other.Append("sessions"), d.cwd);
  blocked->Append(User("q"));
  EXPECT_NE(blocked->error(), std::string());
  EXPECT_FALSE(blocked->saved());
  blocked->Append(User("more"));  // nothing happens

  // A write that fails halfway: the file is too large for the process.
  auto store = SessionStore::Create(d.root, d.cwd);
  store->Append(User("q"));
  ASSERT_TRUE(store->error().empty());
  const base::FilePath path = PathOf(d, *store);
  const int64_t size = *base::GetFileSize(path);
  struct rlimit old = {};
  getrlimit(RLIMIT_FSIZE, &old);
  signal(SIGXFSZ, SIG_IGN);
  struct rlimit small = old;
  small.rlim_cur = static_cast<rlim_t>(size + 100);
  setrlimit(RLIMIT_FSIZE, &small);
  store->Append(User(std::string(1000, 'x')));
  setrlimit(RLIMIT_FSIZE, &old);
  signal(SIGXFSZ, SIG_DFL);
  EXPECT_NE(store->error(), std::string());
  const int64_t damaged = *base::GetFileSize(path);
  EXPECT_TRUE(damaged > size);  // part of the line
  store->Append(User("after the failure"));
  EXPECT_EQ(*base::GetFileSize(path), damaged);
  store.reset();
  // What is left is an incomplete last line, which the next start removes.
  auto reopened = SessionStore::Open(path);
  ASSERT_TRUE(reopened.has_value());
  EXPECT_EQ((*reopened)->TakeHistory().size(), size_t{2});
}

MINISWE_TEST(Commands_Parse) {
  const auto parsed = ParseCommand("/compact a b");
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->name, std::string("compact"));
  EXPECT_EQ(parsed->argument, std::string("a b"));

  // The name need not be a command, and the argument is trimmed.
  const auto unknown = ParseCommand("  /tmp is full  \n");
  ASSERT_TRUE(unknown.has_value());
  EXPECT_EQ(unknown->name, std::string("tmp"));
  EXPECT_EQ(unknown->argument, std::string("is full"));
  const auto tab = ParseCommand("/h-x_1\tyes");
  ASSERT_TRUE(tab.has_value());
  EXPECT_EQ(tab->name, std::string("h-x_1"));
  EXPECT_EQ(tab->argument, std::string("yes"));
  const auto lines = ParseCommand("/compact\nthe parser");
  ASSERT_TRUE(lines.has_value());
  EXPECT_EQ(lines->argument, std::string("the parser"));
  const auto bare = ParseCommand("/session");
  ASSERT_TRUE(bare.has_value());
  EXPECT_TRUE(bare->argument.empty());

  // A path, an upper-case word, a bare slash and a double one are messages.
  for (const char* message : {"/home/me/x.c", "/", "/Compact", "//x", "", "  ", "compact",
                              "/compact!", "/a.b", "/\xc3\xa9", "/skill:"})
    EXPECT_FALSE(ParseCommand(message).has_value());

  const auto skill = ParseCommand("/skill:pdf-tools do this");
  ASSERT_TRUE(skill.has_value());
  EXPECT_EQ(skill->name, std::string("skill:pdf-tools"));
  EXPECT_EQ(skill->argument, std::string("do this"));
  EXPECT_TRUE(IsSkillCommand(skill->name));
  EXPECT_FALSE(IsSkillCommand("compact"));
}

MINISWE_TEST(Commands_TableAndLookup) {
  std::string names;
  for (const CommandInfo& command : Commands()) {
    names += std::string(names.empty() ? "" : ",") + command.name;
    EXPECT_TRUE(ParseCommand(std::string("/") + command.name).has_value());
    EXPECT_TRUE(std::string(command.description).size() > 0);
  }
  EXPECT_EQ(names, std::string("resume,session,thinking,new,compact,y,c,h,quit"));
  ASSERT_TRUE(FindCommand("resume") != nullptr);
  EXPECT_TRUE(FindCommand("resume")->idle_only && FindCommand("resume")->argument_list);
  EXPECT_TRUE(FindCommand("thinking")->argument_list && !FindCommand("thinking")->idle_only);
  EXPECT_TRUE(FindCommand("compact")->idle_only && FindCommand("new")->idle_only);
  EXPECT_TRUE(FindCommand("quit")->live_only && !FindCommand("h")->live_only);
  EXPECT_FALSE(FindCommand("session")->idle_only);
  EXPECT_TRUE(FindCommand("compct") == nullptr);
  EXPECT_TRUE(FindCommand("Resume") == nullptr);
  EXPECT_TRUE(FindCommand("") == nullptr);
  // pi's levels, and the one that sends nothing.
  std::string levels;
  for (const std::string_view level : ThinkingLevelNames())
    levels += (levels.empty() ? "" : ",") + std::string(level);
  EXPECT_EQ(levels, std::string("default,off,minimal,low,medium,high,xhigh,max"));
  EXPECT_TRUE(IsThinkingLevel("xhigh") && IsThinkingLevel("default"));
  EXPECT_FALSE(IsThinkingLevel("none") || IsThinkingLevel("High") || IsThinkingLevel(""));
}

MINISWE_TEST(Store_ListLeavesOneOut) {
  Dirs d;
  std::vector<std::string> ids;
  std::vector<base::FilePath> paths;
  for (int i = 0; i < 3; ++i) {
    auto store = SessionStore::Create(d.root, d.cwd);
    store->Append(User("question " + std::to_string(i)));
    ids.push_back(store->id());
    paths.push_back(PathOf(d, *store));
  }
  // Newest first.
  for (int i = 0; i < 3; ++i)
    ASSERT_TRUE(base::TouchFile(paths[i], base::Time::Now(), base::Time::Now() - base::Hours(3 - i)));
  const auto all = ListSessions(d.root, d.cwd, 20);
  ASSERT_TRUE(all.size() == 3);
  EXPECT_EQ(all[0].id, ids[2]);

  const auto without = ListSessions(d.root, d.cwd, 20, paths[1]);
  ASSERT_TRUE(without.size() == 2);
  EXPECT_EQ(without[0].id, ids[2]);
  EXPECT_EQ(without[1].id, ids[0]);
  // The one that is left out does not count against the limit.
  const auto limited = ListSessions(d.root, d.cwd, 2, paths[2]);
  ASSERT_TRUE(limited.size() == 2);
  EXPECT_EQ(limited[0].id, ids[1]);
  EXPECT_EQ(limited[1].id, ids[0]);
  // A path that is no session, or that is written another way, changes nothing or leaves
  // the same one out.
  EXPECT_EQ(ListSessions(d.root, d.cwd, 20, d.root.Append("nothing.jsonl")).size(), size_t{3});
  const base::FilePath alias = d.dir.GetPath().Append("alias");
  ASSERT_TRUE(base::CreateSymbolicLink(paths[1].DirName(), alias));
  EXPECT_EQ(ListSessions(d.root, d.cwd, 20, alias.Append(paths[1].BaseName())).size(),
            size_t{2});
  // The default leaves nothing out.
  EXPECT_EQ(ListSessions(d.root, d.cwd, 20, base::FilePath()).size(), size_t{3});
}

MINISWE_TEST(Store_ListingTheOpenOneKeepsItsLock) {
  Dirs d;
  auto held = SessionStore::Create(d.root, d.cwd);
  held->Append(User("open"));
  const base::FilePath file = PathOf(d, *held);
  EXPECT_EQ(held->path(), file);
  auto other = SessionStore::Create(d.root, d.cwd);
  other->Append(User("other"));
  other.reset();
  const std::string path = file.value();
  const auto can_lock = [&] {
    const pid_t child = fork();
    if (child == 0) {
      const int fd = open(path.c_str(), O_RDWR);
      struct flock lock = {};
      lock.l_type = F_WRLCK;
      lock.l_whence = SEEK_SET;
      _exit(fd >= 0 && fcntl(fd, F_SETLK, &lock) == 0 ? 0 : 3);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
  };
  EXPECT_FALSE(can_lock());
  EXPECT_EQ(ListSessions(d.root, d.cwd, 20, held->path()).size(), size_t{1});
  EXPECT_FALSE(can_lock());  // not opened, so not closed
  // Without the exception the list reads the file and the lock of this process is gone.
  EXPECT_EQ(ListSessions(d.root, d.cwd, 20).size(), size_t{2});
  EXPECT_TRUE(can_lock());
}

namespace {

bool WriteText(const base::FilePath& path, const std::string& text) {
  return base::CreateDirectory(path.DirName()) && base::WriteFile(path, text);
}

bool WriteSkillFile(const base::FilePath& path,
                    const std::string& name,
                    const std::string& description,
                    const std::string& body = "BODY") {
  return WriteText(path, "---\nname: " + name + "\ndescription: " + description + "\n---\n" +
                             body + "\n");
}

std::string Names(const Skills& loaded) {
  std::string names;
  for (const Skill& skill : loaded.skills) names += (names.empty() ? "" : ",") + skill.name;
  return names;
}

bool HasWarning(const Skills& loaded, const std::string& part) {
  for (const std::string& warning : loaded.warnings) {
    if (Has(warning, part)) return true;
  }
  return false;
}

}  // namespace

MINISWE_TEST(Skills_DiscoveryHidesNestedAndHonorsLocations) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath root = base::MakeAbsoluteFilePath(dir.GetPath());
  const base::FilePath home = root.Append("home");
  const base::FilePath repo = root.Append("repo");
  const base::FilePath cwd = repo.Append("work");
  ASSERT_TRUE(base::CreateDirectory(home));
  ASSERT_TRUE(base::CreateDirectory(cwd));
  ASSERT_TRUE(base::CreateDirectory(repo.Append(".git")));

  ASSERT_TRUE(WriteSkillFile(cwd.Append(".pi/skills/outer/SKILL.md"), "outer", "outer skill"));
  ASSERT_TRUE(WriteSkillFile(cwd.Append(".pi/skills/outer/inner/SKILL.md"), "inner", "hidden"));
  ASSERT_TRUE(WriteText(cwd.Append(".pi/skills/loose.md"),
                        "---\nname: loose-pi\ndescription: from pi root\n---\nloose\n"));
  ASSERT_TRUE(WriteText(cwd.Append(".agents/skills/root.md"),
                        "---\nname: agents-root\ndescription: not taken\n---\nno\n"));
  ASSERT_TRUE(WriteSkillFile(cwd.Append(".agents/skills/pack/tool/SKILL.md"), "tool", "nested"));
  ASSERT_TRUE(WriteText(cwd.Append(".agents/skills/pack/note.md"),
                        "---\nname: note\ndescription: from a subdirectory\n---\nnote\n"));
  ASSERT_TRUE(WriteSkillFile(repo.Append(".agents/skills/parent/SKILL.md"), "parent", "parent"));
  ASSERT_TRUE(WriteSkillFile(root.Append(".agents/skills/outside/SKILL.md"), "outside", "no"));
  ASSERT_TRUE(WriteSkillFile(home.Append(".config/miniswe/skills/user/SKILL.md"), "user", "user"));
  ASSERT_TRUE(WriteSkillFile(home.Append(".agents/skills/agents/SKILL.md"), "agents", "agents"));
  ASSERT_TRUE(WriteSkillFile(home.Append(".pi/agent/skills/piuser/SKILL.md"), "piuser", "skip"));

  SkillLoadOptions options;
  options.cwd = cwd;
  options.home = home;
  const Skills loaded = LoadSkills(options);
  EXPECT_EQ(Names(loaded), std::string("loose-pi,outer,note,tool,parent,user,agents"));
}

MINISWE_TEST(Skills_FirstNameWinsAndNoSkillsKeepsExplicit) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath root = base::MakeAbsoluteFilePath(dir.GetPath());
  const base::FilePath cwd = root.Append("work");
  const base::FilePath extra = root.Append("extra");
  ASSERT_TRUE(base::CreateDirectory(cwd));
  ASSERT_TRUE(WriteSkillFile(extra.Append("one/SKILL.md"), "same", "from extra", "EXTRA"));
  ASSERT_TRUE(WriteSkillFile(cwd.Append(".pi/skills/one/SKILL.md"), "same", "from project",
                             "PROJECT"));
  ASSERT_TRUE(WriteSkillFile(cwd.Append(".pi/skills/other/SKILL.md"), "other", "other"));

  SkillLoadOptions options;
  options.cwd = cwd;
  options.extra_paths = {extra};
  Skills loaded = LoadSkills(options);
  ASSERT_TRUE(loaded.skills.size() == size_t{2});
  EXPECT_EQ(loaded.skills[0].name, std::string("same"));
  EXPECT_EQ(loaded.skills[0].body, std::string("EXTRA"));
  EXPECT_EQ(loaded.skills[1].name, std::string("other"));
  EXPECT_TRUE(HasWarning(loaded, "collision"));

  options.include_defaults = false;
  loaded = LoadSkills(options);
  ASSERT_TRUE(loaded.skills.size() == size_t{1});
  EXPECT_EQ(loaded.skills[0].name, std::string("same"));
}

MINISWE_TEST(Skills_SkipsBadFilesAndDedupesSymlinks) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath root = base::MakeAbsoluteFilePath(dir.GetPath());
  const base::FilePath cwd = root.Append("work");
  const base::FilePath skills = cwd.Append(".pi/skills");
  ASSERT_TRUE(base::CreateDirectory(skills));
  ASSERT_TRUE(WriteSkillFile(skills.Append("good/SKILL.md"), "good", "ok", "GOOD"));
  ASSERT_TRUE(WriteText(skills.Append("nodesc/SKILL.md"), "---\nname: nodesc\n---\nbody\n"));
  ASSERT_TRUE(WriteText(skills.Append("broken/SKILL.md"), "---\nname: broken\n"));
  ASSERT_TRUE(WriteText(skills.Append("quiet.md"), "no frontmatter and no description\n"));
  ASSERT_TRUE(base::CreateDirectory(skills.Append("pipe")));
  ASSERT_TRUE(mkfifo(skills.Append("pipe/SKILL.md").value().c_str(), 0600) == 0);
  ASSERT_TRUE(WriteText(skills.Append("big/SKILL.md"),
                        "---\nname: big\ndescription: big\n---\n" + std::string((1 << 20) + 8, 'x')));
  ASSERT_TRUE(WriteSkillFile(root.Append("shared/SKILL.md"), "good", "shared"));
  ASSERT_TRUE(base::CreateDirectory(skills.Append("alias")));
  ASSERT_TRUE(base::CreateSymbolicLink(skills.Append("good/SKILL.md"),
                                       skills.Append("alias/SKILL.md")));
  ASSERT_TRUE(WriteText(skills.Append(".gitignore"), "ignored/\n"));
  ASSERT_TRUE(WriteSkillFile(skills.Append("ignored/SKILL.md"), "ignored", "no"));
  ASSERT_TRUE(WriteSkillFile(skills.Append(".hidden/SKILL.md"), "hidden", "no"));
  ASSERT_TRUE(WriteSkillFile(skills.Append("node_modules/pkg/SKILL.md"), "pkg", "no"));

  SkillLoadOptions options;
  options.cwd = cwd;
  const Skills loaded = LoadSkills(options);
  EXPECT_EQ(Names(loaded), std::string("good"));
  EXPECT_TRUE(HasWarning(loaded, "description is required"));
  EXPECT_TRUE(HasWarning(loaded, "could not read the frontmatter"));
  EXPECT_TRUE(HasWarning(loaded, "not a regular file"));
  EXPECT_TRUE(HasWarning(loaded, "larger than 1 MiB"));
}

MINISWE_TEST(Skills_PromptEscapesAndHidesDisabled) {
  Skill shown;
  shown.name = "a&b";
  shown.description = "use <x> and \"y\"";
  shown.file_path = base::FilePath("/skills/a&b/SKILL.md");
  Skill hidden = shown;
  hidden.name = "secret";
  hidden.disable_model_invocation = true;
  const std::string text = FormatSkillsForPrompt({shown, hidden}, "read");
  EXPECT_TRUE(Has(text, "Use the read tool"));
  EXPECT_TRUE(Has(text, "<name>a&amp;b</name>"));
  EXPECT_TRUE(Has(text, "use &lt;x&gt; and &quot;y&quot;"));
  EXPECT_TRUE(Has(text, "/skills/a&amp;b/SKILL.md"));
  EXPECT_FALSE(Has(text, "secret"));
  EXPECT_TRUE(FormatSkillsForPrompt({hidden}, "read").empty());
  EXPECT_TRUE(FormatSkillsForPrompt({}, "read").empty());
}

MINISWE_TEST(Skills_ExpandLeavesUnknownNames) {
  Skill skill;
  skill.name = "pdf-tools";
  skill.file_path = base::FilePath("/tmp/pdf/SKILL.md");
  skill.base_dir = base::FilePath("/tmp/pdf");
  skill.body = "Do the work.";
  EXPECT_EQ(ExpandSkillCommand("hello", {skill}), std::string("hello"));
  EXPECT_EQ(ExpandSkillCommand("/skill:missing x", {skill}), std::string("/skill:missing x"));
  const std::string expanded = ExpandSkillCommand("  /skill:pdf-tools do-this  ", {skill});
  EXPECT_TRUE(Has(expanded, "<skill name=\"pdf-tools\" location=\"/tmp/pdf/SKILL.md\">"));
  EXPECT_TRUE(Has(expanded, "References are relative to /tmp/pdf."));
  EXPECT_TRUE(Has(expanded, "Do the work."));
  EXPECT_TRUE(Has(expanded, "</skill>\n\ndo-this"));
  EXPECT_TRUE(expanded.starts_with("<skill"));
}

MINISWE_TEST(Skills_CollapseIsTheReverseOfExpand) {
  Skill skill;
  skill.name = "pdf-tools";
  skill.file_path = base::FilePath("/tmp/pdf/SKILL.md");
  skill.base_dir = base::FilePath("/tmp/pdf");
  skill.body = "Do the work.\n\n<b>Then</b> check it.";
  for (const char* typed : {"/skill:pdf-tools", "/skill:pdf-tools do-this",
                            "/skill:pdf-tools one\n\ntwo\n</skill>\n\nthree"}) {
    const std::string expanded = ExpandSkillCommand(typed, {skill});
    EXPECT_TRUE(expanded.starts_with("<skill "));
    EXPECT_EQ(CollapseSkillBlock(expanded), std::string(typed));
  }
  skill.body.clear();
  EXPECT_EQ(CollapseSkillBlock(ExpandSkillCommand("/skill:pdf-tools x", {skill})),
            std::string("/skill:pdf-tools x"));
}

MINISWE_TEST(Skills_CollapseLeavesOtherText) {
  for (const char* text :
       {"", "hello", "/skill:pdf-tools x", "<skill name=\"a\">\nb\n</skill>",
        "<skill name=\"a\" location=\"/a\">", "<skill name=\"a\" location=\"/a\">\nb",
        "<skill name=\"\" location=\"/a\">\nb\n</skill>",
        "<skill name=\"a\" location=\"/a\">\nb\n</skill> and more",
        "<skill name=\"a\" location=\"/a\">\nb\n</skill>\none line end",
        "see <skill name=\"a\" location=\"/a\">\nb\n</skill>"}) {
    EXPECT_EQ(CollapseSkillBlock(text), std::string(text));
  }
}

MINISWE_TEST(Skills_AnIgnoredSkillFileDoesNotHideTheSkillsBelow) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath cwd = base::MakeAbsoluteFilePath(dir.GetPath());
  const base::FilePath skills = cwd.Append(".pi/skills");
  ASSERT_TRUE(WriteSkillFile(skills.Append("pack/SKILL.md"), "pack", "ignored"));
  ASSERT_TRUE(WriteText(skills.Append("pack/.gitignore"), "/SKILL.md\n"));
  ASSERT_TRUE(WriteSkillFile(skills.Append("pack/tool/SKILL.md"), "tool", "below"));
  // Neither does one that is no file; it is told once.
  ASSERT_TRUE(WriteSkillFile(skills.Append("odd/SKILL.md/deep/SKILL.md"), "deep", "below"));
  const base::FilePath agents = cwd.Append(".agents/skills/pipe");
  ASSERT_TRUE(WriteSkillFile(agents.Append("tool/SKILL.md"), "piped", "below"));
  ASSERT_TRUE(mkfifo(agents.Append("SKILL.md").value().c_str(), 0600) == 0);

  SkillLoadOptions options;
  options.cwd = cwd;
  const Skills loaded = LoadSkills(options);
  EXPECT_EQ(Names(loaded), std::string("deep,tool,piped"));
  ASSERT_TRUE(loaded.warnings.size() == 1);
  EXPECT_TRUE(HasWarning(loaded, "pipe/SKILL.md: not a regular file"));
}

namespace {

/// Loads one `SKILL.md`, in a directory called "folder", whose frontmatter is |yaml|.
Skills LoadFrontmatter(const std::string& yaml) {
  base::ScopedTempDir dir;
  if (!dir.CreateUniqueTempDir()) return {};
  const base::FilePath file = dir.GetPath().Append("folder/SKILL.md");
  if (!WriteText(file, "---\n" + yaml + "---\nBODY\n")) return {};
  SkillLoadOptions options;
  options.include_defaults = false;
  options.extra_paths = {file};
  return LoadSkills(options);
}

/// The description that |yaml|, all of the frontmatter, gives; "(not loaded)" if none.
std::string DescriptionOf(const std::string& yaml) {
  const Skills loaded = LoadFrontmatter(yaml);
  return loaded.skills.size() == 1 ? loaded.skills[0].description : "(not loaded)";
}

/// The same for the name; the directory is "folder".
std::string NameOf(const std::string& yaml) {
  const Skills loaded = LoadFrontmatter(yaml);
  return loaded.skills.size() == 1 ? loaded.skills[0].name : "(not loaded)";
}

}  // namespace

MINISWE_TEST(Skills_FrontmatterBlockScalars) {
  // Folded: a line break is a space, an empty line a line break.
  for (const char* header : {">", ">-", ">+", ">2", ">2-", ">-2", ">- # why"}) {
    EXPECT_EQ(DescriptionOf("description: " + std::string(header) +
                            "\n  Use when: folded\n  text\n\n  next\nname: x\n"),
              std::string("Use when: folded text\nnext"));
  }
  // Literal: the lines stay.
  for (const char* header : {"|", "|-", "|+", "|2-"}) {
    EXPECT_EQ(DescriptionOf("description: " + std::string(header) +
                            "\n  one\n    # two\n\n  - three\nname: x\n"),
              std::string("one\n  # two\n\n- three"));
  }
  // Lines that are indented more are not folded.
  EXPECT_EQ(DescriptionOf("description: >-\n  a\n    b\n  c\n"), std::string("a\n  b\nc"));
  // What follows the block is read.
  EXPECT_EQ(NameOf("description: >-\n  folded\nname: after\n"), std::string("after"));
}

MINISWE_TEST(Skills_FrontmatterScalarsOverSeveralLines) {
  EXPECT_EQ(DescriptionOf("description: first line\n  second line\n  - third line\nname: x\n"),
            std::string("first line second line - third line"));
  EXPECT_EQ(DescriptionOf("description:\n  on the next line\nname: x\n"),
            std::string("on the next line"));
  EXPECT_EQ(DescriptionOf("description: \"first\n  second # no comment\"\nname: x\n"),
            std::string("first second # no comment"));
  EXPECT_EQ(DescriptionOf("description: 'it''s\n\n  here'\n"), std::string("it's\nhere"));
}

MINISWE_TEST(Skills_FrontmatterUnusedFieldsMayHoldAnything) {
  const std::string rest = "name: x\ndescription: d\n";
  for (const char* unused : {
           "allowed-tools:\n  - Read\n  - Bash(git *)\n",
           "allowed-tools:\n- Read\n- Bash\n",
           "allowed-tools: [Read,\n  Bash]\n",
           "metadata:\n  tags:\n    - one\n  text: |\n    no key here\n",
           "license: >-\n  two\n  lines\n",
           "# a comment without a colon\n",
           "argument-hint: \"<file> # x\"\n",
       }) {
    EXPECT_EQ(NameOf(unused + rest), std::string("x"));
    EXPECT_EQ(DescriptionOf(rest + unused), std::string("d"));
  }
}

MINISWE_TEST(Skills_FrontmatterNestedFieldsDoNotCount) {
  const std::string yaml =
      "name: real\ndescription: real one\nmetadata:\n  name: other\n  description: nested\n"
      "  disable-model-invocation: true\n";
  const Skills loaded = LoadFrontmatter(yaml);
  ASSERT_TRUE(loaded.skills.size() == size_t{1});
  EXPECT_EQ(loaded.skills[0].name, std::string("real"));
  EXPECT_EQ(loaded.skills[0].description, std::string("real one"));
  EXPECT_FALSE(loaded.skills[0].disable_model_invocation);
  // Nor do they stand in for a missing one.
  EXPECT_EQ(DescriptionOf("name: x\nmetadata:\n  description: nested\n"),
            std::string("(not loaded)"));
}

MINISWE_TEST(Skills_FrontmatterCommentsAndQuotes) {
  EXPECT_EQ(NameOf("name: x # the name\ndescription: d\n"), std::string("x"));
  EXPECT_EQ(DescriptionOf("description: C#, a#b # comment\n"), std::string("C#, a#b"));
  EXPECT_EQ(DescriptionOf("description: \"a # b\" # comment\n"), std::string("a # b"));
  EXPECT_EQ(DescriptionOf(R"(description: "a\nb\t\"c\" \\ \u00e9 \x41")" "\n"),
            std::string("a\nb\t\"c\" \\ \xc3\xa9 A"));
  EXPECT_EQ(DescriptionOf("'description': 'say \"x\" \\n'\n"), std::string("say \"x\" \\n"));
}

MINISWE_TEST(Skills_FrontmatterDisableModelInvocation) {
  const auto disabled = [](const std::string& value) {
    const Skills loaded =
        LoadFrontmatter("description: d\ndisable-model-invocation: " + value + "\n");
    return loaded.skills.size() == 1 && loaded.skills[0].disable_model_invocation;
  };
  for (const char* yes : {"true", "True", "TRUE", "true # only by hand", "\n  true"})
    EXPECT_TRUE(disabled(yes));
  for (const char* no : {"false", "false # not true", "", "[true]"}) EXPECT_FALSE(disabled(no));
}

MINISWE_TEST(Skills_FrontmatterThatCannotBeRead) {
  for (const char* yaml : {
           "description: \"not closed\n",
           "description: [unclosed bracket\n",
           "description: d\nno key on this line\n",
           "description:\n  - a\n  - list\n",
           "description:\n  a: mapping\n",
           "description:\n",
           "description: ~\n",
       }) {
    const Skills loaded = LoadFrontmatter(yaml);
    EXPECT_TRUE(loaded.skills.empty());
    EXPECT_FALSE(loaded.warnings.empty());
  }
}

MINISWE_TEST(Skills_LinksToTheirOwnDirectoryEnd) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath skills = dir.GetPath().Append("skills");
  ASSERT_TRUE(WriteSkillFile(skills.Append("pack/tool/SKILL.md"), "tool", "d"));
  // Each link leads to all of them again: without a check the paths double with every level.
  for (const char* link : {"a", "b", "pack/up"})
    ASSERT_TRUE(base::CreateSymbolicLink(skills, skills.Append(link)));
  // A link to a directory elsewhere is followed.
  ASSERT_TRUE(WriteSkillFile(dir.GetPath().Append("elsewhere/SKILL.md"), "linked", "d"));
  ASSERT_TRUE(base::CreateSymbolicLink(dir.GetPath().Append("elsewhere"), skills.Append("z")));

  SkillLoadOptions options;
  options.include_defaults = false;
  options.extra_paths = {skills};
  const Skills loaded = LoadSkills(options);
  EXPECT_EQ(Names(loaded), std::string("tool,linked"));
}

MINISWE_TEST(Skills_ScanOfAHugeTreeStops) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath skills = dir.GetPath().Append("skills");
  ASSERT_TRUE(WriteSkillFile(skills.Append("first/SKILL.md"), "first", "d"));
  ASSERT_TRUE(WriteSkillFile(skills.Append("zz/SKILL.md"), "last", "d"));
  // What a link to "/" would lead to.
  const base::FilePath huge = dir.GetPath().Append("huge");
  ASSERT_TRUE(base::CreateDirectory(huge));
  for (int i = 0; i < 10001; ++i)
    ASSERT_TRUE(base::WriteFile(huge.Append(base::NumberToString(i)), ""));
  ASSERT_TRUE(base::CreateSymbolicLink(huge, skills.Append("link")));

  SkillLoadOptions options;
  options.include_defaults = false;
  options.extra_paths = {skills};
  const Skills loaded = LoadSkills(options);
  EXPECT_EQ(Names(loaded), std::string("first"));
  EXPECT_TRUE(HasWarning(loaded, "Stopped looking for skills in " + skills.value()));
}

MINISWE_TEST(Skills_TextIsValidUtf8) {
  const Skills loaded = LoadFrontmatter("name: b\xff\ndescription: d\xff\n");
  ASSERT_TRUE(loaded.skills.size() == size_t{1});
  EXPECT_EQ(loaded.skills[0].name, std::string("b\xef\xbf\xbd"));
  EXPECT_EQ(loaded.skills[0].description, std::string("d\xef\xbf\xbd"));

  // The directory gives the name, and is in the expanded text.
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath file = dir.GetPath().Append("c\xff/SKILL.md");
  ASSERT_TRUE(WriteText(file, "---\ndescription: d\n---\nBODY\n"));
  SkillLoadOptions options;
  options.include_defaults = false;
  options.extra_paths = {file};
  const Skills unnamed = LoadSkills(options);
  ASSERT_TRUE(unnamed.skills.size() == size_t{1});
  EXPECT_EQ(unnamed.skills[0].name, std::string("c\xef\xbf\xbd"));
  EXPECT_EQ(unnamed.skills[0].file_path, file);
  const std::string text = ExpandSkillCommand("/skill:c\xef\xbf\xbd go", unnamed.skills);
  EXPECT_TRUE(Has(text, "BODY"));
  EXPECT_TRUE(base::IsStringUTF8(text));
}
