# MiniSWE++ — Master Product and Engineering Roadmap

## 1. Product Vision

MiniSWE++ is a lightweight, native C++ implementation of mini-SWE-agent, powered by a reusable Chromium-based infrastructure layer.

The project aims to deliver a minimal, reliable, extensible, and observable coding agent without requiring Python, Node.js, or JVM runtimes for the agent itself.

The primary reference implementation is:

https://github.com/SWE-agent/mini-swe-agent

The underlying Chromium Foundation originated from the trimmed Chromium source distribution maintained by NaïveProxy:

https://github.com/klzgrad/naiveproxy

MiniSWE++ should preserve the simplicity of mini-SWE-agent while taking advantage of Chromium's mature native C++ infrastructure.

The long-term objective is to evolve the underlying runtime into a reusable native agent SDK capable of supporting coding agents, simulation agents, and other autonomous applications.

However, the immediate priority is a working, minimal coding agent, not a general-purpose agent framework.

## 2. Product Principles

### Native First

The agent runtime must be implemented in C++.

Use the C++ language standard required by the selected Chromium revision.

Avoid unnecessary managed runtime dependencies.

Python and other languages may be used for development tools, test fixtures, benchmark orchestration, and external user commands.

### Minimal Tooling

Initially expose only one tool to the model:

- Bash

The model can inspect files, search source code, edit files, compile projects, run tests, and use Git through Bash.

Do not introduce specialized tools unless empirical evaluation demonstrates a meaningful benefit.

### Chromium First

Prefer the existing Chromium Foundation for:

- Networking
- JSON processing
- Task scheduling
- Event loops
- Timers
- Thread pools
- File operations
- Process management
- Callbacks
- Object lifetime management
- Logging
- Diagnostics
- Performance tracing

Do not duplicate infrastructure already available in Chromium.

### Asynchronous First

Long-running operations must not block the main agent or network event loop.

Use Chromium's native event-driven execution architecture.

Prefer sequence confinement over unnecessary locking.

Avoid one dedicated thread per agent, HTTP request, or command unless a demonstrated platform requirement makes it necessary.

### Model Agnostic

Do not bind the agent runtime to a specific LLM vendor.

OpenAI-compatible Chat Completions is the initial model protocol.

Additional protocols may be introduced later through model adapters.

### Observable and Reproducible

Agent actions must be inspectable.

Record sufficient information to understand:

- What the model requested
- Which tools were executed
- What results were returned
- Why execution terminated
- Which files changed
- How many resources were consumed

Do not confuse recorded trajectories with deterministic reproduction of model behavior.

### Secure by Design

Model outputs are untrusted input.

Local command execution is not sandboxing.

Explicit approval policies, credential protection, process cleanup, and execution isolation must be treated as architectural requirements.

## 3. Target Architecture

```text
+-------------------------------------------------------+
|                    Applications                       |
|                                                       |
|  Interactive CLI     Batch Runner     Future GUI      |
+-------------------------------------------------------+
                           |
+-------------------------------------------------------+
|                    Agent Runtime                      |
|                                                       |
|  Agent State Machine     Session Lifecycle             |
|  Message History         Execution Limits             |
|  Tool Dispatch           Approval Policy              |
|  Event Observers         Cancellation                 |
+-------------------------------------------------------+
             |               |               |
+-------------------+ +-------------+ +-----------------+
| Model Interface   | | Environment | | Session Store   |
|                   | | Interface   | |                 |
| OpenAI-compatible | |             | | JSONL           |
| Future providers  | | Local       | | Trajectory      |
|                   | | Docker      | | Checkpoints     |
|                   | | Sandbox     | | Replay          |
+-------------------+ +-------------+ +-----------------+
             |               |               |
+-------------------------------------------------------+
|                Chromium Foundation                    |
|                                                       |
| Base | Net | URL | Crypto | JSON | Files | Process    |
| MessagePump | TaskRunner | ThreadPool | Timers         |
+-------------------------------------------------------+
                           |
+-------------------------------------------------------+
|                  Operating System                     |
+-------------------------------------------------------+
```

