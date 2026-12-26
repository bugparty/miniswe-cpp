// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/session_store.h"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

#include "base/containers/span.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/posix/safe_strerror.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/uuid.h"
#include "miniswe/harness/pi/skills.h"

namespace miniswe::pi {

const char kInterruptedCall[] =
    "The program ended before this call returned. It may have run completely, partly or not "
    "at all. Check before repeating it.";

namespace {

constexpr char kFormat[] = "miniswe-pi-session";
constexpr int kVersion = 1;
constexpr char kExtension[] = ".jsonl";
constexpr size_t kInfoBytes = 1 << 20;  ///< the most that is read of a file for its title
constexpr size_t kInfoChunkBytes = 16 << 10;  ///< what is read first
/// Larger counts are not believed: EstimateContext() casts them to integers.
constexpr double kMaxTokens = 1e12;

double Now() { return base::Time::Now().InSecondsFSinceUnixEpoch(); }

/// The directory of the sessions of |cwd|, as pi names it. Two directories can share it
/// (`a/b` and `a-b`), so the cwd in the file decides.
std::string DirectoryName(const base::FilePath& cwd) {
  std::string name = cwd.value();
  if (name.starts_with('/')) name.erase(0, 1);
  for (char& c : name) {
    if (c == '/' || c == '\\' || c == ':') c = '-';
  }
  return "--" + name + "--";
}

/// |path| with its links followed, or as it is if it does not exist.
base::FilePath Resolved(const base::FilePath& path) {
  const base::FilePath real = base::MakeAbsoluteFilePath(path);
  return real.empty() ? path : real;
}

std::string ErrnoText() { return base::safe_strerror(errno); }

/// Creates |dir| and its missing parents with mode 0700; those that exist are left alone.
bool MakePrivateDirectories(const base::FilePath& dir) {
  std::vector<base::FilePath> missing;
  for (base::FilePath p = dir; !base::PathExists(p) && p != p.DirName(); p = p.DirName())
    missing.push_back(p);
  for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
    if (mkdir(it->value().c_str(), 0700) != 0 && errno != EEXIST) return false;
  }
  return true;
}

// ---- Reading ----

const base::DictValue* ExtraOf(const base::DictValue& message) {
  return message.FindDict("extra");
}

bool IsPartial(const base::DictValue& message) {
  const base::DictValue* extra = ExtraOf(message);
  return extra && extra->FindBool("partial").value_or(false);
}

/// What is wrong with |message|, which is of |role|, for the code that reads a history
/// (harness::ToChatMessage(), MessagesToSend(), PlanCompaction(), EstimateContext()); or "".
std::string MessageProblem(const base::DictValue& message, const std::string& role) {
  const base::Value* content = message.Find("content");
  if (content && !content->is_none() && !content->is_string()) return "content is not text";
  if (const base::Value* extra = message.Find("extra")) {
    if (!extra->is_dict()) return "extra is not an object";
    const base::DictValue* response = extra->GetDict().FindDict("response");
    const base::DictValue* usage = response ? response->FindDict("usage") : nullptr;
    for (const char* key : {"prompt_tokens", "completion_tokens", "total_tokens"}) {
      const std::optional<double> tokens = usage ? usage->FindDouble(key) : std::nullopt;
      if (tokens && !(std::abs(*tokens) <= kMaxTokens)) return "a token count is not valid";
    }
  }
  if (const base::Value* calls = message.Find("tool_calls"); calls && !calls->is_none()) {
    if (role != "assistant") return "tool_calls in a message that is not a reply";
    if (!calls->is_list()) return "tool_calls is not a list";
    for (const base::Value& value : calls->GetList()) {
      const base::DictValue* call = value.GetIfDict();
      const std::string* id = call ? call->FindString("id") : nullptr;
      const base::DictValue* function = call ? call->FindDict("function") : nullptr;
      if (!id || id->empty() || !function || !function->FindString("name") ||
          !function->FindString("arguments"))
        return "a tool call is not valid";
    }
  }
  if (role == "tool") {
    const std::string* id = message.FindString("tool_call_id");
    if (!id || id->empty()) return "a tool result without tool_call_id";
  }
  return "";
}

/// What reading a file gives, before anything is changed.
struct Loaded {
  std::string id;
  base::FilePath cwd;
  base::ListValue history;  ///< empty, or the system message and the conversation
  std::vector<std::string> entry_ids;
  size_t kept_bytes = 0;  ///< the file up to here is whole lines
  std::vector<std::string> unanswered;  ///< ids of calls at the end that have no result
};

/// The header of a session, or nullopt; |error| says what is wrong if it is a session of
/// another version.
std::optional<std::pair<std::string, base::FilePath>> ReadHeader(const base::DictValue& header,
                                                                 std::string* error) {
  const std::string* type = header.FindString("type");
  const std::string* format = header.FindString("format");
  const std::string* id = header.FindString("id");
  const std::string* cwd = header.FindString("cwd");
  if (!type || *type != "session" || !format || *format != kFormat || !id || id->empty() ||
      !cwd || cwd->empty()) {
    *error = "not a session file";
    return std::nullopt;
  }
  const std::optional<int> version = header.FindInt("version");
  if (version != kVersion) {
    *error = version && *version > kVersion ? "written by a newer version of miniswe"
                                            : "not a session file of a known version";
    return std::nullopt;
  }
  return std::pair(*id, base::FilePath(*cwd));
}

/// Reads all lines of |text|, which is a file. An incomplete last line is not an error:
/// it is left out of |kept_bytes|.
base::expected<Loaded, std::string> Parse(const base::FilePath& path, const std::string& text) {
  Loaded loaded;
  loaded.entry_ids.push_back("");  // the system message
  std::map<std::string, size_t> index_of;
  std::vector<std::string> pending;  // calls of the last reply that have no result yet
  int number = 0;
  const auto damaged = [&](const std::string& what) {
    return base::unexpected(path.value() + ": line " + std::to_string(number) + ": " + what);
  };
  bool have_header = false;
  for (size_t at = 0; at < text.size();) {
    ++number;
    const size_t newline = text.find('\n', at);
    const size_t end = newline == std::string::npos ? text.size() : newline;
    const std::optional<base::DictValue> entry = base::JSONReader::ReadDict(
        std::string_view(text).substr(at, end - at), base::JSON_PARSE_RFC);
    if (!entry) {
      if (newline == std::string::npos) break;  // cut off by the end of the program
      return damaged(number == 1 ? "not a session file" : "not valid JSON");
    }
    at = newline == std::string::npos ? text.size() : newline + 1;
    loaded.kept_bytes = at;

    if (!have_header) {
      std::string error;
      auto header = ReadHeader(*entry, &error);
      if (!header) return damaged(error);
      loaded.id = header->first;
      loaded.cwd = header->second;
      have_header = true;
      continue;
    }
    const std::string* type = entry->FindString("type");
    const std::string* id = entry->FindString("id");
    const base::DictValue* message = entry->FindDict("message");
    const std::string* role = message ? message->FindString("role") : nullptr;
    if (!type || (*type != "message" && *type != "compaction"))
      return damaged("an entry that is neither a message nor a compaction");
    if (!id || id->empty()) return damaged("an entry without an id");
    if (index_of.contains(*id)) return damaged("the id " + *id + " is used twice");
    const base::Value* parent = entry->Find("parentId");
    const bool first = loaded.entry_ids.size() == 1;
    if (first ? (parent && !parent->is_none())
              : (!parent || !parent->is_string() || parent->GetString() != loaded.entry_ids.back()))
      return damaged("the parent is not the entry before (branches are not supported)");
    if (!message || !role) return damaged("an entry without a message and a role");
    const bool is_record = *type == "compaction";
    if (is_record ? *role != "compaction"
                  : (*role != "user" && *role != "assistant" && *role != "tool"))
      return damaged("a " + *role + " message in an entry of type " + *type);
    if (std::string problem = MessageProblem(*message, *role); !problem.empty())
      return damaged(problem);

    // Calls and their results: in the order of the calls, nothing in between.
    if (*role == "tool") {
      if (pending.empty() || *message->FindString("tool_call_id") != pending.front())
        return damaged("a tool result without its call");
      pending.erase(pending.begin());
    } else if (!pending.empty()) {
      return damaged("the call " + pending.front() + " has no result");
    }
    const base::ListValue* calls = message->FindList("tool_calls");
    if (*role == "assistant" && calls && !IsPartial(*message)) {
      for (const base::Value& call : *calls) pending.push_back(*call.GetDict().FindString("id"));
    }

    if (loaded.history.empty())
      loaded.history.Append(base::DictValue().Set("role", "system").Set("content", ""));
    index_of[*id] = loaded.history.size();
    base::DictValue stored = message->Clone();
    if (is_record) {
      const std::string* kept = entry->FindString("firstKeptEntryId");
      const auto found = kept ? index_of.find(*kept) : index_of.end();
      if (found == index_of.end()) return damaged("the first kept entry is not known");
      stored.EnsureDict("extra")->Set("first_kept", static_cast<int>(found->second));
    }
    loaded.history.Append(std::move(stored));
    loaded.entry_ids.push_back(*id);
  }
  if (!have_header) {
    number = 1;
    return damaged("not a session file");
  }
  loaded.unanswered = std::move(pending);
  return loaded;
}

}  // namespace

