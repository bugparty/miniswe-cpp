# The pi harness

`miniswe --harness=pi` runs a C++ port of the agent harness of [pi](https://github.com/earendil-works/pi) 1.8.0 (commit `867444aa64f64a5dd69efe74a620530fa5fd37ea`). The default, `--harness=mini`, is the mini-SWE-agent port described in [agent.md](agent.md).

```text
$ miniswe --harness=pi --base-url=... --model=...
> fix sum.sh
[read]
sum.sh
[bash]
bash sum.sh 2 3

Steering: and add a test
Alt+Up to edit the queued messages
Waiting for your approval
Run it? Enter = yes, text = no and why, Esc = stop, /y = stop asking
? 
/work/demo | session 3f2a91c0 | confirm
in 12k  out 3.4k  $0.012  context 12.3% of 128k  some-model
```

## In the terminal

The conversation scrolls as ordinary output and stays after the program ends. The lines at the bottom are redrawn, and you can type there at any time, also while the agent works.

| Key | Effect |
| --- | --- |
| Enter | sends; while the agent works, the message steers it: it is delivered after the running tools |
| Alt+Enter | while the agent works: a follow-up, delivered when it would stop |
| Alt+Up | takes the queued messages back into the box |
| Esc | stops the agent or a compaction; queued messages return to the box |
| Shift+Enter, Ctrl+J | a new line. Shift+Enter needs a terminal that reports it |
| Up, Down | move; in the first and last row, earlier messages |
| Ctrl+C | clears the box; if it is empty, stops the agent; twice within half a second quits |
| Ctrl+D, `/quit` | quits (Ctrl+D only with an empty box) |
| Ctrl+Z | suspends; `fg` brings it back |

A pasted text never sends itself; a long one is shown as `[paste #1 +123 lines]` and sent in full.

Control characters in the output of commands are shown as `\u001b` and the like, so that they cannot change the terminal. Colors and the CR of Windows line ends are left out. A command that waits for your approval is shown with everything in it, and the model gets the colors and CRs too.

### Commands

Typing `/` lists the commands in a menu that filters as you type. Up and Down select, Tab completes, Enter runs the selected command, Esc closes the menu without stopping the agent.

```text
> /thinking
  → default  (now)
    off
    low
    high
    xhigh
/work/demo | session 3f2a91c0 | confirm
```

| Command | Effect | When |
| --- | --- | --- |
| `/resume [id]` | continues another [saved conversation](#saved-conversations) of this directory | agent idle |
| `/session` | shows the file of the conversation, its size, tokens and cost | any time |
| `/thinking [level]` | sets [how much the model thinks](#thinking) | any time |
| `/new` | starts another conversation | agent idle |
| `/compact [focus]` | [summarizes the older messages](#context-compaction) | agent idle |
| `/y`, `/c` | run tool calls without asking; ask again | any time |
| `/h` | help | any time |
| `/quit` | quits | any time |
| `/skill:name [text]` | sends that skill's instructions, then `text` | any time |

After `/resume` and `/thinking` the menu goes on with the conversations or levels to choose from. Loaded skills appear as `skill:name`. The letters you type need not be neighbours: `/cpt` finds `compact`, and Enter runs what the menu has selected. If nothing matches, or the menu is closed, a text that starts with an unknown `/name` is not sent at once; Enter again sends it as a message. `/skill:...` is sent at once. A path such as `/home/me/x.c` is sent directly.

### Without the live terminal

**`--plain`** asks line by line instead, for screen readers and recordings. So does the program by itself when input or output is not a terminal, with `TERM=dumb`, in a window under 40 x 10, and with `--exit-immediately`. There is no menu then: type the commands at the `>` prompt, where `/resume` prints the list with ids and `/thinking` the levels.

## How it differs from the default agent

| | `mini` | `pi` |
| --- | --- | --- |
| Tools | bash | read, bash, edit, write |
| The run ends | the model prints a submission marker | the model answers without calling a tool |
| Tool calls of one reply | one after another | approved one at a time, then run in parallel |
| A bad call | the whole reply is refused | that call gets an error; the others run |
| Afterwards | asks for a new task | the next message goes into the same conversation |
| Replies | shown when complete | streamed |
| Command time limit | 30 s | none, unless the model or `--timeout` sets one |

## Approval

In confirm mode (the default) `bash`, `edit`, `write`, and `read` outside the working directory wait for you: Enter runs the call, any text rejects it and is sent to the model as its result. `/y` stops asking, `/c` asks again. End of input never approves. `--yolo` runs everything unasked. The target of each `write` is looked at before the question, and in yolo mode too before the call runs: only a regular file is opened (never a FIFO, a device or a descriptor of the program), and at most 256 KiB are read. The preview says `new file`, `overwrites an existing file (N lines)` (without the count if the file is binary, unreadable, over 256 KiB or not a regular file) or `is a directory (the write will fail)`, before the new text. The old text is shown only to the user and never sent to the model. **This is not a sandbox**; the working-directory rule for `read` is a courtesy.

The box becomes the question only when it is empty and no key was pressed for 0.7 s, so that an Enter meant for a message does not approve a command. Until then, what you type is a message. If there is text in the box, send or clear it, or press Tab to put it aside; it returns after the answer. Enter approves only with nothing typed. Esc stops the run without running the call.

With `--plain`, Ctrl+C while the agent works stops it and returns to the `>` prompt; at any prompt, including an approval, it quits, as does an empty line at `>`. With `--exit-immediately`, or when standard input is not a terminal, the program ends when the agent stops.

## Context files

The system prompt includes `~/.config/miniswe/AGENTS.md` and, from the root down to the working directory, the first of `AGENTS.override.md`, `AGENTS.md`, `AGENTS.MD`, `CLAUDE.md` and `CLAUDE.MD` in each directory. `--no-context-files` turns this off. **They are instructions to the model taken from the directory you work in**; read those of a repository you did not write.

## Skills

A skill is a directory with `SKILL.md`. The harness reads the skill files at session start, puts each visible skill's name, description and path into the system prompt, and leaves the body out. The model loads a body with `read`. `/skill:name` followed by optional text sends the body and that text; the conversation, the queue and the title of a saved conversation show the command.

Skills are read, first name wins, from each `--skill` file or directory, then `<cwd>/.pi/skills`, then `.agents/skills` in the working directory and its parents up to the Git root, then `~/.config/miniswe/skills` and `~/.agents/skills`. `~/.pi/agent/skills` is not read. `--no-skills` skips every directory except `--skill`. `--no-context-files` does not turn skills off. Each loaded file is named on stderr as `Skill:`, and a file that cannot be used with the reason. The search below one of these directories stops at 10,000 files and directories.

A skill with `disable-model-invocation: true` can still be invoked with `/skill:name` and is left out of the prompt. A `read` of a skill outside the working directory still asks. **Skill files are instructions to the model**; read those of a repository you did not write.

## Limits, retries, trajectory

`--step-limit`, `--cost-limit` and `--wall-time-limit` work as for the default agent. A failed model request is retried three times (after 2, 4 and 8 s, or as the provider asks, at most 60 s). Tools are never retried. The history is written to `--output` after every turn, with `trajectory_format` `miniswe-pi-1`.

Exit codes: 0 the agent stopped by itself, 3 a limit, 5 model error, 130 interrupted or cancelled.

## Context compaction

When the conversation grows to within 16384 tokens of the context window, the model is asked to summarize the older messages. From then on it is sent the summary and about the last 20000 tokens unchanged. This is checked before each message of yours and between the steps of a run. If the provider refuses a request as too large, the same is done once and the request sent again.

- **`--context-window=N`** (or `MINISWE_CONTEXT_WINDOW`): the size of the model's window in tokens. Without it the program asks the server at the start, for at most 3 seconds: llama-server's `/props` (`n_ctx` of one slot) or OpenRouter's entry of the model (`context_length`); the room kept for the reply is then at most a quarter of the window. A server that does not say leaves 128000. Set it if the server says nothing and your model's window is smaller: otherwise compaction starts only with an error, and a server that silently drops the beginning is not noticed. With 16384 or less, every step would compact (a window the server reports leaves a smaller room for the reply, so a small one still works).
- **`/compact [focus]`** compacts now; `focus` says what the summary should stress.
- **`--no-compaction`** turns off the automatic kind.

```text
> /compact the parser work
Compacting the conversation...
Compacted: about 112000 -> 24000 tokens.
```

A summary loses detail, including the wording of your first message. It takes one or two model requests, which count towards the cost limit but not as steps. If it fails or you press Ctrl+C, nothing is replaced. The trajectory keeps every message; a compaction is an entry with the role `compaction`.

The size is what the provider reported with the last reply, plus an estimate for what came after it. The estimate does not know the model's tokenizer: in a [measurement](superpowers/specs/2026-12-12-pi-compaction-design.md#token-estimate) it was off by 11% in the median.

## Thinking

`/thinking LEVEL`, or `--thinking=LEVEL` (`MINISWE_THINKING`) at the start, sets how much the model thinks before it answers: `off`, `minimal`, `low`, `medium`, `high`, `xhigh` or `max`. `default`, the state at the start, sends nothing and leaves it to the server. A change counts from the next request on. It is not saved with the conversation.

It is sent as `reasoning_effort`, with `none` for `off`. Servers that expect a field of their own do not get it. Which levels a model has is asked of the server once, when `/thinking` is first used: OpenRouter and llama-server (`/props`) tell. With any other server all levels are offered, and a wrong one fails the next request with the server's error.

## Saved conversations

Every conversation is saved as it goes on, so it can be continued after the program ended, also when it was killed.

| Input | Effect |
| --- | --- |
| `--continue` | goes on with the latest conversation of the working directory |
| `--resume` | lists the latest 20 of the working directory to choose from |
| `--session=ID` | goes on with this one, in the directory it was held in; the start of the id is enough |
| `--no-session` | saves nothing |
| `/new` | starts another conversation; the limits go on counting |
| `/resume` | lists the latest 20 others of the working directory; `/resume ID` goes on with one. The limits go on counting |

With `--task` the text is sent as the next message, otherwise the program goes straight to `>`. The system prompt is built anew, so changes to `AGENTS.md` count. Model, approval mode, thinking level, context window and limits come from the options, not from the saved conversation, and steps, cost and time start from zero.

If `/resume` cannot open a conversation, you are told why and the present one goes on. One of another directory is refused; use `--session=ID` for it.

**If the program ended while a command ran**, the model is told that the command may have run completely, partly or not at all. The program never repeats it by itself.

**What is saved:** your messages, the replies, the commands with their output, and the contents of the files that were read, in `~/.config/miniswe/sessions/`, one file per conversation, readable only by you. That can include secrets. Nothing is deleted automatically: delete the files you do not want to keep.

A conversation that another program has open is refused. A damaged file is refused too, with the line that is wrong; only an incomplete last line, which a kill can leave, is dropped. If a conversation can no longer be written, for example because the disk is full, you are told and it goes on unsaved.

## ACP

`miniswe --harness=pi --acp` speaks the [Agent Client Protocol](https://agentclientprotocol.com) **version 2** (schema `v2.0.0-beta.6`) on stdin and stdout, so a client draws the interface. Tested with [acptui](https://pypi.org/project/acptui/) 0.11.1 (`uv tool install acptui==0.11.1`):

```sh
acptui run -- miniswe --harness=pi --acp --base-url=... --model=...
```

Model, limits and `--yolo` come from the command line and the environment. The client chooses the conversation, so `--task`, `--plain`, `--continue`, `--resume` and `--session` are refused with `--acp`. Diagnostics go to stderr; stdout carries only protocol messages. End of input stops a running command and ends the program.

| ACP | Here |
| --- | --- |
| `session/new` | `cwd` must be an absolute, existing directory: where commands run and where `AGENTS.md`, skills and the saved conversations are looked up. One session at a time; a new or resumed one closes the open one |
| `session/prompt` | text blocks are joined; a `resource_link` becomes a line `[name](uri)`; other blocks are `-32602`. Answered at once as commands: `/h`, `/y`, `/c`, `/compact`, `/thinking` and `/session` (without an argument). `/new` and `/resume` are refused. `/skill:name` is expanded to the skill body. Any other text, an unknown `/foo` too, goes to the model as a message |
| `delivery` | unstable RFD #1261, may change. Top-level parameter of a prompt sent while the agent works: `steer` is delivered after the running tools, `queue` (or none) when the agent would stop. The response comes when the agent takes the message. `$/cancel_request` withdraws it (`-32800`) |
| `session/cancel`, `session/close` | stop the run; queued prompts get `-32800`, an open permission request is cancelled; after close the id gives `-32002`, and closing an id that is not open is answered with `{}` |
| `session/list`, `session/resume` | the saved conversations, newest first (50): of the `cwd` if there is one, of every directory if it is omitted or null; resume by exact id and in the same `cwd`, with a replay of the history if `replayFrom` is `start` |
| approval | `session/request_permission` with `allow_once`, `allow_always` and `reject_once`; `allow_always` switches to yolo. The `edit` and `write` calls carry a diff; for a `write` the file is looked at first (off the event loop, regular files only, at most 256 KiB; the old text goes to the client only): `add` for a new file (a `new file mode` patch), `modify` with the old lines as `-` for a text file, and for one that is too big, unreadable or binary `modify` with the new text only and a text note "Overwrites an existing file (N bytes)", or "The path is a directory; the write will fail" |
| config options | `mode` (`confirm`, `yolo`) and `thinking` (the levels of `/thinking`), set with `session/set_config_option` |
| state | `running`, `requires_action`, `idle` with `end_turn`, `cancelled`, `max_turn_requests` (a step, cost or time limit ends the turn, not the session) or `error` |

Also sent: reply and thinking chunks, tool call updates, `usage_update`, `compaction_update`, notices.

**Not supported:** ACP v1, MCP servers, images and other non-text prompt content, `auth/*`, elicitation, `session/fork`, `session/delete`, `session/set_title`, `tool_call/cancel`, remote transports, the `mini` harness, `/new` and `/resume` as prompt text. The hunks of a diff have placeholder line numbers, and a `write` over a text file shows all old lines as removed, not a line diff. The trajectory file (`--output`) is shared by all sessions of the process. Decisions: [ADR 0007](adr/0007-acp-v2-and-the-session-view.md).

## Using it from C++

The library is `pi`. `pi::Agent` (`harness/pi/agent.h`) is the loop: `Prompt`, `Continue`, `Steer`, `FollowUp`, `Compact`, `Abort`, with events like pi's and more for retries and compaction. It runs no tool unless its approval callback allows it. `pi::Tool` (`harness/pi/tool.h`) is the interface for further tools, and `pi::Session` (`harness/pi/session.h`) is the conversation the program uses. `pi::SessionStore` (`harness/pi/session_store.h`) reads and writes the saved ones. The session reports what happens through `pi::SessionView` (`harness/pi/session_view.h`); `pi::TextView` renders it as text for the terminal, `cli/pi_acp` as ACP.

## Differences from pi

Only the core harness is ported: no session tree (`/tree`, `/fork`, `/clone`), session names or search, prompt templates, extensions, MCP, RPC mode, other provider APIs or images. Other differences:

| Topic | Here |
| --- | --- |
| Approval | asked by default; pi runs tools directly |
| Commands | only those [above](#commands); an unknown `/name` needs Enter twice, pi sends it at once |
| Skills | `~/.config/miniswe/skills` and `~/.agents/skills`, not `~/.pi/agent/skills`; no `/reload`, packages or project-trust prompt |
| `/resume` | a list in the menu, of this directory only, without search in the texts |
| Thinking | levels from the server, pi has a catalogue of models; not shown in the conversation and not saved with it |
| Terminal | no full-screen mode, Markdown, completion of file names, expanding of output, themes or own key settings |
| Ctrl+C | also stops the agent; in pi only Esc does |
| Resizing the window | redraws the bottom lines; pi clears the scrollback and prints everything again. In a terminal that cuts lines instead of wrapping them, narrowing can lose a few of the last lines from the screen |
| Token estimate for compaction | by kinds of characters; pi divides the length by 4 |
| Compaction after an answer | waits for the next message; pi compacts at once |
| An abort after a file was written | the result says it was written |
| Command environment | the `LocalEnvironment` allowlist; no `PI_*` variables |
| File names | no macOS screenshot-name variants, no `file://` URLs |
| File tools | regular files only |
| Saved conversations | not readable by pi; only the owner can read them; one program at a time; a damaged line is an error; the model is not restored |
| A call interrupted by the end of the program | the model is told that it may have run; pi says `No result provided` |
| Saved command output | at most 256 MiB |
| Background processes of a command | killed if they still hold its output when the shell exits, and the model is told |
| Context files in nested Git worktrees | the main repository's file is not skipped |
