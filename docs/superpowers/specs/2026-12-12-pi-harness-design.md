# Design: a C++ port of pi's agent harness

Status: approved by the owner on 2026-12-12. Reference: [pi](https://github.com/earendil-works/pi) v1.8.0, commit `867444aa64f64a5dd69efe74a620530fa5fd37ea` (MIT).

## Intent

Offer pi's way of working (four tools, natural end of turn, event stream, message queues) on the existing native client and command environment, next to the mini-SWE-agent port. The owner asked for it directly and has not stated a further purpose.

Owner's decisions:
- The core harness only (scope A below).
- Approval as in `miniswe` today: ask by default, `--yolo` to run unasked.

## Goals

- pi's loop semantics, tool behaviour and the texts the model sees, comparable with upstream file by file.
- Usable from the command line for a multi-turn conversation.
- No change in the behaviour of `DefaultAgent` and `InteractiveAgent`.

## Non-goals

Session tree, resume, compaction, skills, prompt templates, extensions, MCP, full-screen UI, RPC and JSON modes, other provider APIs, images, and the `grep`, `find`, `ls` and `powershell` tools (not in pi's default set).

It would be a failure if a tool ran without approval or an explicit yolo setting, if a tool call were left without a result, or if an edit damaged text it did not target.

## Approaches

| Scope | Trade-off |
| --- | --- |
| **A. Loop, queues, events, four tools, prompt, context files, command line (chosen)** | Usable as pi; a long task can overflow the context window |
| B. A plus session persistence and compaction | Much larger, overlaps M5 and M7; can be added on A later |
| C. Loop and tool interface with bash only | Smallest, keeps the Bash-only rule, but does not behave like pi |

| Structure | Trade-off |
| --- | --- |
| **New library `src/miniswe/pi/` (chosen)** | Some similar code (request, retry, limits); both agents stay comparable with their originals |
| Generalize `DefaultAgent` | Less code, but it differs in tools, completion, error handling and parallelism, so nearly every method would branch |

## Structure

```text
miniswe --harness=pi
   |
pi::Session       approval, conversation with the user
   |
pi::Agent         loop, queues, events, limits, retries
   |        \
   |         pi::Tool: read, bash, edit, write
   |                         |            |
ChatCompletionClient    Environment    file I/O on the ThreadPool
```

| File in `src/miniswe/pi/` | Ported from |
| --- | --- |
| `agent` | `agent/src/agent-loop.ts`, `agent.ts` |
| `tool` | the tool interface and argument validation |
| `tools/bash_tool`, `read_tool`, `edit_tool`, `write_tool` | `core/tools/*.ts` |
| `tools/edit_diff`, `truncate`, `output_accumulator`, `path_utils` | the same names; no I/O |
| `system_prompt` | `core/system-prompt.ts`, context files from `core/resource-loader.ts` |
| `session` | new: the counterpart of `InteractiveAgent` |

The library may use `Display`, `UserIO`, `SanitizeForTerminal` and output decoding from the `agent` library. It does not depend on the command line.

## Loop

1. Take queued steering messages, add them to the history, send the request (streaming).
2. No tool calls and nothing queued: the run ends. There is no submission marker and no format error.
3. Tool calls are prepared one at a time, in order: look up the tool, validate the arguments, ask for approval. Then all approved calls run in parallel. Results enter the history in the order of the calls.
4. An unknown tool, invalid arguments, a rejection or a failed tool becomes an error result for that call only; the others still run.
5. If the reply stopped at the output token limit, none of its calls run; each gets upstream's "Re-issue the tool call" error.
6. After the calls: steering messages go into the next request. When the agent would stop, follow-up messages start another turn. Both queues deliver one message at a time.
7. Abort stops the request and all running tools, waits for them, and gives every call a result, so the history stays valid. A partial reply is recorded but not sent back to the model.

Events are pi's ten: agent, turn and message start and end, message update, tool execution start, update and end. They are delivered synchronously on the agent's sequence. One is added: a retry of the model request.

Retries: transient errors (network, timeout, 429, 5xx) up to 3 times after 2, 4 and 8 s, as in pi, or after the provider's `retry_after` up to 60 s. Tools are never retried.

Step, cost and wall-time limits of `miniswe` are kept. pi has none.

## Approval

`pi::Agent` takes an approval callback, separate from execution. **Without one every call is blocked**, so a program that embeds the library cannot run commands by omission.

`pi::Session` implements it:

| Call | Confirm mode (default) | Yolo |
| --- | --- | --- |
| `bash`, `edit`, `write` | ask | run |
| `read` inside the working directory, after resolving links | run | run |
| `read` elsewhere | ask: the content goes to the model provider | run |

The prompt works as today: Enter approves, any text rejects and is returned to the model as that call's result, `/y` and `/c` switch mode, `/h` helps. End of input never approves. The whole command, or the path with the old and new text, is shown with control characters made visible. The working-directory check for `read` is a courtesy, not a sandbox.

## Tools

Descriptions, schemas, limits (2000 lines or 50 KB) and result texts are upstream's.

- **bash**: runs through `Environment` with stderr merged. Keeps the end of the output; if truncated, the full output goes to a temporary file (mode 0600) that the result names. No timeout unless the model or `--timeout` gives one. At most 16 calls of a batch run at once, the environment's limit; the rest wait.
- **read**: streams the file, honours `offset` and `limit`, says how to continue. An image gives a text note, as the client sends text only.
- **edit**: several replacements matched against the original file, each unique and not overlapping. Byte order mark and line endings are kept. If there is no exact match, quotes, dashes, spaces and trailing blanks are compared loosely, and untouched lines keep their bytes.
- **write**: creates parent directories, overwrites.

All `edit` and `write` calls run one after another, in call order, on one background sequence; pi serializes per file, which this covers without a queue per path. `read` calls run in parallel. File I/O never runs on the event loop.

The file tools accept regular files only: a FIFO or a device could block forever or never end.

## Prompt and context files

pi's sections `preamble`, `tools`, `rules`, `project_context`, `cwd`. The `docs` section is left out and the preamble names MiniSWE++, because pi's own documentation is not present.

Context files as upstream: in each directory from the root to the working directory, the first of `AGENTS.override.md`, `AGENTS.md`, `AGENTS.MD`, `CLAUDE.md`, `CLAUDE.MD`. The global one is read from `~/.config/miniswe/`. `--no-context-files` turns this off.

## Command line

`miniswe --harness=pi`, in the same program: one binary, the same provider, limit, mode and working-directory options. The default stays `mini`. `--mode=human` is rejected with `--harness=pi`.

```text
$ miniswe --harness=pi --model=...
> fix the failing test
I'll look at the test first.
[read] tests/test_sum.py
[bash] pytest -q
Run it? Enter = yes, text = reject with a comment, /h = help
>
```

Reply text appears as it streams. When the agent stops, a terminal user gets the next `>` prompt in the same conversation; an empty line or end of input quits. With `--exit-immediately`, or when standard input is not a terminal, the program ends there. Ctrl+C during a run aborts it and returns to the prompt; at a prompt it quits.

Typing a message *while* the agent works is available in the C++ API (`Steer`, `FollowUp`) but not from the keyboard yet: it needs a terminal input line that survives concurrent output.

The trajectory file is written after every turn to the same place, with its own format name `miniswe-pi-1`.

Exit codes: 0 when the agent stopped by itself; the others as today.

## Differences from pi

| Topic | Here |
| --- | --- |
| Approval | asked by default; pi runs tools directly |
| Fuzzy matching in `edit` | of Unicode NFKC only the fullwidth ASCII forms (such as `，` and `（`), because the Foundation has no ICU. Other text that needs NFKC is reported as not found |
| An abort after a file was written | the result says it was written; pi says "Operation aborted" |
| Command environment | the `LocalEnvironment` allowlist; no `PI_*` variables |
| File names | no macOS screenshot-name variants, no `file://` URLs |
| Images | `read` says the image was left out; its description does not offer images |
| Saved command output | at most 256 MiB; pi has no limit |
| Background processes of a command | killed if they still hold its output when the shell exits, and the model is told |
| Context files in nested Git worktrees | the main repository's file is not skipped |
| Context overflow | no compaction; the provider's error ends the run |
| Model control hooks (`prepareNextTurn`, `finishTurn`, `transformContext`...) | not ported; nothing in scope A needs them |

## Project documents

- `ROADMAP.md`: "Minimal Tooling" and "Additional Tools" say Bash only until evaluation shows a benefit. Add that the pi harness is an exception the owner authorized; the default harness stays Bash only.
- `PLAN.md`: record this work as authorized. M4 and later stay unauthorized.
- New `docs/pi.md` and ADR 0004; update `STATUS.md`, `README.md`, `docs/architecture.md` and `THIRD_PARTY_NOTICES.md` (MIT notice of pi).

File tools act on the local machine directly, not through `Environment`. If M6 adds isolated environments they will need a file interface.

## Tests

- Unit: truncation, edit matching, paths, validation, prompt, with cases taken from upstream's `tools.test.ts` and `edit-*` tests.
- Integration, against the mock server: the applicable cases of `agent-loop.test.ts` (order of results, parallelism, queues, truncated replies, aborts), approval and rejection, end of input, blocking without a callback, retries, limits, fixing a bug in a test repository.
- All earlier tests. Release, Debug, ASan and UBSan.
- A live model run only if the owner asks for one.

## Left to the builder

Class details, the exact layout of the trajectory, how prompts and tool results are styled, and how the terminal code in `miniswe_main.cc` is shared between the two harnesses.
