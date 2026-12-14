# The agent

A C++ port of [mini-SWE-agent](https://github.com/SWE-agent/mini-swe-agent) 2.4.6 (commit `04d809ceab9df28f9adaed044884180159172930`). **Commands run on your machine with your permissions; nothing here is a sandbox.**

| File in `src/miniswe/harness/mini/` | Ported from |
| --- | --- |
| `default_agent` | `agents/default.py` (`Run`, `Step`, `Query`, `ExecuteActions`, `AddMessages`, `Serialize`, `Save`) |
| `interactive_agent` | `agents/interactive.py` (modes `confirm` default, `yolo`, `human`) |
| `toolcall` | the bash tool, call parsing, observation and format-error texts (`models/utils/actions_toolcall.py`, `config/mini.yaml`), output decoding and submission (`environments/local.py`) |
| `default_templates.h` | the prompts of `config/mini.yaml` |

The `miniswe` program is in `src/miniswe/cli/` (from `run/mini.py`); it is not part of any library.

Output is split in three, so that the loop knows nothing about colors:

| Part | Role |
| --- | --- |
| `harness::Display` | what is shown: a model step, another message, or a notice; untrusted text already sanitized |
| `terminal/style.h` | colors and horizontal rules; knows nothing about the agent |
| `cli/view.h` | maps the first onto the second |

Color is used only when standard output is a terminal, `NO_COLOR` is empty or unset and `TERM` is not `dumb`. Otherwise the output is plain text without rules. The rule before each model step is an addition to upstream.

## Use

```sh
export OPENROUTER_API_KEY=...
build/miniswe --base-url=https://openrouter.ai/api/v1 --model=<model with tool calls> \
  --task="fix the failing test" --cwd=<repository>
```

Variables (`OPENROUTER_API_KEY`, `MINISWE_MODEL`, `MINISWE_BASE_URL`) can also come from `.env` files: `--env-file=FILE`, then `~/.config/miniswe/.env` (as upstream does with its own directory). The process environment wins. `./.env` is **not** read automatically, because an untrusted repository could point the endpoint elsewhere and receive your key. The values are not passed to commands, but commands can read any file you can, including these.

You approve every command: Enter runs it, any text rejects it with that comment, `/y` `/c` `/u` switch mode, `/h` helps. Ctrl+C stops the model request or command and asks for a comment; at a prompt it quits. End of input never approves. Prompts have their own small line editor, so that erasing works for wide characters: Left/Right, Home/End, Backspace, Delete, Ctrl+A/E/W/U/K; no history, and Ctrl+Z is off while it waits. Resizing the window while typing can garble the display, not the text. `--help` lists limits, modes and exit codes.

The run ends when a command exits 0 and its first output line is `COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT`; the rest of the output is the submission. A reply without a tool call is a format error, not completion.

## Trajectory

Written after every step (temporary file and rename, mode 0600; not `fsync`ed, so a power cut can lose it) in upstream's `mini-swe-agent-1.1` layout: `info` (`model_stats`, `config`, `mini_version`, `exit_status`, `submission`), `messages`, `trajectory_format`. **It contains the task, all command output and model replies, so it may contain secrets.** The API key is not written.

Differences from upstream's file: `config` holds only the settings listed above (model name; cwd, env overrides and timeout); `model_stats` adds `cost_reported`, `prompt_tokens`, `completion_tokens`; `extra.response` keeps id, model, choices and usage; type names are `miniswe.*`. Compatibility with upstream's trajectory viewer was not tested.

## Differences from upstream behaviour

| Topic | Here |
| --- | --- |
| Templates | Jinja subset of [minja](https://github.com/ochafik/minja) for the system and instance templates; unknown variables are errors. Variables: `task`, `system`, `release`, `version`, `machine`, `node` (not the process environment). Observation and format-error texts are fixed C++ |
| Configuration | command line only; no YAML files |
| Command environment | the `LocalEnvironment` allowlist, not the whole parent environment, plus `mini.yaml`'s `PAGER` etc. |
| Shell | Bash (upstream: `/bin/sh`); stderr merged by prefixing `exec 2>&1`, so Bash line numbers are one higher |
| Output | at most 16 MiB captured; beyond that the end is lost and the model is told |
| Cost | only what the provider reports (`usage.cost`, requested from OpenRouter). Without it the cost limit never triggers; use `--step-limit` |
| Model errors | retried like upstream (10 attempts, 4-60 s) for network, timeout, 429 and 5xx; then exit status `ModelError`. Commands are never retried |
| Reasoning | a provider's `reasoning` field is sent back as `reasoning_content` (the client's normalisation) |
| Interrupted command | reported as "may have partially run" rather than "not executed" |
| Terminal | control and text-direction characters are printed as `\uXXXX` |
| Cancellation | `SIGTERM`/`SIGHUP` or `Cancel()` end the run with exit status `Cancelled` |
| Not ported | `whitelist_actions`, `/m` multiline input and input history, multimodal output, other model classes and environments |
