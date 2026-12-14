# Design: slash commands in the pi terminal

Status: approved by the owner on 2026-12-14. Reference: pi v1.8.0, commit `867444aa64f64a5dd69efe74a620530fa5fd37ea`; `coding-agent/src/core/slash-commands.ts`, `coding-agent/src/modes/interactive/interactive-mode.ts`, `tui/src/autocomplete.ts`, `tui/src/fuzzy.ts`, `tui/src/components/{editor,select-list}.ts`.

## Intent

Typing `/` shows which commands exist, and three are new:

- `/resume`: go on with another saved conversation without restarting the program.
- `/session`: where the conversation is saved and how large it is.
- `/thinking`: how much the model thinks before it answers.

Today there are six commands, known only from `/h`, and a mistyped one is sent to the model as a message.

Not part of this: `/model`, `/copy`, `/hotkeys`, prompt templates, skills, project resources, completion of `@` files, the commands that need a session tree, login or MCP, and the `mini` harness.

## Approaches

| Question | Chosen (owner, 2026-12-14) | Other |
| --- | --- | --- |
| Which thinking levels to offer | **Ask the server.** pi offers only what the model supports, from its own catalogue of models; we have none, but the servers know | Offer all seven. Less code, but a wrong one fails every request: the owner's local model rejects `minimal`, `medium` and `max` with a 400 |
| How to choose a level or conversation | **The same menu completes the argument.** One component, and typing filters | A separate selector in place of the box, as in pi. Two more screens with keys of their own |

## The menu

```text
> /re_
  -> resume    Continue another saved conversation
/work/demo | session 3f2a91c0 | confirm | thinking high
in 12k  out 3.4k  $0.012  context 12.3% of 128k  some-model
```

It stands directly under the box and has at most 5 entries; if there are more, a row like `(2/10)` follows. The selected entry has the arrow, descriptions are faint.

- It opens and is updated when a character is typed or deleted, the cursor is at the end, and the text is one line that starts with `/`. A paste, moving the cursor and the history do not open it, and they close it. No match: no menu.
- The filter is pi's: the letters must occur in this order; whole words, word starts and neighbouring letters rank first. Equal ranks keep the order of the table.
- While it is open: Up and Down select and wrap around, Tab completes, Esc closes only the menu and does not stop the agent. The next typed character opens it again.
- Enter runs the selected command. For `resume` and `thinking` it completes the name instead, and the menu goes on with the arguments, where Enter runs the command with the selected one.
- Not while the box is the answer to a question. The menu cannot cause an approval: with text in the box the question does not take the box, and after the command the 700 ms of silence count anew.

### Commands

| Command | Effect | When |
| --- | --- | --- |
| `resume [id]` | continue another saved conversation | idle |
| `session` | show the session's file and size | any time |
| `thinking [level]` | how much the model thinks | any time |
| `new` | start another conversation | idle |
| `compact [focus]` | summarize the older messages | idle |
| `y` | run tool calls without asking | any time |
| `c` | ask before tool calls | any time |
| `h` | help | any time |
| `quit` | quit | any time |

One table holds the names, hints and descriptions; the menu and `/h` read it. A command that needs an idle agent is refused while it works, with the text left in the box, as now.

### Mistyped commands

In the live terminal, a text whose first word is `/` and then only lower-case letters, digits, `-` or `_`, and is none of the commands, is not sent. The notice says `No command /compcat. Enter again sends it as a message.`, and Enter with the same text sends it. So `/tmp is full, clean it up` takes one more Enter, and `/home/me/x.c` goes out as before. pi sends all of them. The plain mode sends them as before.

This applies only when the menu is not open. `/compct` still matches `compact`, so the menu shows it and Enter runs it, as in pi.

## /thinking

