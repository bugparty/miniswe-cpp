# Slash commands in the pi terminal: implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** a menu for `/` commands in the pi terminal, and the commands `/resume`, `/session` and `/thinking`.

**Architecture:** the menu is a part without I/O in `terminal/`. `pi::Session` runs the commands and supplies the lists; `cli::TerminalUi` joins them. The chat client asks the server which thinking levels it has.

**Tech stack:** C++ on the Chromium Foundation; no new dependency.

**Spec:** `docs/superpowers/specs/2026-12-14-pi-slash-commands-design.md`. It decides wherever this plan is silent.

## Global constraints

- `AGENTS.md`: Chromium style, no exceptions or RTTI, Doxygen comments, `SEQUENCE_CHECKER`, callbacks once and never synchronously, nothing that blocks on the event loop.
- Only a deliberate, single Enter on an open approval question approves.
- The program sends no request that it did not send before until `/thinking` is used.
- Text from files, servers and the model reaches the terminal only through `SanitizeForTerminal()`.
- At most 5 entries in the menu, 20 conversations, 3 s for the levels, 700 ms before an approval.
- Leave alone the owner's uncommitted changes (`git status` at the start). Commit only the files of the task.

## Review focus

1. A list of conversations while one is open: its lock must survive (Task 3, `Session_ListingKeepsTheLock`).
2. `/new\r` or `/resume\r` in one read, before any list has arrived: the right command, never a wrong entry (Task 4, `TerminalUiMenuFastTyping`).
3. Esc in the menu while the agent works: the run goes on (Task 4, `TerminalUiMenuEscapeDoesNotStop`).
4. An approval that appears while the menu is open: the menu's Enter does not answer it (Task 4, `TerminalUiMenuNeverApproves`).
5. Esc or Ctrl+C while `/resume` reads a file: the next run must not be taken for a stopped one (Task 3, `Session_StopWhileResuming`).

## Task 1: the menu

**Files:** create `src/miniswe/terminal/menu.{h,cc}`; modify `src/miniswe/terminal/editor.{h,cc}`, `CMakeLists.txt` (library `terminal`); test `tests/unit/terminal_unittest.cc`.

**Produces:**

```cpp
namespace miniswe::terminal {

class Menu {
 public:
  struct Entry {
    std::string value;        ///< what completes the text
    std::string label;        ///< shown and searched
    std::string description;
    std::string also;         ///< searched too, not shown
  };
  static constexpr int kRows = 5;

  void Open(std::vector<Entry> entries, std::string_view filter);  // selects the first match
  void SetFilter(std::string_view filter);                         // selects the first match
  void Close();
  bool open() const;                  // has at least one match
  const Entry* selected() const;      // null when not open
  void Move(int direction);           // -1 or 1; wraps around
  std::vector<std::string> Rows(const Style& style) const;  // not cut to the width
};

/// Lower is better; nullopt: no match. As pi's fuzzyMatch(), without its swap of digits.
std::optional<double> FuzzyScore(std::string_view query, std::string_view text);

}  // namespace miniswe::terminal

// Editor
bool cursor_at_end() const;
bool has_paste() const;       // a paste shown as a mark
```

Labels are padded to the widest match by `ColumnsOf()`, at most 32 columns. The visible window follows the selection as in pi's `SelectList`. `FuzzyScore` is a port of `matchQuery()` and `scorePositions()` in `tui/src/fuzzy.ts`; ASCII letters compare without case. A filter with spaces is several words that must all match; the scores add up.

- [ ] Write the tests `Menu_ExactNameWins` (entries of the command table, filter `h`: `h` before `thinking`; `c`: `c` before `compact`), `Menu_EqualRanksKeepTheOrder` (empty filter), `Menu_WrapsAround`, `Menu_ShowsFiveAndTheCount` (9 entries: 5 rows and `(1/9)`; after 6 times down the selected one is visible), `Menu_NoMatchIsClosed`, `Menu_WideLabelsAlign`, `Menu_SearchesAlso`, `Fuzzy_PrefersTheContiguousMatch` (`opus` in `openrouter/anthropic/claude-opus`).
- [ ] Run `cmake --build build && ctest --test-dir build -R terminal_unittests --output-on-failure`: they fail to build.
- [ ] Implement; run again: pass.
- [ ] Commit `terminal: a menu that filters as one types`.

