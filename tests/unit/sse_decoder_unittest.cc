// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include <string>
#include <vector>

#include "tests/fixtures/stream_fixtures.h"
#include "tests/test_util.h"
#include "miniswe/transport/sse_decoder.h"

namespace miniswe {
namespace {

base::span<const uint8_t> Bytes(const std::string& s) {
  return base::as_byte_span(s);
}

std::vector<SseEvent> DecodeAll(const std::string& input, size_t chunk,
                                bool* incomplete = nullptr,
                                SseDecoder::Error* error = nullptr,
                                SseDecoder::Limits limits = {}) {
  SseDecoder decoder(limits);
  std::vector<SseEvent> events;
  for (size_t i = 0; i < input.size(); i += chunk) {
    decoder.Feed(Bytes(input.substr(i, chunk)));
    for (auto& e : decoder.TakeEvents()) events.push_back(std::move(e));
  }
  decoder.Finish();
  for (auto& e : decoder.TakeEvents()) events.push_back(std::move(e));
  if (incomplete) *incomplete = decoder.has_incomplete_event();
  if (error) *error = decoder.error();
  return events;
}

}  // namespace

MINISWE_TEST(Sse_SingleEvent) {
  auto events = DecodeAll("data: hello\n\n", 1000);
  ASSERT_TRUE(events.size() == 1);
  EXPECT_EQ(events[0].data, std::string("hello"));
  EXPECT_EQ(events[0].event, std::string("message"));
}

MINISWE_TEST(Sse_MultipleEventsInOneChunk) {
  auto events = DecodeAll("data: a\n\ndata: b\n\ndata: c\n\n", 1000);
  ASSERT_TRUE(events.size() == 3);
  EXPECT_EQ(events[2].data, std::string("c"));
}

MINISWE_TEST(Sse_ByteByByteMatchesWhole) {
  const std::string input = fixtures::Join(fixtures::TextStreamEvents());
  auto whole = DecodeAll(input, input.size());
  auto bytes = DecodeAll(input, 1);
  ASSERT_TRUE(whole.size() == bytes.size());
  for (size_t i = 0; i < whole.size(); ++i) {
    EXPECT_EQ(whole[i].data, bytes[i].data);
  }
  // 7 data events; the comment-only block yields no event.
  EXPECT_EQ(whole.size(), size_t{7});
}

MINISWE_TEST(Sse_EverySplitPosition) {
  const std::string input = fixtures::Join(fixtures::Utf8StreamEvents());
  auto whole = DecodeAll(input, input.size());
  for (size_t split = 0; split <= input.size(); ++split) {
    SseDecoder decoder;
    decoder.Feed(Bytes(input.substr(0, split)));
    decoder.Feed(Bytes(input.substr(split)));
    decoder.Finish();
    auto events = decoder.TakeEvents();
    ASSERT_TRUE(events.size() == whole.size());
    for (size_t i = 0; i < events.size(); ++i) EXPECT_EQ(events[i].data, whole[i].data);
  }
}

MINISWE_TEST(Sse_LineEndings) {
  for (const char* eol : {"\n", "\r\n", "\r"}) {
    std::string input = std::string("data: x") + eol + "data: y" + eol + eol +
                        "data: z" + eol + eol;
    for (size_t chunk : {size_t{1}, size_t{3}, input.size()}) {
      auto events = DecodeAll(input, chunk);
      ASSERT_TRUE(events.size() == 2);
      EXPECT_EQ(events[0].data, std::string("x\ny"));
      EXPECT_EQ(events[1].data, std::string("z"));
    }
  }
}

MINISWE_TEST(Sse_CrLfSplitAcrossChunksIsOneLineEnding) {
  SseDecoder decoder;
  decoder.Feed(Bytes("data: a\r"));
  decoder.Feed(Bytes("\n\r"));
  decoder.Feed(Bytes("\n"));
  auto events = decoder.TakeEvents();
  ASSERT_TRUE(events.size() == 1);
  EXPECT_EQ(events[0].data, std::string("a"));
}

MINISWE_TEST(Sse_FieldsCommentsAndRetry) {
  auto events = DecodeAll(
      ": heartbeat\nevent: update\nid: 7\nretry: 1500\ndata\n"
      "data: line1\ndata:line2\nbogus: ignored\n\n",
      2);
  ASSERT_TRUE(events.size() == 1);
  EXPECT_EQ(events[0].event, std::string("update"));
  EXPECT_EQ(events[0].id, std::string("7"));
  EXPECT_TRUE(events[0].retry_ms.has_value() && *events[0].retry_ms == 1500);
  EXPECT_EQ(events[0].data, std::string("\nline1\nline2"));
}

MINISWE_TEST(Sse_CommentOnlyAndEventWithoutDataAreNotDispatched) {
  bool incomplete = true;
  auto events = DecodeAll(": ping\n\nevent: x\n\n: ping\n\n", 5, &incomplete);
  EXPECT_EQ(events.size(), size_t{0});
  EXPECT_FALSE(incomplete);
}

MINISWE_TEST(Sse_LastEventIdPersists) {
  auto events = DecodeAll("id: 1\ndata: a\n\ndata: b\n\n", 4);
  ASSERT_TRUE(events.size() == 2);
  EXPECT_EQ(events[1].id, std::string("1"));
}

MINISWE_TEST(Sse_BomIsIgnoredEvenWhenSplit) {
  const std::string bom = "\xEF\xBB\xBF";
  for (size_t chunk : {size_t{1}, size_t{2}, size_t{100}}) {
    auto events = DecodeAll(bom + "data: ok\n\n", chunk);
    ASSERT_TRUE(events.size() == 1);
    EXPECT_EQ(events[0].data, std::string("ok"));
  }
  // A partial BOM prefix that is not a BOM is ordinary data.
  auto events = DecodeAll("\xEF\xBBx\ndata: ok\n\n", 1);
  ASSERT_TRUE(events.size() == 1);
}

MINISWE_TEST(Sse_Utf8SplitAcrossChunksSurvives) {
  const std::string text = "h\xC3\xA9llo \xE4\xB8\x96 \xF0\x9F\x98\x80";
  auto events = DecodeAll("data: " + text + "\n\n", 1);
  ASSERT_TRUE(events.size() == 1);
  EXPECT_EQ(events[0].data, text);
}

MINISWE_TEST(Sse_IncompleteEventAtEofIsDiscardedAndReported) {
  bool incomplete = false;
  auto events = DecodeAll("data: a\n\ndata: partial", 3, &incomplete);
  EXPECT_EQ(events.size(), size_t{1});
  EXPECT_TRUE(incomplete);
  incomplete = false;
  events = DecodeAll("data: a\n\ndata: b\n", 3, &incomplete);  // no blank line
  EXPECT_EQ(events.size(), size_t{1});
  EXPECT_TRUE(incomplete);
}

MINISWE_TEST(Sse_OversizedLineAndEventAreErrors) {
  SseDecoder::Limits limits;
  limits.max_line_bytes = 16;
  SseDecoder::Error error = SseDecoder::Error::kNone;
  DecodeAll("data: " + std::string(100, 'x') + "\n\n", 7, nullptr, &error, limits);
  EXPECT_TRUE(error == SseDecoder::Error::kLineTooLong);

  limits = {};
  limits.max_event_bytes = 20;
  DecodeAll("data: aaaaaaaaaa\ndata: bbbbbbbbbb\ndata: cccccccccc\n\n", 7, nullptr,
            &error, limits);
  EXPECT_TRUE(error == SseDecoder::Error::kEventTooLarge);
}

MINISWE_TEST(Sse_ErrorStopsFurtherInputButKeepsEarlierEvents) {
  SseDecoder::Limits limits;
  limits.max_line_bytes = 10;
  SseDecoder decoder(limits);
  decoder.Feed(Bytes("data: ok\n\n" + std::string(50, 'z')));
  decoder.Feed(Bytes("data: later\n\n"));
  EXPECT_TRUE(decoder.error() == SseDecoder::Error::kLineTooLong);
  EXPECT_EQ(decoder.TakeEvents().size(), size_t{1});
}

}  // namespace miniswe
