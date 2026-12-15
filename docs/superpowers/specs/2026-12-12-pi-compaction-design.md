# Design: context compaction for the pi harness

Status: approved by the owner on 2026-12-12. Reference: pi v1.8.0, commit `867444aa64f64a5dd69efe74a620530fa5fd37ea`; `coding-agent/src/core/compaction/`, `core/agent-session.ts`, `ai/src/utils/overflow.ts`.

## Intent

A long conversation must not end because the model's context window is full. Owner's decision (2026-12-12): do it as pi does, except for the token estimate. The default `mini` harness does not change.

## Approaches

| Approach | Trade-off |
| --- | --- |
| **The model summarizes old messages, recent ones stay as they are (chosen; pi's way)** | Keeps the most information; one or two extra requests per compaction |
| Drop old tool results | Free and simple; the model forgets what it read, and long dialogue is not helped |
| Compact only after an overflow error | Needs no window size; some servers truncate silently instead. Part of the chosen approach as recovery |

Two changes to pi's algorithm were proposed and **rejected by the owner**: keeping the last user message verbatim, and smaller reserves for small windows.

## Behaviour, as in pi

- **Window**: 128000 tokens unless set, pi's default for a model it has no data for. `reserve` is 16384, `keep_recent` 20000.
- **Trigger**: context above `window - reserve`. Checked before the first request of a run and between turns.
- **Context size**: the total that the provider reported for the last complete reply, plus an estimate of the messages after it. Without a report since the last compaction, everything is estimated. Estimate: see below.
- **Cut**: walk back from the newest message until `keep_recent` is reached, and cut at a user or assistant message, never at a tool result. Partial replies are ignored.
- **Summary**: the old messages as text (`[User]:`, `[Assistant]:`, `[Assistant tool calls]:`, `[Tool result]:`, each result at most 2000 characters, no reasoning) with pi's system prompt and structured format. A later compaction updates the previous summary.
- **Cut inside a user's turn**: the beginning of that turn gets its own summary with pi's turn-prefix prompt, joined to the history summary with `**Turn Context (split turn):**`.
- **File lists**: `<read-files>` and `<modified-files>` from the calls of `read`, `edit` and `write`, carried over from one compaction to the next.
- **Afterwards the model is sent**: system prompt (with the context files), one user message with the summary in pi's `<summary>` wrapper, the kept messages unchanged.
- **Overflow**: an error that matches pi's patterns, a reply whose input exceeded the window, or a `length` stop without tool calls below the output limit (16384, pi's default). The failed reply is left out, the history compacted and the request sent again, once. If that fails too, the run ends with a model error.
- **Manual**: `/compact [focus]` at the `>` prompt. "Nothing to compact" if the history is too short.
- **Failure**: an error, a truncated summary or an attempted tool call leaves the history as it was. After a threshold compaction the run goes on and may try again at the next check; after an overflow it ends.
- **Ctrl+C** stops the summary request and changes nothing.
- Summary requests use the retry policy of other requests. Their cost and tokens count in the totals and the cost limit, but not as a step.

## Structure

| File | Contents |
| --- | --- |
| `pi/compaction.{h,cc}` | pure functions: estimate, cut, serialization, prompts, file lists, overflow detection |
| `pi/agent.{h,cc}` | when to compact, the summary requests, recovery; `Compact(focus, done)`; events `kCompactionStart`, `kCompactionEnd` |
| `pi/session.{h,cc}` | `/compact`, what the user sees |
| `cli/miniswe_main.cc` | `--context-window=N` (or `MINISWE_CONTEXT_WINDOW`), `--no-compaction` |

`messages_` stays append-only, so the trajectory keeps the whole history. A compaction appends a record of role `compaction` with the summary, the index of the first kept message, the size before, the file lists and the usage. `SendRequest()` builds what is sent from the last record. A reply left out by recovery is recorded as `partial` when it arrives, like other failed replies.

Overflow must be checked **before** the retry decision: an overflow reported inside a 200 stream has no HTTP status and would otherwise be retried three times.

`--no-compaction` turns off the automatic kind; `/compact` still works, as in pi.

```text
> /compact the parser work
Compacting the conversation...
Compacted: about 112000 -> 24000 tokens.
>
```

## Consequences of following pi

- With a window of about 16000 tokens or less, the threshold is zero or negative and every check tries to compact. Use `--no-compaction` there.
- A model with a window below 128000 and no `--context-window` is compacted only after an overflow error. A server that truncates silently is not noticed.
- The original task survives only in the summary once it is older than the kept part.
- If the kept messages alone exceed the window, the run ends with an error.

## Token estimate

pi counts UTF-16 length / 4. Against the tokenizers of OpenAI (`o200k`), Qwen3, DeepSeek-V3, Llama 3.1, Mistral Nemo, GLM-4.5 and Gemma 3, on 125 samples of at most 50 KB, that was off by 18% (median), and more than 25% too low in 38% of the cases: JSON, listings, tables and Chinese. There is no tokenizer common to all models, and a vocabulary costs megabytes. The owner chose this rule instead, with 11% and 4%:

| Run of characters | Tokens |
| --- | --- |
| ASCII letters | 1 per 7, rounded up |
| letters of other alphabets, or mixed | 1 per 3, rounded up |
| digits | 1 per 3, rounded up |
| punctuation | 1 per 3, rounded up |
| CJK characters, kana, hangul, fullwidth forms, emoji | 1 each |
| one space | 0 |
| several spaces; a line break with the indentation after it | 1 |
| `_` | 1 |

Combining marks count as letters. The measured prototype split words at them; leaving that out lowers Hindi by 33% and Thai by 15%, which the same tokenizers show to be no worse, and saves a table of Unicode ranges.

Hexadecimal dumps and base64 are still 28% to 53% too low. Only messages after the last usage report are estimated, unless the provider reports none.

## Necessary differences

| Topic | Here |
| --- | --- |
| Session entries and `context_edit` | records in the trajectory; there is no session tree |
| Extension hooks, per-model settings, branch summaries | not ported |
| Cache settings of the summary request | none; Chat Completions has no common field |
| Overflow patterns | a small matcher instead of regular expressions; Cerebras' error without a body is not recognized |
| After a run | pi compacts at once; here before the next message, so nothing is spent if the user quits |
| A truncated reply in a history too short to compact | stays in the history; pi leaves it out |

## Tests

- Unit: estimates, cuts (results never separated from their calls), serialization, file lists, every overflow pattern with pi's examples and the rate-limit exclusions.
- Integration with the mock model: threshold between turns, the exact messages sent afterwards, a second compaction, a split turn, recovery once and only once, overflow inside a stream without ordinary retries, failed and truncated summaries, abort, `/compact`, the cost limit, the trajectory.
- Earlier tests; Release, Debug, ASan, UBSan. The quality of summaries needs a live model, run only if the owner asks.

## Order of work

1. Pure functions. 2. Agent. 3. Session and options. 4. Documents and verification.