The architecture must enforce clear dependencies.

- Model clients must not depend on the Agent Runtime.
- Environments must not depend on model clients.
- The Agent Runtime must not depend on the CLI.
- Persistence must not control agent execution.
- Approval policy must remain separate from command execution.
- Chromium Foundation must not depend on MiniSWE++.

Avoid circular dependencies.

## 4. Current Project Status

The project owner has reported completion of:

- M0: Chromium Foundation
- M1: Native Chat Completions Client

M2 is the current planned implementation milestone.

These status statements are provisional until verified against the actual repository and test results.

Before beginning new implementation, inspect the repository and update STATUS.md to reflect confirmed implementation status.

Do not recreate completed milestones merely because their implementation differs from this roadmap.

## 5. Milestone 0 — Chromium Foundation

Status: Reported complete.

### Objective

Provide a lightweight, reusable Chromium-based C++ foundation without building the full browser.

### Deliverables

- Pinned Chromium source distribution
- Chromium Base
- Chromium Net
- Chromium URL
- Chromium Crypto
- Required third-party dependencies
- GN and Ninja build infrastructure
- Reproducible bootstrap and update scripts
- Foundation integration tests
- Documentation
- Third-party licensing information

### Acceptance Gate

- Clean Linux x86-64 builds succeed.
- Base infrastructure operates independently of browser UI and rendering engines.
- HTTP and HTTPS work.
- Incremental HTTP streaming works.
- TLS verification remains enabled.
- Process and filesystem functionality is validated.
- No NaïveProxy application code is required by Foundation consumers.

## 6. Milestone 1 — Native LLM Client

Status: Reported complete.

### Objective

Implement a reusable asynchronous OpenAI-compatible Chat Completions client.

### Deliverables

- Configurable API endpoint
- Request and response data models
- JSON encoding and decoding
- HTTP transport integration
- Non-streaming responses
- SSE decoder
- Streaming responses
- Native tool calling
- Streaming tool call accumulation
- Token usage reporting
- Timeouts
- Cancellation
- Concurrent requests
- Structured error handling
- Example chat_cli executable

### Acceptance Gate

- Standard Chat Completions requests work.
- Streaming content is delivered incrementally.
- Fragmented tool calls are reconstructed correctly.
- Multi-turn tool calling conversations work.
- Cancellation and timeout behavior is reliable.
- Unit and integration tests pass.
- No credentials are exposed in ordinary logs.
- Verified provider compatibility is documented accurately.

## 7. Milestone 2 — Execution Environment

Status: Current planned milestone.

### Objective

Implement a reusable asynchronous Bash execution environment.

### Deliverables

- Environment interface
- LocalEnvironment implementation
- CommandRequest
- CommandResult
- Independent execution handles
- Asynchronous stdout and stderr capture
- Process lifecycle management
- Process group termination
- Timeout handling
- Cancellation
- Bounded output collection
- Credential inheritance policy
- Concurrent command execution
- Example bash_cli executable

### Acceptance Gate

- Bash commands execute in the configured working directory.
- Stdout and stderr are captured independently.
- Large output does not cause pipe deadlocks.
- Output memory usage is bounded.
- Actual process exit status is preserved.
- Timeout and cancellation work.
- Direct child processes are reaped.
- Supported descendants are cleaned up.
- Resource cleanup is bounded.
- The network event loop remains responsive.
- Previous milestone tests continue to pass.

LocalEnvironment is not a security sandbox.

Docker and stronger isolation mechanisms are deferred to M6.

## 8. Milestone 3 — Core Agent Runtime

### Objective

Connect the existing Chat Completions Client and Execution Environment into a functional autonomous coding agent.

This is the first milestone that produces an actual coding agent.

### Core Execution Loop

