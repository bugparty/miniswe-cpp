# Pi Sessions Implementation Plan

**Goal:** a conversation of the pi harness can be continued after the program ended.

**Architecture:** `SessionStore` keeps one JSON-lines file per conversation. `pi::Agent` reports each entry it adds to its history and can start from a given one. `pi::Session` connects the two; the program chooses the session.

**Tech Stack:** C++ on the Foundation; no new dependency.

**Spec:** [2026-12-13-pi-sessions-design.md](../specs/2026-12-13-pi-sessions-design.md). Its tables are the requirements; this plan adds the names.

## Global Constraints

- Nothing is ever run again by the program. A reply is on disk before its calls run.
- Directories 0700, files 0600. Text from files is sanitized before it reaches the terminal.
- The `mini` harness, `--output` and the trajectory format do not change.
- No absolute paths of this machine, names or keys in any file.

## Review Focus

1. Killed while a command ran, then `--continue`: the command is not run again and its call has a result (tasks 1, 4).
2. Killed while several results were being written: those written stay, only the missing ones are added (task 1).
3. Resumed after a compaction: the request is the one that would have been sent (task 2).
4. `/new` or a failed write must not put lines of one conversation into the file of another (task 3).
5. Two programs with the same session; `a/b` and `a-b` (task 1).

### Task 1: `SessionStore`

**Files:** create `src/miniswe/pi/session_store.cc` (the header exists); `CMakeLists.txt`; test `tests/unit/pi_unittest.cc`.

- [x] Tests: round trip of user, assistant with calls, tool, partial and compaction entries (equal `base::Value`s, `first_kept` back to the same index); the stored record has `firstKeptEntryId` and no index; no file before the first `Append()`; modes; incomplete last line removed, a complete last line without newline kept; errors that name the line for: not JSON, wrong parent, newer version, a tool result without its call, a call without a result that is not at the end, unknown `firstKeptEntryId`, not a session; missing results at the end added once and written; a partial reply's calls need none; a second `Open()` from a child process fails; `a/b` and `a-b`; `FindSession()` exact, prefix, ambiguous, none; a failing write gives `error()` and no further writes.
- [x] Implement, pass, commit.

### Task 2: Agent

**Files:** `src/miniswe/pi/agent.{h,cc}`; test `tests/integration/pi_agent_test.cc`.

**Produces:**
- `using EntryCallback = base::RepeatingCallback<void(const base::DictValue& entry)>;` and `void SetEntryCallback(EntryCallback)`: run after a message or compaction record was added to the history, in order, never for the system message, and for a reply before any of its calls is prepared.
- `void SetHistory(base::ListValue history)`: only when not running. Replaces the history; element 0 is a system message whose text is replaced by the configured prompt. An empty list starts afresh. Queued messages are dropped; the totals and limits go on counting. The callback is not run.

- [x] Tests: the sequence of entries for a run with calls and a compaction equals `messages()` without the system message; a reply's entry comes before its tool starts; the request after `SetHistory()` of an earlier agent's history equals the one the earlier agent would send, with and without a compaction; after `SetHistory({})` the next request holds only the new message.
- [x] Implement, pass, commit.

### Task 3: Session and options

**Files:** `src/miniswe/pi/session.{h,cc}`, `src/miniswe/cli/miniswe_main.cc`; test `tests/integration/pi_session_test.cc`.

**Produces:** `void Session::SetStore(std::unique_ptr<SessionStore> store)` before `Run()`; `Run("")` goes straight to the `>` prompt; `SessionOptions::sessions` (`base::FilePath`, the root for `/new`; empty with `--no-session`); `const SessionStore* store() const`.

- [x] Tests: a session saved by one `Session` goes on in another; its last exchange is shown, sanitized; `/new` starts a second file and leaves the first alone, and works without a store; a failed write is told once and the conversation goes on.
- [x] Options as in the spec, with usage errors for combinations; the list; the session chosen before the context files are read; the id told at the end if there is a file. Without `HOME` nothing is saved, and the user is told.
- [x] Implement, pass, commit.

### Task 4: Documents and verification

- [x] `docs/pi.md` (sessions, what the files contain, how to delete them, differences from pi), `STATUS.md`, `PLAN.md`.
- [x] The real program in a pseudo-terminal against a scripted model, with `SIGKILL` during a command; Release, Debug, ASan, UBSan.
