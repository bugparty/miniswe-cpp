// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A lazy coroutine. See docs/superpowers/specs/2026-12-20-coroutines-design.md and
/// ADR 0008.

#ifndef MINISWE_ASYNC_TASK_H_
#define MINISWE_ASYNC_TASK_H_

#include <coroutine>
#include <memory>
#include <optional>
#include <utility>

#include "base/check.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "miniswe/async/task_internal.h"

namespace miniswe::async {

/// Owns a coroutine, which is lazy: it starts when awaited, or with Start(). Destroying
/// the task destroys the suspended coroutine and, with it, everything it waits for.
template <class T = void>
class [[nodiscard]] Task {
 public:
  struct promise_type {
    Task get_return_object() {
      return Task(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    internal::FinalAwaiter final_suspend() noexcept { return {}; }
    void unhandled_exception() { NOTREACHED(); }
    template <class U>
    void return_value(U&& value) {
      value_.emplace(std::forward<U>(value));
    }

    std::coroutine_handle<> continuation_ = std::noop_coroutine();
    raw_ptr<internal::Root> root_ = nullptr;
    std::optional<T> value_;
  };

  Task() = default;
  Task(Task&& other) noexcept { *this = std::move(other); }
  Task& operator=(Task&& other) noexcept {
    if (this == &other) return *this;
    Reset();
    handle_ = other.handle_;
    other.handle_ = nullptr;
    return *this;
  }
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;
  ~Task() { Reset(); }

  /// Destroys the suspended coroutine, if any. A running coroutine is a CHECK.
  void Reset() {
    if (!handle_) return;
    internal::CheckDestroy(handle_.done());
    handle_.destroy();
    handle_ = nullptr;
  }

  explicit operator bool() const { return static_cast<bool>(handle_); }

  bool await_ready() const noexcept { return false; }

  std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
    CHECK(handle_);
    handle_.promise().continuation_ = caller;
    return handle_;
  }

  T await_resume() {
    CHECK(handle_);
    CHECK(handle_.done());
    CHECK(handle_.promise().value_.has_value());
    return std::move(*handle_.promise().value_);
  }

 private:
  explicit Task(std::coroutine_handle<promise_type> handle) : handle_(handle) {}

  std::coroutine_handle<promise_type> handle_;
};

template <>
class [[nodiscard]] Task<void> {
 public:
  struct promise_type {
    Task get_return_object() {
      return Task(std::coroutine_handle<promise_type>::from_promise(*this));
    }
    std::suspend_always initial_suspend() noexcept { return {}; }
    internal::FinalAwaiter final_suspend() noexcept { return {}; }
    void unhandled_exception() { NOTREACHED(); }
    void return_void() {}

    std::coroutine_handle<> continuation_ = std::noop_coroutine();
    raw_ptr<internal::Root> root_ = nullptr;
  };

  Task() = default;
  Task(Task&& other) noexcept { *this = std::move(other); }
  Task& operator=(Task&& other) noexcept {
    if (this == &other) return *this;
    Reset();
    handle_ = other.handle_;
    root_ = std::move(other.root_);
    other.handle_ = nullptr;
    if (root_ && handle_) root_->handle = handle_;
    if (handle_ && root_) handle_.promise().root_ = root_.get();
    return *this;
  }
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;
  ~Task() { Reset(); }

  /// Destroys the suspended coroutine, if any. A running coroutine is a CHECK.
  void Reset() {
    if (!handle_) return;
    internal::CheckDestroy(handle_.done());
    if (root_) root_->Invalidate();
    handle_.destroy();
    handle_ = nullptr;
    root_.reset();
  }

  explicit operator bool() const { return static_cast<bool>(handle_); }

  /// Resumes a lazy task at once. Used to start workers of AwaitAll.
  void ResumeLazy() {
    CHECK(handle_);
    CHECK(!handle_.done());
    internal::Enter();
    handle_.resume();
    internal::Leave();
  }

  /// Posts the first resume. On a normal finish, |done| is posted. Destroying the task
  /// before that does not run |done|.
  void Start(base::OnceClosure done) {
    CHECK(handle_);
    CHECK(!root_);
    root_ = std::make_unique<internal::Root>();
    root_->handle = handle_;
    root_->done = std::move(done);
    handle_.promise().root_ = root_.get();
    root_->PostFirstResume();
  }

  bool await_ready() const noexcept { return false; }

  std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
    CHECK(handle_);
    handle_.promise().continuation_ = caller;
    return handle_;
  }

  void await_resume() {
    CHECK(handle_);
    CHECK(handle_.done());
  }

 private:
  explicit Task(std::coroutine_handle<promise_type> handle) : handle_(handle) {}

  std::coroutine_handle<promise_type> handle_;
  std::unique_ptr<internal::Root> root_;
};

}  // namespace miniswe::async

#endif  // MINISWE_ASYNC_TASK_H_
