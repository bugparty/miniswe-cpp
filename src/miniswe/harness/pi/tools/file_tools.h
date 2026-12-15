// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The read, edit and write tools. Port of pi's core/tools/{read,edit,write}.ts.
///
/// They work on the local file system, on ThreadPool threads, and accept regular files
/// only: a FIFO or a device could block for ever or never end.

#ifndef MINISWE_HARNESS_PI_TOOLS_FILE_TOOLS_H_
#define MINISWE_HARNESS_PI_TOOLS_FILE_TOOLS_H_

#include <memory>
#include <string>

#include "base/files/file_path.h"
#include "base/memory/scoped_refptr.h"
#include "base/task/sequenced_task_runner.h"
#include "miniswe/harness/pi/tool.h"

namespace miniswe::pi {

/// The sequence for tools that change files, so that changes happen in call order.
scoped_refptr<base::SequencedTaskRunner> CreateFileChangeRunner();

std::unique_ptr<Tool> CreateReadTool(base::FilePath cwd, std::string home);
std::unique_ptr<Tool> CreateEditTool(base::FilePath cwd, std::string home,
                                     scoped_refptr<base::SequencedTaskRunner> runner);
std::unique_ptr<Tool> CreateWriteTool(base::FilePath cwd, std::string home,
                                      scoped_refptr<base::SequencedTaskRunner> runner);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_TOOLS_FILE_TOOLS_H_
