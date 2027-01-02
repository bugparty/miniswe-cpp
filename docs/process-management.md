# Process management

## What is reused and what is new

From the Foundation: `base::LaunchProcess` with `LaunchOptions` (`clear_environment`, `current_directory`, `fds_to_remap`, `new_process_group`; it closes all other descriptors in the child; `pre_exec_delegate` resets every signal to its default, which `LaunchProcess` itself does on x86-64 but not on arm64), `FileDescriptorWatcher`, timers, `ThreadPool`, callbacks, `WeakPtr`, `Environment`. POSIX, because Base has no equivalent: `pipe2`, `pidfd_open`, `waitid(WNOWAIT)`, `waitpid`, `kill` on a process group. Chromium is not modified.

## Lifecycle

`created -> starting -> running -> (terminating) -> (draining) -> completed`

The outcome (the *reason*) is decided once, by whichever is observed first on the sequence: process exit, timeout, or cancellation. Later events never overwrite it.

- Exit observed first: `kExited`/`kSignaled`. A later `Cancel()` only cuts the drain wait short.
- Timeout or cancel first: `kTimedOut`/`kCancelled`, even if the process then exits by itself.

## Waiting for exit

A `pidfd` watched by the IO loop; no thread per command and no polling. If `pidfd_open` is unavailable, one ThreadPool task blocks in `waitid` per command. Exit is observed with `WNOWAIT`: the process stays a zombie until cleanup is finished, then is reaped. While it is unreaped its pid, which is also the process group id, cannot be reused, so group signals cannot hit an unrelated group. The application's own group is never signalled.

## Timeout and cancellation

1. `SIGTERM` to the process group.
2. Wait `termination_grace` (default 2 s). Ends early if the main process is gone and both pipes are closed.
3. `SIGKILL` to the group.
4. Drain output for at most `output_drain_grace` (default 500 ms), close pipes, reap, complete.

If a process survives `SIGKILL` for `kill_wait` (5 s, uninterruptible sleep) the execution completes with an explanatory `error_message` and reaping moves to a background task.

The upper bound from the deadline to completion is about `termination_grace + output_drain_grace`, plus `kill_wait` in the uninterruptible case.

## Normal exit and descendants

Completion needs the main process to have exited **and** both pipes to reach EOF. If descendants still hold a pipe, output is collected for `output_drain_grace`; then the group is killed, the pipes are closed, and the result has `output_drain_incomplete = true`.

So a background job that keeps stdout or stderr open (`server &`) is killed shortly after the command ends. One that redirects both (`server >log 2>&1 &`) is **left running** after a normal exit; the environment does not track it.

## Limits of process groups

- A descendant can leave with `setsid`/`setpgid`. It is then not signalled. Completion is still bounded (the pipes are closed), but the process keeps running.
- Process groups are not a security boundary and do not contain a process tree. Containment needs cgroups, PID namespaces or containers (future work).
- If the host process crashes or is `SIGKILL`ed, running commands are not killed (no `PR_SET_PDEATHSIG`). `bash_cli` turns SIGINT, SIGTERM and SIGHUP into cancellation.

## Blocking on the sequence

Launching (`fork`/`exec`) and validating the directory happen inline in `Execute()` (about 0.2 ms here). Reaping is non-blocking in normal paths. Environment destruction blocks until each `SIGKILL`ed child is reaped.
