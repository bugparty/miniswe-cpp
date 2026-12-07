// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "base/at_exit.h"
#include "base/command_line.h"
#include "base/feature_list.h"
#include "base/files/file_descriptor_watcher_posix.h"
#include "base/task/single_thread_task_executor.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "foundation/allocator/foundation_allocator.h"
#include "tests/test_util.h"

int main(int argc, char** argv) {
  foundation::InitializeAllocator();
  base::AtExitManager at_exit;
  base::CommandLine::Init(argc, argv);
  base::FeatureList::InitInstance("", "");
  base::SingleThreadTaskExecutor executor(base::MessagePumpType::IO);
  base::ThreadPoolInstance::CreateAndStartWithDefaultParams("environment_tests");
  int result;
  {
    base::FileDescriptorWatcher watcher(executor.task_runner());
    result = miniswe::testing::RunAllTests(argc, argv);
  }
  // Clean runtime shutdown: no worker task may outlive the tests.
  base::ThreadPoolInstance::Get()->Shutdown();
  return result;
}
