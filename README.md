# MiniSWE++

A native C++ implementation of mini-SWE-agent, built on [Chromium Foundation](https://github.com/bugparty/chromium-foundation) (`base`, `net`, `url`). So far: an asynchronous OpenAI-compatible Chat Completions client (streaming, native tool calls, cancellation, deadlines) an asynchronous Bash execution environment (`bash_cli`), and the agent itself (`miniswe`, see [agent](docs/agent.md)), tested against a mock model and one small live run. **Commands run with your permissions; this is not a sandbox** (see [environment](docs/environment.md)). This repository holds only these components; the Foundation is downloaded as a prebuilt release package (v0.1.1, Linux x86-64, pinned Clang and sysroot).

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
build/chat_cli --base-url=https://openrouter.ai/api/v1 --api-key-env=OPENROUTER_API_KEY \
  --model=<model> --stream --prompt="Hello"
```

Useful options: `-DFOUNDATION_VERSION=...`, `-DFOUNDATION_PACKAGE_DIR=<unpacked package>`, `-DMINISWE_INTEGRATION_TESTS=OFF` (the mock-server tests need Chromium's `net/server` sources, which the CMake file extracts from the release's source snapshot).

Docs: [agent](docs/agent.md), [client API](docs/api.md), [environment](docs/environment.md), [process management](docs/process-management.md), [testing](docs/testing.md), [architecture](docs/architecture.md), [status](STATUS.md), [roadmap](ROADMAP.md).

Test results, measurements and what has not been verified are in [STATUS.md](STATUS.md). The agent is a port of mini-SWE-agent (MIT), see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
