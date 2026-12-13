# The pi harness

`miniswe --harness=pi` runs a C++ port of the agent harness of [pi](https://github.com/earendil-works/pi) 1.8.0 (commit `867444aa64f64a5dd69efe74a620530fa5fd37ea`). The default, `--harness=mini`, is the mini-SWE-agent port described in [agent.md](agent.md).

```text
$ miniswe --harness=pi --base-url=... --model=...
> fix sum.sh
[read]
sum.sh
[bash]
bash sum.sh 2 3
Run it? Enter = yes, text = reject with a comment, /h = help
>
```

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

In confirm mode (the default) `bash`, `edit`, `write`, and `read` outside the working directory wait for you: Enter runs the call, any text rejects it and is sent to the model as its result. `/y` stops asking, `/c` asks again. End of input never approves. `--yolo` runs everything unasked. **This is not a sandbox**; the working-directory rule for `read` is a courtesy.

Ctrl+C while the agent works stops it and returns to the `>` prompt. Ctrl+C at any prompt, including an approval, quits. An empty line at `>` quits. With `--exit-immediately`, or when standard input is not a terminal, the program ends when the agent stops.

## Context files

The system prompt includes `~/.config/miniswe/AGENTS.md` and, from the root down to the working directory, the first of `AGENTS.override.md`, `AGENTS.md`, `AGENTS.MD`, `CLAUDE.md` and `CLAUDE.MD` in each directory. `--no-context-files` turns this off. **They are instructions to the model taken from the directory you work in**; read those of a repository you did not write.

## Limits, retries, trajectory

`--step-limit`, `--cost-limit` and `--wall-time-limit` work as for the default agent. A failed model request is retried three times (after 2, 4 and 8 s, or as the provider asks, at most 60 s). Tools are never retried. The history is written to `--output` after every turn, with `trajectory_format` `miniswe-pi-1`.

Exit codes: 0 the agent stopped by itself, 3 a limit, 5 model error, 130 interrupted or cancelled.

## Context compaction

When the conversation grows to within 16384 tokens of the context window, the model is asked to summarize the older messages. From then on it is sent the summary and about the last 20000 tokens unchanged. This is checked before each message of yours and between the steps of a run. If the provider refuses a request as too large, the same is done once and the request sent again.

- **`--context-window=N`** (or `MINISWE_CONTEXT_WINDOW`): the size of the model's window in tokens, 128000 by default. Set it if your model's is smaller: otherwise compaction starts only with an error, and a server that silently drops the beginning is not noticed. With 16384 or less, every step would compact.
- **`/compact [focus]`** at the `>` prompt compacts now; `focus` says what the summary should stress.
- **`--no-compaction`** turns off the automatic kind.

```text
> /compact the parser work
Compacting the conversation...
Compacted: about 112000 -> 24000 tokens.
```

A summary loses detail, including the wording of your first message. It takes one or two model requests, which count towards the cost limit but not as steps. If it fails or you press Ctrl+C, nothing is replaced. The trajectory keeps every message; a compaction is an entry with the role `compaction`.

The size is what the provider reported with the last reply, plus an estimate for what came after it. The estimate does not know the model's tokenizer: in a [measurement](superpowers/specs/2026-12-12-pi-compaction-design.md#token-estimate) it was off by 11% in the median.

## Using it from C++

The library is `pi`. `pi::Agent` (`pi/agent.h`) is the loop: `Prompt`, `Continue`, `Steer`, `FollowUp`, `Compact`, `Abort`, with events like pi's and more for retries and compaction. It runs no tool unless its approval callback allows it. `pi::Tool` (`pi/tool.h`) is the interface for further tools, and `pi::Session` (`pi/session.h`) is the conversation the program uses.

`Steer` and `FollowUp` cannot be used from the keyboard yet.

## Differences from pi

Only the core harness is ported: no session tree, resume, skills, prompt templates, extensions, MCP, full-screen interface, RPC mode, other provider APIs or images. Other differences:

| Topic | Here |
| --- | --- |
| Approval | asked by default; pi runs tools directly |
| Token estimate for compaction | by kinds of characters; pi divides the length by 4 |
| Compaction after an answer | waits for the next message; pi compacts at once |
| Fuzzy matching in `edit` | of Unicode NFKC only the fullwidth ASCII forms, because the Foundation has no ICU |
| An abort after a file was written | the result says it was written |
| Command environment | the `LocalEnvironment` allowlist; no `PI_*` variables |
| File names | no macOS screenshot-name variants, no `file://` URLs |
| File tools | regular files only |
| Saved command output | at most 256 MiB |
| Background processes of a command | killed if they still hold its output when the shell exits, and the model is told |
| Context files in nested Git worktrees | the main repository's file is not skipped |
