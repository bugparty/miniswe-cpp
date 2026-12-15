# Command execution environment

`LocalEnvironment` runs Bash commands asynchronously and returns structured results. It does not know about LLMs, tool calls or the CLI. CMake targets: `environment` (interface and types) and `local_environment`.

**It is not a sandbox.** A command runs with the full permissions of the current user: it can read, modify or delete any file that user can, including credential files on disk, use the network, and start processes. The working directory restricts nothing. Filtering the environment is not isolation. There is no command filtering, on purpose: shell syntax is too expressive for a blacklist to be a boundary. Whoever calls `Execute()` is responsible for deciding that the command may run; model-generated commands need an explicit approval or isolation policy first.

## API

```cpp
#include "miniswe/environment/local/local_environment.h"
using namespace miniswe::environment;

// On a thread with an IO message pump and a base::FileDescriptorWatcher in scope.
LocalEnvironment env;                       // or LocalEnvironment(config)
CommandRequest request;
request.command = "git status --short";
request.working_directory = base::FilePath("/home/me/project");
request.timeout = base::Seconds(30);
std::unique_ptr<ExecutionHandle> handle = env.Execute(
    std::move(request),
    base::BindRepeating([](const OutputChunk& chunk) { /* live output */ }),
    base::BindOnce([](CommandResult result) { /* exactly once */ }));
```

The host program initializes the runtime once (`foundation::InitializeAllocator()`, `AtExitManager`, `CommandLine`, `FeatureList`, an IO `SingleThreadTaskExecutor`, a `ThreadPoolInstance`, a `FileDescriptorWatcher`); see `examples/bash_cli.cc`.

| Topic | Behaviour |
| --- | --- |
| Sequence | The environment, handles and all callbacks belong to the sequence that constructed it |
| Completion | Exactly once per `Execute()` call, never before `Execute()` returns |
| Handle | Weak: destroying it does not cancel. May outlive the environment |
| `Cancel()` | Idempotent; safe inside callbacks; no effect once the outcome is decided |
| Destruction | Kills active process groups, reaps, and runs every pending completion synchronously (`kCancelled` for running commands). Allowed from inside a callback |
| Shutdown | Destroy the environment before the sequence stops and before `ThreadPoolInstance::Shutdown()` |

### Results

`CommandResult::status` is one of `kExited`, `kSignaled`, `kLaunchFailed`, `kTimedOut`, `kCancelled`, `kInternalError`, `kInvalidRequest`, `kRejected`. A non-zero exit is `kExited` with `exit_code` set, not a failure of the environment. A process that never started has no `exit_code`. For timeouts and cancellations `exit_code`/`termination_signal` record how the process actually ended. `error_message`, `os_error`, `output_drain_incomplete`, truncation flags, byte counts and `metrics` (launch duration, time to first byte per stream, process runtime, cleanup duration, total) complete the result. Nothing is logged by the library.

## Bash invocation

`/bin/bash --noprofile --norc -c <command>` (path configurable), the command passed as one argument; no extra shell layer. Non-interactive, non-login. Standard input is `/dev/null`. Every call is a new process: directory changes, variables, functions, aliases and job tables do not carry over; files do.

A command is limited to 131071 bytes (the kernel's limit for one argument). A missing or non-executable Bash is `kLaunchFailed`; a missing command inside Bash is the usual exit code 127.

## Child environment

Only these are copied from the parent, if set: `PATH`, `HOME`, `USER`, `LOGNAME`, `LANG`, `LC_ALL`, `LC_CTYPE`, `TERM`, `TMPDIR`, `TZ` (configurable). Without a parent `PATH` a standard one is supplied. `request.environment` is applied on top. Everything else, including API keys, cloud credentials, `SSH_AUTH_SOCK`, `BASH_ENV` and `ENV`, is not passed. Bash itself adds `PWD`, `SHLVL` and `_`. Overrides are the caller's explicit choice and are not filtered. `HOME` is inherited, so files such as `~/.netrc` or `~/.aws` remain readable. No descriptors other than 0-2 reach the child.

## Working directory

Request value, else `default_working_directory`, else the process's directory recorded when the environment was constructed. It must be absolute, contain no `..`, exist and be searchable; otherwise the request is `kInvalidRequest`. There is no fallback and nothing is created. The parent process never changes directory.

## Output

Separate pipes for stdout and stderr, read without blocking. Bytes are passed through unchanged (binary safe; chunks may split lines or UTF-8 sequences). Order is preserved within a stream, not between the two.

Each stream keeps a **prefix** of at most the capture limit (default 1 MiB, maximum 1 GiB). Past it the pipe is still drained and bytes are counted, so the command is neither blocked nor killed. **Live callbacks stop at the same limit**, which bounds delivery as well. Chunks are delivered synchronously from the read (at most 64 KiB each), so there is no growing callback queue; a slow callback slows reading, and through the pipe, the command.

With `request.stream_only` nothing is captured and the callback receives all output, without a limit. The caller decides what to keep; the result still has the byte counts, and its truncation flags are false.

## Limits and concurrency

`max_concurrent_executions` (default 16). Excess calls complete with `kRejected`; nothing is queued. Default timeout: none (set `default_timeout` or `request.timeout`). Maximum timeout 24 h, maximum grace 600 s.

## bash_cli

```sh
build/bash_cli --cwd=/home/me/project --timeout=30 --command="git status --short"
build/bash_cli --command="ls nonexistent-file"        # exit 2, from ls
build/bash_cli --timeout=2 --command="sleep 10"       # exit 124
```

Options: `--command`, `--cwd`, `--timeout`, `--max-stdout-bytes`, `--max-stderr-bytes`, `--termination-grace`, `--verbose`, `--help`. Ctrl+C, SIGTERM and SIGHUP cancel. Exit code: the command's own; 128+signal; 124 timeout; 130 cancelled; 126 not started; 2 usage or invalid request; 75 rejected; 70 internal. A command that exits 124 or 130 itself looks the same by code; the status line on stderr distinguishes them.
