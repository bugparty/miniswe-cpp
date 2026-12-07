# Benchmarks

- `environment_bench.cc`: command execution; built as `build/environment_bench`.
- `agent_loop_bench.py`: the whole agent loop against other agents.

## Agent loop

One scripted model on localhost serves every agent. No API key, real model or internet access is used while measuring. Use a Release build.

```sh
# Optional: the agents to compare with, in a directory outside the repository.
python3 -m venv /tmp/bench/py
/tmp/bench/py/bin/pip install "git+https://github.com/SWE-agent/mini-swe-agent@04d809ceab9df28f9adaed044884180159172930" litellm==1.112.2
npm install --prefix /tmp/bench/pi --ignore-scripts @earendil-works/pi-coding-agent@1.8.0
npm install --prefix /tmp/bench/codex --ignore-scripts @openai/codex@0.174.0
CODEX=/tmp/bench/codex/node_modules/@openai/codex-linux-x64/vendor/x86_64-unknown-linux-musl/bin/codex

python3 bench/agent_loop_bench.py --miniswe=build/miniswe \
  --python=/tmp/bench/py/bin/python --pi=/tmp/bench/pi/node_modules/.bin/pi --codex=$CODEX
```

Codex runs in its read-only sandbox. `--codex-no-sandbox` adds a second column with the sandbox off (`danger-full-access`); the only command the scripted model asks for is `echo hello`, but decide for yourself whether to pass it.

Each option is optional except that `build/miniswe` must exist. `--steps` (200), `--rounds` (5) and `--workdir` change the run; the work directory matters because every agent writes a log there, so name one on a real disk to include disk cost. The script fails if an agent did not send back the result of every command.

What the numbers mean: a *turn* is timed by the server, from sending a reply to receiving the next request, so it is the agent's own work (parse, run `echo hello`, record, send). With a real model a step takes seconds and these differences are not noticeable. `miniswe` runs as the program (printing to `/dev/null`); mini-SWE-agent is called as `DefaultAgent`, without printing, with two of its model classes: `LitellmModel`, the default, which goes through the [LiteLLM](https://github.com/BerriAI/litellm) multi-provider adapter library, and `OpenRouterModel`, which sends the HTTP requests itself ("direct HTTP"). pi is a different and fuller agent, run in print mode with only the bash tool; it streams and appends to its log instead of rewriting it.

Codex CLI is a much larger agent. It runs here as `codex exec` with its own empty home directory and the features that do not matter for running commands switched off (the list is in the script), a non-login shell, and the Responses API, which is the only one it speaks.
