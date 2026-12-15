# Architecture


```text
Application / chat_cli
        |
ChatCompletionClient            chat_completion_client
        |
OpenAI encoder / decoder / stream accumulator
        |
SseDecoder   (generic, no OpenAI knowledge)
        |
HttpClient   (generic POST, incremental body, deadlines, no OpenAI knowledge)
        |
Foundation: net::URLRequestContext, base task runners, base::Value JSON
```

Reused from the Foundation: `net::URLRequest`/`URLRequestContextBuilder` (long-lived context, connection reuse, Chromium TLS verification), `base::Value`/`JSONReader`/`JSONWriter`, `base::OneShotTimer`, `base::TimeTicks`, `SingleThreadTaskExecutor`, `foundation::InitializeAllocator()`. This repository contains no Chromium or Foundation source: it links the published prebuilt package. The generic transport and SSE decoder are new because the Foundation only had per-test `URLRequest` code. Details: [api.md](api.md), [testing.md](testing.md).

## Execution environment

```text
miniswe CLI -> InteractiveAgent -> DefaultAgent   mini (also uses ChatCompletionClient)
        |
Environment            environment
        |
LocalEnvironment       local_environment: one state machine per command, OutputCollector
        |
Foundation base + POSIX  ->  bash and its descendants (one process group per command)
```

Independent of the Chat Completions client and of both CLIs.

## The harnesses

| Directory | Library | Content |
| --- | --- | --- |
| `harness/common/` | `harness_common` | what both use: history of messages and trajectory, the interface to the user, cleaning of untrusted text, decoding of command output |
| `harness/mini/` | `mini` | the port of mini-SWE-agent, the default ([agent.md](agent.md)) |
| `harness/pi/` | `pi` | the port of pi ([pi.md](pi.md)) |

`mini` and `pi` depend on `harness_common`, not on each other ([ADR 0006](adr/0006-harness-directories.md)). None depends on a CLI.

## The pi harness

```text
miniswe --harness=pi -> pi::Session (approval, conversation)
                          |
                        pi::Agent (loop, queues, events) -> ChatCompletionClient
                          |
                        pi::Tool: bash -> Environment;  read, edit, write -> files, on the ThreadPool
```

`pi::Session` talks to its user through `pi::SessionView` (structured events: message chunks, tool calls, approval requests, notices, state). `pi::TextView` renders them as text for the terminal and the plain mode; `cli/pi_acp` (`PiAcp`) renders them as ACP v2 messages (`--acp`, [pi.md](pi.md#acp)). The library `acp` (`src/miniswe/acp/`) is JSON-RPC over stdio with the v2 connection rules and depends only on the Foundation ([ADR 0007](adr/0007-acp-v2-and-the-session-view.md)).

```text
PiTerminalUi / plain mode (TextView) --+
                                       +-- pi::SessionView -- pi::Session
PiAcp -> acp::Connection (stdio) ------+
```

See [environment.md](environment.md) and [process-management.md](process-management.md).
