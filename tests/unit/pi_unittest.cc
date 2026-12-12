// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The text functions of the pi port. Cases marked "upstream" are from pi's tools.test.ts.

#include <algorithm>
#include <string>
#include <vector>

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
