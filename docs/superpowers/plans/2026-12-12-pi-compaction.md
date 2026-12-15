# Pi Compaction Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** a conversation of the pi harness goes on when the model's context window fills up.

**Architecture:** pure functions decide what to summarize and how; `pi::Agent` runs the summary requests and appends a record to its append-only history; the request is built from the last record.

**Tech Stack:** C++ on the Foundation; no new dependency.

**Spec:** [2026-12-12-pi-compaction-design.md](../specs/2026-12-12-pi-compaction-design.md)

## Global Constraints

- Window 128000, reserve 16384, keep 20000, output limit 16384; tool results in a summary request at most 2000 characters.
- Prompts and wrappers are pi's texts, unchanged.
- A failed or stopped compaction changes nothing in what is sent.
- The `mini` harness does not change.

## Review Focus

1. Overflow reported inside a 200 stream: one compaction, no ordinary retries (task 2).
2. Cost limit reached: no summary request is sent (task 2).
3. Usage reported before a compaction must not trigger the next one (task 1).
4. Ctrl+C during the summary, also while it waits to retry: the history is as before (task 2).
5. A follow-up queued while a compaction runs is still delivered (task 2).

### Task 1: Pure functions

**Files:** create `src/miniswe/pi/compaction.{h,cc}`; test `tests/unit/pi_unittest.cc`.

**Produces:** `EstimateTokens(text)`, `EstimateContext(messages)`, `PrepareCompaction(messages, keep_recent)`, `HistoryPrompt(...)`, `TurnPrefixPrompt(...)`, `FileLists(...)`, `VisibleMessages(messages)`, `IsContextOverflow(error)`.

- [x] Tests: estimates, cut never at a tool result, split turn, second compaction, stale usage, serialization, file lists, pi's overflow examples and exclusions.
- [x] Implement, pass, commit.

### Task 2: Agent

**Files:** modify `src/miniswe/pi/agent.{h,cc}`; test `tests/integration/pi_agent_test.cc`.

**Produces:** `AgentConfig::compaction`, `Agent::Compact(focus, done)`, events `kCompactionStart` and `kCompactionEnd`.

- [x] Tests: threshold, messages sent afterwards, recovery once and only once, the Review Focus, failed summaries, manual, trajectory.
- [x] Implement, pass, commit.

### Task 3: Session and options

**Files:** modify `src/miniswe/pi/session.{h,cc}`, `src/miniswe/cli/miniswe_main.cc`; test `tests/integration/pi_session_test.cc`.

- [x] Tests: `/compact` with and without a focus, nothing to compact, Ctrl+C.
- [x] Implement `--context-window`, `MINISWE_CONTEXT_WINDOW`, `--no-compaction`; drive the program in a pseudo-terminal; commit.

### Task 4: Documents and verification

- [x] `docs/pi.md`, `STATUS.md`, `README.md` if needed; Release, Debug, ASan, UBSan; commit.
