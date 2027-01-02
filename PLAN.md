# Plan

The product roadmap is [ROADMAP.md](ROADMAP.md) (M0-M10).

**Authorized milestone: M3, port mini-SWE-agent** (owner's specification of 2026-12-06, summarized in roadmap section 8). Implemented; awaiting review. Do not start M4.

**Also authorized (2026-12-12): a port of pi's agent harness**, outside the milestone list ([design](docs/superpowers/specs/2026-12-12-pi-harness-design.md), [plan](docs/superpowers/plans/2026-12-12-pi-harness.md), [ADR 0004](docs/adr/0004-pi-harness-beside-the-default-agent.md)). Core harness only. Context compaction was added on the same day ([design](docs/superpowers/specs/2026-12-12-pi-compaction-design.md), [plan](docs/superpowers/plans/2026-12-12-pi-compaction.md)), and saving and resuming conversations on 2026-12-13 ([design](docs/superpowers/specs/2026-12-13-pi-sessions-design.md), [plan](docs/superpowers/plans/2026-12-13-pi-sessions.md)), as was an interactive terminal ([design](docs/superpowers/specs/2026-12-13-pi-terminal-ui-design.md), [plan](docs/superpowers/plans/2026-12-13-pi-terminal-ui.md), [ADR 0005](docs/adr/0005-own-terminal-code.md)). A menu of slash commands with `/resume`, `/session` and `/thinking` followed on 2026-12-14 ([design](docs/superpowers/specs/2026-12-14-pi-slash-commands-design.md), [plan](docs/superpowers/plans/2026-12-14-pi-slash-commands.md)), and the pi harness as an ACP v2 agent on 2026-12-15 ([design](docs/superpowers/specs/2026-12-14-pi-acp-design.md), [plan](docs/superpowers/plans/2026-12-15-pi-acp.md), [ADR 0007](docs/adr/0007-acp-v2-and-the-session-view.md)). Skills of the pi harness were added on 2026-12-23 ([design](docs/superpowers/specs/2026-12-23-pi-skills-design.md)). Implemented; awaiting review.

| Milestone | State |
| --- | --- |
| M0 Chromium Foundation | Done, in https://github.com/bugparty/chromium-foundation |
| M1 Chat Completions client | Done |
| M2 Execution environment | Done, in review (pull request #1) |
| M3 mini-SWE-agent port | Implemented with mock-model tests; one small live run; in review |
| M4-M10 | Not started; M4 and M5 overlap with M3 and need re-scoping first |

## M3

Direction: translate the Python directly; no agent framework ([ADR 0002](docs/adr/0002-direct-port-of-mini-swe-agent.md)). Reference: mini-swe-agent commit `04d809ceab9df28f9adaed044884180159172930`.

- [x] `DefaultAgent`, upstream tool-call, observation and submission semantics
- [x] `InteractiveAgent` and the `miniswe` CLI
- [x] Trajectory file
- [x] Mock-model tests, including fixing a bug in a test repository
- [x] A run with a live model (by the owner, one trivial bug)

## Where this repository differs from the roadmap

- Build: CMake + Ninja against the Foundation **release package**, not a GN tree (roadmap sections 17 and 18). The Foundation is not vendored under `third_party/`.
- Layout: sources are under `src/miniswe/`.
- See [ADR 0001](docs/adr/0001-cmake-against-release-package.md). No `LICENSE` yet; no release tags.
