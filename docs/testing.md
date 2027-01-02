# Testing the Chat Completions client

Both test programs use the small harness in `tests/test_util.h` (the Foundation has no GoogleTest wiring). `./program [substring]` runs only matching cases; the exit status is non-zero if a case failed or none ran.

| Target | Contents |
|---|---|
| `chat_completion_unittests` | SSE decoder (every split position, byte-by-byte, LF/CRLF/CR incl. CRLF split across chunks, BOM incl. split, split UTF-8, comments, `id`/`retry`, size limits, incomplete event at EOF), request encoder (roles, optional fields, tools, tool messages, `extra_body` merge and conflicts, invalid requests), response decoder (multiple choices, null content, tool calls, usage details, unknown fields kept, `reasoning`/`reasoning_content`, malformed JSON, provider errors), stream accumulator (text, reasoning, fragmented and interleaved tool calls, providers without `index`, multiple choices, usage-only chunks, unknown finish reasons, limits, in-band errors; identical results for every chunking of the fixtures), base-URL resolution and credential rules |
| `chat_completion_integration_tests` | `ChatCompletionClient` against an in-process mock server (Chromium `net/server`, compiled from the Foundation release's source snapshot into a test-only library, which gives byte-level control over when the server sends data, so tests wait on events instead of sleeping), plus opt-in live tests |

Integration cases: non-streaming success and the exact request the server saw; connection reuse; streaming success with usage and timing; deltas delivered before the server finished the response; `[DONE]` without the server ending the response; clean end without `[DONE]`; a JSON answer to a `stream` request; four concurrent requests answered out of order; independent cancellation; cancel after completion and twice; header, idle and total timeouts; 401/429/500 with and without provider error bodies (provider code, request id, `Retry-After`); provider error inside a 200 response and inside a stream; malformed JSON; malformed SSE payloads and oversized events; connection closed during a stream (three variants, never reported as success); oversized response; streaming tool calls; a multi-turn tool conversation (user, assistant tool calls, tool results, final answer) with a mock tool result; client destruction with active requests; cancellation from inside the delta callback; rejected requests completing exactly once and asynchronously; blocked redirects (the second origin sees no connection); connection refused and DNS failure; unauthenticated mode and extra headers; twelve concurrent streams. Exactly-once delivery is checked by counting completions and letting the loop run afterwards. The program shuts the thread pool down at the end.

Not covered by automated tests: TLS against the client (the Foundation's TLS fixture needs a generated certificate chain and a trust environment; the client uses Chromium's verifier unchanged), credential handling across TLS redirects, HTTP/2 behavior of the client, behavior under packet loss.

## Running

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release   # Debug selects DCHECK-enabled libraries
cmake --build build && ctest --test-dir build --output-on-failure
```

### arm64

An arm64 build (`-DFOUNDATION_ARCH=aarch64`) cannot run its tests on the x86-64 machine that made it. `tools/pack-tests.sh <build-dir> tests.tar.gz` packs the programs; on the arm64 machine unpack them at the same path as the build directory (the tests know the path of `miniswe`) and run `ctest --test-dir <build-dir>`. CI does this on an arm64 runner. On x86-64 with QEMU registered for arm64 programs, an arm64 container with the repository mounted at the same path works too. Start the programs from `sh` there: an emulated bash leaves `SIGTSTP` blocked in its children, which fails `TerminalUiSuspendAndContinue`.

## Live provider smoke tests (opt-in)

The live cases are skipped unless `MINISWE_LIVE_TESTS=1`. They may spend money depending on the model:

```sh
export OPENROUTER_API_KEY=...            # never commit it
MINISWE_LIVE_TESTS=1 \
MINISWE_LIVE_BASE_URL=https://openrouter.ai/api/v1 \
MINISWE_LIVE_MODEL=<model that supports tool calls> \
build/chat_completion_integration_tests Live_
```

`MINISWE_LIVE_API_KEY_ENV` names the variable holding the key (default `OPENROUTER_API_KEY`; with no key the endpoint is treated as unauthenticated, e.g. a local llama.cpp server). `Live_Completion` sends a non-streaming and a streaming request; `Live_ToolCallRoundTrip` offers a `bash` tool, checks the streamed tool call, sends a mock tool result and checks the final answer (a model that answers without calling the tool is allowed).

## Execution environment

| Program | Coverage |
| --- | --- |
| `environment_unittests` | request and configuration validation, output capture limits, lifecycle transitions and first-reason-wins, child environment policy |
| `environment_integration_tests` | real Bash processes: exit statuses, incremental and large output, truncation, stdin EOF, credential exclusion, timeout, cancellation at each stage, concurrency, process groups, descendants that ignore SIGTERM / hold pipes / escape the group, destruction (also from callbacks), zombies, descriptor leaks, stress |

They need `/bin/bash` and util-linux `setsid`; no root, network or Docker. The test that creates an escaped process kills it itself. Synchronization uses FIFOs and pid files. `build/environment_bench` prints the measurements recorded in STATUS.md.

## Agent

| Program | Coverage |
| --- | --- |
| `async_unittests` | the coroutine layer: lazy start, posted resume and done, nested await, soft stop, `waiting()` until the result is consumed, hard stop of a result / answer / sleep / `AwaitAll`, a user answer that resumes at once, a million awaits that complete at once |
| `agent_unittests` | observation and format-error texts against Jinja's output, tool-call validation, submission detection, output decoding, templates, terminal sanitizing |
| `agent_integration_tests` | real client and `LocalEnvironment` against a scripted mock model: fixing a bug in a temporary repository and running its test, history sent to the model, trajectory, format errors, step and cost limits, command timeout, model retries, cancellation, destruction, and the interactive modes with scripted answers. Needs `MINISWE_INTEGRATION_TESTS` |

## The pi harness

| Program | Coverage |
| --- | --- |
| `terminal_unittests` | keys (every split position, both keyboard protocols, pastes, broken UTF-8); the editor (rows, wide characters, history, paste marks); the live block against a model of a terminal, with random text and window sizes; the menu (ranking, selection, rows) |
| `pi_unittests` | truncation, edit matching with fuzzy fallback, paths, output accumulation, with cases from pi's tests; compaction: token estimate, what is cut, prompts, overflow errors; the split of a line into command and argument; skill discovery, the prompt list and `/skill:name` expansion |
| `pi_integration_tests` | the four tools on real files and commands (ranges, special files, edits, long and endless output, timeout, cancellation); the agent loop against a streaming mock model (order of results, parallelism, queues, truncated replies, aborts, blocking without approval, retries, limits, compaction and recovery from an overflow, trajectory); the session with scripted answers (approval, end of input, interrupts, `/compact`, `/resume` and its lock, `/session`, `/thinking`, `/skill:name`, fixing a bug); prompt and context files. Needs `MINISWE_INTEGRATION_TESTS` |
| `terminal_ui_tests` | the `miniswe` program in a pseudo-terminal against the mock model: steering and the queue, what may approve a command and what may not, the menu of commands, `/skill:name`, pastes, window sizes, Ctrl+Z, and the state of the terminal after each way out. Needs `MINISWE_INTEGRATION_TESTS` |
| `acp_unittests` | the `acp` library: framing (partial, overlong and invalid UTF-8 lines), `initialize` with versions 1, 2 and 3, requests before `initialize`, unknown methods, invalid ids, requests to the client and their replies, malformed replies, `$/cancel_request`, large output, a closed pipe, destruction inside a handler |
| `acp_tests` | `miniswe --harness=pi --acp` as a child process against the mock model, with a test client: new, prompt, approved, rejected and `allow_always` calls, cancel, close, end of input during an approval, yolo, limits, config options, list and resume with replay, steer and queue, withdrawn prompts, resource links, diffs, usage, errors, and a skill advertised and expanded. Needs `MINISWE_INTEGRATION_TESTS` |

## Coverage
`tools/coverage.sh <build-dir> <report-file>` builds with Clang source-based coverage, runs all tests, prints line coverage per file of `src/` and writes the `llvm-cov` report that the SonarQube workflow uploads. It downloads `llvm-cov` and `llvm-profdata` of the pinned Clang's revision, checked by SHA-256. Of the `miniswe` program only the interactive terminal is tested.
