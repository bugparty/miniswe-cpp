// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/tools/bash_tool.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

#include "base/files/file.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/memory/ref_counted.h"
#include "base/strings/string_util.h"
#include "base/task/thread_pool.h"
#include "base/threading/sequence_bound.h"
#include "base/timer/timer.h"
#include "miniswe/harness/common/shell_command.h"
#include "miniswe/harness/pi/tools/output_accumulator.h"

namespace miniswe::pi {
namespace {

constexpr base::TimeDelta kUpdateInterval = base::Milliseconds(100);

/// The file for output that is too long to show. Lives on a background sequence.
class OutputFile {
 public:
  struct Result {
    base::FilePath path;  ///< empty if it failed
    std::string error;
  };

  OutputFile() {
    base::FilePath directory;
    if (!base::GetTempDir(&directory) || !base::CreateTemporaryFileInDir(directory, &path_)) {
      Fail();
      return;
    }
    file_.Initialize(path_, base::File::FLAG_OPEN | base::File::FLAG_WRITE);
    if (!file_.IsValid()) Fail();
  }

  void Write(std::string data) {
    if (error_.empty() && !file_.WriteAtCurrentPosAndCheck(base::as_byte_span(data))) Fail();
  }
  Result Close() {
    file_.Close();
    if (!error_.empty()) return {base::FilePath(), error_};
    return {path_, ""};
  }

 private:
  void Fail() { error_ = base::File::ErrorToString(base::File::GetLastFileError()); }

  base::FilePath path_;
  base::File file_;
  std::string error_;
};

/// One command. Kept alive by its callbacks until the result was delivered.
class BashRun : public base::RefCounted<BashRun> {
 public:
  BashRun(uint64_t max_saved_bytes, Tool::UpdateCallback on_update,
          Tool::ResultCallback on_result)
      : max_saved_bytes_(max_saved_bytes),
        on_update_(std::move(on_update)),
        on_result_(std::move(on_result)) {}

  void Start(environment::Environment* environment, environment::CommandRequest request) {
    timeout_ = request.timeout.value_or(base::TimeDelta());
    request.stream_only = true;
    handle_ = environment->Execute(std::move(request),
                                   base::BindRepeating(&BashRun::OnOutput, this),
                                   base::BindOnce(&BashRun::OnComplete, this));
  }
  void Cancel() {
    if (handle_) handle_->Cancel();
  }

 private:
  friend class base::RefCounted<BashRun>;
  ~BashRun() = default;

  void OnOutput(const environment::OutputChunk& chunk) {
    output_.Append(chunk.data);
    if (file_) {
      Save(chunk.data);
    } else {
      unsaved_ += chunk.data;
      if (output_.exceeded()) {
        file_.emplace(base::ThreadPool::CreateSequencedTaskRunner(
            {base::MayBlock(), base::TaskShutdownBehavior::SKIP_ON_SHUTDOWN}));
        Save(std::move(unsaved_));
        unsaved_.clear();
      }
    }
    // The timer belongs to |this| and stops with it.
    if (on_update_ && !update_timer_.IsRunning())
      update_timer_.Start(FROM_HERE, kUpdateInterval,
                          base::BindOnce(&BashRun::Update, base::Unretained(this)));
  }

  void Update() { on_update_.Run(output_.Tail().content); }

  void Save(std::string data) {
    const uint64_t room = max_saved_bytes_ - saved_bytes_;
    if (data.size() > room) {
      data.resize(static_cast<size_t>(room));
      save_limit_reached_ = true;
    }
    if (data.empty()) return;
    saved_bytes_ += data.size();
    file_.AsyncCall(&OutputFile::Write).WithArgs(std::move(data));
  }

  void OnComplete(environment::CommandResult result) {
    handle_.reset();
    update_timer_.Stop();
    if (!file_) {
      Finish(std::move(result), OutputFile::Result());
      return;
    }
    file_.AsyncCall(&OutputFile::Close).Then(base::BindOnce(&BashRun::Finish, this, std::move(result)));
  }

  void Finish(environment::CommandResult result, OutputFile::Result file) {
    using environment::ExecutionStatus;
    std::string status;
    bool is_error = true;
    switch (result.status) {
      case ExecutionStatus::kExited:
        is_error = result.exit_code.value_or(1) != 0;
        if (is_error)
          status = "Command exited with code " + std::to_string(result.exit_code.value_or(1));
        break;
      case ExecutionStatus::kSignaled:  // as a shell reports it
        status = "Command exited with code " +
                 std::to_string(128 + result.termination_signal.value_or(0));
        break;
      case ExecutionStatus::kTimedOut: {
        status = "Command timed out";
        // Zero when the deadline is the environment's own, which is not known here.
        if (timeout_.is_positive()) {
          char seconds[32];
          std::snprintf(seconds, sizeof(seconds), "%g", timeout_.InSecondsF());
          status += std::string(" after ") + seconds + " seconds";
        }
        break;
      }
      case ExecutionStatus::kCancelled:
        status = "Command aborted";
        break;
      default:
        status = "Could not run the command: " + ToValidUtf8(result.error_message);
        break;
    }

    std::string text = Text(file);
    auto append = [&text](const std::string& note) {
      if (!text.empty()) text += "\n\n";
      text += note;
    };
    if (text.empty() && (result.status == ExecutionStatus::kExited ||
                         result.status == ExecutionStatus::kSignaled))
      text = "(no output)";
    if (result.output_drain_incomplete)
      append("[Background processes still holding the output were killed.]");
    if (!status.empty()) append(status);
    std::move(on_result_).Run({std::move(text), is_error});
  }

