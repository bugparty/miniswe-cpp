# Status

Current milestone: M3 implemented, in review; M2 in review. Build: Release and Debug build and pass on the host below. CI (`.github/workflows/ci.yml`) builds and tests Release, Debug, ASan and UBSan on Ubuntu 24.04.

**The pi harness** (`miniswe --harness=pi`, [docs/pi.md](docs/pi.md)): implemented on 2026-12-12 with context compaction, in review. Also an ACP v2 agent (`--acp`, below).

**Known blockers:** none.

**Technical debt:** no `LICENSE`; own minimal test harness instead of GoogleTest; sanitizer builds need extra configure flags and do not instrument the Foundation; mock-server tests compile `net/server` out of the source snapshot; per-command latency about 0.15 ms above Python, cause unknown.

**Remaining work:** merge M2 and M3; live runs on realistic tasks; M4-M10 (see ROADMAP.md); verify model providers other than OpenRouter.

## Foundation v0.3.0 and Linux arm64, 2027-01-01

`-DFOUNDATION_ARCH=aarch64` cross-compiles for arm64 on x86-64, with the Foundation's new arm64 package. CI gets an arm64 build and runs its tests on an arm64 runner; a release tag now makes an x86-64 and an arm64 archive. **These workflow changes have not run yet, and nothing has run on real arm64 hardware:** the arm64 results below are from QEMU.

Found and fixed: on arm64 the commands of the model inherited the signals that `miniswe` ignores (`SIGPIPE` with `--acp`), because `base::LaunchProcess` resets all signals on x86-64 but only nine on arm64. `LocalEnvironment` now resets them itself (`Env_ChildrenDoNotInheritIgnoredSignals`, which failed on arm64 before).

