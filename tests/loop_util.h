// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#ifndef MINISWE_TESTS_LOOP_UTIL_H_
#define MINISWE_TESTS_LOOP_UTIL_H_

#include <functional>

#include "base/run_loop.h"
#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"

namespace miniswe::testing {

/// Wakes whichever RunUntil() is waiting; call from any callback.
inline base::RunLoop*& CurrentLoop() {
  static base::RunLoop* loop = nullptr;
  return loop;
}
inline void Poke() {
  if (CurrentLoop()) CurrentLoop()->Quit();
}

/// Runs the message loop until |condition| holds. Returns false on a 20 s timeout so
/// that a broken test fails instead of hanging.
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

/// Lets already-posted work and a little time pass; used to assert that nothing
/// further happens (no extra callbacks).
inline void Settle(base::TimeDelta duration = base::Milliseconds(150)) {
  base::RunLoop loop;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE, loop.QuitClosure(), duration);
  loop.Run();
}

}  // namespace miniswe::testing

#endif  // MINISWE_TESTS_LOOP_UTIL_H_
