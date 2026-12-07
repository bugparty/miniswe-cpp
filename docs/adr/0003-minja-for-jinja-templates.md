# ADR 0003: Render templates with minja

## Context
Upstream's prompts are Jinja templates. Plain `{{name}}` substitution (ADR 0002) needed them edited by hand. minja needs C++ exceptions, RTTI and nlohmann/json, which this project otherwise does not use.

## Decision
Approved by the owner: use https://github.com/ochafik/minja, the original author's continuation, unmodified, for the system and instance templates. Header and nlohmann/json 3.12.0 are downloaded at configure time and pinned by SHA-256. Only `agent/template_renderer.cc` includes them and is built with `-fexceptions -frtti`; its interface uses standard types and nothing throws across it. A `Context` subclass makes unknown variables errors.

## Alternatives
- Porting minja to `base::Value` without exceptions and RTTI: close to a rewrite that we would then maintain.
- Our own Jinja subset: cannot take other upstream templates.
- RTTI for the whole project: fails to link, because the prebuilt Foundation has no type information.

## Consequences
Upstream's prompts are used verbatim. Two third-party headers. `template_renderer.cc` must not include Foundation headers. Observation and format-error texts stay in C++: minja counts and slices strings by bytes and its `tojson` differs from Jinja's. Templates are trusted configuration.