## Task 2: reasoning effort in requests, and the levels of a server

**Files:** modify `src/miniswe/model/openai/{chat_completion_types.h,chat_completion_types.cc,chat_completion_encoder.h,chat_completion_encoder.cc,chat_completion_client.h,chat_completion_client.cc}`, `src/miniswe/pi/agent.{h,cc}`; create `src/miniswe/model/openai/reasoning_efforts.{h,cc}`; `CMakeLists.txt`; tests `tests/unit/protocol_unittest.cc`, `tests/integration/client_integration_test.cc`, `tests/integration/pi_agent_test.cc`; `docs/api.md`.

**Produces:**

```cpp
namespace miniswe::openai {

// ChatCompletionRequest
std::optional<std::string> reasoning_effort;   ///< sent as given; absent: the server's default

// reasoning_efforts.h
struct ReasoningEfforts {
  std::vector<std::string> values;  ///< as `reasoning_effort` takes them, "none" first, then rising
};
/// Where to ask: OpenRouter's entry of |model|, or llama-server's /props.
GURL ReasoningEffortsUrl(const GURL& chat_endpoint, std::string_view model);
/// nullopt: the reply does not tell.
std::optional<ReasoningEfforts> ParseReasoningEfforts(const base::DictValue& reply);

// ChatCompletionClient
using ReasoningEffortsCallback =
    base::OnceCallback<void(std::optional<ReasoningEfforts>)>;
/// Asks the server. nullopt after 3 s, an error, a redirect, or a reply that does not tell.
/// |done| runs once, asynchronously, or from the destructor.
void FetchReasoningEfforts(std::string model, ReasoningEffortsCallback done);

}  // namespace miniswe::openai

// pi::Agent
/// From the next request on, also in a run. nullopt: the server's default.
void SetReasoningEffort(std::optional<std::string> effort);
const std::optional<std::string>& reasoning_effort() const;
```

- OpenRouter is the host `openrouter.ai` or a subdomain of it. Its path is the chat path with `/chat/completions` replaced by `/model/<model>`; otherwise the path is `/props`, without query.
- The parser takes the shape from the reply: `data.id` for OpenRouter, `chat_template_caps.reasoning_effort_levels` for llama-server. The results are those of the spec's table. A known set without any level is an empty list, not `nullopt`. Values outside pi's levels are dropped.
- GET with the same `Authorization` and user agent as a chat request, at most 1 MB. It does not count in `active_requests()`.
- `Agent::model_` stays const; the effort is a member of its own, set on each request, also for summaries. `Save()` records it as `model.reasoning_effort` when set.

- [ ] Write the tests: `Encoder_ReasoningEffort` (absent by default; `"reasoning_effort":"high"`; in conflict with the same key in `extra_body`), `ReasoningEfforts_Urls`, `ReasoningEfforts_OpenRouter` (list reversed to rising order, `null`, omitted, mandatory, without `reasoning`), `ReasoningEfforts_LlamaServer` (`["low","high","xhigh"]` gives `none, low, high, xhigh`; caps without the key give `nullopt`), `Client_FetchReasoningEfforts` (200, 404, redirect, not JSON, client destroyed while asking), `Agent_ReasoningEffortCountsFromTheNextRequest` (changed while a tool runs; the summary of a compaction has it too).
- [ ] Run them: they fail to build. Implement. Run them: pass.
- [ ] Commit `openai: reasoning effort, and which ones a server has`.

## Task 3: the commands in the session

