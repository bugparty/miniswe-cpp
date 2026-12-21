// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Shared by Task and the awaiters: posted resume, and the check that a running
/// coroutine is not destroyed.

#ifndef MINISWE_ASYNC_TASK_INTERNAL_H_
#define MINISWE_ASYNC_TASK_INTERNAL_H_

#include <coroutine>
#include <memory>

#include "base/check.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/task/single_thread_task_runner.h"

namespace miniswe::async::internal {

void Enter();
void Leave();
/// A completed frame may be destroyed while its waiter runs. A frame that has not
/// finished may be destroyed only while no coroutine of this library is running.
void CheckDestroy(bool done);

/// Resumes |handle| and marks the thread as running for the duration.
void Resume(std::coroutine_handle<> handle);

/// Posts Resume(|handle|). |alive| is a WeakPtr of the awaiter: a late task does
/// nothing if that object is gone.
template <class T>
void PostResume(base::WeakPtr<T> alive, std::coroutine_handle<> handle) {
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(
                     [](base::WeakPtr<T> alive, std::coroutine_handle<> handle) {
                       if (!alive) return;
                       Resume(handle);
                     },
                     std::move(alive), handle));
}

class Root {
 public:
  Root();
  ~Root();
  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;

  void PostFirstResume();
  void Invalidate();
  void OnFinished();
  void RunDone();

  std::coroutine_handle<> handle;
  base::OnceClosure done;

 private:
  void ResumeFirst();

  base::WeakPtrFactory<Root> factory_{this};
};

/// After the body finishes: a nested task transfers to its waiter; a started root
/// posts |done|.
struct FinalAwaiter {
  bool await_ready() noexcept { return false; }

  template <class Promise>
  std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
    Promise& promise = handle.promise();
    if (promise.root_) promise.root_->OnFinished();
    return promise.continuation_;
  }

  void await_resume() noexcept {}
};

}  // namespace miniswe::async::internal

#endif  // MINISWE_ASYNC_TASK_INTERNAL_H_
