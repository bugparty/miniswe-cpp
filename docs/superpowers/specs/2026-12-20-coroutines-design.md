# Design: coroutines for the agent loops

Status: approved by the owner on 2026-12-20 for step 1. Steps 1 and 2 are implemented. Step 3 is not started.

## Intent

The logic of an agent is a short sequence: ask the model, ask the user, run the commands, go round again. In the code it is cut into callbacks, and the state between two callbacks lives in members. `mini::DefaultAgent` needs 11 members only for that, `pi::Agent` about as many, and every way to stop has to reset the right ones. The owner finds this code too hard to follow.

Goal: the sequential logic of the harnesses reads from top to bottom, with local variables, loops and `co_return`, on the Foundation we have.

Non-goals: another runtime or a new dependency; HTTP, SSE, processes, the terminal and the ACP connection (they react to file descriptors and timers, and a state machine is the right shape there); new features; speed.

Anti-goals: any visible change in behaviour; a command that runs twice, or after a cancel; two styles side by side in one class for longer than one pull request.

## Approaches

| Approach | Trade-off |
| --- | --- |
| **A thin coroutine layer over `base`** (the one this design follows) | About 200 lines of our own to get right. Event loop, network, processes and public interfaces stay |
| Folly coroutines, with or without Proxygen | A mature `Task` with cancellation. But a second event loop, exceptions and RTTI, Boost and six or more libraries, and all I/O code rewritten |
| Callbacks with one explicit state enum per class | No new language feature. Illegal states get visible, but the sequence stays cut up, which is the complaint |

Chromium's style guide bans coroutines: "Requires significant support code and planning around API and migration. Re-evaluate once supported on win32 and there is a plan for how to integrate with Chrome task scheduling." Windows does not concern us, and the support code and its tie to the task runner are what this design defines. It is still an exception to "Chromium style" in `AGENTS.md`, so **approving this design approves that exception**; ADR 0008 records it.

## What was tried

A throwaway prototype (about 160 lines, not in the repository), built with the Foundation v0.2.1 package and its Clang in C++23. These passed in Release, Debug, ASan and UBSan:

- a loop over an awaited virtual function that returns `base::expected` with a move-only value;
- stopping softly, and destroying a suspended chain: every local was destroyed, every operation cancelled once, and late callbacks did nothing;
- 40 operations on 16 workers: finished, stopped and destroyed;
- 1,000,000 awaits in a loop that complete at once, and a recursion 100,000 deep, without a stack overflow;
- destroying a coroutine from inside itself is caught by a `CHECK`.

Not tried: the agents themselves, the real client and environment, a posted `Start()`, destructor completion, and the Interrupt window after a result has arrived. The numbers below are from that prototype run; this revision did not repeat it.

One await, with the task that completes the operation and the task that resumes, took about 0.9 µs (Release). A step of an agent has a handful, so this does not matter.

## Language rules this design relies on

A coroutine call returns when the coroutine first suspends, or when it finishes. After that return, the caller's stack is gone. Parameters, locals and the awaiter live in the coroutine frame until the frame is destroyed.

- `Task` owns the frame. Destroying a suspended `Task` calls `destroy()`: live locals and the awaiter are destroyed, and the body does not run further. Code after the `co_await` does not run.
- `destroy()` is allowed only while the coroutine is suspended. Destroying a running frame is undefined behaviour.
- A parameter passed by reference is only an address in the frame. A temporary bound to that reference dies when the call returns, which is the first suspension. Coroutine parameters are therefore passed by value, or as pointers to objects that outlive the owner.
- A member coroutine holds `this`. The frame must be destroyed while the members it uses are still alive.

## The layer: `src/miniswe/async/`

A library `async` that depends only on the Foundation, in namespace `miniswe::async`.