On top of the pi skills, all 13 test programs (591 cases) passed in Release on x86-64 and, in QEMU, on arm64. Before that rebase (564 cases) they also passed in Debug and ASan on x86-64; in UBSan, and in Debug on arm64 in QEMU, only `TerminalUiSuspendAndContinue` failed, whose race is fixed since. `AcpListDuringAResumeKeepsTheLock` needed a longer limit in that emulated Debug build, where it takes 40 s. In QEMU `TerminalUiSuspendAndContinue` also fails when bash starts it ([testing](docs/testing.md#arm64)).

Both archives need only glibc 2.17 and started on CentOS 7. Kernels with 16 or 64 KiB pages (the Raspberry Pi 5's default) are untested, in the Foundation as well.

An existing build directory keeps v0.2.1 in its cache: delete it and configure again.

## Pi skills, 2026-12-23

The pi harness now loads skills ([docs/pi.md](docs/pi.md#skills), [design](docs/superpowers/specs/2026-12-23-pi-skills-design.md)). Visible skills are listed in the system prompt. `/skill:name` expands in the terminal, plain mode and ACP. `--skill` and `--no-skills` are on the command line. `pi::Agent` is unchanged.

All 13 test programs passed in Release, Debug, ASan and UBSan on this host (2026-12-25):

| Program | Cases |
| --- | --- |
| `pi_unittests` | 75 |
| `pi_integration_tests` | 149 |
| `terminal_ui_tests` | 48 |
| `acp_tests` | 65 |
| the other nine programs | 43, 19, 18, 16, 49, 12, 43, 32, 20 |

A review on 2026-12-25 found that the frontmatter reader refused valid skills (24 of 53 in one real directory: `>-` blocks, lists, text over several lines), took nested fields for top-level ones, never ended on links that lead back, and passed invalid UTF-8 in a name to the ACP client. Fixed, with tests. The reader was then compared with PyYAML on 1187 real `SKILL.md` files: the same name, description and flag in all that both load.

An invoked skill is shown as the command that was typed, in the conversation, the queue, the input history, the titles of saved conversations and to the ACP client; the model and the saved file have the whole text. A `SKILL.md` that an ignore file excludes no longer hides the skills below it, as in pi. Paths of skills and context files are printed to stderr with control characters made visible.

Not checked: a live model.

## Coroutines, step 2, 2026-12-20

Step 2 of the coroutine design: `pi::Agent` is a coroutine on `src/miniswe/async/` ([ADR 0008](docs/adr/0008-coroutines-for-the-agent-loops.md)). `pi::Session` is unchanged. The existing pi tests were not edited. `~Agent` still reports `kAborted` before it returns. `Abort()` still cancels the approval reply the session holds, so `Session_StopWhileTheReadCheckIsStillRunning` and `PiSessionViewACancelWhileAWriteIsLookedAtAsksNothing` ask nothing.

All 13 test programs passed in Release, Debug, ASan with leak detection and UBSan on this host:

| Program | Cases |
| --- | --- |
| `async_unittests` | 16 |
| `agent_unittests` | 18 |
| `agent_integration_tests` | 20 |
| `pi_integration_tests` | 148 |
| the other nine programs | 42, 19, 49, 56, 12, 43, 32, 45, 60 |

The same programs passed under ThreadSanitizer with `ignore_noninstrumented_modules=1`. A default ThreadSanitizer run still reports the Foundation mutex race and exits 66.

Release `miniswe`, not stripped: 30482632 bytes before, 30555736 bytes after. The agent sources: 1209 lines before, 1177 after. Sanitizers do not instrument the prebuilt Foundation. Not checked: a live model, or whether the loop is easier to follow.

## Coroutines, step 1, 2026-12-20

Step 1 of the coroutine design: `src/miniswe/async/` and a rewrite of `mini::DefaultAgent` and `mini::InteractiveAgent` ([ADR 0008](docs/adr/0008-coroutines-for-the-agent-loops.md)). `pi::Agent` and `pi::Session` are unchanged. The existing agent tests were not edited. `DestroyingARunningAgentReportsCancelled` still sees the completion before `reset()` returns.

All 13 test programs passed in Release, Debug, ASan with leak detection and UBSan on this host:

| Program | Cases |
| --- | --- |
| `async_unittests` | 16 |
| `agent_unittests` | 18 |
| `agent_integration_tests` | 20 |
| the other ten programs | 42, 19, 49, 56, 12, 43, 32, 148, 45, 60 |

Release `miniswe`, not stripped: 30442512 bytes before, 30482632 bytes after. The two agent sources: 1119 lines before, 975 after. The layer is 720 lines, including comments. Sanitizers do not instrument the prebuilt Foundation. Not checked: a live model, or whether the loop is easier to follow; that is for the owner to judge.

| Milestone | Reported | Confirmed here |
| --- | --- | --- |
| M0 | complete | The v0.1.1 release package downloads, links and runs on this host. Its own acceptance gate was not re-run for this repository |
| M1 | complete | Tests re-run (38 unit, 30 integration). Live runs: OpenRouter only |
| M2 | - | Gate covered by the tests and measurements below |
| M3 | - | Gate covered with a mock model; one small live run |

## The pi harness over ACP v2, 2026-12-15

`miniswe --harness=pi --acp` ([docs/pi.md](docs/pi.md#acp), [ADR 0007](docs/adr/0007-acp-v2-and-the-session-view.md)): ACP v2 (schema `v2.0.0-beta.6`), tested with acptui 0.11.1. `delivery` on `session/prompt` is the unstable RFD #1261 as acptui implements it. Not supported: see the list in docs/pi.md.

Automated: new test programs `acp_unittests` and `acp_tests` (54 cases: a child `miniswe --acp` against the mock model, with a test client). All 12 test programs passed in Release and Debug; the earlier tasks of this work also ran them from clean clones in ASan and UBSan. About 270 messages of `acp_tests` were checked against the schema's `$defs` with a Python validator. Once, `terminal_ui_tests` failed in the Debug run directly after a rebuild and passed in the three following runs; the cause was not looked into.

By hand in tmux with acptui 0.11.1 (`acptui run -- miniswe --harness=pi --acp`), model `meta/muse-ember-1.1:free` on OpenRouter, a throwaway directory as the session's `cwd`, with the traffic copied from and to the pipes by a wrapper. What was run and seen:

| Step | Result |
| --- | --- |
| new session | started; mode `confirm`, `miniswe 0.1.1` in the status line |
| a prompt with a bash call, allowed | menu in acptui, command ran, output and the model's answer shown |
| a call rejected | `failed` tool call, the model said it was rejected, the file was not created |
| allow always | later calls ran without a question; `ctrl+o` showed mode `yolo`; switching back to `confirm` there worked |
| cancel (Esc) | before the reply began: `Cancelled`; with a permission request open: the request closed, `Cancelled`; during `sleep 60`: `Command aborted`, no `sleep` left behind |
| Enter (steer) and Tab (queue) while a command ran | the steer was taken after the command (`delivery: steer`), the queued one after the turn (`delivery: queue`), in order, each with its own `messageId` |
| `ctrl+o` thinking | levels listed, `medium` set and shown; a later prompt worked (not checked what was sent to the server) |
| `ctrl+r`, after quitting acptui and starting it again | the list showed the sessions of the directory; the chosen one replayed its history, and the model knew the earlier turns |
| `/compact` | worked; found a defect (below) |
| rate limit (429 from the first model tried) | the retries were shown as notices, then the turn ended with an error |
| stderr | empty in every run; the traffic checked with the schema validator: 0 invalid of 83 and 265 messages in the two longest runs, no `error` response in them |

Found and fixed: `/compact` with nothing to compact sent a finished `compaction_update` (with no start); now a `notice`.

Not checked: Alt+z (withdraw), which tmux could not deliver to acptui; a cancel during the retry wait; `ctrl+l` log and the sidebar; several tabs; a model that really thinks (the reasoning of this one was a short line); a session started while another is open (only in `acp_tests`). After a cancel before any reply, the user message stays in the history, so the next answer covers it as well (as in the terminal).

Again by hand, with a local llama-server (Qwen3-Coder-30B-A3B, Q3_K_L): read inside the directory unasked, bash allowed, an edit rejected twice (the model tried again), Esc with the question open, quitting and `ctrl+r` with the history replayed, allow always (mode `yolo`), Enter-steer and Tab-queue during `sleep 15`, mode and thinking in `ctrl+o`, Esc during a long reply (no chunk after the cancel, the server's slot free). stderr was empty; 171 and 337 messages of the two runs passed acptui's own v2 models, with no error response. Found and fixed: a rejection without a message told the model "...with the following message: " and nothing after it; the thinking levels now each have a description. Alt+z still could not be sent through tmux, and the command palette has no entry for it. Then fixed: a `write` over an existing file was shown as lines added only. The session now reads what is at the path (on the thread pool, before the call is asked about or run; at most 256 KiB of text) and gives it to the view: ACP sends `add` for a new file, `modify` with the old lines as `-` and the new as `+` for a text file, and `modify` with the new text and a note "Overwrites an existing file (N bytes)" for one that is too big, unreadable or binary; the terminal preview says "new file" or "overwrites an existing file (N lines)". Only regular files are opened (a FIFO, a device or `/proc/self/fd/0` is not read), also in yolo mode. A cancel while the file is read asks nothing (shown in a session test that holds the read open; not shown through ACP, whose program runs as a separate process, so the ACP marking of the call as not run is untested). Tested with the mock model; not tried again with acptui.

## The context window from the server, 2026-12-19

The window was 128000 unless `--context-window` said otherwise, whatever the model. Now the program asks the server once at its start (at most 3 seconds): llama-server's `/props` (`default_generation_settings.n_ctx`, the window of one slot) or OpenRouter's entry of the model (`context_length`). That is the request that already read the thinking levels, so `ReasoningEfforts` became `ModelInfo` (`values` with `values_known`, and `context_window`), and `FetchReasoningEfforts()` became `FetchModelInfo()`. A server that does not say leaves 128000; the option and `MINISWE_CONTEXT_WINDOW` win. The room kept for the reply is at most a quarter of a window that the server reported. Tested: unit tests of the parsing (both servers, values that are not a window), `AcpContextWindowComesFromTheServer` (server, default, option), and all twelve test programs in Release. By hand against a llama-server with 262144: the terminal header showed 262k. The mock server of the integration tests now answers a GET with 404 instead of using up a scripted reply, and the terminal tests count chat requests only. Not run in Debug or with the sanitizers.

## Foundation v0.2.1, 2026-12-17

The package now exports its ICU include directories, so `CMakeLists.txt` no longer adds one. `release.yml` still had the v0.1.1 hashes; all three workflows now have those of v0.2.1. From new build directories all twelve test programs passed in Release. In Debug `TerminalUiSuspendAndContinue` timed out once waiting for the program to end; `terminal_ui_tests` then passed five times in a row.

An existing build directory keeps v0.2.0 in its cache: delete it, or configure with `-DFOUNDATION_VERSION=v0.2.1` and a new package.

## Directories of the harnesses, 2026-12-14

`agent/` and `pi/` became `harness/mini/` and `harness/pi/`, and what both use moved to `harness/common/` ([ADR 0006](docs/adr/0006-harness-directories.md)). No change in behaviour. All ten test programs passed in Debug, and from a clean clone in Release, ASan and UBSan. Afterwards `cli/terminal_ui` was renamed to `cli/pi_terminal_ui`; all passed again in Release and Debug.

## Foundation v0.2.0, 2026-12-14

It brings ICU with its data inside the library. All ten test programs passed in Debug, and from a clean clone in Release, ASan and UBSan. `miniswe` grew from 13.8 to 25.4 MB stripped, the packed release from 6.5 to 11.5 MB, most of it ICU's data (10.8 MB); it still needs only glibc 2.17. The CI workflows have the new hashes but have not run.

`edit` of the pi harness now compares text in Unicode NFKC, as pi does. Against pi's own function on all code points and 200000 random strings, the only differences were a trailing U+1680, U+2028, U+2029 or U+FEFF, which pi removes from the end of a line and this does not, and U+A7F1, which is newer than the Unicode tables of the Node used.

An existing build directory keeps v0.1.1 in its cache and no longer compiles: delete it and configure again. The package does not export the include directory of its ICU headers, so `CMakeLists.txt` adds it; without that they pick up the sysroot's ICU 67 and fail to link.

## The pi harness, 2026-12-12

Same host as below. All eight test programs passed in Release, Debug (DCHECKs), ASan with leak detection and UBSan:

| Program | Cases |
| --- | --- |
| `pi_unittests` | 47 |
| `pi_integration_tests` (tools, agent loop, session, compaction) | 90 |
| the six earlier programs | 17, 20, 19, 43, 38, 31 |

Sanitizers do not instrument the prebuilt Foundation. `pi_integration_tests` also passed 24 runs, eight at once, in Release and in ASan. The `miniswe --harness=pi` program was driven by a script through a pseudo-terminal against a local scripted model: context file, streamed reply, read, approval of bash and edit, rejection, `/y`, Ctrl+C during a command and return to the prompt, a second message, quitting, trajectory. That script is not part of the repository. The numbers of this paragraph are from before compaction was added.

With compaction: `pi_integration_tests` passed 24 runs, eight at once, in Release. Another script drove the program in a pseudo-terminal: an automatic compaction, `/compact` with a focus, nothing to compact, Ctrl+C during a summary, and the conversation going on after each.

The token estimate was compared with seven tokenizers on 125 samples (median error 11%; more than 25% too low in 4%) with a Python prototype. The C++ version counts the same as the prototype within 1.5% on files of this repository and on texts in 12 languages, except Hindi (33% lower) and Thai (15% lower), where it does not split words at combining marks; against the tokenizers that is no worse.

Live, 2026-12-13, free models on OpenRouter, `--yolo` inside a bubblewrap sandbox on a copy of this repository:

| Model | Window given | What happened |
| --- | --- | --- |
| `nvidia/nemotron-3-ultra-550b-a55b:free` | 40000 | automatic compaction, about 26445 -> 15999 tokens; wrote and edited a small script |
| `meta/muse-ember-1.1:free` | 128000 | `/compact` with a focus, 35052 -> 14660; found and fixed a one-line bug |
| `recursive/flint-v1.1:free` | 1000000 (really 262144) | refused as too large, compacted 332507 -> 102489, sent again, finished with the right answer |

After each compaction the model still knew two rules from the first message and the files read. The next request had, by the provider's count, 15350, 12836 and 104991 tokens. One summary named functions that do not exist: as in pi, the summarizer sees only the first 2000 characters of a tool result. The runs found one bug, fixed since: an extra blank line when a streamed piece ended with a newline. It is fixed.

A review of the pi code by `meta/muse-ember-1.1:free`, checked by hand, found three more defects, now fixed: the file tools cut a path at a NUL byte and so changed another file; `read` gave a self-contradicting size for a long first line that is not UTF-8; a command ended by the environment's default deadline was reported as timed out after 0 seconds. All eight test programs passed after these fixes in Release, Debug, ASan and UBSan. A second pass over the loop and session, and a review by a local Qwen4-35B-A3B, found two more, also fixed and tested in Release: `max_parallel_tools` of 0 hung, and `edit` dropped one of two replacements when `edits` was an object and another stood beside it.

With saved conversations (2026-12-13): all eight test programs passed in Release, Debug, ASan and UBSan. A script drove the program in a pseudo-terminal against a local scripted model: `SIGKILL` during a command, then `--continue`, where the command had run once and the model got the note about it; a second program refused; `--resume`, `--session` from another directory, `/new`, `--no-session`; a damaged file, a missing directory and wrong options refused. Not tried with a live model or after a power cut.

With the interactive terminal (2026-12-13): all ten test programs passed in Release, Debug, ASan and UBSan, among them `terminal_unittests` (39 cases) and `terminal_ui_tests` (33, the real program in a pseudo-terminal). By hand in tmux with a local Qwen4-35B-A3B, sandboxed: a small fix with approval, rejection by text, `/y`, two changes of the window size with no line lost or doubled, Ctrl+Z and `fg`, `--continue`, a pasted text of several lines in Chinese, a long paste, Ctrl+D. Not tried: other terminals (so Shift+Enter only in tests), SSH, a terminal that cuts lines on a resize (only a model of one), screen readers.

With the menu of slash commands (2026-12-14): all ten test programs passed in Debug, and from a clean clone in Release, ASan and UBSan, among them `terminal_unittests` (49 cases), `pi_unittests` (51), `pi_integration_tests` (136) and `terminal_ui_tests` (45). By hand in tmux with a local Qwen4-35B-A3B on llama-server, sandboxed: the menu, the levels the server offers, `/thinking low`, a command whose output has Windows line ends, `/new`, `/resume` to the first conversation (the model knew the word from it) and back, `/session`, an unknown `/name`, `/quit`. The levels of OpenRouter were tested only with replies of its format from a mock server.

Not verified: long realistic tasks, overflow errors of providers other than OpenRouter (their texts are taken from pi), the limit prompts on a real terminal, CI, coverage.

The environment gained `CommandRequest::stream_only`; `DefaultAgent`'s history helpers moved to `agent/chat_history` without a change in behaviour.

## Milestone 3, 2026-12-06

Same host as below.

| Build | agent_unittests | agent_integration_tests | M1 and M2 tests |
| --- | --- | --- | --- |
| Release | 14/14 | 20/20 | pass |
| Debug (DCHECKs) | 14/14 | 20/20 | pass |
| ASan with leak detection | 14/14 | 20/20 | pass |
| UBSan | 14/14 | 20/20 | pass |

Sanitizers do not instrument the prebuilt Foundation. The agent integration program also passed 24 runs executed in parallel. The `miniswe` binary was driven by a script through a pseudo-terminal and pipes against a local scripted model: confirm, reject, Ctrl+C at a prompt and during a command, end of input, control characters, a non-ASCII task, step limit, usage error. That script is not part of the repository. The line editor was also checked by hand in tmux: cursor movement, insertion and erasing in CJK text, also across wrapped lines, and terminal settings after Ctrl+C. Resizing the window while typing can garble the display (the text entered is unaffected).

Live: the owner ran `miniswe` interactively with `stealth/tinsel-alpha` on OpenRouter on a one-line bug; the shown output has the fixed file, the passing test, the submission and a follow-up task. One free model and one trivial task only.

Not verified: whether models solve realistic tasks with these prompts, a non-zero `usage.cost` in the agent, the limit prompts on a real terminal, upstream's trajectory viewer, other distributions.

### Agent loop compared with the Python original (Release, mock model on localhost)

200 steps of `echo hello`, machine not idle. These numbers can be reproduced with `bench/agent_loop_bench.py` ([bench/README.md](bench/README.md)). "Turn" is measured by the server from sending a reply to receiving the next request. C++ is the `miniswe` program (printing to /dev/null); Python calls `DefaultAgent` without printing.

| | C++ | Python, `OpenRouterModel` | Python, `LitellmModel` |
| --- | --- | --- | --- |
| process start to end of a 1-step run | 19 ms | 153 ms | 2007 ms |
| turn p50, tmpfs | 2.6-2.7 ms | 3.6-3.8 ms | 6.7 ms |
| turn p50, last 20 of 200 steps | 3.9-4.0 ms | 3.9-4.0 ms | 7.9 ms |
| turn p50, btrfs | 2.7 ms | 3.6 ms | not measured |
| peak RSS | 21 MB | 46 MB | 281 MB |

Before the trajectory write dropped `fsync`, the C++ turn on btrfs was 5.9 ms (201 syncs, 0.53 s in total); upstream does not sync. C++ turn time grew with the history. Timing the parts showed that most of the growth was saving: cloning and re-serializing the whole history each step (0.2 ms in the first 20 steps, 1.8 ms in the last 20), then request encoding (0.1 to 0.7 ms). Each message is now serialized once and cached.

A later run on tmpfs added [pi](https://github.com/earendil-works/pi) 1.8.0 (Node 24), a different agent rather than a port: it streams, appends to a session log and sends its own prompt. Print mode, bash tool only, extensions and context files off: 1-step run 183 ms, turn p50 4.6 ms (4.3 first 20, 5.4 last 20), 200 steps 1.15 s, peak RSS 206 MB. C++ in the same run: 15 ms, 2.9 ms, 0.61 s, 21 MB.

The run quoted in the README, with that cache (installed as `bench/README.md` says, 5 rounds, load 3.6): C++ / Python direct HTTP / Python LiteLLM / pi, 1-step run 14 / 148 / 1969 / 180 ms; 200 steps 0.45 / 0.97 / 3.33 / 1.17 s; turn p50 2.0 / 3.9 / 6.6 / 4.6 ms (last 20: 2.5 / 4.4 / 7.6 / 5.9); CPU 0.39 / 0.87 / 3.30 / 1.54 s; peak RSS 22 / 46 / 281 / 209 MB. The tables above are from before the cache.

With Codex CLI 0.174.0 added to the script (5 rounds, load 3.4; non-login shell, unneeded features off): sandboxed / sandbox off, 1-step run 118 / 86 ms; 200 steps 7.59 / 3.77 s; turn p50 37.2 / 17.4 ms; CPU 7.44 / 3.33 s; peak RSS 153 / 155 MB. C++ in the same run: 15 ms, 0.44 s, 1.9 ms, 0.39 s, 23 MB. The sandbox was turned off only with the owner's permission. Where Codex's remaining time per step goes was not analyzed. These are the README's current numbers.

## Terminal colors, 2026-12-07

Colors and rules added (`terminal/style.h`, `cli/view.h`); `InteractiveAgent` now reports what to show (`agent::Display`) instead of formatted text. Tests passed in Release, Debug, ASan and UBSan. In a pseudo-terminal against a local mock model: colors and a rule of the terminal's width appeared, line editing worked after a colored prompt, an escape sequence in the model's reply stayed visible as text, and `NO_COLOR=1` gave no color codes.

## Coverage, 2026-12-07

`tools/coverage.sh` run locally: all tests passed; line coverage of `src/` 90.0% (3778 lines, 378 missed). `cli/miniswe_main.cc` is 0%: no test starts the program. llvm-cov reported 27 functions with mismatched data. The SonarQube workflow now runs it and excludes `bench/` from analysis; the workflow has not run yet.

## Portability and releases, 2026-12-07

The Release `miniswe` needs only glibc (>= 2.17), libm, libdl, libpthread and libgcc_s; libc++ is linked statically. In containers on a 7.2 kernel it ran a command and made an HTTPS request on CentOS 7, Ubuntu 18.04 and Debian 12; it does not start on Alpine (musl). Without a system CA store, public HTTPS still verified (an error line is logged) and a self-signed certificate was rejected. Old kernels were not tested.

Fixed: an invalid certificate was reported as a network error (`ERR_ABORTED`) and therefore retried; it is now a TLS error, with a test.

`.github/workflows/release.yml` publishes a binary when a `v*` tag is pushed. `tools/package-release.sh` was run locally and its output started on CentOS 7; the workflow itself has not run. The repository is under the MIT License (`LICENSE`).

## Milestone 2, 2026-12-06

Host: Intel Core Ultra 7 270K Plus (24 threads), 125 GiB RAM, Fedora 44, kernel 7.2.11. Foundation release v0.1.1, CMake + Ninja.

### Tests (all run on this host)

| Build | environment_unittests | environment_integration_tests | chat client tests |
| --- | --- | --- | --- |
| Release | 19/19 | 41/41 | 38/38, 30/30 |
| Debug (DCHECKs) | 19/19 | 41/41 | 38/38, 30/30 |
| ASan with leak detection | 19/19 | 41/41 | not rebuilt this way |
| UBSan | 19/19 | 41/41 | not rebuilt this way |

The final Release run was configured in an empty build directory and downloaded the v0.1.1 package and snapshot from GitHub. ASan/UBSan instrument this repository's code and tests, **not** the prebuilt Foundation libraries. ThreadSanitizer was not run. The integration program passed 10 consecutive runs and 24 runs executed six at a time.

Sanitizer configure line: `-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY -DCMAKE_CXX_FLAGS="-fsanitize=address" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address -fuse-ld=lld"` (same with `undefined`).

### Measurements (Release, `environment_bench`, machine not idle: load average about 3)

| Workload | p50 | p95 | rate |
| --- | --- | --- | --- |
| `:` sequential, n=500 | 0.69 ms | 0.88 ms | 1384/s |
| `echo hello` sequential | 0.75 ms | 0.95 ms | 1300/s |
| `ls / >/dev/null` sequential | 1.46 ms | 1.77 ms | 672/s |
| `:` 1 in flight, n=1000 | 0.86 ms | 1.05 ms | 1148/s |
| 8 in flight | 1.01 ms | 1.57 ms | 6267/s |
| 32 in flight | 3.81 ms | 6.52 ms | 5011/s |
| 64 in flight | 10.75 ms | 14.84 ms | 3972/s |

- Draining 1 GB with 1 MiB captured: 0.22 s (about 4.6 GB/s); peak RSS 4.8 -> 5.7 MB.
- Capturing 200 MB completely: 0.22 s.
- 2 ms timer lateness while 8 commands emit 100 MB each: p50 0.01 ms, max 3.95 ms (n=90).
- Cancel to completion: p50 0.43 ms; for a command ignoring SIGTERM with a 200 ms grace, 200.65 ms.
- Open descriptors: 8 before, 8 after.

Python 3.13 `subprocess.run` of the same Bash command line (own process group, same variables): p50 0.54 / 0.58 / 1.33 ms for the three sequential workloads, so **this implementation is not faster than Python** per command; it is about 0.15 ms slower. The cause was not investigated.

### Not verified
Kernels without `pidfd` (the fallback is exercised only by forcing it), a process stuck in uninterruptible sleep (`kill_wait` path), pipe or fork failure under resource exhaustion, non-UTF-8 locales, other distributions, a fresh-machine build, CI.

## Milestone 1
38 unit and 30 integration tests; also passed under ASan and UBSan in a GN build made before this repository moved to CMake. Live runs against OpenRouter (completion, streaming, tool call round trip, cancellation). Not verified: OpenAI, vLLM, llama.cpp, Ollama endpoints, TLS failure cases.
