// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/system_prompt.h"

#include <sys/stat.h>

#include <algorithm>
#include <set>
#include <utility>

#include "base/files/file.h"
#include "base/files/file_util.h"
#include "base/strings/string_util.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::pi {
namespace {

constexpr size_t kMaxContextBytes = 1 << 20;

/// The context file of |directory|, if it has one that can be used.
void AddFrom(const base::FilePath& directory, std::set<base::FilePath>& seen, ContextFiles& out) {
  for (const char* name :
       {"AGENTS.override.md", "AGENTS.md", "AGENTS.MD", "CLAUDE.md", "CLAUDE.MD"}) {
    const base::FilePath path = directory.Append(name);
    base::File::Info info;
    // Asked first: opening a FIFO would block.
    if (!base::GetFileInfo(path, &info)) continue;
    std::string content;
    struct stat status = {};
    if (info.is_directory) continue;
    if (stat(path.value().c_str(), &status) != 0 || !S_ISREG(status.st_mode)) {
      out.warnings.push_back("Skipped " + path.value() + ": not a regular file.");
      continue;
    }
    if (!base::ReadFileToStringWithMaxSize(path, &content, kMaxContextBytes)) {
      out.warnings.push_back("Could not read " + path.value() + ", or it is larger than " +
                             FormatSize(kMaxContextBytes) + ".");
      continue;
    }
    if (content.starts_with("\xEF\xBB\xBF")) content.erase(0, 3);
    if (seen.insert(path).second) out.files.push_back({path, ToValidUtf8(content)});
    return;
  }
}

}  // namespace

ContextFiles LoadContextFiles(const base::FilePath& cwd, const base::FilePath& global_directory) {
  ContextFiles out;
  std::set<base::FilePath> seen;
  if (!global_directory.empty()) AddFrom(global_directory, seen, out);
  std::vector<base::FilePath> directories = {cwd};
  while (directories.back().DirName() != directories.back())
    directories.push_back(directories.back().DirName());
  for (auto it = directories.rbegin(); it != directories.rend(); ++it) AddFrom(*it, seen, out);
  return out;
}

std::string BuildSystemPrompt(const std::vector<std::unique_ptr<Tool>>& tools,
                              const std::vector<ContextFile>& context_files,
                              const base::FilePath& cwd,
                              const std::vector<Skill>& skills) {
  std::string list;
  std::vector<std::string> rules;
  auto add_rule = [&rules](const std::string& rule) {
    if (std::find(rules.begin(), rules.end(), rule) == rules.end()) rules.push_back(rule);
  };
  for (const auto& tool : tools) {
    if (tool->name() == "bash") add_rule("Use bash for file operations like ls, rg, find");
  }
  for (const auto& tool : tools) {
    list += "- " + tool->name() + ": " + tool->PromptSnippet() + "\n";
    for (const std::string& rule : tool->PromptGuidelines()) add_rule(rule);
  }
  add_rule("Be concise in your responses");
  add_rule("Show file paths clearly when working with files");

  std::string prompt =
      "You are a coding assistant running inside MiniSWE++, a coding agent harness. Help users "
      "inspect files, run commands, and modify code.";
  auto section = [&prompt](const std::string& name, const std::string& content) {
    prompt += "\n\n<" + name + ">\n" + content + "\n</" + name + ">";
  };
  section("tools", (list.empty() ? "(none)\n" : list) + "\nAdditional tools may be available.");
  std::string text;
  for (const std::string& rule : rules) text += (text.empty() ? "- " : "\n- ") + rule;
  section("rules", text);
  if (!context_files.empty()) {
    text = "Project-specific instructions and guidelines:";
    for (const ContextFile& file : context_files) {
      text += "\n\n<project_instructions path=\"" + file.path.value() + "\">\n" + file.content +
              "\n</project_instructions>";
    }
    section("project_context", text);
  }
  std::string read_tool;
  for (const auto& tool : tools) {
    if (tool->name() == "read") read_tool = "read";
    else if (read_tool.empty() && tool->name() == "bash") read_tool = "bash";
  }
  if (!read_tool.empty()) {
    const std::string skills_prompt = FormatSkillsForPrompt(skills, read_tool);
    if (!skills_prompt.empty()) section("skills", skills_prompt);
  }
  section("cwd", cwd.value());
  return prompt;
}

}  // namespace miniswe::pi
