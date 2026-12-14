// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Paths given by the model. Port of pi's core/tools/path-utils.ts.

#ifndef MINISWE_HARNESS_PI_TOOLS_PATH_UTILS_H_
#define MINISWE_HARNESS_PI_TOOLS_PATH_UTILS_H_

#include <string>

#include "base/files/file_path.h"

namespace miniswe::pi {

/// Makes |path| absolute: Unicode spaces become spaces, a leading "@" is dropped, "~" is
/// |home|, anything relative is below |cwd|. "." and ".." are removed from the text, without
/// looking at the file system.
base::FilePath ResolveToCwd(const std::string& path, const base::FilePath& cwd,
                            const std::string& home);

/// Whether |path| is |directory| or below it, comparing the text only.
bool IsWithin(const base::FilePath& path, const base::FilePath& directory);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_TOOLS_PATH_UTILS_H_
