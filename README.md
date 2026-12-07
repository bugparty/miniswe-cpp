# MiniSWE++

## 15 ms to start. 23 MB of memory.

How much time and memory does the **agent itself** cost, leaving the model out? Each program did the same job: a fake model on localhost asks for `echo hello` 200 times, then ends the run.

| | **MiniSWE++** | mini-SWE-agent, direct HTTP | mini-SWE-agent, default (LiteLLM) | pi | Codex CLI, sandbox off |
| --- | --- | --- | --- | --- | --- |
| Start, run one step, exit | **15 ms** | 153 ms | 1962 ms | 176 ms | 86 ms |
| 200 steps | **0.44 s** | 1.01 s | 3.32 s | 1.16 s | 3.77 s |
| Agent time per step (median) | **1.9 ms** | 4.0 ms | 6.6 ms | 4.6 ms | 17.4 ms |
| CPU time, 200 steps | **0.39 s** | 0.90 s | 3.29 s | 1.54 s | 3.33 s |
| Peak memory | **23 MB** | 45 MB | 281 MB | 206 MB | 155 MB |

Who is who:

- **mini-SWE-agent, default (LiteLLM)**: the Python original as it comes. It reaches models through [LiteLLM](https://github.com/BerriAI/litellm), an adapter library that offers one interface to 100+ model providers (request translation, error types, cost). It is what you get unless you choose another model class, and it does much more than MiniSWE++, which speaks only the OpenAI Chat Completions format. Loading it is a large part of that two-second start and of the memory.
- **mini-SWE-agent, direct HTTP**: the same Python agent with its `OpenRouterModel` class, which sends the HTTP requests itself, without an adapter library. This is the closer comparison. (Here it is pointed at the local fake model.)
- **[pi](https://github.com/earendil-works/pi)**: a coding agent for Node. Not a port of mini-SWE-agent and fuller than either; run with only its bash tool.
- **[Codex CLI](https://github.com/openai/codex)** (0.174.0, Rust): a far larger agent, with sandboxing and approvals that MiniSWE++ does not have. It is shown with its sandbox **off** and unneeded features disabled, which is its fastest setup here. With the read-only sandbox on, as you would normally run it, it took 37 ms per step and 7.59 s for the 200 steps. It speaks the Responses API, the others Chat Completions.

**What this does not show:** nothing about how well tasks get solved, and little about real-world speed. A real model takes seconds per step, so a few milliseconds of agent time will not be noticed; the start-up time and memory are what you would feel. One machine, not idle. [Run it yourself](bench/README.md).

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

A `.env` file in the current directory is **not** picked up automatically. Pass `--env-file=.env`, or put the file at `~/.config/miniswe/.env`, which is always read. (Otherwise a repository you did not write could send your key to a server of its choosing.) A line is `OPENROUTER_API_KEY=...`; `MINISWE_MODEL` and `MINISWE_BASE_URL` can go in the same file.

Variables already set in your shell win over the files, even if empty, and `--env-file` wins over the one in your home directory. Commands the model runs do not receive these values, but they can read the files.

Prebuilt binaries are attached to tagged [releases](https://github.com/bugparty/miniswe-cpp/releases), once there is one: Linux x86-64 with glibc 2.17 or newer (not musl) and `/bin/bash`.

By default every command waits for you to say yes. **This is not a sandbox**: commands run with your permissions, so they can do whatever you can. See [environment](docs/environment.md).

Networking, JSON and the event loop come from [Chromium Foundation](https://github.com/bugparty/chromium-foundation). The first configure downloads its prebuilt package (v0.1.1, Linux x86-64 only). This repository holds only the agent, plus the chat client and Bash environment it needs; the Foundation is not kept here.

Occasionally useful at configure time: `-DFOUNDATION_VERSION=...`, `-DFOUNDATION_PACKAGE_DIR=<already unpacked package>`, `-DMINISWE_INTEGRATION_TESTS=OFF` (the mock-server tests pull Chromium's `net/server` out of the source snapshot shipped with the release package).

`build/chat_cli` and `build/bash_cli` are only examples for trying a model or a command on their own. They are not the project.

Docs: [how the agent works](docs/agent.md), [client API](docs/api.md), [environment](docs/environment.md), [process management](docs/process-management.md), [testing](docs/testing.md), [architecture](docs/architecture.md), [where things stand](STATUS.md), [what's left](ROADMAP.md).

What was tested, and what was not, is in [STATUS.md](STATUS.md). The prompts come from mini-SWE-agent (MIT); see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## License

MIT, see [LICENSE](LICENSE). The binary also contains Chromium and other components under their own licenses: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
