# Design: skills in the pi harness

Status: implemented. Reference: pi 1.8.0, commit `867444aa64f64a5dd69efe74a620530fa5fd37ea`.

## Intent

A skill is a directory with `SKILL.md`, or a Markdown file that pi would accept. At session start the harness reads the skill files, puts each visible skill's name, description and path into the system prompt, and leaves the body out. The model loads a body with the existing `read` tool. `/skill:name` followed by optional text expands to the body plus that text.

`pi::Agent` does not change. Skills are session and prompt work, the same place context files already live.

## Scope

In:

- Discover skills and put the list in the system prompt.
- Expand `/skill:name` in the terminal, plain mode and ACP.
- CLI `--skill=PATH` (repeatable) and `--no-skills`.
- List loaded skills on stderr, as context files already are.

Left out, matching what this port already leaves out of pi:

- Pi packages, extensions, `settings.json`, and `/reload`.
- A project-trust prompt. Context files already load from the working directory.
- Prompt templates, RPC, themes, and a compact `[skill]` rendering of a `read`.
- Reading `~/.pi/agent/skills`. This program's user directory is `~/.config/miniswe`.

## Discovery

Locations, first name wins:

1. Each `--skill` file or directory, in command-line order. `base::CommandLine` keeps only the last repeated switch, so the paths are collected from `argv`.
2. `<cwd>/.pi/skills`.
3. `.agents/skills` in `cwd` and each parent, stopping at the Git root when `.git` exists, otherwise at the filesystem root. `~/.agents/skills` is not a project skill when `cwd` is the home directory.
4. `~/.config/miniswe/skills`.
5. `~/.agents/skills`.

`--no-skills` skips 2 through 5. Explicit `--skill` paths still load.

Scan rules follow pi: a directory that contains `SKILL.md` is one skill; otherwise recurse, skipping names that start with `.` and `node_modules`. Under `.pi/skills` and `~/.config/miniswe/skills`, a `.md` file in the skills root is a skill. Under `.agents/skills`, a `.md` file is a skill only in a subdirectory. Only a regular file is opened. A symlink is followed; the same real path is kept once. A file larger than 1 MiB is skipped. Beyond pi: within one skills directory a real directory is entered once, so links that lead back end, and the search stops with a warning at more than 10,000 files and directories, so that a link to `/` does not read the whole disk.

`.gitignore`, `.ignore` and `.fdignore` in the scanned tree are honored with a small matcher: comments, `!`, a trailing `/`, a leading `/`, and `*` and `?`. It is not a full gitignore implementation. A `SKILL.md` that is ignored or is no regular file does not end the search in its directory, as in pi.

Frontmatter is a subset of YAML, with no YAML library (`skill_frontmatter.cc`): `name`, `description` and `disable-model-invocation`, at the top level only. Plain and quoted text over one or more lines, `|` and `>` blocks with their indicators (`>-`, `|2`), escapes and comments are read as YAML does. Other fields may hold anything, such as lists and nested fields, and are skipped. Anchors, aliases and tags are not supported. Text that is not valid UTF-8 is repaired, the name included. Missing `name` uses the parent directory name. Missing or empty `description` means the file is not a skill. A name that breaks the Agent Skills rules still loads, with a warning.

The loaded record keeps the body, so `/skill:name` needs no second read and `Session::Send` stays synchronous. A skill edited on disk is picked up the next time a session is built. `/new` keeps the skills of the running session.

Scanning blocks. The CLI loads skills before the message loop. ACP loads them on the thread pool with the context files, for that session's `cwd`. Skills still load when `--no-context-files` is set.

## System prompt

When the session has `read` or `bash` and at least one skill is visible, the prompt gains pi's `<skills>` section after `project_context` and before `cwd`. Skills with `disable-model-invocation: true` stay loaded for `/skill:name` and are omitted from this section.

## Forcing a skill

`ParseCommand` accepts `/skill:name`. `Session::Run`, `Session::Send` and the plain-mode path expand a known `/skill:name` before the text reaches the agent. An unknown name is left as ordinary user text. The live terminal does not treat `/skill:...` as an unknown command that needs a second Enter. The menu lists `skill:name`. ACP advertises one `skill:name` command per loaded skill, and expands the prompt before matching it to the message the session reports.

The session, the saved file and the model have the expanded text. What a person reads has the command: `CollapseSkillBlock()` recognizes the block as pi's `parseSkillBlock` does, and the views, the queue rows, the input history, session titles and ACP's `user_message` use it. Alt+Up and Esc put the command back into the box if sending it would give the same text again; the skill of a queued message that is not the first stays written out, because a command counts only at the start of a message.

## Security

Skill descriptions and bodies are untrusted instructions, the same class as `AGENTS.md`. Loading a skill does not run it. A `read` outside the working directory still asks. Project skill directories are not a sandbox.
