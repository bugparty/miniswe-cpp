// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/async/stop_signal.h"

#include "base/check.h"

namespace miniswe::async {

void StopSignal::Stop() {
  if (stopped_) return;
  stopped_ = true;
  callbacks_.Notify();
}

void StopSignal::AddWaiter() {
  ++waiters_;
}

void StopSignal::RemoveWaiter() {
  CHECK_GT(waiters_, 0);
  --waiters_;
}

base::CallbackListSubscription StopSignal::Subscribe(base::RepeatingClosure on_stop) {
  return callbacks_.Add(std::move(on_stop));
}

}  // namespace miniswe::async
