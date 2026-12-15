# Design: the pi harness as an ACP v2 agent

Status: approved by the owner on 2026-12-15. Reference: ACP schema `v2.0.0-beta.6` (`schema/v2/schema.json` in agentclientprotocol/agent-client-protocol, the version acptui 0.11.1 implements), the v2 migration guide, the announcement of the v2 Preview (2026-11-20), and for `delivery` on `session/prompt` the unstable RFD #1261 as acptui 0.11.1 implements it (`docs/spec-coverage.md` there); it is not in the schema yet and may change.

## Intent

`miniswe --harness=pi --acp` speaks the Agent Client Protocol v2 on stdin and stdout, so a client draws the interface: `acptui run -- miniswe --harness=pi --acp`. We stop growing our own interface for features a client already has (several sessions, diffs, menus, a browser view). The terminal interface stays and stays the default.

Goals:

- acptui can start, prompt, approve, cancel, list and resume pi conversations, and change the mode and the thinking level.
- One copy of the conversation logic: the terminal and ACP are two views of the same `pi::Session`.

Non-goals: ACP v1, Zed and JetBrains (they do not ship v2 yet), MCP servers, images and other non-text prompt content, `auth/*`, elicitation, `session/fork`, `session/delete`, `session/set_title`, `tool_call/cancel`, remote transports, the `mini` harness.

Anti-goals: the terminal looks or behaves differently afterwards; a command runs without an approval that the user gave in the client or by `--yolo`; anything but protocol messages on stdout.

## Approaches

| Question | Chosen (owner, 2026-12-14) | Other |
| --- | --- | --- |
| Protocol version | **v2 only**, tested with acptui | v1, or both. v1 is what editors speak today, but the owner wants v2 |
| Where ACP meets pi | **`pi::Session` reports structured events**; the terminal and ACP each turn them into their output | ACP drives `pi::Agent` itself: no change to `Session`, but steering, limits, resume, compaction and `/thinking` written twice. Wrapping today's text `UserIO`: approvals would arrive as text, with no buttons in the client |

## Structure

- `src/miniswe/acp/`: JSON-RPC 2.0 over stdio and the v2 rules that do not depend on a harness: newline-delimited messages, `initialize` and version negotiation, request ids, the required error codes, requests to the client with their replies and `$/cancel_request`. It depends only on the Foundation. Library `acp`.
- `pi::Session` gets a structured view interface in place of `harness::UserIO` (the `mini` harness keeps `UserIO`). It reports what happens, not text: message chunks with a message id (reply and thinking), tool calls with their state, output and a kind, approval requests that are answered with a decision, notices (command output, retries, compaction, errors) and the state (running, waiting for the user, idle with a reason). Questions for a new message or for new limits become a state, not a prompt string.
- `cli/pi_terminal_ui` and the plain line mode in `miniswe_main.cc` render these events as the text they show today. The terminal and plain-mode tests are the acceptance test for this step: they pass with only construction changes.
- `cli/pi_acp.{h,cc}` (`PiAcp`), beside `PiTerminalUi`: maps the events to `session/update` and handles the agent methods. `miniswe_main.cc` picks it for `--acp`; `--acp` without `--harness=pi`, or with `--task`, `--plain`, `--continue`, `--resume` or `--session` (the client chooses the conversation), is a usage error.

The order of work: the structured view with the terminal unchanged, then the protocol layer, then `PiAcp`.

## Mapping

