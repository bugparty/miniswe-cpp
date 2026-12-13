// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The text functions of the pi port. Cases marked "upstream" are from pi's tools.test.ts.

#include <algorithm>
#include <string>
#include <vector>

#include "base/json/json_writer.h"
#include "base/values.h"
#include "miniswe/model/openai/chat_completion_result.h"
#include "miniswe/pi/compaction.h"
#include "miniswe/pi/tools/edit_diff.h"
#include "miniswe/pi/tools/output_accumulator.h"
#include "miniswe/pi/tools/path_utils.h"
#include "miniswe/pi/tools/truncate.h"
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
