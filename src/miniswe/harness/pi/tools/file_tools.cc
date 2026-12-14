// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/tools/file_tools.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

#include "base/files/scoped_file.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/memory/ref_counted.h"
#include "base/numerics/safe_conversions.h"
#include "base/posix/eintr_wrapper.h"
#include "base/posix/safe_strerror.h"
#include "base/strings/string_util.h"
#include "base/synchronization/atomic_flag.h"
#include "base/task/thread_pool.h"
#include "miniswe/harness/pi/tools/edit_diff.h"
#include "miniswe/harness/pi/tools/path_utils.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace miniswe::pi {
namespace {

constexpr size_t kChunk = 64 * 1024;
constexpr size_t kMaxEditBytes = 256 << 20;
constexpr char kAborted[] = "Operation aborted";
constexpr char kNulInPath[] = "Path must not contain a NUL byte.";

/// Set on the agent's sequence, read by the background task.
class CancelFlag : public base::RefCountedThreadSafe<CancelFlag> {
 public:
  void Set() { flag_.Set(); }
  bool IsSet() const { return flag_.IsSet(); }

 private:
  friend class base::RefCountedThreadSafe<CancelFlag>;
  ~CancelFlag() = default;
  base::AtomicFlag flag_;
};

class FileExecution : public ToolExecution {
 public:
  explicit FileExecution(scoped_refptr<CancelFlag> flag) : flag_(std::move(flag)) {}
  void Cancel() override { flag_->Set(); }

