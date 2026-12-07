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
miniswe CLI -> InteractiveAgent -> DefaultAgent   agent (also uses ChatCompletionClient)
        |
Environment            environment
        |
LocalEnvironment       local_environment: one state machine per command, OutputCollector
        |
Foundation base + POSIX  ->  bash and its descendants (one process group per command)
```

Independent of the Chat Completions client and of both CLIs. See [environment.md](environment.md) and [process-management.md](process-management.md).
