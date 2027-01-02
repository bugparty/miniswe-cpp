# Instructions for coding agents

Read `ROADMAP.md`, `PLAN.md` and `STATUS.md` before changing anything.

## Milestone authorization
Implement only the milestone the project owner explicitly authorized. When it is done, update the documents, report, and stop. Do not start the next one. Change major objectives in `ROADMAP.md` only with the owner's approval.

## Build and test
```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release     # Debug enables DCHECKs
cmake --build build
ctest --test-dir build --output-on-failure
```
Builds run on Linux x86-64 only; the first configure downloads the Foundation package. `-DFOUNDATION_ARCH=aarch64`, in a build directory of its own, cross-compiles for arm64 ([testing](docs/testing.md#arm64)). Sanitizers: add `-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY -DCMAKE_CXX_FLAGS="-fsanitize=address" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address -fuse-ld=lld"` (or `undefined`).

## Coding conventions
- Chromium style and the C++ standard the package's flags select. No exceptions, no RTTI.
- Coroutines are allowed only in `src/miniswe/async/` and in `harness/` (ADR 0008). Parameters by value or pointers to what outlives the owner. No coroutine lambda with captures. A plain lambda passed as `start` lists what it captures (`[this]`, or the pointers and values it needs), not `[&]` or `[=]`. Public interfaces keep callbacks.
- Sources in `src/miniswe/`, included as `"miniswe/..."`.
- Doxygen comments: `/// @file` after the license lines, `///` above declarations, `///<` after members. Comments inside function bodies stay `//`. Put code, backslashes and `<...>` in backticks.
- Asynchronous, sequence-confined objects with `SEQUENCE_CHECKER`; `base::OnceCallback`/`RepeatingCallback`; `WeakPtr` for handles. Never block the event loop; no thread per request or command.
- Completion callbacks run exactly once and never synchronously from the call that started the work (except from a destructor).
- Structured results, not error strings alone.
- Tests use `tests/test_util.h` (`ASSERT_TRUE` returns from the test body).

## Dependencies
Use the Foundation. No Boost, libcurl, nlohmann/json, other async runtimes or agent frameworks. An exception needs a demonstrated limitation, evaluated alternatives and the owner's approval. Approved: minja with nlohmann/json, only inside `harness/mini/template_renderer.cc` (ADR 0003).

## Architecture boundaries
Model clients do not depend on the agent runtime; environments do not depend on model clients; the runtime does not depend on a CLI; persistence does not control execution; approval policy is separate from execution. CLIs and benchmarks are not linked into libraries. `harness/mini` and `harness/pi` do not depend on each other; what both need is in `harness/common` (ADR 0006).

## Security
Model output is untrusted. `LocalEnvironment` is not a sandbox. Never execute model-generated commands without an explicit approval or trusted-execution setting. Never hardcode or log credentials, never disable TLS verification, never repeat a command that may have had side effects. Live provider tests are opt-in. This repository is public: no keys, personal data, local paths or private links in files, commits or pull requests.

## Testing and documentation
Unit and integration tests for each change; run the earlier milestones' tests too. Report only what was actually run. Keep `STATUS.md` factual and update the relevant file in `docs/`. Record significant decisions in `docs/adr/` (context, decision, alternatives, consequences).