 private:
  const scoped_refptr<CancelFlag> flag_;
};

std::string ErrorName(int error) {
  switch (error) {
    case EACCES: return "EACCES";
    case EAGAIN: return "EAGAIN";
    case EEXIST: return "EEXIST";
    case EIO: return "EIO";
    case EISDIR: return "EISDIR";
    case ELOOP: return "ELOOP";
    case EMFILE: return "EMFILE";
    case ENAMETOOLONG: return "ENAMETOOLONG";
    case ENOENT: return "ENOENT";
    case ENOSPC: return "ENOSPC";
    case ENOTDIR: return "ENOTDIR";
    case ENXIO: return "ENXIO";
    case EPERM: return "EPERM";
    case EROFS: return "EROFS";
    case ETXTBSY: return "ETXTBSY";
    default: return "errno " + std::to_string(error);
  }
}

/// As Node words it: "ENOENT: no such file or directory, open '/x'".
std::string SystemError(int error, const char* call, const base::FilePath& path) {
  std::string text = base::safe_strerror(error);
  if (!text.empty()) text[0] = base::ToLowerASCII(text[0]);
  return ErrorName(error) + ": " + text + ", " + call + " '" + path.value() + "'";
}

/// Opens a regular file without ever waiting for it. |error| is for the model.
base::ScopedFD OpenRegular(const base::FilePath& path, int flags, struct stat* info,
                           std::string* error) {
  // O_NONBLOCK: opening a FIFO would otherwise wait for its other end.
  base::ScopedFD fd(HANDLE_EINTR(
      open(path.value().c_str(), flags | O_NONBLOCK | O_CLOEXEC | O_NOCTTY, 0666)));
  if (!fd.is_valid()) {
    *error = errno == ENXIO ? "Not a regular file: " + path.value()
                            : SystemError(errno, "open", path);
    return fd;
  }
  if (fstat(fd.get(), info) != 0) {
    *error = SystemError(errno, "stat", path);
    fd.reset();
  } else if (S_ISDIR(info->st_mode)) {
    *error = SystemError(EISDIR, "read", path);
    fd.reset();
  } else if (!S_ISREG(info->st_mode)) {
    *error = "Not a regular file: " + path.value();
    fd.reset();
  }
  return fd;
}

uint32_t LittleEndian32(std::string_view bytes, size_t at) {
  uint32_t value = 0;
  for (size_t i = 4; i-- > 0;) value = value << 8 | static_cast<unsigned char>(bytes[at + i]);
  return value;
}

/// base::FilePath ends at the first NUL, so such a path would name another file.
bool HasNul(const std::string& path) {
  return path.find('\0') != std::string::npos;
}

/// The type of an image that pi would send as a picture, by its first bytes.
const char* ImageType(std::string_view head) {
  if (head.starts_with("\xFF\xD8\xFF")) return "image/jpeg";
  if (head.starts_with("\x89PNG\r\n\x1A\n")) return "image/png";
  if (head.starts_with("GIF87a") || head.starts_with("GIF89a")) return "image/gif";
  if (head.size() >= 12 && head.starts_with("RIFF") && head.substr(8, 4) == "WEBP")
    return "image/webp";
  if (head.size() >= 26 && head.starts_with("BM")) {
    const uint32_t header = LittleEndian32(head, 14);
    if ((header == 12 || (header >= 40 && header <= 124)) &&
        LittleEndian32(head, 10) >= 14 + header)
      return "image/bmp";
  }
  return nullptr;
}

ToolResult ReadFile(base::FilePath path, std::string shown_path, double offset,
                    std::optional<double> limit, scoped_refptr<CancelFlag> cancelled) {
  if (HasNul(shown_path)) return ErrorResult(kNulInPath);
  struct stat info = {};
  std::string error;
  base::ScopedFD fd = OpenRegular(path, O_RDONLY, &info, &error);
  if (!fd.is_valid()) return ErrorResult(error);

  const uint64_t start = offset > 1 ? base::saturated_cast<uint64_t>(offset) - 1 : 0;
  const uint64_t count =
      limit ? base::saturated_cast<uint64_t>(std::max(*limit, 0.0)) : UINT64_MAX;
  const uint64_t end = count > UINT64_MAX - start ? UINT64_MAX : start + count;

  // Only text that may be shown is kept; the rest of the file is just counted. More than
  // the limit is kept so that TruncateHead() sees that there is more.
  constexpr size_t kKeep = 2 * kMaxBytes;
  std::string selected;
  uint64_t first_line_bytes = 0;
  uint64_t line = 0;
  // Text appended to the file meanwhile is not read. Files in /proc report size 0.
  uint64_t left = info.st_size > 0 ? static_cast<uint64_t>(info.st_size) : UINT64_MAX;
  std::vector<char> buffer(kChunk);
  bool first = true;
  while (left > 0) {
    if (cancelled->IsSet()) return ErrorResult(kAborted);
    const ssize_t n = HANDLE_EINTR(
        read(fd.get(), buffer.data(), static_cast<size_t>(std::min<uint64_t>(left, kChunk))));
    if (n < 0) return ErrorResult(SystemError(errno, "read", path));
    if (n == 0) break;
    left -= static_cast<uint64_t>(n);
    std::string_view chunk(buffer.data(), static_cast<size_t>(n));
    if (first) {
      first = false;
      if (const char* type = ImageType(chunk)) {
        return {std::string("Read image file [") + type +
                    "]\n[Image omitted: only text can be sent to the model.]",
                false};
      }
    }
    while (!chunk.empty()) {
      const size_t newline = chunk.find('\n');
      const std::string_view part = chunk.substr(0, newline);
      if (line >= start && line < end) {
        if (line == start) first_line_bytes += part.size();
        if (selected.size() < kKeep) selected += part.substr(0, kKeep - selected.size());
        if (newline != std::string_view::npos && line + 1 < end && selected.size() < kKeep)
          selected += '\n';
      }
      if (newline == std::string_view::npos) break;
      ++line;
      chunk.remove_prefix(newline + 1);
    }
  }
  const uint64_t total = line + 1;
  if (start >= total) {
    return ErrorResult("Offset " + std::to_string(start + 1) + " is beyond end of file (" +
                       std::to_string(total) + " lines total)");
  }

  const std::string decoded = ToValidUtf8(selected);
  const Truncation shown = TruncateHead(decoded);
  const std::string first_shown = std::to_string(start + 1);
  if (shown.first_line_too_long) {
    // As long as it would be shown. Of a line too long to be kept, only the file's bytes
    // are known.
    if (first_line_bytes <= kKeep)
      first_line_bytes = std::min(decoded.find('\n'), decoded.size());
    return {"[Line " + first_shown + " is " + FormatSize(first_line_bytes) + ", exceeds " +
                FormatSize(kMaxBytes) + " limit. Use bash: sed -n '" + first_shown + "p' " +
                shown_path + " | head -c " + std::to_string(kMaxBytes) + "]",
            false};
  }
  std::string text = shown.content;
  if (shown.truncated()) {
    const uint64_t last_shown = start + shown.output_lines;
    text += "\n\n[Showing lines " + first_shown + "-" + std::to_string(last_shown) + " of " +
            std::to_string(total);
    if (shown.by == Truncation::By::kBytes) text += " (" + FormatSize(kMaxBytes) + " limit)";
    text += ". Use offset=" + std::to_string(last_shown + 1) + " to continue.]";
  } else if (end < total) {
    text += "\n\n[" + std::to_string(total - end) + " more lines in file. Use offset=" +
            std::to_string(end + 1) + " to continue.]";
  }
  return {std::move(text), false};
}

/// Replaces the content of an open file, which keeps its owner, mode and links.
bool Overwrite(int fd, std::string_view content) {
  if (ftruncate(fd, 0) != 0 || lseek(fd, 0, SEEK_SET) != 0) return false;
  while (!content.empty()) {
    const ssize_t n = HANDLE_EINTR(write(fd, content.data(), content.size()));
    if (n < 0) return false;
    content.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

std::string IncompleteWrite(const base::FilePath& path) {
  return SystemError(errno, "write", path) + ". The file may now be incomplete.";
}

ToolResult EditFile(base::FilePath path, std::string shown_path, std::vector<Edit> edits,
                    scoped_refptr<CancelFlag> cancelled) {
  if (cancelled->IsSet()) return ErrorResult(kAborted);
  if (HasNul(shown_path)) return ErrorResult(kNulInPath);
  if (access(path.value().c_str(), R_OK | W_OK) != 0) {
    return ErrorResult("Could not edit file: " + shown_path +
                       ". Error code: " + ErrorName(errno) + ".");
  }
  struct stat info = {};
  std::string error;
  base::ScopedFD fd = OpenRegular(path, O_RDWR, &info, &error);
  if (!fd.is_valid()) return ErrorResult("Could not edit file: " + shown_path + ". " + error);

  std::string original;
  std::vector<char> buffer(kChunk);
  while (true) {
    if (cancelled->IsSet()) return ErrorResult(kAborted);
    const ssize_t n = HANDLE_EINTR(read(fd.get(), buffer.data(), buffer.size()));
    if (n < 0) return ErrorResult(SystemError(errno, "read", path));
    if (n == 0) break;
    original.append(buffer.data(), static_cast<size_t>(n));
    if (original.size() > kMaxEditBytes) {
      return ErrorResult("Could not edit file: " + shown_path + ". It is larger than " +
                         FormatSize(kMaxEditBytes) + ".");
    }
  }
  const auto edited = ApplyEdits(original, edits, shown_path);
  if (!edited.has_value()) return ErrorResult(edited.error());
  if (cancelled->IsSet()) return ErrorResult(kAborted);
  // From here on the file changes, so the result says so even if the call is cancelled.
  if (!Overwrite(fd.get(), *edited)) return ErrorResult(IncompleteWrite(path));
  return {"Successfully replaced " + std::to_string(edits.size()) + " block(s) in " + shown_path +
              ".",
          false};
}

/// Creates |directory| and its missing parents; returns an errno or 0.
int MakeDirectories(const base::FilePath& directory) {
  struct stat info = {};
  if (stat(directory.value().c_str(), &info) == 0) return S_ISDIR(info.st_mode) ? 0 : ENOTDIR;
  if (errno != ENOENT) return errno;
  if (const int error = MakeDirectories(directory.DirName())) return error;
  return mkdir(directory.value().c_str(), 0777) == 0 || errno == EEXIST ? 0 : errno;
}

ToolResult WriteFile(base::FilePath path, std::string shown_path, std::string content,
                     scoped_refptr<CancelFlag> cancelled) {
  if (cancelled->IsSet()) return ErrorResult(kAborted);
  if (HasNul(shown_path)) return ErrorResult(kNulInPath);
  if (const int error = MakeDirectories(path.DirName()))
    return ErrorResult(SystemError(error, "mkdir", path.DirName()));
  struct stat info = {};
  std::string error;
  base::ScopedFD fd = OpenRegular(path, O_WRONLY | O_CREAT, &info, &error);
  if (!fd.is_valid()) return ErrorResult(error);
  if (!Overwrite(fd.get(), content)) return ErrorResult(IncompleteWrite(path));
  return {"Successfully wrote to " + shown_path, false};
}

base::DictValue Property(const char* type, const char* description) {
  return base::DictValue().Set("type", type).Set("description", description);
}

openai::ToolDefinition Definition(const char* name, const char* description,
                                  base::DictValue properties, base::ListValue required) {
  openai::ToolDefinition tool;
  tool.name = name;
  tool.description = description;
  tool.parameters = base::DictValue()
                        .Set("type", "object")
                        .Set("properties", std::move(properties))
                        .Set("required", std::move(required));
  return tool;
}

/// Runs |work| on |runner| and its result on the calling sequence.
std::unique_ptr<ToolExecution> RunInBackground(
    scoped_refptr<base::TaskRunner> runner,
    base::OnceCallback<ToolResult(scoped_refptr<CancelFlag>)> work,
    Tool::ResultCallback on_result) {
  auto flag = base::MakeRefCounted<CancelFlag>();
  runner->PostTaskAndReplyWithResult(FROM_HERE, base::BindOnce(std::move(work), flag),
                                     std::move(on_result));
  return std::make_unique<FileExecution>(std::move(flag));
}

class FileTool : public Tool {
 public:
  FileTool(openai::ToolDefinition definition, base::FilePath cwd, std::string home,
           scoped_refptr<base::TaskRunner> runner)
      : Tool(std::move(definition)),
        cwd_(std::move(cwd)),
        home_(std::move(home)),
        runner_(std::move(runner)) {}

 protected:
  base::FilePath Resolve(const std::string& path) const { return ResolveToCwd(path, cwd_, home_); }
  const scoped_refptr<base::TaskRunner>& runner() const { return runner_; }

 private:
  const base::FilePath cwd_;
  const std::string home_;
  const scoped_refptr<base::TaskRunner> runner_;
};

class ReadTool : public FileTool {
 public:
  ReadTool(base::FilePath cwd, std::string home)
      : FileTool(Definition("read",
                            "Read the contents of a text file. Output is truncated to 2000 lines "
                            "or 50KB (whichever is hit first). Use offset/limit for large files. "
                            "When you need the full file, continue with offset until complete.",
                            base::DictValue()
                                .Set("path", Property("string", "Path to the file to read "
                                                                "(relative or absolute)"))
                                .Set("offset", Property("number", "Line number to start reading "
                                                                  "from (1-indexed)"))
                                .Set("limit", Property("number", "Maximum number of lines to read")),
                            base::ListValue().Append("path")),
                 std::move(cwd), std::move(home),
                 base::ThreadPool::CreateTaskRunner(
                     {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN})) {}

  std::string PromptSnippet() const override { return "Read file contents"; }
  std::vector<std::string> PromptGuidelines() const override {
    return {"Use read to examine files instead of cat or sed."};
  }

  std::unique_ptr<ToolExecution> Execute(base::DictValue arguments, UpdateCallback,
                                         ResultCallback on_result) override {
    const std::string& path = *arguments.FindString("path");
    return RunInBackground(runner(),
                           base::BindOnce(&ReadFile, Resolve(path), path,
                                          arguments.FindDouble("offset").value_or(1),
                                          arguments.FindDouble("limit")),
                           std::move(on_result));
  }
};

class EditTool : public FileTool {
 public:
  EditTool(base::FilePath cwd, std::string home, scoped_refptr<base::TaskRunner> runner)
      : FileTool(
            Definition(
                "edit",
                "Edit a single file using exact text replacement. Every edits[].oldText must match "
                "a unique, non-overlapping region of the original file. If two changes affect the "
                "same block or nearby lines, merge them into one edit instead of emitting "
                "overlapping edits. Do not include large unchanged regions just to connect distant "
                "changes.",
                base::DictValue()
                    .Set("path",
                         Property("string", "Path to the file to edit (relative or absolute)"))
                    .Set("edits",
                         Property("array",
                                  "One or more targeted replacements. Each edit is matched against "
                                  "the original file, not incrementally. Do not include overlapping "
                                  "or nested edits. If two changes touch the same block or nearby "
                                  "lines, merge them into one edit instead.")
                             .Set("items",
                                  base::DictValue()
                                      .Set("type", "object")
                                      .Set("properties",
                                           base::DictValue()
                                               .Set("oldText",
                                                    Property("string",
                                                             "Exact text for one targeted "
                                                             "replacement. It must be unique in the "
                                                             "original file and must not overlap "
                                                             "with any other edits[].oldText in the "
                                                             "same call."))
                                               .Set("newText",
                                                    Property("string", "Replacement text for this "
                                                                       "targeted edit.")))
                                      .Set("required",
                                           base::ListValue().Append("oldText").Append("newText")))),
                base::ListValue().Append("path").Append("edits")),
            std::move(cwd), std::move(home), std::move(runner)) {}

  std::string PromptSnippet() const override {
    return "Make precise file edits with exact text replacement, including multiple disjoint edits "
           "in one call";
  }
  std::vector<std::string> PromptGuidelines() const override {
    return {"Use edit for targeted changes. Batch changes to one file in a single call.",
            "Each edits[].oldText must exactly and uniquely match the original file. Keep matches "
            "short and non-overlapping; merge nearby changes without including large unchanged "
            "regions."};
  }

  /// Some models send the list as JSON text, or the texts of a single edit at the top.
  void PrepareArguments(base::DictValue& arguments) const override {
    if (const std::string* text = arguments.FindString("edits")) {
      std::optional<base::Value> parsed = base::JSONReader::Read(*text, base::JSON_PARSE_RFC);
      if (parsed && (parsed->is_list() || parsed->is_dict()))
        arguments.Set("edits", std::move(*parsed));
    }
    const std::string* old_text = arguments.FindString("oldText");
    const std::string* new_text = arguments.FindString("newText");
    if (!old_text || !new_text) return;
    if (base::DictValue* single = arguments.FindDict("edits")) {
      base::DictValue first = std::move(*single);
      arguments.Set("edits", base::ListValue().Append(std::move(first)));
    }
    base::DictValue edit =
        base::DictValue().Set("oldText", *old_text).Set("newText", *new_text);
    if (base::ListValue* edits = arguments.FindList("edits")) edits->Append(std::move(edit));
    else arguments.Set("edits", base::ListValue().Append(std::move(edit)));
    arguments.Remove("oldText");
    arguments.Remove("newText");
  }

  std::unique_ptr<ToolExecution> Execute(base::DictValue arguments, UpdateCallback,
                                         ResultCallback on_result) override {
    const std::string& path = *arguments.FindString("path");
    std::vector<Edit> edits;
    for (const base::Value& edit : *arguments.FindList("edits"))
      edits.push_back({*edit.GetDict().FindString("oldText"), *edit.GetDict().FindString("newText")});
    if (edits.empty()) {
      base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
          FROM_HERE, base::BindOnce(std::move(on_result),
                                    ErrorResult("Edit tool input is invalid. edits must contain at "
                                                "least one replacement.")));
      return std::make_unique<FileExecution>(base::MakeRefCounted<CancelFlag>());
    }
    return RunInBackground(runner(),
                           base::BindOnce(&EditFile, Resolve(path), path, std::move(edits)),
                           std::move(on_result));
  }
};

class WriteTool : public FileTool {
 public:
  WriteTool(base::FilePath cwd, std::string home, scoped_refptr<base::TaskRunner> runner)
      : FileTool(Definition("write",
                            "Write content to a file. Creates the file if it doesn't exist, "
                            "overwrites if it does. Automatically creates parent directories.",
                            base::DictValue()
                                .Set("path", Property("string", "Path to the file to write "
                                                                "(relative or absolute)"))
                                .Set("content", Property("string", "Content to write to the file")),
                            base::ListValue().Append("path").Append("content")),
                 std::move(cwd), std::move(home), std::move(runner)) {}

  std::string PromptSnippet() const override { return "Create or overwrite files"; }
  std::vector<std::string> PromptGuidelines() const override {
    return {"Use write only for new files or complete rewrites."};
  }

  std::unique_ptr<ToolExecution> Execute(base::DictValue arguments, UpdateCallback,
                                         ResultCallback on_result) override {
    const std::string& path = *arguments.FindString("path");
    return RunInBackground(
        runner(),
        base::BindOnce(&WriteFile, Resolve(path), path, *arguments.FindString("content")),
        std::move(on_result));
  }
};

}  // namespace

scoped_refptr<base::SequencedTaskRunner> CreateFileChangeRunner() {
  // A write that has begun finishes before the program exits.
  return base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskShutdownBehavior::SKIP_ON_SHUTDOWN});
}

std::unique_ptr<Tool> CreateReadTool(base::FilePath cwd, std::string home) {
  return std::make_unique<ReadTool>(std::move(cwd), std::move(home));
}
std::unique_ptr<Tool> CreateEditTool(base::FilePath cwd, std::string home,
                                     scoped_refptr<base::SequencedTaskRunner> runner) {
  return std::make_unique<EditTool>(std::move(cwd), std::move(home), std::move(runner));
}
std::unique_ptr<Tool> CreateWriteTool(base::FilePath cwd, std::string home,
                                      scoped_refptr<base::SequencedTaskRunner> runner) {
  return std::make_unique<WriteTool>(std::move(cwd), std::move(home), std::move(runner));
}

}  // namespace miniswe::pi
