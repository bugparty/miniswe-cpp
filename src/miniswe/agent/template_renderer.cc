// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Built with -fexceptions -frtti (see CMakeLists.txt). Do not include Foundation headers
/// here: the Foundation libraries have no type information to link against.

#include "miniswe/agent/template_renderer.h"

#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

#include "minja/minja.hpp"

namespace miniswe::agent {
namespace {

/// minja renders an unknown variable as nothing; fail instead.
class StrictContext : public minja::Context {
 public:
  using minja::Context::Context;
  bool contains(const minja::Value& key) override {
    if (minja::Context::contains(key)) return true;
    throw std::runtime_error("undefined template variable " + key.dump());
  }
};

}  // namespace

TemplateResult RenderJinja(const std::string& source,
                           const std::map<std::string, std::string>& variables) {
  try {
    nlohmann::ordered_json values = nlohmann::ordered_json::object();
    for (const auto& [name, value] : variables) values[name] = value;
    auto parsed = minja::Parser::parse(source, minja::Options{});
    auto context = std::make_shared<StrictContext>(minja::Value(values),
                                                   minja::Context::builtins());
    return {true, parsed->render(context)};
  } catch (const std::exception& e) {
    return {false, e.what()};
  } catch (...) {
    return {false, "unknown template error"};
  }
}

}  // namespace miniswe::agent
