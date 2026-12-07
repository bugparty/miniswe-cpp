# ADR 0002: Port mini-SWE-agent directly instead of building an agent framework

## Context
The roadmap's first Milestone 3 text asked for a session object, a state machine, an event interface and an approval policy. The owner judged this overengineered and asked for a faithful, minimal port.

## Decision
Two classes following the Python ones, `DefaultAgent` and `InteractiveAgent`. Synchronous calls become callbacks, exceptions become a `Flow` value. They use `ChatCompletionClient` and `Environment` directly. What upstream keeps in its model and environment classes is a handful of functions in `toolcall`. Templates were plain `{{name}}` substitution (replaced by [ADR 0003](0003-minja-for-jinja-templates.md)).

## Alternatives
- The state machine and event design: more code and concepts with no consumer yet.
- A Jinja implementation: a new dependency for five variables.
- Merging stderr in `LocalEnvironment`: changes working infrastructure; a shell redirection is enough.

## Consequences
Behaviour can be compared with upstream file by file. Custom upstream YAML configurations cannot be loaded. Another front end that needs progress events must override `AddMessages` or add an interface then.
