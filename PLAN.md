# Plan

The product roadmap is [ROADMAP.md](ROADMAP.md) (M0-M10).

**Authorized milestone: none at the moment.** M2 is implemented and in review (pull request #1). M3 starts only when the owner authorizes it; its tasks, decisions, tests and acceptance criteria will be written here then.

| Milestone | State |
| --- | --- |
| M0 Chromium Foundation | Done, in https://github.com/bugparty/chromium-foundation |
| M1 Chat Completions client | Done |
| M2 Execution environment | Done, in review |
| M3 Core agent runtime | Next; not started |
| M4-M10 | Not started |

## Where this repository differs from the roadmap

- Build: CMake + Ninja against the Foundation **release package**, not a GN tree (roadmap sections 17 and 18). The Foundation is not vendored under `third_party/`.
- Layout: sources are under `src/miniswe/`.
- See [ADR 0001](docs/adr/0001-cmake-against-release-package.md). No `LICENSE` yet; no CI; no release tags.

## M3 preparation

Reference implementation for prompts and completion semantics: SWE-agent/mini-swe-agent, local copy in `references/` at commit `04d809ceab9df28f9adaed044884180159172930` (2026-09-03). It has not been studied yet.
