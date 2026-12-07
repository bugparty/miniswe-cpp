// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_TESTS_INTEGRATION_INTEGRATION_UTIL_H_
#define MINISWE_TESTS_INTEGRATION_INTEGRATION_UTIL_H_

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/functional/bind.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"
#include "miniswe/model/openai/chat_completion_client.h"
#include "tests/integration/mock_server.h"
#include "tests/test_util.h"

namespace miniswe::testing {

using namespace miniswe::openai;

// Wakes whichever RunUntil() is waiting; call from any callback.
inline base::RunLoop*& CurrentLoop() {
  static base::RunLoop* loop = nullptr;
  return loop;
}
inline void Poke() {
  if (CurrentLoop()) CurrentLoop()->Quit();
}

// Runs the message loop until |condition| holds. Returns false on a 20 s timeout so
// that a broken test fails instead of hanging.
inline bool RunUntil(const std::function<bool()>& condition,
                     base::TimeDelta limit = base::Seconds(20)) {
  const base::TimeTicks deadline = base::TimeTicks::Now() + limit;
  while (!condition()) {
    if (base::TimeTicks::Now() >= deadline) return false;
    base::RunLoop loop;
    CurrentLoop() = &loop;
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE, loop.QuitClosure(), base::Milliseconds(200));
    loop.Run();
    CurrentLoop() = nullptr;
  }
  return true;
}

// Lets already-posted work and a little time pass; used to assert that nothing
// further happens (no extra callbacks).
inline void Settle(base::TimeDelta duration = base::Milliseconds(150)) {
  base::RunLoop loop;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE, loop.QuitClosure(), duration);
  loop.Run();
}

// Records everything a request reports.
struct Recorder {
  int completions = 0;
  std::optional<CompletionResult> result;
  std::vector<ChatCompletionDelta> deltas;
  std::unique_ptr<RequestHandle> handle;
  std::function<void(const ChatCompletionDelta&)> on_delta_hook;
  bool done() const { return completions > 0; }

  CompletionCallback Completion() {
    return base::BindOnce(
        [](Recorder* self, CompletionResult r) {
          ++self->completions;
          self->result = std::move(r);
          Poke();
        },
        base::Unretained(this));
  }
  DeltaCallback Delta() {
    return base::BindRepeating(
        [](Recorder* self, ChatCompletionDelta d) {
          self->deltas.push_back(d);
          if (self->on_delta_hook) self->on_delta_hook(self->deltas.back());
          Poke();
        },
        base::Unretained(this));
  }
  std::string Text() const {
    std::string text;
    for (const auto& d : deltas) text += d.content;
    return text;
  }
};

inline ClientConfig ConfigFor(const MockServer& server) {
  ClientConfig config;
  config.base_url = server.base_url();
  config.api_key = "test-key";
  config.done_grace_period = base::Milliseconds(100);
  return config;
}

inline ChatCompletionRequest SimpleRequest(const std::string& user = "Hello") {
  ChatCompletionRequest request;
  request.model = "test-model";
  request.messages.push_back(ChatMessage::System("You are a helpful assistant."));
  request.messages.push_back(ChatMessage::User(user));
  return request;
}

inline bool WaitDone(Recorder& r) { return RunUntil([&] { return r.done(); }); }

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_INTEGRATION_INTEGRATION_UTIL_H_