```cpp
/// Owns a coroutine, which is lazy: it starts when awaited, or with Start(). Destroying
/// the task destroys the suspended coroutine and, with it, everything it waits for.
template <class T = void> class [[nodiscard]] Task;      // move-only
void Task<void>::Start(base::OnceClosure done);          // first resume posted; see below

/// A stop request. Sticky. For one sequence.
class StopSignal {
  void Stop();               // tells whoever waits; never resumes a coroutine itself
  bool stopped() const;
  bool waiting() const;      // an AwaitResult or Sleep is still open, including the gap
                             // after its result arrived and before the coroutine resumed
};

/// For operations that report their own cancellation. |start| gets the callback and returns
/// a handle with Cancel(). |start| is called before the await suspends. A stop cancels the
/// handle; the result still comes.
co_await AwaitResult<CompletionResult>(start, &stop);          // -> CompletionResult
/// For operations that cannot be cancelled. A stop gives up the wait: nullopt.
/// Resume is posted, except a mini user answer: see guarantee 1.
co_await AwaitAnswer<Approval>(start, &stop);                  // -> std::optional<Approval>
co_await Sleep(delay, &stop);                                  // -> bool, false if stopped
co_await AwaitAll(std::move(tasks));                           // Task<void>s, concurrently
```

The handle types we have (`RequestHandle`, `ExecutionHandle`, `ToolExecution`) all fit `AwaitResult`. `stop` may be null. A plain lambda passed as `start` names every capture. It is called before the await suspends and is not stored past that call unless the awaiter copies it. `[&]` and `[=]` are not used.

`Start()` posts the first resume, matching today's `PostTask` of the first step. On a normal finish, `done` is posted. In a destructor, `done` runs before the destructor returns, matching `~DefaultAgent`, `~Agent` and the tests that check the outcome immediately after `reset()`.

Guarantees, each with a test:

1. **A result, a timer or a `pi::Agent` approval resumes the coroutine from a posted task**, also if the callback ran inside `start`. So a coroutine never continues inside `CreateCompletion`, `Execute`, a delta or an approval callback. `pi::Agent::OnApprovalReply` already posts, because the answer may come from inside that callback. Only a `co_await` of a `Task` continues directly. A mini user answer is different: `UserIO` already delivers it asynchronously, and today's `OnAnswer` handles it, and may start the next command, before that callback returns. That answer therefore resumes the coroutine at once, so that Ctrl+C after Enter still sees the command that the answer started.
2. **The awaiter delivers a result that arrived.** The code after the await sees that result and `stop.stopped()`, and decides. Soft stop wins over a successful result: after `AwaitResult`, if `stopped()`, the success is discarded, as the old `OnResponse` and `OnCommandDone` discarded a result when `interrupted_` was set. For `AwaitAnswer`, an answer after the stop is dropped.
3. **Destruction is a hard stop.** An awaiter that is destroyed before the await has returned to the coroutine calls `Cancel()` on its handle, drops its callback, and ignores a later completion, even if the result had already arrived. Destroying `Sleep` stops its timer. Destroying `AwaitAll` destroys the workers still waiting and cancels their operations. A late result is not written into the history.
4. **A running coroutine cannot be destroyed**: `CHECK`, in Release too. Anything else would be a use after free.
5. No exceptions: errors are values (`base::expected`, `Flow`, `RunResult`). `unhandled_exception()` is `NOTREACHED()`.

## Two ways to stop

The code has both today, but mixes their bookkeeping. They become separate:

| | Soft: `StopSignal::Stop()` | Hard: the task is destroyed |
| --- | --- | --- |
| Used by | `pi::Agent::Abort()`, `InteractiveAgent::Interrupt()` during a request, a command, a retry wait, or the gap after a result arrived and before the coroutine resumed | `DefaultAgent::Cancel()`, the destructors |
| The coroutine | goes on: records partial output, gives every call a result, ends the turn | is gone, locals and all |
| Called from inside the coroutine (an event, a print callback) | allowed | not allowed (guarantee 4) |

The agent owns its task (`async::Task<void> run_`), declared after the members the coroutine uses, so destroying the members destroys `run_` first among them. That is not enough for `InteractiveAgent`: its destructor runs, then `io_` is destroyed, and only then does `~DefaultAgent` run. `~InteractiveAgent` therefore resets `run_` first, while `io_` is still alive. `~DefaultAgent` and `~Agent` reset `run_` if it is still there, cancel what the frame was waiting for, and then report the current destructor outcome synchronously: `Cancelled` for `DefaultAgent`, `kAborted` for `pi::Agent`.

`Cancel()` destroys `run_`, writes the `Cancelled` exit message, saves, and posts `on_done_`, as today. It does not wait for the cancelled command to finish, and a result that arrives later is dropped.