std::string Timestamp(base::Time time, bool for_name) {
  base::Time::Exploded t;
  time.UTCExplode(&t);
  std::string text = base::StringPrintf("%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", t.year, t.month,
                                        t.day_of_month, t.hour, t.minute, t.second,
                                        t.millisecond);
  if (for_name) {
    std::ranges::replace(text, ':', '-');
    std::ranges::replace(text, '.', '-');
  }
  return text;
}

namespace {

/// What ReadSessionInfo() finds in |text|, the start of the file: nullopt if there is no
/// header. |titled| tells whether the title was found.
std::optional<SessionInfo> ParseSessionInfo(const base::FilePath& path,
                                            const std::string& text,
                                            bool* titled) {
  SessionInfo info;
  bool have_header = false;
  *titled = false;
  for (size_t at = 0; at < text.size();) {
    const size_t newline = text.find('\n', at);
    if (newline == std::string::npos) break;
    const std::optional<base::DictValue> entry = base::JSONReader::ReadDict(
        std::string_view(text).substr(at, newline - at), base::JSON_PARSE_RFC);
    at = newline + 1;
    if (!entry) break;  // if it is a session, Open() tells what is wrong
    if (!have_header) {
      std::string ignored;
      const auto header = ReadHeader(*entry, &ignored);
      if (!header) return std::nullopt;
      info.path = path;
      info.id = header->first;
      info.cwd = header->second;
      have_header = true;
      continue;
    }
    const base::DictValue* message = entry->FindDict("message");
    const std::string* role = message ? message->FindString("role") : nullptr;
    const std::string* content = message ? message->FindString("content") : nullptr;
    if (role && *role == "user" && content) {
      info.title = SessionTitle(*content);
      *titled = true;
      break;
    }
  }
  if (!have_header) return std::nullopt;
  return info;
}

}  // namespace

