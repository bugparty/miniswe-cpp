# ADR 0007: ACP v2 and the structured session view

## Context
The pi harness has its own terminal. A client such as acptui already has several sessions, diffs, menus and a browser view, and speaks the Agent Client Protocol. The owner asked (2026-12-14) for the pi harness as an ACP agent, in version 2 only, tested with acptui. The schema is `v2.0.0-beta.6`; acptui 0.11.1 implements it. `delivery` on `session/prompt` is not in that schema: it is the unstable RFD #1261, as acptui 0.11.1 implements it, and may change.

## Decision
- `src/miniswe/acp/` (library `acp`): JSON-RPC 2.0 over stdio, one message per line, `initialize` and version negotiation (version 2, else `-32022`), request ids, requests to the client with their replies, `$/cancel_request`. It depends only on the Foundation.
- `pi::Session` reports events through `pi::SessionView` (message chunks with ids, tool calls with state and output, approval requests answered with a decision, notices, state) instead of writing text to a `harness::UserIO`. `pi::TextView` turns the events into the text of the terminal and the plain mode, so those stay as they were. The `mini` harness keeps `UserIO`.
- `cli/pi_acp` (`PiAcp`) is the second view and handles the agent methods. `miniswe --harness=pi --acp` selects it; `--acp` without `--harness=pi`, or with `--task`, `--plain`, `--continue`, `--resume` or `--session`, is a usage error. One session lives at a time.
- Without `--yolo` every tool call waits for the client's decision, except `read` inside the working directory, which runs unasked as in the terminal. A closed pipe, a cancelled or an erroneous reply is a rejection. stdout carries only protocol messages.

## Alternatives
- ACP v1, or both: v1 is what editors speak today, but v2 was the owner's choice and Zed and JetBrains do not ship v2 yet.
- `PiAcp` drives `pi::Agent` itself: no change to `Session`, but steering, limits, resume, compaction and `/thinking` would be written twice.
- Wrapping the text `UserIO`: approvals would arrive as text, with no buttons in the client.

## Consequences
The terminal and ACP share the conversation logic; a change to `Session` is seen by both views, and the terminal tests are the check for the first. A beta schema can change: `capabilities.session: {}` already means that new, list, resume, close, prompt and cancel are supported in beta.6; the `list`, `resume` and `close` keys that are advertised as well are unknown to it and harmless. `prompt.delivery` is not in beta.6 and is advertised as the design says. Diffs of `edit` and `write` carry placeholder hunk line numbers because the file is not read to build them. No image or other non-text content, no MCP, no `auth`.
