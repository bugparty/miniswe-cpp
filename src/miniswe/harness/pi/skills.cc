// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Skill discovery, the system-prompt list, and `/skill:name` expansion.

#include "miniswe/harness/pi/skills.h"

#include <sys/stat.h>

#include <algorithm>
#include <optional>
#include <set>
#include <utility>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "miniswe/harness/pi/skill_frontmatter.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::pi {
namespace {

constexpr size_t kMaxSkillBytes = 1 << 20;
constexpr size_t kMaxNameLength = 64;
constexpr size_t kMaxDescriptionLength = 1024;
/// The most files and directories that are looked at below one skills directory: a link in
/// it may lead to the root of the file system.
constexpr size_t kMaxScannedEntries = 10000;

enum class SkillMode { kPi, kAgents };

struct IgnoreRule {
  std::string pattern;
  bool negated = false;
  bool directory_only = false;
  bool anchored = false;
};

std::string TrimCopy(std::string_view text) {
  return std::string(base::TrimWhitespaceASCII(text, base::TRIM_ALL));
}

void WarnName(const std::string& name, const base::FilePath& path, Skills& out) {
  if (name.size() > kMaxNameLength) {
    out.warnings.push_back(path.value() + ": name exceeds 64 characters.");
  }
  bool bad = name.empty();
  for (char c : name) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) bad = true;
  }
  if (bad) out.warnings.push_back(path.value() + ": name contains invalid characters.");
  if (name.starts_with("-") || name.ends_with("-")) {
    out.warnings.push_back(path.value() + ": name must not start or end with a hyphen.");
  }
  if (name.find("--") != std::string::npos) {
    out.warnings.push_back(path.value() + ": name must not contain consecutive hyphens.");
  }
}

bool RegularFile(const base::FilePath& path, Skills& out, bool warn) {
  base::File::Info info;
  if (!base::GetFileInfo(path, &info)) return false;
  struct stat status = {};
  if (stat(path.value().c_str(), &status) != 0 || !S_ISREG(status.st_mode)) {
    if (warn) out.warnings.push_back("Skipped " + path.value() + ": not a regular file.");
    return false;
  }
  return true;
}

std::string RelativePosix(const base::FilePath& root, const base::FilePath& path) {
  base::FilePath relative;
  if (!root.AppendRelativePath(path, &relative)) return path.BaseName().value();
  std::string text = relative.value();
  std::replace(text.begin(), text.end(), '\\', '/');
  return text;
}