std::string SessionTitle(const std::string& message) {
  const std::string text = CollapseSkillBlock(message);
  return text.substr(0, text.find('\n'));
}

std::optional<SessionInfo> ReadSessionInfo(const base::FilePath& path) {
  // The start is enough, and the first chunk usually is; more is read only to look further
  // for the title.
  for (size_t limit = kInfoChunkBytes;; limit = kInfoBytes) {
    std::string text;
    base::ReadFileToStringWithMaxSize(path, &text, limit);
    bool titled = false;
    std::optional<SessionInfo> info = ParseSessionInfo(path, text, &titled);
    if (titled || text.size() < limit || limit >= kInfoBytes) return info;
  }
}

std::vector<SessionInfo> ListSessions(const base::FilePath& root,
                                      const base::FilePath& directory,
                                      size_t limit,
                                      const base::FilePath& except) {
  const base::FilePath cwd = Resolved(directory);
  const base::FilePath real_except = except.empty() ? except : Resolved(except);
  std::vector<std::pair<base::Time, base::FilePath>> files;
  base::FileEnumerator enumerator(root.Append(DirectoryName(cwd)), false,
                                  base::FileEnumerator::FILES,
                                  std::string("*") + kExtension);
  for (base::FilePath path = enumerator.Next(); !path.empty(); path = enumerator.Next())
    files.emplace_back(enumerator.GetInfo().GetLastModifiedTime(), path);
  std::ranges::sort(files, std::greater());
  std::vector<SessionInfo> sessions;
  for (const auto& [modified, path] : files) {
    if (sessions.size() >= limit) break;
    // Before anything is opened: closing the file would let go of its lock.
    if (!except.empty() && (path == except || Resolved(path) == real_except)) continue;
    std::optional<SessionInfo> info = ReadSessionInfo(path);
    if (!info || info->cwd != cwd) continue;
    info->modified = modified;
    sessions.push_back(std::move(*info));
  }
  return sessions;
}

