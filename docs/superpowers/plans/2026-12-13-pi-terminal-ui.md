# Interactive terminal for the pi harness: implementation plan

**Goal:** the user can type at any time while the pi agent works, in a small block at the bottom of the terminal.

**Architecture:** four parts without I/O (`terminal/`), a few additions to `pi::Agent` and `pi::Session`, and `cli/terminal_ui`, which owns the terminal and joins them.

**Spec:** `docs/superpowers/specs/2026-12-13-pi-terminal-ui-design.md`. It decides wherever this plan is silent.

## Global constraints

- `AGENTS.md`: Chromium style, no exceptions or RTTI, Doxygen comments, no new dependency, `SEQUENCE_CHECKER` for asynchronous objects, callbacks once and never synchronously.
- The plain mode, the `mini` harness, pipes and `TERM=dumb` behave exactly as before.
- Nothing but a deliberate, single Enter on an open approval question may approve.
- Times: approval 700 ms, Ctrl+C twice 500 ms, drawing 30 ms, resize 100 ms, Esc 10 ms, sequence 50 ms.
- Text of the model reaches the terminal only through `SanitizeForTerminal()`.

## Review focus

1. Enter while a question appears: must steer, not approve.
2. A message sent as the run ends: must be sent or returned, never lost.
3. Leaving by a signal, a crash or Ctrl+Z: the shell must get its terminal back.
4. A window that shrinks while text arrives: no line of the conversation erased or doubled (terminal that rewraps).
5. Wide characters and emoji in the box and in the arriving line: the block stays whole.

## Task 1: the parts without I/O

Files: `src/miniswe/terminal/{width.h,key_decoder.h,key_decoder.cc,editor.h,editor.cc,live_screen.h,live_screen.cc}`, library `terminal` in `CMakeLists.txt`, `tests/unit/terminal_unittest.cc` as program `terminal_unittests`. `ColumnsOf` moves from `cli/line_editor.h` to `width.h`.

```cpp
namespace miniswe::terminal {

int ColumnsOf(char32_t c);                                  // -1: not printable
/// Columns of |text|; color sequences (CSI ... m) take none, a tab takes 4.
int ColumnsOf(std::string_view text);
/// The start of |text| that fits in |columns|, with the color sequences kept.
std::string CutToColumns(std::string_view text, int columns);

struct Key {
  enum class Code {
    kText,      ///< |text| is one character
    kPaste,     ///< |text| is all of it, "\n" for every line end, no other control but tab
    kControl,   ///< |text| is the lower-case letter; Ctrl+J is one of them
    kEnter, kTab, kEscape, kBackspace, kDelete,
    kUp, kDown, kLeft, kRight, kHome, kEnd,
    kKittyReply,        ///< the terminal speaks the Kitty keyboard protocol
    kDeviceAttributes,  ///< answer to CSI c
  };
  Code code = Code::kText;
  std::string text;
  bool shift = false;
  bool alt = false;
  bool alone = false;  ///< nothing else came in the same Feed() and nothing was pending
};

class KeyDecoder {
 public:
  enum class Pending { kNone, kEscape, kSequence };
  std::vector<Key> Feed(std::string_view bytes);
  /// What waits for more bytes. The caller runs Flush() after 10 ms or 50 ms of silence.
  Pending pending() const;
  /// kEscape becomes the Esc key; an incomplete sequence or character is dropped.
  std::vector<Key> Flush();
};

class Editor {
 public:
  struct Rows {
    std::vector<std::string> rows;  ///< at least one
    int cursor_row = 0;
    int cursor_column = 0;
  };
  void SetColumns(int columns);       ///< of a row; the cursor may stand after the last
  /// Returns whether |key| was one for editing. Enter without Shift, Alt+Up and the keys
  /// of the program (Esc, Tab, Ctrl+C, Ctrl+D in an empty box, Ctrl+Z) are not.
  bool Handle(const Key& key);
  std::string text() const;           ///< with the pastes in full
  bool empty() const;
  void SetText(std::string_view text);  ///< cursor at the end
  void Clear();
  void AddHistory(std::string text);  ///< not twice in a row; the last 100
  Rows Layout(int max_rows) const;    ///< scrolled so that the cursor is visible
};

class LiveScreen {
 public:
  struct Block {
    std::vector<std::string> rows;  ///< may hold colors; cut to the width here
    int cursor_row = 0;             ///< in |rows|
    int cursor_column = 0;
  };
  LiveScreen(int columns, int rows);
  /// Text of the conversation. Shown by the next Draw().
  void Append(std::string_view text);
  /// The bytes that write the finished lines and draw the unfinished one and |block|.
  /// Empty if nothing changed.
  std::string Draw(const Block& block);
  void Resize(int columns, int rows);
  /// Removes the block and ends the unfinished line; the next Draw() starts afresh.
  std::string Leave();
};

}  // namespace miniswe::terminal
```

