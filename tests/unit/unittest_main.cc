// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "base/at_exit.h"
#include "base/command_line.h"
#include "foundation/allocator/foundation_allocator.h"
#include "tests/test_util.h"

int main(int argc, char** argv) {
  foundation::InitializeAllocator();
  base::AtExitManager at_exit;
  base::CommandLine::Init(argc, argv);
  return miniswe::testing::RunAllTests(argc, argv);
}
