// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Conversations of the pi port on disk: one append-only file of JSON lines each. The
/// layout follows core/session-manager.ts of pi's coding agent, without branches; the
/// messages are the ones of pi::Agent. Knows nothing about the agent loop.
///
/// Everything here blocks, for a moment.

#ifndef MINISWE_HARNESS_PI_SESSION_STORE_H_
#define MINISWE_HARNESS_PI_SESSION_STORE_H_

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/time/time.h"
#include "base/types/expected.h"
#include "base/values.h"

namespace miniswe::pi {

/// ISO 8601 in UTC with milliseconds (`2026-01-02T03:04:05.678Z`); for a file name, without
/// the characters that shells and other systems dislike.
std::string Timestamp(base::Time time, bool for_name = false);

/// The result given to a call that was interrupted by the end of the program.
extern const char kInterruptedCall[];

struct SessionInfo {
  base::FilePath path;
  std::string id;
  base::FilePath cwd;
  base::Time modified;
  std::string title;  ///< SessionTitle() of the first user message; not sanitized
};

/// What a session is listed as: the first line of |message|, its first user message. A skill
/// is told as its command.
std::string SessionTitle(const std::string& message);

/// The id, directory and title of the session in |path|, without |modified|; nullopt if it
/// is not a session. Reads the start of the file and closes it: see ListSessions() about
/// locks. Changes nothing.
std::optional<SessionInfo> ReadSessionInfo(const base::FilePath& path);

/// The sessions of |directory| below |root|, newest first, at most |limit|. Files that are not
/// sessions are skipped. Closes the files it reads, which drops the lock of a
/// SessionStore of this process on them. So give the file of an open one as |except|: it is
/// left out, by its path and before anything is opened, and does not count against
/// |limit|. Also when it does not exist yet. Call it from no other place while one is
/// being opened.
std::vector<SessionInfo> ListSessions(const base::FilePath& root,
                                      const base::FilePath& directory,
                                      size_t limit,
                                      const base::FilePath& except = base::FilePath());

/// The sessions of every directory below |root|, newest first, at most |limit|; |except| as
/// for ListSessions().
std::vector<SessionInfo> ListAllSessions(const base::FilePath& root,
                                         size_t limit,
                                         const base::FilePath& except = base::FilePath());

/// The file of the session whose id is |id| or, if only one does, starts with it, in any
/// directory. The error is for the user. See ListSessions() about locks.
base::expected<base::FilePath, std::string> FindSession(const base::FilePath& root,
                                                        const std::string& id);

/// One session. Holds an exclusive lock on its file while it lives.
class SessionStore {
 public:
  /// A new session of |cwd|, whose links are followed. The file is created by the first Append().
  static std::unique_ptr<SessionStore> Create(const base::FilePath& root,
                                              const base::FilePath& cwd);
  /// Opens, locks and reads a session. An incomplete last line is removed, and calls
  /// without a result get one (kInterruptedCall). The error names the file and, for a
  /// damaged one, the line; the file is then unchanged.
  static base::expected<std::unique_ptr<SessionStore>, std::string> Open(
      const base::FilePath& path);

  ~SessionStore();
  SessionStore(const SessionStore&) = delete;
  SessionStore& operator=(const SessionStore&) = delete;

  const std::string& id() const { return id_; }
  const base::FilePath& cwd() const { return cwd_; }
  /// The file; of a session that is not saved yet, where it will be.
  const base::FilePath& path() const { return path_; }
  /// Whether there is a file.
  bool saved() const { return file_.IsValid(); }

  /// What Open() read, as Agent::SetHistory() takes it: first a system message without
  /// text, then the conversation. Empty for a new session. Call once.
  base::ListValue TakeHistory();

  /// The id of the entry of each message of the history, by its index there: the system
  /// message has an empty one. Grows with every Append() that succeeds.
  const std::vector<std::string>& entry_ids() const { return entry_ids_; }

  /// The id that the next Append() gives its entry, so that a message that is shown before
  /// it is written can carry the id it will have in the file. Stays the same until then.
  const std::string& next_entry_id() const;

  /// Writes the next message or compaction record of the history; system messages are
  /// not given to it. After a failure nothing more is written.
  void Append(const base::DictValue& message);
  /// The failure of Append(), for the user; empty if there was none.
  const std::string& error() const { return error_; }

 private:
  SessionStore();

  /// Records |reason| as the error; nothing more is written.
  void Fail(const std::string& reason);
  /// An id that no entry has yet.
  std::string NewEntryId() const;

  base::FilePath path_;  ///< of a new session: where the first Append() creates it
  base::FilePath cwd_;
  std::string id_;
  base::File file_;
  /// Entry ids by index in the history; the system message has an empty one.
  std::vector<std::string> entry_ids_;
  mutable std::string next_entry_id_;  ///< made by next_entry_id(), used by Append()
  base::ListValue history_;
  std::string error_;
};

}  // namespace miniswe::pi

#endif  // MINISWE_HARNESS_PI_SESSION_STORE_H_