bool GlobMatch(std::string_view pattern, std::string_view text) {
  size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star = p++;
      mark = t;
    } else if (star != std::string_view::npos) {
      p = star + 1;
      t = ++mark;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

bool RuleMatches(const IgnoreRule& rule, const std::string& relative, bool directory) {
  if (rule.directory_only && !directory) return false;
  std::string pattern = rule.pattern;
  if (pattern.empty()) return false;
  if (rule.anchored || pattern.find('/') != std::string::npos) {
    return GlobMatch(pattern, relative);
  }
  // An unanchored pattern matches the basename, or any path segment's tail via **/
  if (GlobMatch(pattern, base::FilePath(relative).BaseName().value())) return true;
  return GlobMatch("*/" + pattern, relative) || GlobMatch(pattern, relative);
}

class IgnoreMatcher {
 public:
  void AddFile(const base::FilePath& dir, const base::FilePath& root) {
    for (const char* name : {".gitignore", ".ignore", ".fdignore"}) {
      const base::FilePath path = dir.Append(name);
      std::string content;
      if (!RegularFileQuiet(path) ||
          !base::ReadFileToStringWithMaxSize(path, &content, kMaxSkillBytes)) {
        continue;
      }
      const std::string prefix = dir == root ? "" : RelativePosix(root, dir) + "/";
      for (const std::string& raw :
           base::SplitString(content, "\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL)) {
        AddLine(raw, prefix);
      }
    }
  }

  bool Ignores(const std::string& relative, bool directory) const {
    bool ignored = false;
    for (const IgnoreRule& rule : rules_) {
      if (RuleMatches(rule, relative, directory)) ignored = !rule.negated;
    }
    return ignored;
  }

 private:
  static bool RegularFileQuiet(const base::FilePath& path) {
    struct stat status = {};
    return stat(path.value().c_str(), &status) == 0 && S_ISREG(status.st_mode);
  }

  void AddLine(std::string line, const std::string& prefix) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::string trimmed = TrimCopy(line);
    if (trimmed.empty() || (trimmed[0] == '#' && !line.starts_with("\\#"))) return;
    IgnoreRule rule;
    std::string pattern = line;
    if (pattern.starts_with("!")) {
      rule.negated = true;
      pattern.erase(0, 1);
    } else if (pattern.starts_with("\\!")) {
      pattern.erase(0, 1);
    }
    if (pattern.starts_with("/")) {
      rule.anchored = true;
      pattern.erase(0, 1);
    }
    if (pattern.ends_with("/")) {
      rule.directory_only = true;
      pattern.pop_back();
    }
    if (pattern.empty()) return;
    rule.pattern = prefix + pattern;
    if (!prefix.empty()) rule.anchored = true;
    rules_.push_back(std::move(rule));
  }

  std::vector<IgnoreRule> rules_;
};

bool LoadOne(const base::FilePath& path,
             bool declared,
             Skills& out,
             std::set<base::FilePath>& seen) {
  if (!RegularFile(path, out, declared)) return false;
  std::string content;
  if (!base::ReadFileToStringWithMaxSize(path, &content, kMaxSkillBytes)) {
    out.warnings.push_back("Could not read " + path.value() + ", or it is larger than 1 MiB.");
    return false;
  }
  const std::optional<SkillFile> front = ParseSkillFile(content);
  if (!front) {
    if (declared) out.warnings.push_back(path.value() + ": could not read the frontmatter.");
    return false;
  }
  const bool has_description =
      front->description && !TrimCopy(*front->description).empty();
  if (!has_description) {
    if (declared) out.warnings.push_back(path.value() + ": description is required.");
    return false;
  }
  if (front->description->size() > kMaxDescriptionLength) {
    out.warnings.push_back(path.value() + ": description exceeds 1024 characters.");
  }
  const std::string name = ToValidUtf8(
      front->name && !front->name->empty() ? *front->name : path.DirName().BaseName().value());
  WarnName(name, path, out);

  const base::FilePath real = base::MakeAbsoluteFilePath(path);
  const base::FilePath key = real.empty() ? path : real;
  if (!seen.insert(key).second) return false;

  Skill skill;
  skill.name = name;
  skill.description = ToValidUtf8(*front->description);
  skill.file_path = path;
  skill.base_dir = path.DirName();
  skill.body = ToValidUtf8(front->body);
  skill.disable_model_invocation = front->disable_model_invocation;
  out.skills.push_back(std::move(skill));
  return true;
}

/// nullopt if there are more than |limit|.
std::optional<std::vector<base::FilePath>> SortedChildren(const base::FilePath& dir,
                                                          size_t limit) {
  std::vector<base::FilePath> children;
  base::FileEnumerator enumerator(dir, false,
                                  base::FileEnumerator::FILES | base::FileEnumerator::DIRECTORIES);
  for (base::FilePath path = enumerator.Next(); !path.empty(); path = enumerator.Next()) {
    if (children.size() == limit) return std::nullopt;
    children.push_back(path);
  }
  std::sort(children.begin(), children.end());
  return children;
}

bool IsDirectoryPath(const base::FilePath& path) {
  base::File::Info info;
  // Follows a symlink: a link to a directory is a directory.
  return base::GetFileInfo(path, &info) && info.is_directory;
}

/// The state of looking through one skills directory.
struct Scan {
  const base::FilePath root;
  const SkillMode mode;
  IgnoreMatcher ignore;
  std::set<base::FilePath> visited;  ///< real paths: links may lead back
  size_t entries = 0;
  bool stopped = false;  ///< at kMaxScannedEntries
};

void ScanDir(const base::FilePath& dir, Scan& scan, Skills& out, std::set<base::FilePath>& seen) {
  if (!base::DirectoryExists(dir)) return;
  const base::FilePath real = base::MakeAbsoluteFilePath(dir);
  if (real.empty() || !scan.visited.insert(real).second) return;
  scan.ignore.AddFile(dir, scan.root);

  const base::FilePath skill_file = dir.Append("SKILL.md");
  // As in pi, one that is ignored or is no file does not hide what is below.
  if (!IsDirectoryPath(skill_file) &&
      !scan.ignore.Ignores(RelativePosix(scan.root, skill_file), false) &&
      RegularFile(skill_file, out, true)) {
    LoadOne(skill_file, true, out, seen);
    return;
  }

  const std::optional<std::vector<base::FilePath>> children =
      SortedChildren(dir, kMaxScannedEntries - scan.entries);
  if (!children) {
    scan.stopped = true;
    out.warnings.push_back("Stopped looking for skills in " + scan.root.value() +
                           ": it leads to more than " + base::NumberToString(kMaxScannedEntries) +
                           " files and directories.");
    return;
  }
  scan.entries += children->size();
  for (const base::FilePath& child : *children) {
    const std::string name = child.BaseName().value();
    if (name.starts_with(".") || name == "node_modules") continue;
    const bool directory = IsDirectoryPath(child);
    const std::string relative = RelativePosix(scan.root, child);
    if (scan.ignore.Ignores(relative, directory)) continue;
    if (directory) {
      ScanDir(child, scan, out, seen);
      if (scan.stopped) return;
      continue;
    }
    if (!name.ends_with(".md") || name == "SKILL.md") continue;
    if ((scan.mode == SkillMode::kPi) == (dir == scan.root)) LoadOne(child, false, out, seen);
  }
}

void AddDirectory(const base::FilePath& dir, SkillMode mode, Skills& loaded,
                  std::set<std::string>& names, std::set<base::FilePath>& seen) {
  Skills found;
  Scan scan{.root = dir, .mode = mode};
  ScanDir(dir, scan, found, seen);
  loaded.warnings.insert(loaded.warnings.end(), found.warnings.begin(), found.warnings.end());
  for (Skill& skill : found.skills) {
    if (!names.insert(skill.name).second) {
      loaded.warnings.push_back("name \"" + skill.name + "\" collision: " +
                                skill.file_path.value());
      continue;
    }
    loaded.skills.push_back(std::move(skill));
  }
}

void AddPath(const base::FilePath& path, Skills& loaded, std::set<std::string>& names,
             std::set<base::FilePath>& seen) {
  if (!base::PathExists(path)) {
    loaded.warnings.push_back("Skill path does not exist: " + path.value());
    return;
  }
  if (IsDirectoryPath(path)) {
    AddDirectory(path, SkillMode::kPi, loaded, names, seen);
    return;
  }
  if (!path.value().ends_with(".md")) {
    loaded.warnings.push_back("Skill path is not a markdown file: " + path.value());
    return;
  }
  Skills found;
  LoadOne(path, path.BaseName().value() == "SKILL.md", found, seen);
  loaded.warnings.insert(loaded.warnings.end(), found.warnings.begin(), found.warnings.end());
  for (Skill& skill : found.skills) {
    if (!names.insert(skill.name).second) {
      loaded.warnings.push_back("name \"" + skill.name + "\" collision: " +
                                skill.file_path.value());
      continue;
    }
    loaded.skills.push_back(std::move(skill));
  }
}

std::optional<base::FilePath> GitRoot(base::FilePath dir) {
  while (true) {
    if (base::PathExists(dir.Append(".git"))) return dir;
    const base::FilePath parent = dir.DirName();
    if (parent == dir) return std::nullopt;
    dir = parent;
  }
}

std::vector<base::FilePath> ProjectAgentSkillDirs(const base::FilePath& cwd,
                                                  const base::FilePath& home) {
  std::vector<base::FilePath> dirs;
  const base::FilePath user_agents =
      home.empty() ? base::FilePath() : home.Append(".agents").Append("skills");
  const std::optional<base::FilePath> git_root = GitRoot(cwd);
  base::FilePath dir = cwd;
  while (true) {
    const base::FilePath skills = dir.Append(".agents").Append("skills");
    if (user_agents.empty() || skills != user_agents) dirs.push_back(skills);
    if (git_root && dir == *git_root) break;
    const base::FilePath parent = dir.DirName();
    if (parent == dir) break;
    dir = parent;
  }
  return dirs;
}

std::string EscapeXml(std::string_view text) {
  std::string out;
  for (char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

}  // namespace

Skills LoadSkills(const SkillLoadOptions& options) {
  Skills loaded;
  std::set<std::string> names;
  std::set<base::FilePath> seen;
  for (const base::FilePath& path : options.extra_paths) AddPath(path, loaded, names, seen);
  if (!options.include_defaults) return loaded;

  AddDirectory(options.cwd.Append(".pi").Append("skills"), SkillMode::kPi, loaded, names, seen);
  for (const base::FilePath& dir : ProjectAgentSkillDirs(options.cwd, options.home)) {
    AddDirectory(dir, SkillMode::kAgents, loaded, names, seen);
  }
  if (!options.home.empty()) {
    AddDirectory(options.home.Append(".config").Append("miniswe").Append("skills"),
                 SkillMode::kPi, loaded, names, seen);
    AddDirectory(options.home.Append(".agents").Append("skills"), SkillMode::kAgents, loaded,
                 names, seen);
  }
  return loaded;
}

std::string FormatSkillsForPrompt(const std::vector<Skill>& skills,
                                  std::string_view file_read_tool) {
  std::string visible;
  size_t count = 0;
  for (const Skill& skill : skills) {
    if (skill.disable_model_invocation) continue;
    ++count;
    visible += "  <skill>\n    <name>" + EscapeXml(skill.name) + "</name>\n    <description>" +
               EscapeXml(skill.description) + "</description>\n    <location>" +
               EscapeXml(skill.file_path.value()) + "</location>\n  </skill>\n";
  }
  if (count == 0) return "";
  std::string text =
      "The following skills provide specialized instructions for specific tasks.\n";
  if (file_read_tool == "read") {
    text += "Use the read tool to load a skill's file when the task matches its description.\n";
  } else if (file_read_tool == "bash") {
    text += "Use bash to load a skill's file when the task matches its description.\n";
  } else {
    text += "Load a skill's file when the task matches its description.\n";
  }
  text +=
      "Resolve relative paths against the skill's directory (parent of SKILL.md). Use "
      "absolute paths in tool calls.\n\n<available_skills>\n";
  text += visible;
  text += "</available_skills>";
  return text;
}

bool IsSkillCommand(std::string_view name) {
  return name.starts_with("skill:") && name.size() > 6;
}

std::string ExpandSkillCommand(std::string_view text, const std::vector<Skill>& skills) {
  const std::string trimmed = TrimCopy(text);
  if (!trimmed.starts_with("/skill:")) return std::string(text);
  size_t end = 7;
  while (end < trimmed.size() && !base::IsAsciiWhitespace(trimmed[end])) ++end;
  if (end == 7) return std::string(text);
  const std::string name = trimmed.substr(7, end - 7);
  const std::string args = TrimCopy(trimmed.substr(end));
  const Skill* found = nullptr;
  for (const Skill& skill : skills) {
    if (skill.name == name) {
      found = &skill;
      break;
    }
  }
  if (!found) return std::string(text);
  std::string block = "<skill name=\"" + found->name + "\" location=\"" +
                      found->file_path.value() + "\">\nReferences are relative to " +
                      found->base_dir.value() + ".\n\n" + found->body + "\n</skill>";
  if (!args.empty()) block += "\n\n" + args;
  return ToValidUtf8(block);  // a path may be anything
}

std::string CollapseSkillBlock(std::string_view text) {
  // pi's parseSkillBlock().
  constexpr std::string_view kStart = "<skill name=\"";
  constexpr std::string_view kLocation = "\" location=\"";
  constexpr std::string_view kEnd = "\n</skill>";
  const std::string unchanged(text);
  if (!text.starts_with(kStart)) return unchanged;
  const size_t name_end = text.find('"', kStart.size());
  if (name_end == std::string_view::npos || name_end == kStart.size()) return unchanged;
  const std::string_view name = text.substr(kStart.size(), name_end - kStart.size());
  if (!text.substr(name_end).starts_with(kLocation)) return unchanged;
  const size_t location = name_end + kLocation.size();
  const size_t location_end = text.find('"', location);
  if (location_end == std::string_view::npos || location_end == location ||
      !text.substr(location_end).starts_with("\">\n")) {
    return unchanged;
  }
  // The first end that is followed by nothing, or by an empty line and the arguments.
  for (size_t end = text.find(kEnd, location_end + 3); end != std::string_view::npos;
       end = text.find(kEnd, end + 1)) {
    const std::string_view rest = text.substr(end + kEnd.size());
    if (rest.empty()) return "/skill:" + std::string(name);
    if (rest.starts_with("\n\n") && rest.size() > 2)
      return "/skill:" + std::string(name) + " " + TrimCopy(rest);
  }
  return unchanged;
}

}  // namespace miniswe::pi