`Interrupt()` during a retry wait today stops the timer and asks for the comment before `Interrupt()` returns. With `Sleep`, `Stop()` ends the wait and the comment is asked from the posted resume. `Interrupt()` still returns after requesting the stop. The existing test waits until the prompt is there.

## Rules for coroutines

For `docs/architecture.md`, checked in review:

- Parameters by value, or pointers to what outlives the owner. No references: a reference to a temporary dangles after the first suspension.
- No coroutine lambda with captures: the captures live in the lambda, not in the coroutine.
- A plain lambda passed as `start` lists what it captures: `[this]`, or the pointers and values it needs. Not `[&]` or `[=]`.
- No reference or iterator into `messages_`, or another container that can change, across a `co_await`.
- After a `co_await`, look at the state again: anything may have happened.
- The frame is destroyed only while suspended, and only while the members it uses are alive.
- Only in `src/miniswe/async/` and in `harness/`. Public interfaces keep callbacks; a class starts its coroutine inside.
- Streaming (reply deltas, tool output) stays a callback bound to a `WeakPtr`: it is pushed, not awaited.

## Step 1: `mini`

`DefaultAgent` and `InteractiveAgent` together, because they share virtual functions, which become `Task<std::optional<Flow>> Step()`, `Task<base::expected<base::DictValue, Flow>> Query()` and `Task<std::optional<Flow>> ExecuteActions(base::DictValue)`. `Step()` is virtual today and is not overridden; it may stay a plain method that awaits `Query()` and `ExecuteActions()`.

```cpp
async::Task<void> DefaultAgent::RunLoop() {
  do {
    operation_.emplace();                       // a StopSignal for this step
  } while (!RecordStep(co_await Step()));       // history, format errors, Save(); true at "exit"
  Finish();
}

async::Task<base::expected<base::DictValue, Flow>> DefaultAgent::Query() {
  if (std::optional<Flow> limit = ReachedLimit()) co_return base::unexpected(std::move(*limit));
  ++n_calls_;
  for (int attempt = 1;; ++attempt) {
    openai::CompletionResult result = co_await async::AwaitResult<openai::CompletionResult>(
        [this](openai::CompletionCallback done) {
          return client_->CreateCompletion(BuildRequest(), std::move(done));
        },
        &*operation_);
    if (operation_->stopped()) co_return base::unexpected(InterruptedFlow());
    if (!ShouldRetry(result, attempt)) co_return UseReply(std::move(result));
    if (!co_await async::Sleep(Backoff(attempt), &*operation_))
      co_return base::unexpected(InterruptedFlow());
  }
}
```

`ExecuteActions` keeps the two current endings, which differ:

- Commands run one after another. A submission ends the step. `DefaultAgent` then adds no observation of this turn. `InteractiveAgent` adds the observations first, including on a submission or an interrupt, then confirms the exit or asks for a comment.
- Soft stop of a command keeps that command's partial output, marks it interrupted, and marks each later command `action was not executed`. The next command does not start.
- Hard stop (`Cancel()` or destruction) writes `Cancelled` and does not add a late command result.

`InteractiveAgent` keeps its present branches, written as loops:

- Confirm: Enter or `/y` runs the commands; `/u` switches to human mode; any other text rejects them and is sent to the model. `/h` asks again.
- Human mode: `Query` does not call the model and does not count a model call. A line is one user command. `/y` or `/c` returns to the model.
- After a soft stop, ask for a comment. An empty comment, or a mode command, becomes `Temporary interruption caught.`
- When limits are exceeded and `prompt_for_new_limits` is set, ask for a new step limit and a new cost limit. A value that does not parse leaves the old limits and ends the run. A time limit is not raised this way.
- After a submission, unless `confirm_exit` is off, ask for a new task or Enter to quit.

Questions are awaited without a stop signal. `Interrupt()` stays `operation_ && operation_->waiting() ? operation_->Stop() : Cancel()`. Because `waiting()` stays true until the coroutine has consumed an `AwaitResult`, Ctrl+C after a reply or a command result has arrived, and before the posted resume, is still an interrupt of that operation. Because a user answer resumes at once, Enter followed by Ctrl+C still sees the command that Enter started.

No input (end of file) calls `Cancel()` today from inside the answer continuation. That would destroy a running coroutine, so the question returns a new `Flow::Kind::kCancelled` that ends the run with the same `Cancelled` message. The existing end-of-input test checks that outcome.

