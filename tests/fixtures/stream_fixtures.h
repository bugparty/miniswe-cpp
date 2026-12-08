// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Canned provider responses used by unit and integration tests. They contain no
/// credentials.

#ifndef MINISWE_TESTS_FIXTURES_STREAM_FIXTURES_H_
#define MINISWE_TESTS_FIXTURES_STREAM_FIXTURES_H_

#include <string>
#include <vector>

namespace miniswe::fixtures {

/// Individual SSE events (each `data: ...\n\n`), so tests can send them one by one.
inline std::vector<std::string> TextStreamEvents() {
  return {
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\",\"model\":\"m\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"},"
      "\"finish_reason\":null}],\"usage\":null}\n\n",
      ": keep-alive\n\n",
      "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"content\":\"Hel\"}}]}\n\n",
      "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"reasoning_content\":\"think\"}}]}\n\n",
      "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"content\":\"lo \\u00e9\\u4e16\\ud83d\\ude00\"}}]}\n\n",
      "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\n\n",
      "data: {\"id\":\"c1\",\"model\":\"m\",\"choices\":[],\"usage\":{\"prompt_tokens\":5,"
      "\"completion_tokens\":3,\"total_tokens\":8,\"prompt_tokens_details\":"
      "{\"cached_tokens\":2},\"completion_tokens_details\":{\"reasoning_tokens\":1}}}"
      "\n\n",
      "data: [DONE]\n\n",
  };
}

/// Raw UTF-8 content (not `\u` escapes) so byte-level splits cut multi-byte characters.
inline std::vector<std::string> Utf8StreamEvents() {
  return {
      "data: {\"id\":\"u\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"role\":\"assistant\",\"content\":\"h\xC3\xA9llo \xE4\xB8\x96\xE7\x95\x8C "
      "\xF0\x9F\x98\x80\"}}]}\n\n",
      "data: {\"id\":\"u\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\n\n",
      "data: [DONE]\n\n",
  };
}

/// A bash tool call whose name/arguments are fragmented, a second interleaved call,
/// and a second choice.
inline std::vector<std::string> ToolStreamEvents() {
  return {
      "data: {\"id\":\"t1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":[{\"index\":0,"
      "\"id\":\"call_a\",\"type\":\"function\",\"function\":{\"name\":\"ba\","
      "\"arguments\":\"\"}}]}}]}\n\n",
      "data: {\"id\":\"t1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"tool_calls\":[{\"index\":0,\"function\":{\"name\":\"sh\",\"arguments\":"
      "\"{\\\"comm\"}}]}}]}\n\n",
      "data: {\"id\":\"t1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"tool_calls\":[{\"index\":1,\"id\":\"call_b\",\"type\":\"function\","
      "\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\"}}]}}]}"
      "\n\n",
      "data: {\"id\":\"t1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"and\\\": "
      "\\\"ls -l\\\"}\"}}]}}]}\n\n",
      "data: {\"id\":\"t1\",\"model\":\"m\",\"choices\":[{\"index\":1,\"delta\":"
      "{\"content\":\"second\"}}]}\n\n",
      "data: {\"id\":\"t1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":"
      "{\"tool_calls\":[{\"index\":1,\"function\":{\"arguments\":\" \\\"pwd\\\"}\"}}"
      "]}}]}\n\n",
      "data: {\"id\":\"t1\",\"model\":\"m\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"tool_calls\"},{\"index\":1,\"delta\":{},\"finish_reason\":"
      "\"stop\"}]}\n\n",
      "data: [DONE]\n\n",
  };
}

inline std::string Join(const std::vector<std::string>& parts) {
  std::string out;
  for (const auto& p : parts) out += p;
  return out;
}

inline const char* kNonStreamingText =
    "{\"id\":\"chatcmpl-1\",\"object\":\"chat.completion\",\"created\":1700000000,"
    "\"model\":\"m\",\"system_fingerprint\":\"fp\",\"choices\":[{\"index\":0,"
    "\"message\":{\"role\":\"assistant\",\"content\":\"Hello!\"},\"finish_reason\":"
    "\"stop\"}],\"usage\":{\"prompt_tokens\":9,\"completion_tokens\":2,"
    "\"total_tokens\":11}}";

inline const char* kNonStreamingToolCall =
    "{\"id\":\"chatcmpl-2\",\"model\":\"m\",\"choices\":[{\"index\":0,\"message\":"
    "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":[{\"id\":\"call_1\","
    "\"type\":\"function\",\"function\":{\"name\":\"bash\",\"arguments\":"
    "\"{\\\"command\\\":\\\"echo hi\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}";

}  // namespace miniswe::fixtures

#endif  // MINISWE_TESTS_FIXTURES_STREAM_FIXTURES_H_
