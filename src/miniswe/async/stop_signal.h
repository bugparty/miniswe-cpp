// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// A sticky stop request for one sequence.

#ifndef MINISWE_ASYNC_STOP_SIGNAL_H_
#define MINISWE_ASYNC_STOP_SIGNAL_H_

#include "base/callback_list.h"
#include "base/functional/callback.h"

namespace miniswe::async {

/// A stop request. Sticky. For one sequence. Stop() tells whoever waits; it never
/// resumes a coroutine itself.
class StopSignal {
 public:
  StopSignal() = default;
  StopSignal(const StopSignal&) = delete;
  StopSignal& operator=(const StopSignal&) = delete;

  void Stop();
  bool stopped() const { return stopped_; }
  /// An AwaitResult or Sleep is still open, including the gap after its result
  /// arrived and before the coroutine resumed.
  bool waiting() const { return waiters_ > 0; }

  /// Used by the awaiters of this library.
  void AddWaiter();
  void RemoveWaiter();
  base::CallbackListSubscription Subscribe(base::RepeatingClosure on_stop);

 private:
  bool stopped_ = false;
  int waiters_ = 0;
  base::RepeatingCallbackList<void()> callbacks_;
};

}  // namespace miniswe::async

#endif  // MINISWE_ASYNC_STOP_SIGNAL_H_