```text
Receive Task
     |
Construct Initial Messages
     |
Request Model
     |
Receive Assistant Response
     |
Validate Response
     |
Tool Calls Present?
     |
     +-- No --> Evaluate Completion Condition
     |
     +-- Yes
           |
      Validate Tool Calls
           |
      Apply Approval Policy
           |
      Execute Approved Commands
           |
      Construct Tool Responses
           |
      Append to Message History
           |
      Request Model Again
```

### Deliverables

- Agent interface
- AgentConfig
- AgentSession
- Agent state machine
- Message history
- Bash tool definition
- Tool call validation
- Tool dispatch
- Tool result serialization
- Completion detection
- Cancellation propagation
- Step limits
- Tool execution limits
- Request limits
- Token usage tracking
- Explicit command approval policy
- Structured terminal result
- Agent event observer interface
- Minimal noninteractive agent runner

### Suggested State Machine

```text
IDLE
STARTING
REQUESTING_MODEL
PROCESSING_RESPONSE
WAITING_APPROVAL
EXECUTING_TOOL
RECORDING_OBSERVATION
COMPLETED
FAILED
CANCELLED
LIMIT_REACHED
```

### Requirements

- Preserve complete assistant tool call messages.
- Match tool responses to their original tool call IDs.
- Do not execute incomplete streaming tool calls.
- Validate tool arguments before execution.
- Use a single active command per agent by default.
- Handle multiple tool calls deterministically.
- Treat nonzero shell exit codes as observations.
- Distinguish model errors from environment errors.
- Do not silently retry commands with possible side effects.
- Propagate cancellation to active model requests and commands.
- Enforce configured resource limits.
- Preserve the original task and system instructions.
- Do not block the event loop.
- Require explicit approval or explicit trusted execution configuration for local commands.

Inspect the selected mini-SWE-agent reference version before defining completion semantics and prompt compatibility.

Do not invent completion markers that conflict with the selected reference behavior.

### Agent Events

Provide events equivalent to:

```text
AgentStarted
ModelRequestStarted
ModelDeltaReceived
ModelResponseReceived
ToolCallReceived
ApprovalRequested
ToolExecutionStarted
ToolOutputReceived
ToolExecutionFinished
ObservationRecorded
UsageUpdated
AgentCompleted
AgentFailed
AgentCancelled
LimitReached
```

Consumers must be able to observe the agent without controlling its internal state.

### Acceptance Gate

Using a deterministic mock model, the agent must:

1. Receive a coding task.
2. Request a Bash command.
3. Execute the approved command.
4. Return the command result to the model.
5. Receive another tool call.
6. Modify a controlled test repository.
7. Run tests.
8. Complete the task.

Verify cancellation, malformed tool calls, rejected commands, model failures, execution failures, and resource limits.

After deterministic tests pass, optionally verify a real coding task using an explicitly authorized live model endpoint.

## 9. Milestone 4 — Interactive CLI

### Objective

Transform the core Agent Runtime into a usable command-line coding product.

### Deliverables

- Main miniswe executable
- Interactive task input
- Noninteractive task execution
- Streaming assistant output
- Live command output
- Command approval prompts
- Command rejection
- Command editing before approval
- Human intervention
- Ctrl+C cancellation
- Model configuration
- Workspace configuration
- Execution limits
- JSON configuration files
- Environment variable credentials
- Structured CLI exit codes

### Proposed Commands

```bash
miniswe

miniswe run "Fix the failing unit tests"

miniswe run --model MODEL "Optimize this function"

miniswe run --cwd PATH "Inspect this repository"

miniswe run --max-steps 50 "Implement the requested feature"

miniswe run --yolo "Fix this bug"

miniswe config

miniswe doctor

miniswe --help

miniswe --version
```

### Interactive Commands

```text
/help
/status
/model
/confirm
/yolo
/diff
/context
/exit
```

The exact CLI syntax may be adjusted after inspecting implementation conventions.

### Execution Modes

**Confirm mode**

Require user approval before executing each model-generated command.

**Autonomous mode**

Execute commands without interactive approval only when explicitly requested.

Local autonomous mode must clearly communicate that commands run with the current user's operating system permissions.

