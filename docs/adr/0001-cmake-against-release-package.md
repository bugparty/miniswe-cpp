# ADR 0001: build with CMake against the Foundation release package

Date: 2026-12-06. Status: accepted.

## Context
The roadmap (sections 17 and 18) assumes a GN tree with the Foundation under `third_party/`. MiniSWE++ was first developed inside the Foundation's own repository, which mixed two projects. The project owner asked for the Foundation to be removed from this repository.

## Decision
This repository holds only MiniSWE++. It builds with CMake and Ninja against a published Chromium Foundation release package (pinned Clang and sysroot); the first configure downloads it.

## Alternatives
- A GN tree with the Foundation vendored or fetched: matches the roadmap, but every build compiles Chromium sources and the repository carries Foundation machinery.
- A git submodule of the Foundation repository: same build cost.

## Consequences
- A build takes seconds instead of compiling the Foundation.
- Only what the package exports is available. Test-only Chromium sources (`net/server`) are taken from the release's source snapshot.
- Sanitizers instrument this repository's code, not the Foundation.
- Changing the Foundation means publishing a new release first.
- `ROADMAP.md` sections 17 and 18 still describe GN; changing them needs the owner's approval.
