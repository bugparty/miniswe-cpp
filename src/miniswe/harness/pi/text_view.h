// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The SessionView of the terminal and the plain mode: everything is text, shown and asked
/// through a harness::UserIO.

#ifndef MINISWE_HARNESS_PI_TEXT_VIEW_H_
#define MINISWE_HARNESS_PI_TEXT_VIEW_H_

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "miniswe/harness/common/user_io.h"
#include "miniswe/harness/pi/session_view.h"

namespace miniswe::pi {

/// The line as the answer to a question reads: valid text, "\n" line ends, trimmed.
std::string NormalizeLine(std::string_view line);

/// What a call is about: bash's command, or the path. Chosen by the tool: an extra
/// argument must not be able to stand in for what the call acts on. The arguments as they
/// are if they do not say.
std::string Subject(const std::string& tool, const std::string& arguments);
/// The same, for |arguments| that were parsed already: |dict| is null if they are not an
/// object, and |raw| is the text they came as.
std::string Subject(const std::string& tool, const base::DictValue* dict, const std::string& raw);

/// |text|'s lines, without the empty one that a final newline leaves.
std::vector<std::string> SplitLines(const std::string& text);

/// Lives on one sequence, with the session that owns it.
class TextView : public SessionView {
 public:
  explicit TextView(harness::UserIO io);
  ~TextView() override;
  TextView(const TextView&) = delete;
  TextView& operator=(const TextView&) = delete;

  void OnUserMessage(const std::string& text) override;
  void OnReplyDelta(const std::string& text, bool thinking) override;
  void OnReplyEnd() override;
  void OnToolStart(const std::string& id,
                   const std::string& name,
                   const std::string& arguments) override;
  void OnToolEnd(const std::string& id, bool is_error, const std::string& output) override;
  void OnNotice(const Notice& notice) override;
  void OnResumed(const std::string& session_id,
                 const base::FilePath& cwd,
                 const base::ListValue& messages) override;
  void RequestApproval(const ApprovalRequest& request,
                       base::OnceCallback<void(ApprovalAnswer)> answer) override;
  void AskMessage(Input answer) override;
  void AskLine(const std::string& prompt, Input answer) override;

 private:
  void Print(std::string text);
  /// Ends the line that streamed text may have left open.
  void EndLine();
  /// What the call is about to do: the path, and what goes into the file.
  void ShowPreview(const ApprovalRequest& request);
  void OnApprovalLine(base::OnceCallback<void(ApprovalAnswer)> answer,
                      std::optional<std::string> line);

  const harness::UserIO io_;
  bool reply_open_ = false;  ///< text of the current reply was shown
  bool line_open_ = false;   ///< and it did not end with a newline
  /// The preview of the call being approved was shown: a command asks again without
  /// repeating it. Every call is announced by OnToolStart() first, which clears it.
  bool previewed_ = false;
  std::map<std::string, std::string> call_labels_;  ///< by call id

  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<TextView> weak_factory_{this};
};

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_TEXT_VIEW_H_
