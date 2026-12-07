# MiniSWE++

## 14 ms to start. 22 MB of memory.

**On the same scripted job, MiniSWE++ starts over 100× sooner and finishes 200 steps 5× faster than mini-SWE-agent's default Python setup.**

| 200 agent steps | **MiniSWE++** | [pi](https://github.com/earendil-works/pi) (Node) | mini-SWE-agent (`requests`) | mini-SWE-agent (LiteLLM, default) |
| --- | --- | --- | --- | --- |
| Start and finish one step | **14 ms** | 178 ms | 149 ms | 1967 ms |
| Total time | **0.60 s** | 1.17 s | 0.99 s | 3.35 s |
| Overhead per step (median) | **2.7 ms** | 4.6 ms | 3.9 ms | 6.8 ms |
| CPU time | **0.55 s** | 1.55 s | 0.87 s | 3.29 s |
| Peak memory | **22 MB** | 206 MB | 46 MB | 281 MB |

The fine print: this measures the agent, not the model. All four talked to the same scripted model on localhost and ran `echo hello`; with a real model, each step waits seconds for the reply and these milliseconds disappear. The per-step lead over the `requests` setup shrinks as the history grows. pi is a different, fuller agent (run here with only its bash tool), not a port. One machine, not idle. [Run it yourself](bench/README.md).

A C++ rewrite of [mini-SWE-agent](https://github.com/SWE-agent/mini-swe-agent) (Python) .

The original does one thing: it lets a model run Bash on your machine. Reading code, editing files, building, running tests — all through that one command, no other tools. This rewrites the same behaviour in C++, against 2.4.6 (commit `04d809ceab9df28f9adaed044884180159172930`). Running the agent itself does not need Python.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure

export OPENROUTER_API_KEY=...
build/miniswe --base-url=https://openrouter.ai/api/v1 --model=<a model that supports tool calls> \
  --task="fix the failing test" --cwd=<repository>
```

The key can also go in `~/.config/miniswe/.env`, one line `OPENROUTER_API_KEY=...` (quotes optional, a leading `export ` optional). Or pass `--env-file=that-file` when you start it; names in that file win over the home-directory one. The model and the URL can live in the same file: `MINISWE_MODEL`, `MINISWE_BASE_URL`.

Easy to get wrong: a `./.env` in the repository **is not** read. On purpose — an untrusted repository that could change the endpoint would receive your key. A name already set in the environment wins, and an empty value counts, so a blank `OPENROUTER_API_KEY` in your shell means the one in the file is ignored. These values are not passed to commands, but commands run as you and can read the files.

By default every command waits for you to say yes. **This is not a sandbox**: commands run with your permissions, so they can do whatever you can. See [environment](docs/environment.md).

Networking, JSON and the event loop come from [Chromium Foundation](https://github.com/bugparty/chromium-foundation). The first configure downloads its prebuilt package (v0.1.1, Linux x86-64 only). This repository holds only the agent, plus the chat client and Bash environment it needs; the Foundation is not kept here.

Occasionally useful at configure time: `-DFOUNDATION_VERSION=...`, `-DFOUNDATION_PACKAGE_DIR=<already unpacked package>`, `-DMINISWE_INTEGRATION_TESTS=OFF` (the mock-server tests pull Chromium's `net/server` out of the source snapshot shipped with the release package).

`build/chat_cli` and `build/bash_cli` are only examples for trying a model or a command on their own. They are not the project.

Docs: [how the agent works](docs/agent.md), [client API](docs/api.md), [environment](docs/environment.md), [process management](docs/process-management.md), [testing](docs/testing.md), [architecture](docs/architecture.md), [where things stand](STATUS.md), [what's left](ROADMAP.md).

What was tested, and what was not, is in [STATUS.md](STATUS.md). The prompts come from mini-SWE-agent (MIT); see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
