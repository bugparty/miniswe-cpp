# Design: saving and resuming conversations in the pi harness

Status: approved by the owner on 2026-12-13. Reference: pi v1.8.0, commit `867444aa64f64a5dd69efe74a620530fa5fd37ea`; `coding-agent/src/core/session-manager.ts`, `src/main.ts`, `docs/sessions.md`, `ai/src/api/transform-messages.ts`.

## Intent

A conversation can be continued after the program ended, normally or not. Today the history is written only as a trajectory: the whole file after each turn, overwritten by the next run, and never read back. If the program dies while a command runs, there is no trace that the model asked for it.

Not part of this: going back to an earlier point of a conversation (`/tree`, `/fork`, `/clone`), names, search, deletion and export from the program, replay, checkpoints of the files, and any change to the `mini` harness, whose sessions remain milestone M5.

## Approaches

| Approach | Trade-off |
| --- | --- |
| **Save and resume as pi does, without branches (chosen by the owner, 2026-12-13)** | Covers daily use. Each entry names its parent as in pi, so branches can be added without a new format |
| Read the trajectory back | Least code; a crash still loses the running command, and there is no list of conversations |
| All of pi, with the tree | Much larger; pi's tree and picker need its full-screen interface |

## What the user sees

| Input | Effect |
| --- | --- |
| nothing | a new session, saved |
| `--continue` | the latest session of the working directory; if there is none, a new one, and it says so |
| `--resume` | a numbered list of the sessions of the working directory, newest first, at most 20; an empty line quits |
| `--session=ID` | the session with this id or the only one whose id starts so, in any directory |
| `--no-session` | nothing is saved |
| `/new` at `>` | ends this session and starts another |

The four options exclude each other and need `--harness=pi`. `--resume` needs a terminal; with nothing to choose from it starts a new session, like `--continue`. With `--task` the text is sent as the next message; without it the program goes straight to `>`.

```text
$ miniswe --harness=pi --resume
  1  2026-12-13 14:02  fix the addition in sum.sh
  2  2026-12-12 20:15  explain the agent loop
Session: 1
Resumed 3f2a91c0 (14 messages) in /work/demo
You: fix the addition in sum.sh
...the last answer...
>
```

At the end the program prints the session's id and how to resume it.

## Storage

`~/.config/miniswe/sessions/--<directory>--/<time>_<id>.jsonl`, as pi lays it out: the working directory with `/` replaced by `-`, the id a UUID. Two directories can share a name (`a/b`, `a-b`), so the directory in the file decides. Directories get mode 0700 and files 0600.

One JSON object per line:

```json
{"type":"session","format":"miniswe-pi-session","version":1,"id":"...","timestamp":"...","cwd":"/work/demo"}
{"type":"message","id":"a1b2c3d4","parentId":null,"timestamp":"...","message":{"role":"user","content":"..."}}
{"type":"compaction","id":"...","parentId":"...","timestamp":"...","firstKeptEntryId":"...","message":{"role":"compaction", ...}}
```

`message` is what the trajectory holds, in OpenAI's format, so pi itself cannot read these files. The system prompt is not stored.

- The file is created with the first message, so opening and quitting leaves nothing.
- Each message is appended when it enters the history. The reply that asks for tools is therefore on disk **before** any of them runs. Results follow when all tools of that reply are done, as in pi.
- No `fsync`, like the trajectory: a crash of the program loses nothing, a power cut may.
- If a write fails, the user is told once, the conversation goes on, and this session is not written any further.
- The file stays locked while in use. A second program gets an error instead of mixing its lines in.
- Nothing is deleted automatically. The documents say that the files contain commands, their output and file contents, and how to delete them.

## Resuming

1. The session's recorded directory becomes the working directory. If it no longer exists, the program says so and ends. `--cwd` chooses whose sessions `--continue` and `--resume` look at; together with `--session` it is an error.
2. The system prompt is built anew, so a changed `AGENTS.md` counts.
3. A compaction record refers to the first kept message by entry id; it is turned back into the index that the agent uses. The model is sent exactly what it would have been sent without the interruption.
4. **Tool calls without a result** get one, which is also written to the file: `The program ended before this call returned. It may have run completely, partly or not at all. Check before repeating it.` Nothing is ever run again by the program itself.
5. Model, approval mode, window and limits come from this start's options, not from the session. Steps, cost and time count from zero.

An incomplete last line is dropped. Any other damage (a line that is not JSON, a missing parent, a branch, a newer version) is an error that names the file and line: continuing with a hole in the history is worse than not continuing.

## Structure

| File | Contents |
| --- | --- |
| `pi/session_store.{h,cc}` | new: names and finds files, reads one into a history, appends entries, the lock. No knowledge of the agent loop |
| `pi/agent.{h,cc}` | a callback for each entry added to the history; `SetHistory()` before the first prompt |
| `pi/session.{h,cc}` | starts without a task, `/new`, shows the last exchange, reports a failed write |
| `cli/miniswe_main.cc` | the options and the list. The session is chosen before the context files are read, because it decides the directory |

The agent does not know what the callback does, so persistence does not control execution. `--output` and its trajectory stay as they are; after a resume it contains the whole conversation.

## Differences from pi

| Topic | Here | pi |
| --- | --- | --- |
| A call that was interrupted | says that it may have run | `No result provided` |
| File modes | only the owner can read | the default of the system |
| Two programs, one session | the second is refused | both write |
| `--session` of another directory | runs in that directory | offers a copy for the current one |
| Damaged line | an error | skipped |
| Model | from the options | from the session |

## Tests

- Unit: round trip of every kind of message; a compaction; an incomplete last line; each kind of damage; a call without a result, also when others of the same reply have one; two directories with the same name; file modes; the lock; a failing write.
- Integration with the scripted model: the request after a resume equals the one that an uninterrupted conversation would send, with and without a compaction; the reply is on disk while its command still runs.
- The real program in a pseudo-terminal: `--continue`, `--resume`, `/new`, and `SIGKILL` during a command followed by `--continue`, where the command must not run twice.
- Earlier tests; Release, Debug, ASan, UBSan.

## Order of work

1. `session_store` with unit tests. 2. Agent callback and `SetHistory()`. 3. Session and options. 4. Documents and verification. `ROADMAP.md` already says that it is about the `mini` harness.
