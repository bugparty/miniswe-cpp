// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Awaiters for operations that complete with a callback. |start| is called before
/// the await suspends. A result, a timer or a pi approval resumes from a posted task.
/// A mini user answer resumes at once.

#ifndef MINISWE_ASYNC_AWAIT_H_
#define MINISWE_ASYNC_AWAIT_H_

#include <coroutine>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/functional/bind.h"
#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "miniswe/async/stop_signal.h"
#include "miniswe/async/task.h"
#include "miniswe/async/task_internal.h"

namespace miniswe::async {

/// For operations that report their own cancellation. |start| gets the callback and
/// returns a handle with Cancel(). A stop cancels the handle; the result still comes.
template <class T, class Start>
class ResultAwaiter {
 public:
  ResultAwaiter(Start start, StopSignal* stop)
      : start_(std::move(start)), stop_(stop), state_(std::make_unique<State>()) {}

  ~ResultAwaiter() {
    if (!state_) return;
    state_->factory.InvalidateWeakPtrs();
    if (state_->handle) state_->handle->Cancel();
    if (watching_) stop_->RemoveWaiter();
  }

  bool await_ready() const noexcept { return false; }

  void await_suspend(std::coroutine_handle<> waiting) {
    state_->waiting = waiting;
    if (stop_) {
      stop_->AddWaiter();
      watching_ = true;
      state_->subscription = stop_->Subscribe(base::BindRepeating(
          &ResultAwaiter::OnStop, state_->factory.GetWeakPtr()));
    }
    state_->handle = start_(base::BindOnce(&ResultAwaiter::OnDone, state_->factory.GetWeakPtr()));
    if (stop_ && stop_->stopped()) CancelHandle(state_.get());
  }

  T await_resume() {
    CHECK(state_->result.has_value());
    if (watching_) {
      stop_->RemoveWaiter();
      watching_ = false;
    }
    state_->subscription = {};
    return std::move(*state_->result);
  }

 private:
  using Handle = decltype(std::declval<Start>()(std::declval<base::OnceCallback<void(T)>>()));

  struct State {
    Handle handle;
    std::optional<T> result;
    std::coroutine_handle<> waiting;
    base::CallbackListSubscription subscription;
    base::WeakPtrFactory<State> factory{this};
  };

  static void OnDone(base::WeakPtr<State> state, T result) {
    if (!state || state->result.has_value()) return;
    state->result.emplace(std::move(result));
    state->handle.reset();
    internal::PostResume(state->factory.GetWeakPtr(), state->waiting);
  }

  static void OnStop(base::WeakPtr<State> state) {
    if (state && state->handle) state->handle->Cancel();
  }

  void CancelHandle(State* state) {
    if (state->handle) state->handle->Cancel();
  }

  Start start_;
  StopSignal* stop_ = nullptr;
  bool watching_ = false;
  std::unique_ptr<State> state_;
};

template <class T, class Start>
ResultAwaiter<T, Start> AwaitResult(Start start, StopSignal* stop) {
  return ResultAwaiter<T, Start>(std::move(start), stop);
}

/// For operations that cannot be cancelled. A stop gives up the wait: nullopt.
/// Resume is posted, except when |immediate| is true (a mini user answer).
template <class T, class Start, bool immediate>
class AnswerAwaiter {
 public:
  AnswerAwaiter(Start start, StopSignal* stop)
      : start_(std::move(start)), stop_(stop), state_(std::make_unique<State>()) {}

  ~AnswerAwaiter() {
    if (!state_) return;
    state_->factory.InvalidateWeakPtrs();
    if (watching_) stop_->RemoveWaiter();
  }

  bool await_ready() const noexcept { return false; }

  void await_suspend(std::coroutine_handle<> waiting) {
    state_->waiting = waiting;
    if (stop_) {
      stop_->AddWaiter();
      watching_ = true;
      state_->subscription = stop_->Subscribe(
          base::BindRepeating(&AnswerAwaiter::OnStop, state_->factory.GetWeakPtr()));
      if (stop_->stopped()) {
        OnStop(state_->factory.GetWeakPtr());
        return;
      }
    }
    start_(base::BindOnce(&AnswerAwaiter::OnDone, state_->factory.GetWeakPtr()));
  }

  std::optional<T> await_resume() {
    if (watching_) {
      stop_->RemoveWaiter();
      watching_ = false;
    }
    state_->subscription = {};
    return std::move(state_->result);
  }

 private:
  struct State {
    std::optional<T> result;
    std::coroutine_handle<> waiting;
    base::CallbackListSubscription subscription;
    bool finished = false;
    base::WeakPtrFactory<State> factory{this};
  };

  static void OnDone(base::WeakPtr<State> state, T result) {
    if (!state || state->finished) return;
    state->finished = true;
    state->result.emplace(std::move(result));
    Resume(state);
  }

  static void OnStop(base::WeakPtr<State> state) {
    if (!state || state->finished) return;
    state->finished = true;
    Resume(state);
  }

  static void Resume(base::WeakPtr<State> state) {
    if constexpr (immediate) {
      // Already inside a resume only if |start| answered at once; UserIO posts.
      internal::Resume(state->waiting);
    } else {
      internal::PostResume(state->factory.GetWeakPtr(), state->waiting);
    }
  }