- Gone: `interrupted_`, `attempt_`, `pending_query_`, `request_`, `retry_timer_`, `actions_`, `outputs_`, `pending_outputs_`, `running_command_`, `command_handle_`, `step_factory_`. New: `run_`, `operation_`.
- `~InteractiveAgent` resets `run_` before `io_` is destroyed.

**Then we stop and look.** The owner decides whether to go on, with the diff and these facts:

- the existing tests pass **without changes** in Release, Debug, ASan and UBSan, including the 20 tests in `agent_integration_test.cc` and `agent_unittests`. That unit program also covers dotenv, the line editor and the terminal; those cases are not the agent loop, and they stay unchanged as well;
- the destructor tests still see the completion before `reset()` returns;
- line counts and the size of the binary, before and after;
- whether the code really reads better. If not, step 1 is reverted and nothing else was touched.

## Step 2: `pi::Agent`

The public interface, the events and their order stay; the 47 tests in `pi_agent_test.cc` are the check. `~Agent` still reports `kAborted` before it returns.

- One `StopSignal` per run replaces `aborted_`. `Abort()` is `stop_.Stop()` and can still be called from an event.
- `RunLoop` is a loop over `Turn`. `Turn` compacts if needed, asks (with retries and one recovery from overflow), prepares the calls one by one (`AwaitAnswer<Approval>`), runs them and adds the results in the order of the calls.
- Parallel tools: `std::max(max_parallel_tools, 1)` workers, and no more than the number of allowed calls. Each worker takes the next allowed call, under `AwaitAll`. `max_parallel_tools == 0` still means one worker, as `Agent_ALimitOfNoParallelToolsMeansOne` requires. After a stop the remaining calls get the result "aborted", as now. Approvals stay one at a time, and no call starts before every approval of that reply has been answered.
- A compaction is `Task<base::expected<void, std::string>> CompactHistory(kind, focus, plan)`. Its caller goes on with what it was doing, so the waiting prompt and the `switch` over the kind at the end of the old `FinishCompaction()` go away. A threshold compaction still continues the turn whether the summary worked or not. An overflow recovery that fails is still a model error. A manual compaction still reports "Nothing to compact" as an error and does not emit `kAgentStart` or `kAgentEnd`.
- Gone: `compaction_`, `aborted_`, `retries_`, `request_`, `retry_timer_`, `calls_`, `next_to_prepare_`, `ready_`, `running_tools_`, `awaiting_approval_`. `approval_factory_` stays so `Abort()` can drop a late approval reply; `run_factory_` stays for the streaming callbacks.

## Step 3: `pi::Session`

It gets a short design of its own after step 2, because its flags are visible through `busy()`, `waiting()`, `compacting()` and `resuming()` to two views. Known now:

- The conversation (ask for a message, command or run, limits, again) becomes one coroutine, and the flags one `Phase`. `Approve()` becomes a second, short one.
- The phase must change when an answer **arrives**, not one task later when the coroutine resumes. Otherwise Ctrl+C in between ends the conversation instead of stopping the run. That short design also says how this sits with posted resumption of model and tool results.
- "Withdrawn" and "no input" differ: `AwaitAnswer<std::optional<std::string>>` tells them apart.
- `Session::Cancel()` today asks the agent to `Abort()` and then finishes. It stays a soft stop of the run, followed by the end of the conversation.

Not part of this: telling the views explicitly where a tool call stands. It changes `SessionView`, so it is a separate decision.

## Delivery

Each step is one pull request, and `main` works after each. The first contains the layer, a new test program `async_unittests` (the guarantees above and the cases of the prototype), ADR 0008, the exception in `AGENTS.md`, the rules in `docs/architecture.md`, and step 1. `STATUS.md` is updated with every step.

Risks:

- **Lifetime mistakes** of a new kind (the rules above). Mitigation: ASan in CI, the ownership rule, the destructor order, the `CHECK`. ASan only finds what a test runs.
- **Debugging:** a stack trace shows the coroutine that runs, not who awaits it. With callbacks it is no better today.
- **Order of tasks:** a posted resume after a model or command result is a new gap. `waiting()` and the immediate resume of a user answer are what keep Ctrl+C on the current path. A test that fails because of task order is examined, not adjusted.

Left to the builder: file split inside `async/`, private helper names, how the `CHECK` is tested (the test harness has no death tests).
