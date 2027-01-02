# MiniSWE++

**A coding agent for your terminal, written in C++.** Tell it what you want ("fix the failing test"), and a language model reads your code, edits files and runs the tests by proposing shell commands. By default, each command waits for your approval.

It works with **any OpenAI-compatible Chat Completions API** that supports tool calls: OpenAI, OpenRouter, a local server such as Ollama, and others. It is one self-contained binary; no Python or Node needed. It is a port of [mini-SWE-agent](https://github.com/SWE-agent/mini-swe-agent) 2.4.6 (commit `04d809ceab9df28f9adaed044884180159172930`), which does everything through Bash and has no other tools.

A second way of working is built in: `--harness=pi` is a port of [pi](https://github.com/earendil-works/pi)'s core agent harness, with `read`, `bash`, `edit` and `write` tools and a conversation that goes on after each answer. It asks before acting in the same way. `--harness=pi --acp` makes it an [ACP](https://agentclientprotocol.com) v2 agent for a client such as acptui. See [the pi harness](docs/pi.md).

[Quick start](#quick-start) · [How the agent works](docs/agent.md) · [Releases](https://github.com/bugparty/miniswe-cpp/releases)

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

## Quick start

Download a [release](https://github.com/bugparty/miniswe-cpp/releases) (Linux x86-64, glibc 2.17 or newer, not musl, with `/bin/bash`):

```sh
curl -LO https://github.com/bugparty/miniswe-cpp/releases/download/v0.1.0/miniswe-v0.1.0-linux-x86_64.tar.gz
tar xzf miniswe-v0.1.0-linux-x86_64.tar.gz
cd miniswe-v0.1.0-linux-x86_64
```

Then point it at your model provider. `--api-key-env` names the environment variable that holds the key.

```sh
# OpenAI
export OPENAI_API_KEY=...
./miniswe --base-url=https://api.openai.com/v1 --api-key-env=OPENAI_API_KEY --model=<model>

# A local Ollama server, no key
./miniswe --base-url=http://localhost:11434/v1 --no-auth --model=<model>

# OpenRouter (OPENROUTER_API_KEY is the variable read when --api-key-env is not given)
export OPENROUTER_API_KEY=...
./miniswe --base-url=https://openrouter.ai/api/v1 --model=<model>
```

It asks you for the task unless you give `--task="fix the failing test"`; `--cwd=<repository>` chooses where it works. The model must support tool calls. So far only OpenRouter has been tried with a real model; the other lines follow those services' OpenAI-compatible addresses.

**This is not a sandbox**: approved commands run with your permissions, so they can do whatever you can. See [environment](docs/environment.md). The cost limit (`--cost-limit`, default $3) works only if the provider reports the cost of each reply, as OpenRouter does; elsewhere use `--step-limit`.

### Settings in a file

Instead of exporting variables, put them in `~/.config/miniswe/.env`, which is always read:

```sh
MINISWE_BASE_URL=https://openrouter.ai/api/v1
MINISWE_MODEL=<model>
OPENROUTER_API_KEY=...
```

A `.env` file in the current directory is **not** picked up automatically; pass `--env-file=.env` if you want it. (Otherwise a repository you did not write could send your key to a server of its choosing.) Variables already set in your shell win over the files, even if empty, and `--env-file` wins over the one in your home directory. Commands the model runs do not receive these values, but they can read the files.

## Build from source

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
build/miniswe --help
```

Networking, JSON and the event loop come from [Chromium Foundation](https://github.com/bugparty/chromium-foundation). The first configure downloads its prebuilt package (v0.3.0). Building needs Linux x86-64. This repository holds only the agent, plus the chat client and Bash environment it needs; the Foundation is not kept here.

For arm64 Linux, cross-compile on x86-64 and copy `build-arm64/miniswe` over:

```sh
cmake -S . -B build-arm64 -G Ninja -DCMAKE_BUILD_TYPE=Release -DFOUNDATION_ARCH=aarch64
cmake --build build-arm64
```

Occasionally useful at configure time: `-DFOUNDATION_VERSION=...`, `-DFOUNDATION_PACKAGE_DIR=<already unpacked package>`, `-DMINISWE_INTEGRATION_TESTS=OFF` (the mock-server tests pull Chromium's `net/server` out of the source snapshot shipped with the release package).

`build/chat_cli` and `build/bash_cli` are only examples for trying a model or a command on their own. They are not the project.

Docs: [how the agent works](docs/agent.md), [the pi harness](docs/pi.md), [client API](docs/api.md), [environment](docs/environment.md), [process management](docs/process-management.md), [testing](docs/testing.md), [architecture](docs/architecture.md), [where things stand](STATUS.md), [what's left](ROADMAP.md).

What was tested, and what was not, is in [STATUS.md](STATUS.md). The prompts come from mini-SWE-agent (MIT) and the pi harness is ported from pi (MIT); see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## License

MIT, see [LICENSE](LICENSE). The binary also contains Chromium and other components under their own licenses: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
