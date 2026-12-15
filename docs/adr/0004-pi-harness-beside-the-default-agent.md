# ADR 0004: A port of pi's harness beside the default agent

## Context
The owner asked for pi's agent harness in C++ (2026-12-12). It differs from mini-SWE-agent in its tools, in how a run ends, in error handling and in running calls in parallel. The roadmap asked for Bash as the only tool until evaluation shows a benefit.

## Decision
A separate library, `src/miniswe/pi/`, selected with `miniswe --harness=pi`. The default agent keeps its behaviour. The two share the model client, `LocalEnvironment` and the history helpers in `agent/chat_history`. The file tools act on the local machine directly. Without an approval callback the pi agent runs nothing. `CommandRequest` gained `stream_only`, so that the end of any amount of output can be shown.

## Alternatives
- Generalize `DefaultAgent`: nearly every method would branch, and neither port could be compared with its original.
- A separate program: a second copy of the options and terminal handling.
- pi's loop with Bash only: keeps the roadmap's rule but does not behave like pi.

## Consequences
The Bash-only rule now holds for the default harness alone, by the owner's authorization. Some code is similar in both agents (request, limits, approval prompt). Isolated environments (M6) would need a file interface for `read`, `edit` and `write`.
