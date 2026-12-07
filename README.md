# MiniSWE++ Chat Completions client

An asynchronous, OpenAI-compatible Chat Completions client in C++ (streaming, native tool calls, cancellation, deadlines), built on [Chromium Foundation](https://github.com/bugparty/chromium-foundation) (`base`, `net`, `url`). This repository holds only the client; the Foundation is downloaded as a prebuilt release package (v0.1.1, Linux x86-64, pinned Clang and sysroot).

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
build/chat_cli --base-url=https://openrouter.ai/api/v1 --api-key-env=OPENROUTER_API_KEY \
  --model=<model> --stream --prompt="Hello"
```

Useful options: `-DFOUNDATION_VERSION=...`, `-DFOUNDATION_PACKAGE_DIR=<unpacked package>`, `-DMINISWE_INTEGRATION_TESTS=OFF` (the mock-server tests need Chromium's `net/server` sources, which the CMake file extracts from the release's source snapshot).

Docs: [API](docs/api.md), [testing](docs/testing.md), [architecture](docs/architecture.md). Goals and non-goals: no agent loop, tool execution, persistence, MCP or other APIs yet.

Status (2026-12-06): 38 unit and 30 integration tests pass in Release and Debug against Foundation v0.1.1, and under ASan and UBSan in a GN build of the same sources; live runs against OpenRouter worked (streaming, tool call round trip, cancellation). Not verified: OpenAI, vLLM, llama.cpp, Ollama, TLS failure cases, ThreadSanitizer.
