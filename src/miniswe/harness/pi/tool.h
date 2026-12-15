// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The tool interface of the pi port and the checking of a model's arguments. Port of
/// AgentTool in pi's agent/src/types.ts and of ai/src/utils/validation.ts.

#ifndef MINISWE_HARNESS_PI_TOOL_H_
#define MINISWE_HARNESS_PI_TOOL_H_

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/types/expected.h"
#include "base/values.h"
#include "miniswe/environment/environment.h"
#include "miniswe/model/openai/chat_completion_types.h"

namespace miniswe::pi {

struct ToolResult {
  std::string text;  ///< for the model; valid UTF-8
  bool is_error = false;
};

ToolResult ErrorResult(std::string text);

/// A running tool call. Destroying it does not stop the call.
class ToolExecution {
 public:
  virtual ~ToolExecution() = default;
  /// Asks the call to stop. Its result still arrives: an error, or the real result if the
  /// work was already done. May be called more than once and after the end.
  virtual void Cancel() = 0;
};

/// Lives on one sequence. Any number of calls may run at the same time.
class Tool {
 public:
  using ResultCallback = base::OnceCallback<void(ToolResult)>;
  /// What the output shows so far. Each call replaces the previous text.
  using UpdateCallback = base::RepeatingCallback<void(const std::string&)>;

  explicit Tool(openai::ToolDefinition definition) : definition_(std::move(definition)) {}
  virtual ~Tool() = default;

  const openai::ToolDefinition& definition() const { return definition_; }
  const std::string& name() const { return definition_.name; }
  virtual std::string PromptSnippet() const = 0;  ///< one line for the system prompt
  virtual std::vector<std::string> PromptGuidelines() const { return {}; }

  /// Repairs arguments in a form that some models send, before they are checked.
  virtual void PrepareArguments(base::DictValue& arguments) const {}

  /// |arguments| passed CheckArguments(). |on_result| runs exactly once, after Execute()
  /// has returned; |on_update| may be null and only runs before it.
  virtual std::unique_ptr<ToolExecution> Execute(base::DictValue arguments,
                                                 UpdateCallback on_update,
                                                 ResultCallback on_result) = 0;

 private:
  const openai::ToolDefinition definition_;
};

/// Parses |json|, the text the model sent, and checks it against the tool's schema. Like
/// upstream it accepts near misses: a number as text, one value for a list, null for an
/// optional property. The error is the message for the model.
base::expected<base::DictValue, std::string> CheckArguments(const Tool& tool,
                                                            std::string_view json);

/// read, bash, edit and write, working in |command|'s directory, which must be set.
/// |command| supplies bash's environment and default timeout. |environment| must outlive
/// the tools. |home| is what "~" means.
std::vector<std::unique_ptr<Tool>> CreateCodingTools(environment::Environment* environment,
                                                     const environment::CommandRequest& command,
                                                     const std::string& home);

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_TOOL_H_
