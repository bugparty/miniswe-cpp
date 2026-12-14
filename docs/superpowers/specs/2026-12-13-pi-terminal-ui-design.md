# Design: an interactive terminal for the pi harness

Status: approved by the owner on 2026-12-13. Reference: pi v1.8.0, commit `867444aa64f64a5dd69efe74a620530fa5fd37ea`; `tui/src/tui-main-screen.ts`, `tui/src/terminal.ts`, `tui/src/stdin-buffer.ts`, `tui/src/components/editor.ts`, `coding-agent/src/modes/interactive/`, `docs/usage.md`, `docs/keybindings.md`.

## Intent

The user can type at any time, also while the agent works. Today the program reads a line only when it asks for one: the agent cannot be steered, a message has one line, a pasted text is cut at its first newline, and nothing shows how full the context is.

Not part of this: a full-screen mode, Markdown, completion after `/` and `@`, expanding tool output, images, themes, settings, configurable keys, selecting models, and any change to the `mini` harness. Markdown and completion are the likely next step.

## Approaches

| Approach | Trade-off |
| --- | --- |
| **As pi: the conversation scrolls in the terminal, a small block at the bottom is redrawn; own code (chosen by the owner, 2026-12-13)** | The terminal's own scrollback, selection and search keep working and the conversation stays after the program ends. About 1000 to 1500 lines, no dependency |
| Turbo Vision | Windows and menus on the whole screen; needs ncurses; the licence of Borland's part is unclear |
| FTXUI | Worth another look if lists, menus and settings are wanted. A dependency, and its strength is the layout of a whole screen |

## What the user sees

```text
[bash]
npm test
done: [bash] npm test
... 14 passed

The tests pass now. I will also                     <- still arriving

Steering: and update the changelog
Follow-up: then commit it
Alt+Up to edit the queued messages
Working 12 s (Esc to stop)
> a message of several
  lines_
/work/demo | session 3f2a91c0 | confirm
in 12k  out 3.4k  $0.012  context 12.3% of 128k  some-model
```

Everything from the unfinished line down is the **block**. What is above it belongs to the terminal and is never touched again. Queue, working line and unfinished line are there only when needed.

- The status shows `yolo` in red; the context share is yellow above 70% and red above 90%, as in pi. The cost is left out if the provider reports none.
- A message appears in the conversation, marked `> `, when the agent takes it, not when it is typed.
- The input box grows to 30% of the screen, at least 5 rows, and then scrolls, as in pi.
- With no `--task` the program starts with an empty box instead of `What do you want to do?`.

### Keys

| Key | Effect |
| --- | --- |
| Enter | send; while the agent works: steer (delivered after the running tools) |
| Alt+Enter | while the agent works: follow-up (delivered when it would stop); otherwise send |
| Alt+Up | take the queued messages back into the box |
| Esc | stop the agent, or a compaction; queued messages return to the box |
| Shift+Enter, Ctrl+J | new line |
| Up, Down | move; in the first and last row: earlier messages, up to 100. A resumed session supplies its own |
| Left, Right, Home, End, Backspace, Delete, Ctrl+A B D E F K U W | as today, by row where that applies |
| Ctrl+C | clears the box; if it is empty, stops the agent; twice within 500 ms quits |
| Ctrl+D | quits when the box is empty |
| Ctrl+Z | suspends; `fg` brings the program back |

Ctrl+C differs from pi, where it never stops the agent. Here it always did, and a user who presses it wants the command to stop.

An empty Enter does nothing (today it quits). `/quit` is new. `/h`, `/y`, `/c` and `/quit` work at any time; `/compact` and `/new` only when the agent is idle: otherwise a notice says so and the text stays in the box. Messages sent during a `/compact` are kept and go out when it ends.

A paste goes into the box and never sends. Over 10 lines or 1000 characters it is shown as `[paste #1 +123 lines]` or `[paste #1 1234 chars]`, one unit for the cursor, and sent in full. Control characters are dropped; tabs stay tabs (pi replaces them, which damages a pasted Makefile).

## Approval

pi does not ask, so this part is our own. The box is used both for messages and for answers, and **an Enter meant for a message must never approve a command**.

When a call needs approval, it is shown as today and the working line becomes `Waiting for your approval`. The box turns into the question only when all of these hold:

1. the box is empty,
2. the question has been on the screen for 700 ms,
3. no key was pressed for 700 ms.

Until then keys go on to the message, Enter sends it as steering, and the line says `Approval needed: send or clear your text, or press Tab to answer now`. Tab puts the text aside; it returns after the answer. After Tab, Enter approves only once 700 ms have passed: who typed Tab to complete a word has not seen the question. Then:

```text
Run it? Enter = yes, text = no and why, Esc = stop, /y = stop asking
? _
```

- Enter approves only with nothing typed and only if it arrived alone, not in the middle of other input.
- Text rejects the call and is given to the model, as today. A paste is text.
- Esc stops the run: the call does not run and the agent is idle again. Today Ctrl+C at this question ends the program, because the reader cannot be called back; here it stops the run too.
- `/y` and `/c` typed as a message while a question waits count as its answer.
- End of input or losing the terminal is never consent: it cancels, as today.

Questions about new limits use the box in the same way.

## Drawing