**Files:** create `src/miniswe/pi/commands.{h,cc}`; modify `src/miniswe/pi/{session.h,session.cc,session_store.h,session_store.cc}`, `src/miniswe/cli/miniswe_main.cc`, `CMakeLists.txt`; tests `tests/unit/pi_unittest.cc`, `tests/integration/pi_session_test.cc`.

**Consumes:** `ChatCompletionClient::FetchReasoningEfforts()`, `Agent::SetReasoningEffort()`.

**Produces:**

```cpp
namespace miniswe::pi {

// commands.h
struct CommandInfo {
  const char* name;         ///< without the slash
  const char* hint;         ///< of the argument, or ""
  const char* description;
  bool idle_only;
  bool live_only;           ///< /quit
  bool argument_list;       ///< the menu goes on with the arguments
};
base::span<const CommandInfo> Commands();          // in the order of the spec's table
struct CommandLine {
  std::string name;
  std::string argument;     ///< trimmed
};
/// nullopt: |line| is a message. The name need not be one of Commands().
std::optional<CommandLine> ParseCommand(std::string_view line);
const CommandInfo* FindCommand(std::string_view name);

// session_store.h
std::vector<SessionInfo> ListSessions(root, directory, size_t limit,
                                      const base::FilePath& except = base::FilePath());
const base::FilePath& SessionStore::path() const;

// SessionOptions
std::optional<std::string> thinking;               ///< a level at the start; nullopt: default

// Session
/// The latest 20 of the directory without the present one. Empty while one is being opened.
void ListOthers(base::OnceCallback<void(std::vector<SessionInfo>)> done);
/// "default" and the levels to offer. Asks the server the first time.
void ThinkingLevels(base::OnceCallback<void(std::vector<std::string>)> done);
const std::string& thinking() const;               // "default" or a level
bool resuming() const;                             // a file is being opened; busy() is true

}  // namespace miniswe::pi
```

- `ParseCommand`: the trimmed line is `/`, then one or more of `[a-z0-9_-]`, then the end or white space. `Command()`, `IsCompact()` and the comparisons with `/new` use it. Exact names stay exact: `/h x`, `/y x`, `/c x` and `/new x` remain messages, as today; so are `/session x` and, in the plain mode, unknown names.
- Files are read on one `base::SequencedTaskRunner` of the pool, so that a list and an opening follow one another. `ListOthers()` passes the present store's path as |except|, and `ListSessions()` must skip it before it opens anything. While `resuming()`, `ListOthers()` answers with an empty list.
- `/resume ID`: `FindSession()`, then refuse the present path, then `SessionStore::Open()`, all on that runner; compare the directory with the store's `cwd()` (both with links followed). Then, on the session's sequence: `TakeQueued()`, `SetHistory()`, clear `call_labels_`, `write_told_ = false`, `ShowResumed()`, queue again, `AskMessage()`. On an error: print it and `AskMessage()`.
- `Stop()` does nothing while `resuming()`. `Interrupt()` and `Cancel()` end the conversation as at the prompt; the result of the opening is then dropped.
- `/thinking LEVEL`: `off` is sent as `none`. Unknown word or level known not to exist: `No level "foo". Choose one of: default, off, low, high, xhigh.` Set: `Thinking: high.`
- `--thinking=LEVEL` and `MINISWE_THINKING` are checked against pi's seven and `default` only; a wrong one, or the option without `--harness=pi`, is a usage error.
- `/h` prints the modes as now and then a line for each command from the table, in the live form also the keys.

