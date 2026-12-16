// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// What a pi::Session tells the user and asks of the user, as events and questions rather
/// than text. TextView renders them as the terminal and the plain mode show them.

#ifndef MINISWE_HARNESS_PI_SESSION_VIEW_H_
#define MINISWE_HARNESS_PI_SESSION_VIEW_H_

#include <cstdint>
#include <optional>
#include <string>

#include "base/files/file_path.h"
#include "base/functional/callback.h"
#include "base/values.h"

namespace miniswe::pi {

/// The largest file whose old text a view is given for a `write` over it.
inline constexpr int64_t kMaxOverwriteBytes = 256 * 1024;

/// What a `write` call finds at its path, read before the call is approved.
struct WriteTarget {
  enum class Kind {
    kUnknown,  ///< not looked at: the call is not a write, or has no usable path
    kNew,      ///< nothing is there: the call creates the file
    kText,     ///< a text file of at most kMaxOverwriteBytes: |old_text| is its content
    kOpaque,   ///< something is there that is too big, unreadable, binary or not a regular file
    kDirectory,  ///< a directory: the write will fail
  };
  Kind kind = Kind::kUnknown;
  std::string old_text;  ///< kText
  int64_t size = -1;     ///< in bytes, if known; kText and kOpaque
};

/// A tool call that waits for the user's decision.
struct ApprovalRequest {
  std::string tool_call_id;
  std::string tool_name;
  base::DictValue arguments;  ///< a copy; checked by CheckArguments()
  bool outside_cwd = false;   ///< a read outside the working directory
  WriteTarget target;         ///< a `write`: what is at its path now
};

struct ApprovalAnswer {
  enum class Kind {
    kAllow,
    kReject,
    kCommand,  ///< |text| is a line for the session's commands (/h, /y, /c); it asks again
    kCancel,   ///< nobody to answer: never taken as consent
  };
  Kind kind = Kind::kCancel;
  std::string text;  ///< kReject: the user's message, may be empty; kCommand: the line
};

/// Something to tell the user that is not part of the conversation.
struct Notice {
  enum class Kind {
    kInfo,
    kRetry,            ///< |text| is the whole line: the failure and when the retry comes
    kCompactionStart,
    kCompactionEnd,    ///< |text| says how it ended; empty when the user interrupted it
    kModelError,
    kInterrupted,
    kSaveError,
    kLimitsExceeded,   ///< a step, cost or time limit ended the run; |text| tells which
  };
  /// How a compaction ended, for a view that does not read |text|.
  enum class Compaction {
    kNone,       ///< not a kCompactionEnd
    kDone,
    kNothing,    ///< there was nothing to compact
    kFailed,
    kCancelled,  ///< the user interrupted it
  };
  Kind kind = Kind::kInfo;
  Compaction compaction = Compaction::kNone;  ///< kCompactionEnd
  std::string text;  ///< unsanitized
};

/// The answer to a question: a line, or nullopt if no input is possible (end of file).
using Input = base::OnceCallback<void(std::optional<std::string>)>;

/// Lives on the session's sequence. |answer| callbacks follow harness::UserIO::ask: they run
/// asynchronously on that sequence, and the session ignores one that arrives after it
/// withdrew the question (Session::Stop()).
class SessionView {
 public:
  virtual ~SessionView() = default;

  /// The agent took a message of the user's (with SessionOptions::live_input).
  virtual void OnUserMessage(const std::string& text) = 0;
  /// Text of the reply, or of its reasoning when |thinking|. Unsanitized.
  virtual void OnReplyDelta(const std::string& text, bool thinking) = 0;
  /// The reply is complete, or the session needs the line to be ended; may come with no
  /// reply open.
  virtual void OnReplyEnd() = 0;
  /// A call is about to be approved or run. |arguments| is the JSON the model sent.
  virtual void OnToolStart(const std::string& id,
                           const std::string& name,
                           const std::string& arguments) = 0;
  virtual void OnToolEnd(const std::string& id, bool is_error, const std::string& output) = 0;
  virtual void OnNotice(const Notice& notice) = 0;
  /// A saved conversation was continued. |messages| is the history, the system prompt first.
  virtual void OnResumed(const std::string& session_id,
                         const base::FilePath& cwd,
                         const base::ListValue& messages) = 0;
  /// A `write` that is not asked about (yolo mode) is about to run: |target| is what is at
  /// its path now. After OnToolStart() and before OnToolEnd() of the call.
  virtual void OnWriteTarget(const std::string& id, const WriteTarget& target) {
    // Optional: a view that shows nothing before a write runs ignores it.
  }
  /// A call needs the user's decision. For the same call this may be called again, after a
  /// kCommand answer. |request| is for reading while this runs; a view that needs it later
  /// copies what it needs.
  virtual void RequestApproval(const ApprovalRequest& request,
                               base::OnceCallback<void(ApprovalAnswer)> answer) = 0;
  /// The next message; nullopt or an empty line ends the conversation.
  virtual void AskMessage(Input answer) = 0;
  /// A line for |prompt|; used for new limits only.
  virtual void AskLine(const std::string& prompt, Input answer) = 0;
};

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_SESSION_VIEW_H_