pi keeps every line of the conversation, compares, and rewrites from the first difference; on a resize it clears the screen **and the scrollback** and prints all again. That would also erase what the user had in the terminal before. This design keeps only the block in memory:

- To add finished text: go to the first row of the block, clear to the end of the screen, write the text, draw the block again. Wrapped in synchronized output (`CSI ? 2026 h/l`), so it does not flicker; terminals that do not know it ignore it.
- Finished text is written as whole lines and the **terminal** wraps it. A long line can be copied in one piece, follows a resize, and its width need not be known.
- Rows of the block are cut by us and written with automatic wrapping off, so each is exactly one row. A character whose width we judge wrong (some emoji) can shift the cursor in its row, but never the block.
- The line that is still arriving belongs to the block until its newline comes. Once it needs more than half of the screen, its upper rows are written as finished.
- The block is never higher than the screen less one row; the unfinished line gives way first, then the queue.
- At most one drawing in 30 ms, however fast the text arrives. The working line changes once a second and no timer runs when idle.

**Resize:** redrawn 100 ms after the last change. When the window gets narrower most terminals wrap the old rows, so the height of the old block is computed for the new width. Nothing is drawn across the full width, so that height seldom changes. A terminal that cuts instead of wrapping (xterm) can lose a few of the last lines from the screen; the saved session has them. The scrollback is never cleared.

## The terminal

Set at the start, and again after `fg`: no line mode, echo, flow control or CR translation (Enter and Ctrl+J must differ); Ctrl+C and Ctrl+Z arrive as keys, Ctrl+\ stays a signal; bracketed paste. For Shift+Enter the Kitty keyboard protocol is asked for, with `modifyOtherKeys` as the fallback, as in pi; where neither exists, Ctrl+J works.

A lone Esc and the start of a sequence look alike. As in pi, Esc counts after 10 ms of silence and an incomplete sequence is dropped after 50 ms.

All of it is undone on every way out: the normal end, SIGTERM, SIGHUP, Ctrl+\, Ctrl+Z, and a crash, where a handler that only uses `write` and `tcsetattr` restores the terminal and raises the signal again. After SIGKILL nothing can: `reset` helps.

Input is read when the event loop reports it, not on a thread; stdin is not made non-blocking, because the shell shares it. Commands of the model run in a process group of their own, so they cannot read the keyboard, as today. One that writes to `/dev/tty` directly can disturb the block until it is next drawn.

## When it is used

`--harness=pi`, standard input and output both a terminal, `TERM` set and not `dumb`, at least 40 columns and 10 rows at the start. Otherwise, with `--exit-immediately`, or with the new option `--plain`, the program asks line by line exactly as now. `--plain` also serves screen readers and recordings.

## Structure

| File | Role |
| --- | --- |
| `terminal/width.h` | `ColumnsOf`, moved from `cli/line_editor.h` |
| `terminal/key_decoder.{h,cc}` | bytes to keys, pastes and replies of the terminal. Knows no clock: it is told when the silence is over |
| `terminal/editor.{h,cc}` | the text, cursor, history and paste marks; gives rows for a width |
| `terminal/live_screen.{h,cc}` | finished text and block in, bytes out |
| `cli/terminal_ui.{h,cc}` | owns the terminal, the watcher and the timers; joins the above with a `pi::Session` |

The first four do no I/O and know nothing about the agent. They form a library `terminal`; `LineEditor` stays for the plain mode and `mini`. `pi` does not depend on any of it.

Changes to `pi::Agent`: `TakeQueued()` returns the queued messages and empties the queue; readers for the queue and for the token totals.

Changes to `pi::Session`, which keeps deciding what a line means:

- `Send(text, kSteer | kFollowUp)`: a message or command typed while no question is open.
- `Stop()`: ends the run and returns to the message prompt, also from an approval, whose question it withdraws. `Interrupt()` keeps its meaning for the plain mode.
- `waiting()`: nothing, a message, an approval or a limit; and a callback for "something changed", after which the UI reads what it shows.
- If messages are queued when it would ask for the next one, it sends them instead. A message sent at the very end of a run is therefore not lost. After a stop, an error or a limit they go back to the box.

`agent::UserIO` is unchanged. What the model wrote goes through `SanitizeForTerminal()` as before.

## Tests

- **Key decoder:** every sequence split at each byte; Esc alone and before other keys; both keyboard protocols; pastes containing escape sequences; broken UTF-8.
- **Editor:** moving by rows with wide characters, history, paste marks, limits of height.
- **Live screen:** against a small model of a terminal in the test (wrapping, scrolling, resize with and without rewrapping). After random steps each finished line is there once and in order, and the block is whole.
- **Session:** steering, follow-ups, taking back, `Stop()` in each state, a message at the end of a run.
- **Approval:** Enter in mid-message, within the 700 ms, inside a paste, and with other bytes never approves; the text put aside returns.
- **Whole program** in a pseudo-terminal with a scripted model: a conversation with all of it, modes of the terminal afterwards for each way out, `fg`, and that `--plain`, a pipe and `TERM=dumb` behave as now.

By hand, and recorded only for what was really tried: which terminals, tmux, SSH.

## Order of work

1. Key decoder, editor, live screen, with their tests.
2. Agent and session.
3. `TerminalUi`, options, restoring the terminal, program tests.
4. `docs/pi.md`, an ADR for the own terminal code, `STATUS.md`, `PLAN.md`.