| ACP | pi |
| --- | --- |
| `initialize` | Version 2 or `-32022`. `info` names miniswe and its version. Capabilities: `session` with `list`, `resume` and `close`, and `session.prompt.delivery` with `steer` and `queue`; no image, no audio, no embedded context, no MCP, no `authMethods` |
| `session/new` `cwd` | An absolute, existing directory, or `-32602`. It is the working directory of the commands and where `AGENTS.md` and the saved conversations are looked up, as the current directory is today. Model, provider, limits and `--yolo` come from the command line and environment as today |
| `session/prompt` | Text blocks are joined; a `resource_link` (which v2 requires every agent to take) becomes a line with its name and URI, for the model to read with its tools; any other block: `-32602`. Idle: the run starts and the response gives the id of the user message, as soon as it is in the history. Running: `delivery` `steer` is `Delivery::kSteer` (after the running tools), `queue` or none is `Delivery::kFollowUp` (when the agent would stop); the response comes when the agent takes the message, in order. `$/cancel_request` for a prompt not taken yet withdraws it and answers `-32800`. A text starting with `/` goes to the commands, as in the plain mode |
| `session/cancel` | `Session::Interrupt()`. Queued prompts get `-32800`, an open permission request `$/cancel_request`; the turn ends idle with `cancelled` |
| `session/close` | As cancel, then the session is gone; later requests for it get `-32002` |
| `session/list` | `ListSessions()` for `cwd` (or the `cwd` of the process), newest first; title from the first message, `updatedAt` from the file |
| `session/resume` | Opens the saved file. With `replayFrom` `start`: the history is sent as `user_message`, `agent_message`, `agent_thought` and finished `tool_call_update`s, then `replay_complete`. Without `replayFrom`: no replay. Then the state, idle |
| reply and thinking deltas | `agent_message_chunk`, `agent_thought_chunk`, with the id of the message |
| tool calls | `tool_call_update`: created `pending` with a title and kind (`bash` execute; `read` read; `grep`, `find`, `ls` search; `edit`, `write` edit), then `in_progress`, then `completed` or `failed` with the output as text; for `edit` and `write` a `diff` content as well |
| approval | `session/request_permission` with the tool call as subject and `allow_once`, `allow_always`, `reject_once`. `allow_always` switches the session to yolo and updates the mode option. Cancelled or an error reply: rejected, as `nullopt` is today |
| state | `state_update`: `running`; `requires_action` while a permission request is open; `idle` with `end_turn` (stopped), `cancelled` (aborted), `max_turn_requests` (step, cost or time limit; the client is never asked for new limits), `error` (model error, with a `notice` carrying the message) |
| mode | Config option `mode` (category `mode`): `confirm` and `yolo`, like `/c` and `/y` |
| thinking | Config option `thinking` (category `thought_level`) with the levels `Session::ThinkingLevels()` finds; sent with `config_option_update` when they are known. `session/set_config_option` sets either option |
| commands | `available_commands_update` with `compact` and `session`. `new`, `resume`, `y`, `c`, `thinking` and `quit` are what the client already does |
| compaction, retries | `compaction_update` around a compaction; a retry is a `notice` |
| usage | `usage_update` with the context tokens and the cost so far |

One `Session` lives at a time. `session/new` or `session/resume` while one is open closes the old one first, as cancel does. acptui opens a process per tab, so tabs still run side by side.

## Rules kept

- Model output and anything from the client are untrusted. Without `--yolo` every tool call waits for the client's decision; a broken pipe or an unknown reply never counts as consent.
- stdout carries only protocol messages. Diagnostics go to stderr. No key is ever in a message.
- Reading stdin never blocks the sequence: the descriptor is watched; a line longer than 64 MiB ends the connection. End of input ends the process, after the running command is stopped.
- Text from the model is sent as it is, without `SanitizeForTerminal()`: the client draws it, and acptui does not interpret HTML or escapes. Invalid UTF-8 is replaced before it is put into JSON.

## Tests

- Unit tests for `acp`: framing, partial and overlong lines, `initialize` with versions 1, 2 and 3, requests before `initialize` (`-32600`), unknown methods (`-32601`), a `null` id, a batch, replies to the agent's own requests and `$/cancel_request`.
- Unit tests for the structured `Session` view: the events of a run with a tool call, an approval, a cancel and a limit.
- Integration test: the test spawns `miniswe --harness=pi --acp` against the fake model server (`tests/test_http_server`), plays a client and checks the messages for: a turn with a bash call that is approved and one that is rejected, a prompt sent with `steer` and one with `queue` while the agent works, a withdrawn one, a `resource_link`, cancel, list and resume with replay, set_config_option.
- The existing terminal and plain-mode tests, unchanged in what they check.
- By hand, recorded in `STATUS.md` (acptui is a tool on the tester's machine, not a dependency of the build or of CI): acptui 0.11.1 with the local model, through new, prompt, approve, cancel, mode, thinking, resume.

## Documentation

`docs/pi.md` (an ACP section and what is not supported), `docs/architecture.md` (the `acp` library and `PiAcp`), `docs/testing.md`, `STATUS.md`, and ADR 0007: ACP v2 and the structured session view.

## Left to the builder

Names and shapes of the view interface and its event types; how message ids are made (unique within the process and stable in a saved file, so that a replay gives the same ids); how the plain line mode is ported; the exact titles of tool calls.
