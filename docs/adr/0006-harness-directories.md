# ADR 0006: The two harnesses side by side

## Context
The port of mini-SWE-agent was in `src/miniswe/agent/`, the port of pi in `src/miniswe/pi/`. The names did not show that they are alternatives, and `pi` linked the whole of `agent` to get a few helpers that both use.

## Decision
`src/miniswe/harness/mini/`, `harness/pi/` and `harness/common/`, with the libraries `mini`, `pi` and `harness_common` and the namespaces `miniswe::mini`, `miniswe::pi` and `miniswe::harness`. `mini` and `pi` depend only on `harness_common`. Only names and places changed (2026-12-14, approved by the owner). Trajectories keep `miniswe.agent.DefaultAgent` and `miniswe.agent.InteractiveAgent` as agent types, as readers may rely on them.

The interactive terminal, which only the pi harness uses, is now `cli/pi_terminal_ui` with the class `PiTerminalUi`. It stays in `cli/`, because a harness does not depend on a terminal.

## Alternatives
- `src/mini`, `src/pi` and `src/core` without `miniswe/`: include paths without the project's name, which can collide when the libraries are used elsewhere.
- Only rename `agent/`: `pi` would still depend on it.

## Consequences
Includes and namespaces of code that uses the libraries change. ADR 0003 to 0005 and older designs name the former paths.
