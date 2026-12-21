// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The coroutine layer: posted resume, soft stop, hard stop, waiting() until the
/// result is consumed, and a mini user answer that resumes at once.

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"
#include "miniswe/async/await.h"
#include "miniswe/async/stop_signal.h"
#include "miniswe/async/task.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

using miniswe::async::AwaitAll;
using miniswe::async::AwaitAnswer;
using miniswe::async::AwaitResult;
using miniswe::async::AwaitUserAnswer;
using miniswe::async::Sleep;
using miniswe::async::StopSignal;
using miniswe::async::Task;
using miniswe::testing::Poke;
using miniswe::testing::RunUntil;

namespace {

class FakeHandle {
 public:
  explicit FakeHandle(bool* cancelled) : cancelled_(cancelled) {}
  void Cancel() {
    *cancelled_ = true;
    ++cancels_;
  }
  int cancels() const { return cancels_; }

 private:
  bool* cancelled_;
  int cancels_ = 0;
};

Task<int> Nested(int value) {
  co_return value + 1;
}

Task<int> Outer() {
  int inner = co_await Nested(41);
  co_return inner;
}

MINISWE_TEST(TaskIsLazyUntilAwaitedOrStarted) {
  bool ran = false;
  auto body = [&]() -> Task<void> {
    ran = true;
    co_return;
  };
  Task<void> task = body();
  EXPECT_TRUE(!ran);
  bool done = false;
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  EXPECT_TRUE(!ran);
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_TRUE(ran);
}

MINISWE_TEST(StartPostsTheFirstResumeAndTheDone) {
  bool ran = false;
  bool done = false;
  auto body = [&]() -> Task<void> {
    ran = true;
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  EXPECT_TRUE(!ran);
  EXPECT_TRUE(!done);
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_TRUE(ran);
}

MINISWE_TEST(DestroyingAStartedTaskDoesNotRunDone) {
  bool done = false;
  auto body = []() -> Task<void> {
    co_await Sleep(base::Seconds(30), nullptr);
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; }, &done));
  miniswe::testing::Settle(base::Milliseconds(20));
  task.Reset();
  miniswe::testing::Settle();
  EXPECT_TRUE(!done);
}

MINISWE_TEST(AwaitingATaskContinuesDirectlyAndReturnsTheValue) {
  int result = 0;
  bool done = false;
  auto body = [&]() -> Task<void> {
    result = co_await Outer();
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_EQ(result, 42);
}

MINISWE_TEST(AwaitResultResumesFromAPostedTaskEvenIfStartCompletesAtOnce) {
  bool inside_start = false;
  bool resumed_inside_start = false;
  int value = 0;
  bool done = false;
  auto body = [&]() -> Task<void> {
    value = co_await AwaitResult<int>(
        [&](base::OnceCallback<void(int)> complete) {
          inside_start = true;
          std::move(complete).Run(7);
          inside_start = false;
          return std::unique_ptr<FakeHandle>();
        },
        nullptr);
    resumed_inside_start = inside_start;
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_EQ(value, 7);
  EXPECT_TRUE(!resumed_inside_start);
}

MINISWE_TEST(SoftStopCancelsAndStillDeliversTheResult) {
  StopSignal stop;
  bool cancelled = false;
  base::OnceCallback<void(int)> complete;
  int value = 0;
  bool stopped_after = false;
  bool done = false;
  auto body = [&]() -> Task<void> {
    value = co_await AwaitResult<int>(
        [&](base::OnceCallback<void(int)> done_cb) {
          complete = std::move(done_cb);
          return std::make_unique<FakeHandle>(&cancelled);
        },
        &stop);
    stopped_after = stop.stopped();
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return !complete.is_null(); }));
  EXPECT_TRUE(stop.waiting());
  stop.Stop();
  EXPECT_TRUE(cancelled);
  EXPECT_TRUE(stop.waiting());
  std::move(complete).Run(3);
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_EQ(value, 3);
  EXPECT_TRUE(stopped_after);
  EXPECT_TRUE(!stop.waiting());
}

MINISWE_TEST(WaitingStaysTrueUntilTheCoroutineConsumesTheResult) {
  StopSignal stop;
  base::OnceCallback<void(int)> complete;
  bool saw_waiting_before_consume = false;
  bool done = false;
  auto body = [&]() -> Task<void> {
    co_await AwaitResult<int>(
        [&](base::OnceCallback<void(int)> done_cb) {
          complete = std::move(done_cb);
          return std::unique_ptr<FakeHandle>();
        },
        &stop);
    saw_waiting_before_consume = stop.waiting();
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return !complete.is_null(); }));
  std::move(complete).Run(1);
  EXPECT_TRUE(stop.waiting());
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_TRUE(!saw_waiting_before_consume);
}

MINISWE_TEST(DestroyingAwaitResultCancelsAndIgnoresALateResult) {
  StopSignal stop;
  bool cancelled = false;
  base::OnceCallback<void(int)> complete;
  int cancels_seen = 0;
  auto body = [&]() -> Task<void> {
    co_await AwaitResult<int>(
        [&](base::OnceCallback<void(int)> done_cb) {
          complete = std::move(done_cb);
          auto handle = std::make_unique<FakeHandle>(&cancelled);
          return handle;
        },
        &stop);
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([] {}));
  ASSERT_TRUE(RunUntil([&] { return !complete.is_null(); }));
  task.Reset();
  EXPECT_TRUE(cancelled);
  std::move(complete).Run(9);  // must not resume a destroyed frame
  miniswe::testing::Settle();
  EXPECT_TRUE(cancelled);
  (void)cancels_seen;
}

