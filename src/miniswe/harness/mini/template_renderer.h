// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Jinja rendering with minja. The implementation is the only file built with exceptions
/// and RTTI, so this header uses standard types only and nothing throws across it.

#ifndef MINISWE_HARNESS_MINI_TEMPLATE_RENDERER_H_
#define MINISWE_HARNESS_MINI_TEMPLATE_RENDERER_H_

#include <map>
#include <string>

namespace miniswe::mini {

struct TemplateResult {
  bool ok = false;
  std::string text;  ///< the rendered template, or the error
};

/// Unknown variables are errors, as with upstream's StrictUndefined. Templates are
/// trusted configuration; never pass model output as |source|.
TemplateResult RenderJinja(const std::string& source,
                           const std::map<std::string, std::string>& variables);

}  // namespace miniswe::mini

#endif  // MINISWE_HARNESS_MINI_TEMPLATE_RENDERER_H_