### Acceptance Gate

- Users can complete a multi-step coding task through the CLI.
- Users can inspect and approve commands.
- Rejected commands do not execute.
- Cancellation works during model streaming and command execution.
- Configuration is validated.
- Credentials are not printed.
- The application exits cleanly.
- The CLI remains separate from the reusable Agent Runtime.

Do not implement a full-screen terminal UI during this milestone.

## 10. Milestone 5 — Session Persistence and Trajectories

### Objective

Make agent sessions inspectable, recoverable, and replayable.

### Deliverables

- Session identifiers
- Session metadata
- Message history persistence
- Append-only event records
- Tool execution records
- Usage records
- Checkpoints
- Final Git diff export
- Session history
- Safe session recovery
- Offline replay
- Structured trajectory export

### Proposed Storage Layout

```text
~/.local/share/miniswe/
└── sessions/
    └── SESSION_ID/
        ├── metadata.json
        ├── messages.jsonl
        ├── events.jsonl
        ├── checkpoints/
        ├── outputs/
        └── final.patch
```

Use Chromium filesystem utilities where appropriate.

Use atomic writes for critical metadata.

Bound session output storage and document retention behavior.

### Proposed Commands

```bash
miniswe history

miniswe resume SESSION_ID

miniswe replay SESSION_ID

miniswe export SESSION_ID
```

### Recovery Semantics

A command that started but has no recorded terminal result must be considered uncertain.

Never automatically repeat an uncertain command during recovery.

The workspace may have changed since the checkpoint.

Validate and report relevant inconsistencies before continuing.

### Replay Semantics

Replay must display recorded events without:

- Sending new model requests
- Re-executing commands
- Modifying the workspace
- Consuming additional inference credits

### Acceptance Gate

- Sessions survive normal application shutdown.
- Partial records caused by interruption are handled safely.
- Completed sessions can be inspected.
- Replay has no execution side effects.
- Recoverable sessions can be resumed.
- Sensitive data retention behavior is documented.

## 11. Milestone 6 — Execution Isolation

### Objective

Provide practical isolation for autonomous agent execution.

### Deliverables

- DockerEnvironment
- Explicit execution security policies
- Controlled workspace mounts
- Network access policies
- CPU and memory limits
- Process count limits
- Execution time limits
- Credential injection restrictions
- Container lifecycle management
- Cleanup after cancellation
- Optional Linux namespace-based environment

### Security Requirements

Do not mount the following by default:

- Host HOME directory
- SSH private keys
- Cloud credentials
- Docker socket
- Unrelated host directories
- Host devices

Avoid privileged containers.

Disable unnecessary Linux capabilities.

Prefer non-root execution where practical.

Document the actual isolation guarantees and remaining risks.

### Acceptance Gate

- Agents can modify a controlled container workspace.
- Container commands return standard Environment results.
- Containers are cleaned up after task termination.
- Resource limits are enforced where supported.
- Network and mount policies behave as configured.
- Isolation tests verify configured boundaries.
- Agent Runtime requires no model-specific Docker logic.

Autonomous execution in an isolated environment should become the recommended workflow.

## 12. Milestone 7 — Context and Model Management

### Objective

Improve reliability for longer coding tasks and heterogeneous model providers.

### Deliverables

- Context window configuration
- Token budget tracking
- Context overflow detection
- Observation size management
- Configurable output truncation strategies
- Conversation compaction
- Prompt caching compatibility
- Provider capability configuration
- Model registry
- Additional provider adapters where justified

### Context Management Principles

Do not silently discard critical instructions.

Preserve:

- Original task
- System instructions
- Important user decisions
- Required tool call and response pairs
- Active execution state
- Relevant workspace information

Avoid assuming that byte counts are exact token counts.

Clearly distinguish estimated token counts from provider-reported usage.

### Provider Expansion

Prioritize according to actual demand:

- OpenAI Responses API
- Anthropic Messages API
- Gemini native API
- Additional OpenAI-compatible endpoints