- [ ] Write the unit tests `Commands_Parse` (`/compact a b`, `/home/me/x.c`, `/tmp is full`, `/`, `/Compact`, `//x`) and `Store_ListLeavesOneOut`.
- [ ] Write the session tests: `Session_ResumeSwitchesAndGoesOn` (the next request holds the other conversation; each file has only its own messages; `/new` and `/resume` back work), `Session_ResumeFailures` (damaged, locked by another process, present one, other directory, unknown id, not saved: each is told, and the next message is sent and saved as before), `Session_ListingKeepsTheLock` (after `ListOthers()` a child process still cannot lock the present file; a lock of the same process would prove nothing), `Session_StopWhileResuming`, `Session_MessagesWhileResumingComeBack`, `Session_InfoNamesTheFileAndTheTotals`, `Session_ThinkingChangesTheNextRequest`, `Session_ThinkingRefusesWhatTheServerLacks`, `Session_ThinkingIsNotAskedForAtTheStart` (no GET), `Session_PlainResumeLists`.
- [ ] Run them: they fail to build. Implement. Run `ctest --test-dir build --output-on-failure`: all pass.
- [ ] Commit `pi: /resume, /session and /thinking`.

## Task 4: the menu in the terminal

**Files:** modify `src/miniswe/cli/terminal_ui.{h,cc}`, `src/miniswe/cli/miniswe_main.cc` (help); test `tests/integration/terminal_ui_test.cc`.

**Consumes:** everything above.

- The menu is a member beside the two editors. `UpdateMenu()` runs after a key of kind `kText` or `kBackspace`/`kDelete` (and the editing controls that delete) changed the message; every other key that is not one of the menu's closes it, and so do a question taking the box, sending, `SetText()` and leaving.
- Name context: the text has no white space. Argument context: `/resume ` or `/thinking ` and a filter. Entering it asks for the list; until it arrives a faint row `Looking for conversations...` or `Asking the server...` stands there, and Enter does nothing if the filter is empty. An answer that comes after the context was left is dropped. An empty list: `No other conversation here.`
- Order of keys: a question that has the box, then the menu, then what each key did before. So Tab completes while the menu is open, and takes the question only when it is not.
- A level's entry is marked `(now)` if it is in force. A conversation's entry: value is the id, label is `12-13 18:40  first line`, `also` is the id.
- `/resume` or `/thinking` sent without an argument sets the box to the name and a space and opens the menu.
- Mistyped: if `ParseCommand()` gives a name that `FindCommand()` does not know, and the text is not the one refused just before, the notice of the spec appears for 5 s and nothing is sent.
- When `session_->store()` is another one than before: forget the cached context size, which is kept by the number of messages only, and `RememberUserMessages()`.
- The status line gets ` | thinking high` after the mode; `StatusLine()` counts it when it shortens the directory.
- The menu's rows come after the box and before the status lines, in `BuildBlock()`.

- [ ] Write the tests `TerminalUiMenuFiltersAndRuns`, `TerminalUiMenuTabCompletes`, `TerminalUiMenuFastTyping` (`/new\r`, `/resume\r` and `/thinking high\r` each in one write), `TerminalUiMenuEscapeDoesNotStop`, `TerminalUiMenuNeverApproves`, `TerminalUiMenuIsNotOpenedByPasteOrHistory`, `TerminalUiMistypedCommandNeedsAnotherEnter` (also `/tmp is full`, and `/home/me/x.c` at once), `TerminalUiResume` (choose the second conversation, see its last answer, send a message, check the request and the context share), `TerminalUiThinking` (the levels of a scripted `/props`; the status line; `reasoning_effort` in the next request), `TerminalUiMenuInASmallWindow` (40 x 10: box, cursor and status stay visible).
- [ ] Run them: they fail. Implement. Run all programs: pass.
- [ ] Commit `pi: a menu for commands in the terminal`.

## Task 5: review, checks and documents

- [ ] Review the whole diff against the spec and "Review focus".
- [ ] Build and test Debug, ASan, UBSan and Release, the last from a clean clone of the commits.
- [ ] By hand in tmux with a local llama-server: the levels offered, a change of level, `/resume` there and back, `/session`.
- [ ] `docs/pi.md` (commands, `--thinking`, differences from pi), `docs/testing.md`, `STATUS.md`, `PLAN.md`. Look for private data in the diff. Commit `Document the slash commands of the pi harness`. Report; do not push.