  Start start_;
  StopSignal* stop_ = nullptr;
  bool watching_ = false;
  std::unique_ptr<State> state_;
};

template <class T, class Start>
AnswerAwaiter<T, Start, false> AwaitAnswer(Start start, StopSignal* stop) {
  return AnswerAwaiter<T, Start, false>(std::move(start), stop);
}

template <class T, class Start>
AnswerAwaiter<T, Start, true> AwaitUserAnswer(Start start, StopSignal* stop) {
  return AnswerAwaiter<T, Start, true>(std::move(start), stop);
}

/// Waits |delay|. True if the timer fired; false if stopped. Resume is posted.
class SleepAwaiter {
 public:
  SleepAwaiter(base::TimeDelta delay, StopSignal* stop)
      : delay_(delay), stop_(stop), state_(std::make_unique<State>()) {}

  ~SleepAwaiter() {
    if (!state_) return;
    state_->factory.InvalidateWeakPtrs();
    state_->timer.Stop();
    if (watching_) stop_->RemoveWaiter();
  }

  bool await_ready() const noexcept { return false; }

  void await_suspend(std::coroutine_handle<> waiting) {
    state_->waiting = waiting;
    if (stop_) {
      stop_->AddWaiter();
      watching_ = true;
      state_->subscription = stop_->Subscribe(
          base::BindRepeating(&SleepAwaiter::OnStop, state_->factory.GetWeakPtr()));
      if (stop_->stopped()) {
        OnStop(state_->factory.GetWeakPtr());
        return;
      }
    }
    state_->timer.Start(FROM_HERE, delay_,
                        base::BindOnce(&SleepAwaiter::OnTimer, state_->factory.GetWeakPtr()));
  }

  bool await_resume() {
    if (watching_) {
      stop_->RemoveWaiter();
      watching_ = false;
    }
    state_->subscription = {};
    return state_->ok;
  }

 private:
  struct State {
    bool ok = false;
    bool finished = false;
    std::coroutine_handle<> waiting;
    base::CallbackListSubscription subscription;
    base::OneShotTimer timer;
    base::WeakPtrFactory<State> factory{this};
  };

  static void OnTimer(base::WeakPtr<State> state) { Finish(std::move(state), true); }
  static void OnStop(base::WeakPtr<State> state) { Finish(std::move(state), false); }

  static void Finish(base::WeakPtr<State> state, bool ok) {
    if (!state || state->finished) return;
    state->finished = true;
    state->ok = ok;
    state->timer.Stop();
    internal::PostResume(state->factory.GetWeakPtr(), state->waiting);
  }

  base::TimeDelta delay_;
  StopSignal* stop_ = nullptr;
  bool watching_ = false;
  std::unique_ptr<State> state_;
};

inline SleepAwaiter Sleep(base::TimeDelta delay, StopSignal* stop) {
  return SleepAwaiter(delay, stop);
}

/// Runs the tasks concurrently. Destroying the awaiter destroys the workers still
/// waiting and cancels their operations.
class AllAwaiter {
 public:
  explicit AllAwaiter(std::vector<Task<void>> tasks)
      : state_(std::make_unique<State>(std::move(tasks))) {}

  ~AllAwaiter() {
    if (!state_) return;
    state_->factory.InvalidateWeakPtrs();
    state_->drivers.clear();
  }

  bool await_ready() const noexcept { return state_->tasks.empty(); }

  void await_suspend(std::coroutine_handle<> waiting) {
    state_->waiting = waiting;
    state_->left = static_cast<int>(state_->tasks.size());
    state_->drivers.reserve(state_->tasks.size());
    base::WeakPtr<State> self = state_->factory.GetWeakPtr();
    for (Task<void>& task : state_->tasks) {
      state_->drivers.push_back(Drive(std::move(task), self));
    }
    state_->tasks.clear();
    for (Task<void>& driver : state_->drivers) driver.ResumeLazy();
    if (state_->left == 0) MaybeResume(self);
  }

  void await_resume() {}

 private:
  struct State {
    explicit State(std::vector<Task<void>> tasks) : tasks(std::move(tasks)) {}
    std::vector<Task<void>> tasks;
    std::vector<Task<void>> drivers;
    std::coroutine_handle<> waiting;
    int left = 0;
    bool resume_posted = false;
    base::WeakPtrFactory<State> factory{this};
  };

  static Task<void> Drive(Task<void> task, base::WeakPtr<State> self) {
    co_await std::move(task);
    if (!self) co_return;
    CHECK_GT(self->left, 0);
    --self->left;
    if (self->left == 0) MaybeResume(self);
  }

  static void MaybeResume(base::WeakPtr<State> self) {
    if (!self || self->resume_posted || !self->waiting) return;
    self->resume_posted = true;
    internal::PostResume(self->factory.GetWeakPtr(), self->waiting);
  }

  std::unique_ptr<State> state_;
};

inline AllAwaiter AwaitAll(std::vector<Task<void>> tasks) {
  return AllAwaiter(std::move(tasks));
}

}  // namespace miniswe::async

#endif  // MINISWE_ASYNC_AWAIT_H_