Do not introduce separate adapters for providers that work correctly through the existing compatible protocol.

### Acceptance Gate

- Long-running tasks respect configured context limits.
- Tool call history remains protocol-valid after compaction.
- Context overflow produces a controlled result.
- Provider differences do not require changes to Environment implementations.
- Context management behavior is measurable and testable.

## 13. Milestone 8 — Evaluation and Benchmarking

### Objective

Measure correctness, compatibility, resource consumption, and practical coding effectiveness.

### Reference Baseline

Pin an exact mini-SWE-agent version or commit for comparison.

Record the selected:

- Agent version
- Model version
- Prompt configuration
- Environment
- Tool configuration
- Execution limits
- Benchmark dataset

### Deliverables

- Deterministic coding task suite
- Batch evaluation runner
- SWE-bench integration
- Reference trajectory compatibility where practical
- Metrics export
- Regression test suite
- Comparison against Python mini-SWE-agent

### Metrics

Measure:

- Task success rate
- Patch correctness
- Test pass rate
- Number of model calls
- Number of tool calls
- Token consumption
- Inference cost
- End-to-end task duration
- Agent startup latency
- Idle memory consumption
- Peak memory consumption
- Process execution overhead
- Networking overhead
- Concurrent session throughput
- Cancellation latency

### Evaluation Methodology

Separate model performance from runtime performance.

Use equivalent models, prompts, environments, and limits when comparing implementations.

Use deterministic mock workloads to isolate infrastructure overhead.

Do not claim C++ improves coding task success rate merely because it reduces runtime overhead.

Do not claim overall speed improvements without end-to-end measurements.

### Acceptance Gate

- Benchmark executions produce reproducible reports.
- Failed tasks retain inspectable trajectories.
- Infrastructure regressions are detectable.
- Comparisons against the reference implementation are methodologically fair.
- Results are based on actual executed tests.

## 14. Milestone 9 — Production Release

### Objective

Prepare MiniSWE++ for practical distribution and long-term maintenance.

### Deliverables

- Stable command-line interface
- Release configuration
- Linux x86-64 release binaries
- Installation instructions
- Configuration documentation
- Security documentation
- Continuous integration
- Sanitizer builds
- Release automation
- Dependency update workflow
- Third-party notices
- Versioned release artifacts
- Checksums
- Troubleshooting documentation

### Platform Expansion

After the Linux release is stable, evaluate:

1. Linux ARM64
2. macOS ARM64
3. macOS x86-64
4. Windows x86-64

Do not promise platform support until the relevant build and execution tests pass.

### Acceptance Gate

- Users can install and run the supported release.
- Release builds are reproducible from pinned dependencies.
- Supported platform tests pass.
- Security boundaries and limitations are documented.
- Dependency updates can be validated without disrupting existing releases.

## 15. Milestone 10 — Native Agent Runtime SDK

### Objective

Extract the proven agent infrastructure into a reusable native runtime capable of supporting applications beyond coding agents.

This milestone must follow successful implementation and evaluation of the coding agent.

Do not generalize prematurely.

### Target Applications

- Coding agents
- Batch evaluation agents
- Research agents
- Simulation agents
- Multi-agent systems
- Embedded C++ applications

### Deliverables

- Documented public C++ API
- Runtime lifecycle management
- Multiple independent agent sessions
- Shared networking context
- Shared worker infrastructure
- Configurable concurrency limits
- Per-agent resource accounting
- Pluggable model interfaces
- Pluggable environment interfaces
- Structured event subscriptions
- Batch execution API
- Cancellation and shutdown coordination

### Concurrency Architecture

Multiple agents should share runtime infrastructure where appropriate.

Each agent must retain independent:

- Message history
- Tool execution state
- Cancellation state
- Resource budgets
- Session identifiers
- Event streams

Avoid creating one permanent native thread for every agent.

Use Chromium TaskRunner, sequence management, MessagePump, and ThreadPool as appropriate.

### Acceptance Gate

