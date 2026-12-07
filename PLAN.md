# Plan

## Milestone 0: Chromium Foundation
Done; lives in https://github.com/bugparty/chromium-foundation (this repository uses its release package).

## Milestone 1: Chat Completions client
Done. See docs/api.md.

## Milestone 2: asynchronous Bash execution environment
- [x] A. Inspect Foundation process APIs and runtime conventions.
- [x] B. Request/result types, interface, launch, working directory, exit status, `bash_cli`.
- [x] C. Separate nonblocking stdout/stderr, incremental delivery, capture limits.
- [x] D. Process groups, timeout, cancellation, escalation, bounded drain, reaping.
- [x] E. Concurrency limit, environment allowlist, descriptor inheritance, destruction races.
- [x] F. Unit and integration tests, sanitizers, measurements, docs.

The spec asks for GN targets; this repository builds with CMake against the release package, so the targets are CMake targets of the same names.

## Milestone 3: agent runtime
Not started.