std::vector<SessionInfo> ListAllSessions(const base::FilePath& root,
                                         size_t limit,
                                         const base::FilePath& except) {
  const base::FilePath real_except = except.empty() ? except : Resolved(except);
  std::vector<std::pair<base::Time, base::FilePath>> files;
  // No pattern: it would also be applied to the directories, which are then not entered.
  base::FileEnumerator enumerator(root, true, base::FileEnumerator::FILES);
  for (base::FilePath path = enumerator.Next(); !path.empty(); path = enumerator.Next()) {
    if (path.MatchesExtension(kExtension))
      files.emplace_back(enumerator.GetInfo().GetLastModifiedTime(), path);
  }
  std::ranges::sort(files, std::greater());
  std::vector<SessionInfo> sessions;
  for (const auto& [modified, path] : files) {
    if (sessions.size() >= limit) break;
    if (!except.empty() && (path == except || Resolved(path) == real_except)) continue;
    std::optional<SessionInfo> info = ReadSessionInfo(path);
    if (!info) continue;
    info->modified = modified;
    sessions.push_back(std::move(*info));
  }
  return sessions;
}

base::expected<base::FilePath, std::string> FindSession(const base::FilePath& root,
                                                        const std::string& id) {
  if (id.empty()) return base::unexpected("the session id is empty");
  std::vector<base::FilePath> starting;
  // No pattern: it would also be applied to the directories, which are then not entered.
  base::FileEnumerator enumerator(root, true, base::FileEnumerator::FILES);
  for (base::FilePath path = enumerator.Next(); !path.empty(); path = enumerator.Next()) {
    if (!path.MatchesExtension(kExtension)) continue;
    // <time>_<id>.jsonl
    const std::string stem = path.BaseName().RemoveExtension().value();
    const size_t underscore = stem.rfind('_');
    if (underscore == std::string::npos) continue;
    const std::string found = stem.substr(underscore + 1);
    if (found == id) return path;
    if (found.starts_with(id)) starting.push_back(path);
  }
  if (starting.size() == 1) return starting[0];
  if (starting.empty()) return base::unexpected("no session has the id '" + id + "'");
  return base::unexpected("more than one session has an id that starts with '" + id + "'");
}

SessionStore::SessionStore() = default;
SessionStore::~SessionStore() = default;

std::unique_ptr<SessionStore> SessionStore::Create(const base::FilePath& root,
                                                   const base::FilePath& cwd) {
  std::unique_ptr<SessionStore> store(new SessionStore());
  store->id_ = base::Uuid::GenerateRandomV4().AsLowercaseString();
  store->cwd_ = Resolved(cwd);
  store->path_ = root.Append(DirectoryName(store->cwd_))
                     .Append(Timestamp(base::Time::Now(), true) + "_" + store->id_ + kExtension);
  store->entry_ids_.push_back("");
  return store;
}

base::expected<std::unique_ptr<SessionStore>, std::string> SessionStore::Open(
    const base::FilePath& path) {
  // Everything through this one descriptor: closing another one of the file would let go
  // of the lock.
  base::File file(path, base::File::FLAG_OPEN | base::File::FLAG_READ | base::File::FLAG_APPEND);
  if (!file.IsValid()) {
    return base::unexpected(path.value() + ": cannot open: " +
                            base::File::ErrorToString(file.error_details()));
  }
  if (file.Lock(base::File::LockMode::kExclusive) != base::File::FILE_OK) {
    return base::unexpected(path.value() +
                            ": cannot be locked; another program may be using this session");
  }
  const int64_t length = file.GetLength();
  std::string text(std::max<int64_t>(length, 0), '\0');
  if (length < 0 || !file.ReadAndCheck(0, base::as_writable_byte_span(text)))
    return base::unexpected(path.value() + ": cannot read");
  base::expected<Loaded, std::string> loaded = Parse(path, text);
  if (!loaded.has_value()) return base::unexpected(std::move(loaded.error()));

  // Valid as a whole: now repair the end.
  if (loaded->kept_bytes < text.size()) {
    if (!file.SetLength(static_cast<int64_t>(loaded->kept_bytes)))
      return base::unexpected(path.value() + ": cannot remove the incomplete last line");
  } else if (!text.empty() && text.back() != '\n' &&
             !file.WriteAtCurrentPosAndCheck(base::as_byte_span(std::string_view("\n")))) {
    return base::unexpected(path.value() + ": cannot write: " + ErrnoText());
  }
  std::unique_ptr<SessionStore> store(new SessionStore());
  store->path_ = path;
  store->cwd_ = std::move(loaded->cwd);
  store->id_ = std::move(loaded->id);
  store->file_ = std::move(file);
  store->entry_ids_ = std::move(loaded->entry_ids);
  store->history_ = std::move(loaded->history);
  for (const std::string& call : loaded->unanswered) {
    base::DictValue result = base::DictValue()
                                 .Set("role", "tool")
                                 .Set("tool_call_id", call)
                                 .Set("content", kInterruptedCall)
                                 .Set("extra", base::DictValue()
                                                   .Set("is_error", true)
                                                   .Set("timestamp", Now()));
    store->Append(result);
    if (!store->error_.empty()) return base::unexpected(store->error_);
    store->history_.Append(std::move(result));
  }
  return store;
}