- External C++ applications can embed the runtime.
- Multiple sessions execute independently.
- Cancellation of one session does not affect unrelated sessions.
- Resource limits are enforced.
- Concurrent execution remains observable.
- Runtime shutdown cleans up active operations.

## 16. Experimental Future Directions

These are research directions, not committed implementation requirements.

### Native Local Inference

Potential integration with llama.cpp and other native inference engines.

Evaluate:

- Model loading
- Streaming generation
- Request cancellation
- Shared inference resources
- Batching
- Memory management
- Scheduler integration

Do not assume native inference integration is necessarily superior to a separate inference server.

### Multi-Agent Execution

Potential support for:

- Agent coordination
- Task delegation
- Shared workspaces
- Structured communication
- Resource scheduling

Introduce these capabilities only after single-agent execution is reliable.

### Simulation Runtime

Potential application to large-scale social and institutional simulations.

Possible components:

- Discrete-event scheduling
- Persistent structured agent state
- Simulated environments
- Role-specific behavior
- Structured memory
- Shared world state
- Selective LLM inference

Keep simulation-specific functionality outside the core coding agent implementation.

### Additional Tools

Potential support for:

- MCP
- Specialized file editing
- Structured search
- External APIs
- Browser interaction

Require evidence of practical benefit before expanding beyond Bash.

## 17. Repository Organization

Suggested target organization:

```text
miniswe-cpp/
├── README.md
├── AGENTS.md
├── ROADMAP.md
├── PLAN.md
├── STATUS.md
├── BUILD.gn
├── LICENSE
├── third_party/
│   └── chromium-foundation/
├── src/
│   ├── runtime/
│   ├── model/
│   │   └── openai/
│   ├── transport/
│   ├── environment/
│   │   ├── local/
│   │   ├── docker/
│   │   └── sandbox/
│   ├── agent/
│   ├── tools/
│   ├── policy/
│   ├── session/
│   ├── context/
│   ├── config/
│   ├── observability/
│   └── cli/
├── prompts/
├── examples/
├── tests/
├── benchmarks/
├── tools/
├── docs/
└── .github/
```

This layout is illustrative.

Follow the existing repository conventions and Chromium's actual GN source-root requirements.

Do not move working code merely to match this diagram.

Do not create empty modules for future milestones.

## 18. Build and Dependency Policy

Use:

- Chromium Foundation
- GN
- Ninja
- Clang
- Existing Chromium-compatible testing infrastructure

Preserve reproducible source and toolchain versions.

Avoid redundant dependencies, including:

- Boost.Asio
- Boost.Process
- libcurl
- nlohmann/json
- Additional asynchronous runtimes
- External agent frameworks

An exception may be introduced only when:

1. Existing infrastructure cannot reasonably satisfy the requirement.
2. The technical limitation is demonstrated.
3. Alternatives have been evaluated.
4. The new dependency is justified.
5. The project owner approves the architectural change.

## 19. Global Testing Strategy

Every milestone must include appropriate tests.

### Unit Tests

Validate isolated components and protocol behavior.

### Integration Tests

Validate actual communication between runtime components.

### End-to-End Tests

Validate complete coding tasks in controlled repositories.

### Regression Tests

Prevent completed milestones from breaking.

### Sanitizer Tests

Use supported configurations, including:

- AddressSanitizer
- UndefinedBehaviorSanitizer
- ThreadSanitizer where practical

### Performance Tests

Measure actual resource consumption and latency.

### Live Provider Tests

Require explicit opt-in.

Never consume paid inference credits automatically.

## 20. Global Security Requirements

- Never hardcode credentials.
- Never log authorization headers.
- Never disable TLS verification to bypass failures.
- Never trust model-generated tool arguments without validation.
- Never treat local command execution as sandboxed.
- Never claim complete descendant containment without a suitable containment mechanism.
- Never automatically repeat uncertain side-effecting commands.
- Never perform implicit privilege escalation.
- Bound memory, output, and execution resource usage.
- Clearly distinguish trusted configuration from untrusted model output.
- Preserve user approval boundaries.
- Document remaining security limitations.