  /// The end of the output and, if that is not all, where the rest is.
  std::string Text(const OutputFile::Result& file) const {
    const Truncation tail = output_.Tail();
    if (!output_.exceeded()) return tail.content;
    const std::string saved =
        file.path.empty() ? "Could not save the full output: " + file.error
        : save_limit_reached_
            ? "First " + FormatSize(max_saved_bytes_) + " of the output: " + file.path.value()
            : "Full output: " + file.path.value();
    const uint64_t last = output_.total_lines();
    const uint64_t first = last - std::min<uint64_t>(last, tail.output_lines) + 1;
    std::string note;
    if (tail.partial_line) {
      note = "Showing last " + FormatSize(tail.content.size()) + " of line " +
             std::to_string(first);
      if (output_.last_line_bytes() > 0)
        note += " (line is " + FormatSize(output_.last_line_bytes()) + ")";
    } else {
      note = "Showing lines " + std::to_string(first) + "-" + std::to_string(last) + " of " +
             std::to_string(last);
      if (tail.by == Truncation::By::kBytes) note += " (" + FormatSize(kMaxBytes) + " limit)";
    }
    return tail.content + "\n\n[" + note + ". " + saved + "]";
  }

  const uint64_t max_saved_bytes_;
  const Tool::UpdateCallback on_update_;
  Tool::ResultCallback on_result_;
  base::TimeDelta timeout_;
  std::unique_ptr<environment::ExecutionHandle> handle_;
  OutputAccumulator output_;
  std::string unsaved_;  ///< all output, until it is too long; then empty
  base::SequenceBound<OutputFile> file_;
  uint64_t saved_bytes_ = 0;
  bool save_limit_reached_ = false;
  base::OneShotTimer update_timer_;
};

class BashExecution : public ToolExecution {
 public:
  explicit BashExecution(scoped_refptr<BashRun> run) : run_(std::move(run)) {}
  void Cancel() override { run_->Cancel(); }

 private:
  const scoped_refptr<BashRun> run_;
};

/// For arguments that are wrong only in their value: the error, asynchronously.
class FailedExecution : public ToolExecution {
 public:
  void Cancel() override {}
};

openai::ToolDefinition Definition() {
  openai::ToolDefinition tool;
  tool.name = "bash";
  tool.description =
      "Execute a bash command in the current working directory. Returns stdout and stderr. "
      "Output is truncated to last 2000 lines or 50KB (whichever is hit first). If truncated, "
      "full output is saved to a temp file. Optionally provide a timeout in seconds.";
  tool.parameters =
      base::DictValue()
          .Set("type", "object")
          .Set("properties",
               base::DictValue()
                   .Set("command", base::DictValue()
                                       .Set("type", "string")
                                       .Set("description", "Shell command to execute"))
                   .Set("timeout",
                        base::DictValue()
                            .Set("type", "number")
                            .Set("description",
                                 "Timeout in seconds (optional, no default timeout)")))
          .Set("required", base::ListValue().Append("command"));
  return tool;
}

class BashTool : public Tool {
 public:
  BashTool(environment::Environment* environment, environment::CommandRequest defaults,
           uint64_t max_saved_bytes)
      : Tool(Definition()),
        environment_(environment),
        defaults_(std::move(defaults)),
        max_saved_bytes_(max_saved_bytes) {}

  std::string PromptSnippet() const override {
    return "Execute bash commands (ls, grep, find, etc.)";
  }

  std::unique_ptr<ToolExecution> Execute(base::DictValue arguments, UpdateCallback on_update,
                                         ResultCallback on_result) override {
    environment::CommandRequest request =
        harness::CommandFor(defaults_, *arguments.FindString("command"));
    if (const std::optional<double> timeout = arguments.FindDouble("timeout")) {
      if (!std::isfinite(*timeout) || *timeout <= 0) {
        base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
            FROM_HERE,
            base::BindOnce(std::move(on_result),
                           ErrorResult("Invalid timeout: must be a finite number of seconds")));
        return std::make_unique<FailedExecution>();
      }
      request.timeout = base::Seconds(*timeout);
    }
    auto run = base::MakeRefCounted<BashRun>(max_saved_bytes_, std::move(on_update),
                                             std::move(on_result));
    run->Start(environment_, std::move(request));
    return std::make_unique<BashExecution>(std::move(run));
  }

 private:
  const raw_ptr<environment::Environment> environment_;
  const environment::CommandRequest defaults_;
  const uint64_t max_saved_bytes_;
};

}  // namespace

std::unique_ptr<Tool> CreateBashTool(environment::Environment* environment,
                                     environment::CommandRequest defaults,
                                     uint64_t max_saved_bytes) {
  return std::make_unique<BashTool>(environment, std::move(defaults), max_saved_bytes);
}

}  // namespace miniswe::pi
