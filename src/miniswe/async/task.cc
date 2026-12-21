// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/async/task_internal.h"

#include "base/functional/bind.h"

namespace miniswe::async::internal {
namespace {

thread_local int g_running = 0;

}  // namespace

void Enter() {
  ++g_running;
}

void Leave() {
  DCHECK_GT(g_running, 0);
  --g_running;
}

void CheckDestroy(bool done) {
  if (!done) CHECK_EQ(g_running, 0);
}

void Resume(std::coroutine_handle<> handle) {
  CHECK(handle);
  Enter();
  handle.resume();
  Leave();
}

Root::Root() = default;
Root::~Root() = default;

void Root::PostFirstResume() {
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&Root::ResumeFirst, factory_.GetWeakPtr()));
}

void Root::Invalidate() {
  factory_.InvalidateWeakPtrs();
  done.Reset();
}

void Root::OnFinished() {
  if (!done) return;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&Root::RunDone, factory_.GetWeakPtr()));
}

void Root::RunDone() {
  if (done) std::move(done).Run();
}

void Root::ResumeFirst() {
  if (!handle || handle.done()) return;
  Resume(handle);
}

}  // namespace miniswe::async::internal