- Keys: legacy sequences, `CSI ... u` (Kitty, flag 1; ignore releases, mask the lock keys) and `CSI 27;m;c~` (modifyOtherKeys). CR is Enter, LF is Ctrl+J, 0x08 and 0x7F are Backspace, Esc before a key is Alt (also before a sequence). Unknown sequences and OSC, DCS and APC strings are dropped. A paste ends only at `CSI 201~`.
- Editor: a paste over 10 lines or 1000 characters is one unit shown as in the spec. Numbers count up until the box is cleared. Up in the first row and Down in the last go through the history; leaving it at the end gives the unsent text back.
- Draw: up from the cursor to the first row of the old block, `\r`, `CSI J`, wrapping on, finished lines with `\r\n`, wrapping off, rows, cursor, wrapping on; all inside `CSI ? 2026 h/l`. A row ends with a color reset. Too high: rows are dropped from the top. An unfinished line higher than half the screen gives up its upper rows as finished.
- Resize: the rows above the cursor count as `ceil(width / new columns)`.

Tests, first, as listed in the spec. The model of a terminal lives in the test: cursor moves, `J`, SGR, `?7`, `?2026`, wrapping with a pending column, scrolling into a scrollback, resize with rewrapping. The random test uses a fixed seed and at least 2000 steps of append, draw and resize.

## Task 2: agent and session

Files: `src/miniswe/pi/agent.{h,cc}`, `src/miniswe/pi/session.{h,cc}`, tests beside the existing ones of both.

```cpp
// Agent
const std::deque<std::string>& steering() const;
const std::deque<std::string>& follow_up() const;
std::vector<std::string> TakeQueued();   // steering first; empties both
int64_t prompt_tokens() const;
int64_t completion_tokens() const;
int64_t ContextTokens();                 // EstimateContext() of the history

// SessionOptions
/// The user can type while the agent works: messages are shown when the agent takes
/// them, and queued ones are sent instead of asking for the next.
bool live_input = false;

// Session
enum class Delivery { kSteer, kFollowUp };
enum class Waiting { kNothing, kMessage, kApproval, kLimit };
/// Text typed while no message is asked for. False if it can only be used when the agent
/// is idle (/compact, /new); the user was told.
bool Send(std::string text, Delivery delivery);
std::vector<std::string> TakeQueued();
/// Stops the run or the compaction and returns to the message prompt, also from an
/// approval or a question about limits, which is withdrawn. Nothing at the prompt.
void Stop();
Waiting waiting() const;                 // already set when io.ask runs
bool compacting() const;                 // automatic ones too
bool busy() const;                       // neither finished nor waiting for a message
void SetChangeCallback(base::RepeatingClosure changed);  // after events, questions, modes, queue
```

- `Send`: `/h`, `/y`, `/c` at once; anything else is queued. During a `/compact` both kinds are steering.
- With `live_input`, where it would ask for a message and something is queued after a normal end or a `/compact`, it calls `Agent::Continue()` instead. After a stop, an error or a limit it asks, and the UI takes the queue back.
- With `live_input` a user message is printed at its `kMessageStart`: an empty line, `> ` before the first line, two spaces before the others. `/h` then describes the live keys instead of the empty line that quits.
- Without `live_input` nothing changes.

Tests: steering and follow-up in order; `TakeQueued()`; `Send` just before `done` runs; `Stop()` while requesting, in a tool, at an approval (the call does not run, the next message works), at the limits, in a compaction and at the prompt; `/compact` and `/new` refused when busy; a late answer to a withdrawn question does nothing.

## Task 3: the terminal UI

Files: `src/miniswe/cli/terminal_ui.{h,cc}`, `src/miniswe/cli/miniswe_main.cc`, `tests/integration/terminal_ui_test.cc` as program `terminal_ui_tests`.

```cpp
class TerminalUi {
 public:
  struct Info {
    std::string directory;  ///< as shown, safe for a terminal
    std::string model;
  };
  /// The descriptors must be the same terminal and outlive this.
  TerminalUi(int in, int out, terminal::Style style, Info info);
  ~TerminalUi();                       // Leave()
  agent::UserIO io();
  /// Takes the terminal. |session| was made with io() and must outlive Leave().
  bool Enter(pi::Session* session);
  void Leave();
  void OnSignal(int number);           // from the signal pipe, on the event loop
  static bool IsUsable(int in, int out);  // terminals, TERM, 40 x 10
};
```

- Two editors: the message, and the answer to a question. The message is never touched by a question.
- Quitting (`/quit`, Ctrl+D, Ctrl+C twice): an open question gets nullopt, otherwise `Session::Cancel()`. End of input: `Cancel()`.
- Esc and Ctrl+C in an empty box: `Session::Stop()`, then the queue into the box as pi does (queued messages, then the text, joined by blank lines).
- Ctrl+Z: leave the terminal, default action, `kill(0, SIGTSTP)`. Return on SIGCONT, or after 200 ms if the process was not stopped. SIGCONT without that takes the terminal again as well.
- Crash: handlers for SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP and SIGABRT on their own stack.
- On leaving, the answers of the terminal still on their way are read for at most 50 ms and dropped.
- `miniswe`: option `--plain`; the UI is used as the spec says, with `live_input`. `What do you want to do?` is then not asked. SIGWINCH, SIGCONT and SIGTSTP go into the signal pipe only with the UI. The help text covers both modes.

Tests run the real program in a pseudo-terminal against the scripted server: everything in the spec's list, and each line of "Review focus".

## Task 4: review and documents

Review by the author of this plan; all variants (Release, Debug, ASan, UBSan); `docs/pi.md`, `docs/adr/0005`, `STATUS.md`, `PLAN.md`, usage in `README.md` if it describes the prompts.