Levels, as in pi: `off`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`; also `default`, which sends nothing and leaves it to the server. That is the state at the start, so nothing changes for who does not use it.

- It counts from the next request on, also in a run that is under way, and for summaries. The status line shows it unless it is `default`.
- `--thinking=LEVEL` (or `MINISWE_THINKING`) sets it at the start, also without the live terminal. Only for `--harness=pi`.
- It is not saved with the conversation: like the model and the approval mode it comes from the options. `/new` and `/resume` keep it.
- `/thinking` alone shows the level and the choices in the plain mode; in the live terminal it opens the menu.

**On the wire** it is `reasoning_effort`, with `none` for `off`. Both servers in use take it: OpenRouter documents it as a short form of `reasoning.effort`, and llama-server was tried on 2026-12-14 with Qwen4-35B-A3B: `none`, `low`, `high` and `xhigh` work. Providers with fields of their own (DeepSeek, Z.ai, Together and others, which pi knows one by one) are not covered.

**Which levels exist** is asked once, when it is first needed and not at the start:

| Server | Request | Offered |
| --- | --- | --- |
| host `openrouter.ai` | `GET /api/v1/model/<model>` | `data.reasoning.supported_efforts`; `off` unless `mandatory`. `null`: all. No `reasoning`: only `default`. `reasoning` without `supported_efforts`: `default` and, unless mandatory, `off` |
| any other | `GET /props` at the root of the server | `chat_template_caps.reasoning_effort_levels` (llama-server) and `off` |
| no answer within 3 s, an error, or a reply without these fields | | all |

The request follows the rules of the chat request for the key and for redirects. A level that is known not to be supported is refused with the list of those that are. As long as the answer is not there, the menu says `Asking the server...`, and a level typed in full is accepted; if it is wrong, the server's error says so.

## /resume

The menu lists the latest 20 conversations of the working directory, without the present one, as date, time and first line: the choice of `--resume`. Letters filter by that text or by the id. `/resume 3f2a` takes the start of an id too.

Choosing one opens its file, replaces the history, and shows the last question and answer as `--resume` does. The conversation left behind stays saved. Steps, cost and time go on counting, as with `/new`. The box's history gets the messages of the conversation.

If the file is damaged, in use by another program, the present one, or of another directory, the user is told why and the present conversation goes on unchanged. Another directory is refused because the tools and the context files are those of this one; the message names `--session=ID`.

With `--no-session` the command says that conversations are not saved. Messages typed while the file is read return to the box. In the plain mode `/resume` prints the list with ids, and `/resume ID` continues one.

**The lock.** A conversation is protected by a POSIX lock on its file, and such a lock is lost when the program closes *any* descriptor of that file. Listing the conversations opens and closes each one. So the list must never read the file that is open, and a list and an opening must not overlap.

## /session

```text
Session 3f2a91c0-...
File: /home/me/.config/miniswe/sessions/.../2026-12-14T...jsonl
Messages: 42 (6 of yours, 18 replies, 18 tool results)
Context: 12.3% of 128k
Since the program started: 25 requests, in 412k, out 9.1k, $0.031
Model: some-model, thinking high
```

Without a file the second line says `not saved yet` or `not saved`. The cost is left out if the provider reports none. A resumed conversation's earlier tokens are not stored, so the totals name what they cover.

## Structure

| File | Change |
| --- | --- |
| `terminal/menu.{h,cc}` | new: entries, filter, selection, rows. No I/O, knows no command |
| `terminal/editor.{h,cc}` | tells whether the cursor is at the end |
| `pi/commands.{h,cc}` | new: the table, and the split of a line into command and argument |
| `pi/agent.{h,cc}` | `SetReasoningEffort()` |
| `pi/session.{h,cc}` | the three commands; lists of conversations and levels for the menu |
| `pi/session_store.{h,cc}` | `ListSessions()` leaves one file out; `path()` |
| `model/openai/` | `reasoning_effort` in the request; `FetchReasoningEfforts()` of the client |
| `cli/terminal_ui.{h,cc}` | opens, feeds and draws the menu; mistyped commands |
| `cli/miniswe_main.cc` | `--thinking`, help |

`terminal` still knows nothing about the agent, and `pi` nothing about the terminal. Files are read on a thread of the pool, never on the event loop.

## Tests

- **Menu:** ranking (`h` before `thinking`), order of equals, wrapping, the 5 rows, wide characters.
- **Requests:** `reasoning_effort` is there or absent, `none` for `off`; the levels from each kind of reply in the table, from an error, a redirect and silence.
- **Session:** each way `/resume` can fail leaves the conversation usable and still saved; the lock is still held after a list; messages typed meanwhile return; `/thinking` in the middle of a run counts for the next request.
- **Whole program:** the menu's keys; Esc in the menu while the agent works does not stop it; an approval that comes while the menu is open is not answered by its Enter; mistyped commands; resume and go on.
- All earlier tests. `--plain` without a new command behaves as before.

By hand with the local model: the levels offered, switching levels and `/resume`.
