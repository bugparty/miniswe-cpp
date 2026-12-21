# ADR 0008: Coroutines for the agent loops

## Context
The logic of an agent is a short sequence: ask the model, ask the user, run the commands, go round again. In the code it was cut into callbacks, and the state between two callbacks lived in members. `mini::DefaultAgent` needed eleven members only for that. Chromium's style guide bans coroutines until they fit Chrome's task scheduling. Windows does not concern this repository. Folly coroutines would bring a second event loop, exceptions, RTTI and Boost.

## Decision
A thin coroutine layer in `src/miniswe/async/` (`Task`, `StopSignal`, `AwaitResult`, `AwaitAnswer`, `AwaitUserAnswer`, `Sleep`, `AwaitAll`) over the Foundation we already have. The sequential logic of the harnesses uses it. Public interfaces keep callbacks. HTTP, SSE, processes, the terminal and the ACP connection stay state machines. Approving the design of 2026-12-20 approves this exception to "Chromium style" in `AGENTS.md`. Step 1 rewrote `mini::DefaultAgent` and `mini::InteractiveAgent`. Step 2 rewrote `pi::Agent`. `pi::Session` is unchanged.

Rules: coroutine parameters by value or as pointers to objects that outlive the owner; no coroutine lambda with captures; a plain lambda passed as `start` names every capture, and is not `[&]` or `[=]`; the frame is destroyed only while suspended and while the members it uses are alive. A model result, a command result, a timer or a pi approval resumes from a posted task. A mini user answer resumes at once, so that Enter followed by Ctrl+C still sees the command that Enter started. `waiting()` stays true after a result arrives until the coroutine consumes it.

## Alternatives
- Folly coroutines, with or without Proxygen: a mature `Task`, but a second runtime and a rewrite of the I/O code.
- Callbacks with one explicit state enum per class: no new language feature, but the sequence stays cut up.

## Consequences
The mini loop and `pi::Agent` read from top to bottom. Stack traces show the coroutine that runs, not who awaits it. Lifetime mistakes are a new kind of bug; ASan and the ownership rules are the check. `Abort()` still invalidates the approval reply the session holds, so a read or write check that finishes later asks nothing. `pi::Session` is unchanged until a later step.