## 21. Milestone Dependencies

```text
M0: Foundation
 |
M1: LLM Client
 |
M2: Execution Environment
 |
M3: Agent Runtime
 |
M4: Interactive CLI
 |
M5: Session Persistence
 |
M6: Execution Isolation
 |
M7: Context Management
 |
M8: Evaluation
 |
M9: Production Release
 |
M10: Agent Runtime SDK
```

M1 and M2 are architecturally independent and may be developed independently.

Testing, security review, and performance measurements should occur throughout development rather than being postponed until later milestones.

Evaluation infrastructure may begin earlier when useful.

This roadmap defines the intended dependency order, not a prohibition against small supporting improvements.

## 22. Release Mapping

| Release | Required milestones | Product capability |
|---|---|---|
| v0.0.1 | M0–M1 | Native LLM client |
| v0.0.2 | M2 | Native command execution |
| v0.1 | M3–M4 | Minimal functional coding agent |
| v0.2 | M5–M6 | Persistent and isolated coding agent |
| v0.3 | M7–M8 | Context-aware and benchmarked agent |
| v1.0 | M9 | Supported production release |
| v2.0 | M10 | Reusable native Agent Runtime SDK |

Version numbers are provisional.

## 23. Project Management Documents

Maintain the following documents:

### ROADMAP.md

Master product vision, architecture, and milestone definitions.

Change major objectives only when approved by the project owner.

### PLAN.md

Detailed implementation plan for the currently authorized milestone.

Include:

- Tasks
- Dependencies
- Implementation decisions
- Tests
- Acceptance criteria

### STATUS.md

Actual verified project status.

Include:

- Completed milestones
- Current milestone
- Build status
- Test results
- Known blockers
- Technical debt
- Remaining work

### AGENTS.md

Persistent engineering instructions for coding agents working on the repository.

Include:

- Build commands
- Coding conventions
- Dependency restrictions
- Testing requirements
- Architecture boundaries
- Security requirements
- Documentation expectations
- Milestone authorization rules

### Architecture Decision Records

Record significant engineering decisions under docs/adr/ where appropriate.

Include:

- Context
- Decision
- Alternatives
- Consequences

Do not introduce extensive project management overhead for minor changes.

## 24. Coding Agent Operating Instructions

The coding agent must follow this roadmap as the overall project direction.

For every authorized milestone:

- Inspect the current repository.
- Read ROADMAP.md, AGENTS.md, PLAN.md, and STATUS.md.
- Verify the actual status of previous milestones.
- Create a focused implementation plan.
- Reuse existing working implementations.
- Implement the milestone in small, testable steps.
- Run relevant tests.
- Run regression tests for previous milestones.
- Update documentation.
- Update STATUS.md.
- Report actual results and remaining limitations.

Do not automatically implement every milestone in this roadmap.

Only implement the milestone explicitly authorized by the project owner.

When a milestone is complete, stop and report results.

Do not expand the scope into later milestones without approval.

If a future requirement affects a current architectural decision, preserve a reasonable extension point without implementing the future functionality prematurely.

Never invent:

- Successful builds
- Passing tests
- Benchmark results
- Provider compatibility
- Security guarantees
- Completed implementation status

Report uncertainty and blockers explicitly.

## 25. Definition of Project Success

MiniSWE++ succeeds when it provides a small, reliable, native C++ coding agent that:

- Can solve real software engineering tasks.
- Supports multiple model providers.
- Uses a simple Bash-based tool interface.
- Runs on Chromium's native asynchronous infrastructure.
- Supports safe cancellation and resource management.
- Produces inspectable execution trajectories.
- Supports isolated execution environments.
- Can be evaluated against the original mini-SWE-agent.
- Can be embedded in other C++ applications.
- Remains maintainable as Chromium and LLM APIs evolve.

The project must prioritize simplicity, reliability, maintainability, and empirical validation over feature count.

Build a useful coding agent first.

Generalize the runtime only after its architecture has been validated through real workloads.