base::ListValue SessionStore::TakeHistory() {
  return std::move(history_);
}

void SessionStore::Fail(const std::string& reason) {
  error_ = "Could not write " + path_.value() + " (" + reason +
           "): the conversation is not saved any further.";
}

std::string SessionStore::NewEntryId() const {
  while (true) {
    std::string id = base::Uuid::GenerateRandomV4().AsLowercaseString().substr(0, 8);
    if (!std::ranges::contains(entry_ids_, id)) return id;
  }
}

const std::string& SessionStore::next_entry_id() const {
  if (next_entry_id_.empty()) next_entry_id_ = NewEntryId();
  return next_entry_id_;
}

void SessionStore::Append(const base::DictValue& message) {
  if (!error_.empty()) return;
  const std::string* role = message.FindString("role");
  const bool is_record = role && *role == "compaction";
  const std::string id = next_entry_id();
  next_entry_id_.clear();
  base::DictValue stored = message.Clone();
  base::DictValue entry;
  entry.Set("type", is_record ? "compaction" : "message");
  entry.Set("id", id);
  entry.Set("parentId", entry_ids_.size() > 1 ? base::Value(entry_ids_.back()) : base::Value());
  entry.Set("timestamp", Timestamp(base::Time::Now(), false));
  if (is_record) {
    // The index counts the system message. The record's own index means "nothing is
    // kept", which comes after a reply that failed.
    base::DictValue* extra = stored.FindDict("extra");
    const std::optional<int> kept = extra ? extra->FindInt("first_kept") : std::nullopt;
    if (!kept || *kept < 1 || static_cast<size_t>(*kept) > entry_ids_.size())
      return Fail("a compaction record without a valid first_kept");
    entry.Set("firstKeptEntryId",
              static_cast<size_t>(*kept) == entry_ids_.size() ? id : entry_ids_[*kept]);
    extra->Remove("first_kept");
  }
  entry.Set("message", std::move(stored));
  std::optional<std::string> line = base::WriteJson(entry);
  if (!line) return Fail("the message cannot be written as JSON");
  *line += '\n';

  if (!file_.IsValid()) {
    // Header and first entry in one write.
    if (!MakePrivateDirectories(path_.DirName())) return Fail(ErrnoText());
    base::File file(path_, base::File::FLAG_CREATE | base::File::FLAG_APPEND);  // mode 0600
    if (!file.IsValid()) return Fail(base::File::ErrorToString(file.error_details()));
    if (file.Lock(base::File::LockMode::kExclusive) != base::File::FILE_OK)
      return Fail("the file cannot be locked");
    file_ = std::move(file);
    *line = *base::WriteJson(base::DictValue()
                                 .Set("type", "session")
                                 .Set("format", kFormat)
                                 .Set("version", kVersion)
                                 .Set("id", id_)
                                 .Set("timestamp", Timestamp(base::Time::Now(), false))
                                 .Set("cwd", cwd_.value())) +
            "\n" + *line;
  }
  if (!file_.WriteAtCurrentPosAndCheck(base::as_byte_span(*line))) return Fail(ErrnoText());
  entry_ids_.push_back(id);
}

}  // namespace miniswe::pi
