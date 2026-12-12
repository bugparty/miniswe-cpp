# pi Harness Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `miniswe --harness=pi`: a C++ port of pi's agent loop with its read, bash, edit and write tools.

**Architecture:** A new library `pi` (`src/miniswe/pi/`) beside `agent`. `pi::Agent` runs the loop over `ChatCompletionClient` and a list of `pi::Tool`s; `pi::Session` adds approval and the conversation with the user. Message conversion, retry classification and the trajectory writer move out of `default_agent.cc` so both agents share them.

**Tech Stack:** C++ with the Chromium Foundation, CMake, the test harness in `tests/test_util.h`.

**Spec:** [2026-12-12-pi-harness-design.md](../specs/2026-12-12-pi-harness-design.md). Upstream sources: pi v1.8.0.

## Global Constraints

- Chromium style, no exceptions, no RTTI, no new dependencies.
- Never block the event loop; completion callbacks run exactly once and never synchronously (except from a destructor).
- No tool runs without approval or yolo; an `Agent` without an approval callback blocks every call.
- `DefaultAgent` and `InteractiveAgent` keep their behaviour; their tests pass unchanged.
- Result texts are upstream's. Limits: 2000 lines, 50 KB, 16 parallel tools, 3 retries after 2, 4, 8 s.
- Owner's uncommitted changes (`CMakeLists.txt` debug flag, `docs/testing.md`, `default_agent.h`, `template_renderer.cc`, two files in `tools/`) are not part of these commits.

## Review Focus

1. `read` or `edit` on a FIFO or device: an error, not a hang (task 2).
2. A file with invalid UTF-8: `edit` keeps the other bytes; `read` still gives valid JSON text (tasks 1, 2).
3. A command that prints without end: memory stays bounded, the saved file stops at its limit (task 2).
4. Ctrl+C while a call waits for approval or a file is being written: every call still gets one result (task 3).
5. A cost limit reached in a long conversation: the user can raise it and go on (task 4).

### Task 1: Text functions

**Files:** create `src/miniswe/pi/tools/{truncate,edit_diff,path_utils,output_accumulator}.{h,cc}`, `tests/unit/pi_unittest.cc`; modify `CMakeLists.txt` (library `pi`, test `pi_unittests`).

**Interfaces, produces:**
- `std::string ToValidUtf8(std::string_view)`, `std::string FormatSize(uint64_t)`, `Truncation TruncateHead/TruncateTail(std::string_view, size_t max_lines = kMaxLines, size_t max_bytes = kMaxBytes)`
- `base::expected<std::string, std::string> ApplyEdits(std::string_view original, const std::vector<Edit>&, const std::string& path)`: the new file content, or upstream's message
- `base::FilePath ResolveToCwd(const std::string& path, const base::FilePath& cwd, const std::string& home)`
- `class OutputAccumulator { void Append(std::string_view); Snapshot Finish() const; bool truncated() const; }` keeping at most 4 times the byte limit

- [ ] Write tests: upstream's truncation cases, every fuzzy, CRLF, BOM and seam case of `tools.test.ts` (3000 random mixed line endings included), invalid UTF-8 kept by an edit, fullwidth punctuation.
- [ ] Run `pi_unittests`: does not build.
- [ ] Implement; tests pass; commit.

### Task 2: Tools

**Files:** create `src/miniswe/pi/tool.{h,cc}` and `src/miniswe/pi/tools/{bash_tool,file_tools}.{h,cc}`, `tests/integration/pi_integration_test.cc`.

**Interfaces, produces:**
- `struct ToolResult { std::string text; bool is_error; }`
- `class Tool { definition(); snippet(); guidelines(); PrepareArguments(DictValue); unique_ptr<ToolExecution> Execute(DictValue, UpdateCallback, ResultCallback); }`, `class ToolExecution { void Cancel(); }`
- `base::expected<base::DictValue, std::string> ValidateArguments(const openai::ToolDefinition&, const std::string& json, Tool*)` with upstream's coercions (`"42"` to a number, null for an optional, one value for an array)
- `std::vector<std::unique_ptr<Tool>> CreateCodingTools(environment::Environment*, environment::CommandRequest)`

- [ ] Write tests: read (range, continuation notices, offset past the end, image, missing, FIFO, invalid UTF-8), write (parent directories, result), edit (several, failure leaves the file alone, ENOENT, EACCES, legacy arguments), bash (exit code, timeout, stderr, truncation with a full-output file of mode 0600, cancel, missing directory, bounded saved output).
- [ ] Run: fail. Implement; pass; commit.

### Task 3: Agent

**Files:** create `src/miniswe/agent/chat_history.{h,cc}` (moved from `default_agent.cc`), `src/miniswe/pi/agent.{h,cc}`, `src/miniswe/pi/system_prompt.{h,cc}`; modify `default_agent.cc`.

**Interfaces, produces:**
- `pi::Agent(client, model, tools, AgentConfig, ApproveCallback, EventCallback)`; `Prompt(text, done)`, `Continue(done)`, `Steer(text)`, `FollowUp(text)`, `Abort()`, `SetLimits(steps, cost)`
- `std::string BuildSystemPrompt(tools, context_files, cwd)`, `ContextFiles LoadContextFiles(cwd, global_directory)`

- [ ] Move the shared helpers; the existing agent tests pass unchanged; commit.
- [ ] Write tests: tool round trip, results in call order with parallel execution, one failed call beside good ones, unknown tool, invalid arguments, truncated reply runs nothing, steering after a batch, follow-up before the end, one queued message at a time, abort in a request, in a tool, in an approval, rejection text, no approval callback blocks, more than 16 calls, retries and no retry on 401, limits, destruction while running, partial replies not sent back, prompt sections and context file order.
- [ ] Run: fail. Implement; pass; commit.

### Task 4: Session and command line

**Files:** create `src/miniswe/pi/session.{h,cc}`; modify `src/miniswe/cli/miniswe_main.cc`.

**Interfaces, produces:** `pi::Session(client, environment, model, command, AgentConfig, SessionOptions, agent::UserIO)`; `Run(task, done)`, `Interrupt()`, `Cancel()`.

- [ ] Write tests: Enter runs, text rejects, `/y` stops asking, end of input never approves and ends the run, yolo does not ask, `read` inside, outside and through a link, next message keeps the history, Ctrl+C returns to the prompt, raising limits, control characters made visible.
- [ ] Run: fail. Implement; pass.
- [ ] Drive the real program in a pseudo-terminal against a local scripted model; commit.

### Task 5: Documents and verification

- [ ] `docs/pi.md`, ADR 0004, `ROADMAP.md`, `PLAN.md`, `STATUS.md`, `README.md`, `docs/architecture.md`, `docs/testing.md`, `THIRD_PARTY_NOTICES.md`.
- [ ] All tests in Release, Debug, ASan and UBSan; record only what ran.
- [ ] Review the whole branch diff; commit.