MINISWE_TEST(AwaitAnswerStopGivesNulloptAndDropsALateAnswer) {
  StopSignal stop;
  base::OnceCallback<void(std::string)> complete;
  std::optional<std::string> got = std::string("unset");
  bool done = false;
  auto body = [&]() -> Task<void> {
    got = co_await AwaitAnswer<std::string>(
        [&](base::OnceCallback<void(std::string)> done_cb) { complete = std::move(done_cb); },
        &stop);
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return !complete.is_null(); }));
  stop.Stop();
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_TRUE(!got.has_value());
  std::move(complete).Run("late");
  miniswe::testing::Settle();
  EXPECT_TRUE(!got.has_value());
}

MINISWE_TEST(AwaitUserAnswerResumesAtOnce) {
  bool in_answer = false;
  bool resumed_in_answer = false;
  base::OnceCallback<void(int)> complete;
  int value = 0;
  bool done = false;
  auto body = [&]() -> Task<void> {
    std::optional<int> answer = co_await AwaitUserAnswer<int>(
        [&](base::OnceCallback<void(int)> done_cb) { complete = std::move(done_cb); }, nullptr);
    resumed_in_answer = in_answer;
    value = answer.value_or(0);
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return !complete.is_null(); }));
  in_answer = true;
  std::move(complete).Run(5);
  in_answer = false;
  EXPECT_TRUE(resumed_in_answer);
  EXPECT_EQ(value, 5);
  ASSERT_TRUE(RunUntil([&] { return done; }));
}

MINISWE_TEST(SleepFiresAndStopEndsTheWait) {
  bool slept = false;
  bool done = false;
  auto body = [&]() -> Task<void> {
    slept = co_await Sleep(base::Milliseconds(1), nullptr);
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_TRUE(slept);

  StopSignal stop;
  bool stopped_sleep = true;
  bool done2 = false;
  auto body2 = [&]() -> Task<void> {
    stopped_sleep = co_await Sleep(base::Seconds(30), &stop);
    co_return;
  };
  Task<void> task2 = body2();
  task2.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done2));
  ASSERT_TRUE(RunUntil([&] { return stop.waiting(); }));
  stop.Stop();
  ASSERT_TRUE(RunUntil([&] { return done2; }));
  EXPECT_TRUE(!stopped_sleep);
}

MINISWE_TEST(DestroyingSleepStopsTheTimer) {
  StopSignal stop;
  auto body = [&]() -> Task<void> { co_await Sleep(base::Seconds(30), &stop); };
  Task<void> task = body();
  task.Start(base::BindOnce([] {}));
  ASSERT_TRUE(RunUntil([&] { return stop.waiting(); }));
  task.Reset();
  miniswe::testing::Settle(base::Milliseconds(20));
}

MINISWE_TEST(AwaitAllRunsTasksConcurrently) {
  int finished = 0;
  bool done = false;
  auto child = [&](int) -> Task<void> {
    co_await Sleep(base::Milliseconds(1), nullptr);
    ++finished;
  };
  auto body = [&]() -> Task<void> {
    std::vector<Task<void>> tasks;
    tasks.push_back(child(1));
    tasks.push_back(child(2));
    co_await AwaitAll(std::move(tasks));
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return done; }));
  EXPECT_EQ(finished, 2);
}

MINISWE_TEST(DestroyingAwaitAllDestroysTheWorkers) {
  StopSignal stop;
  bool cancelled = false;
  base::OnceCallback<void(int)> complete;
  auto child = [&]() -> Task<void> {
    co_await AwaitResult<int>(
        [&](base::OnceCallback<void(int)> done_cb) {
          complete = std::move(done_cb);
          return std::make_unique<FakeHandle>(&cancelled);
        },
        &stop);
  };
  auto body = [&]() -> Task<void> {
    std::vector<Task<void>> tasks;
    tasks.push_back(child());
    co_await AwaitAll(std::move(tasks));
  };
  Task<void> task = body();
  task.Start(base::BindOnce([] {}));
  ASSERT_TRUE(RunUntil([&] { return !complete.is_null(); }));
  task.Reset();
  EXPECT_TRUE(cancelled);
  std::move(complete).Run(1);
  miniswe::testing::Settle();
}

MINISWE_TEST(AMillionAwaitsThatCompleteAtOnce) {
  int n = 0;
  bool done = false;
  auto body = [&]() -> Task<void> {
    for (int i = 0; i < 1000000; ++i) {
      n += co_await Nested(0);
    }
    co_return;
  };
  Task<void> task = body();
  task.Start(base::BindOnce([](bool* done) { *done = true; Poke(); }, &done));
  ASSERT_TRUE(RunUntil([&] { return done; }, base::Seconds(60)));
  EXPECT_EQ(n, 1000000);
}

MINISWE_TEST(DestroyingASuspendedChainDestroysLocals) {
  struct Guard {
    int* count;
    ~Guard() { ++*count; }
  };
  int destroyed = 0;
  StopSignal stop;
  auto inner = [&]() -> Task<void> {
    Guard guard{&destroyed};
    co_await Sleep(base::Seconds(30), &stop);
  };
  auto body = [&]() -> Task<void> {
    Guard guard{&destroyed};
    co_await inner();
  };
  Task<void> task = body();
  task.Start(base::BindOnce([] {}));
  ASSERT_TRUE(RunUntil([&] { return stop.waiting(); }));
  task.Reset();
  EXPECT_EQ(destroyed, 2);
}

}  // namespace
