# ADR 0005: Own code for the interactive terminal

## Context
The pi harness was to accept input while the agent works, with several lines, a queue and a status line, as pi does (owner's decision of 2026-12-13). The Foundation has nothing for terminals, and a dependency needs the owner's approval.

## Decision
About 2500 lines of our own. `src/miniswe/terminal/` decodes keys, edits text and computes what to write, without I/O; `cli/terminal_ui` and `cli/terminal_mode` own the terminal. The conversation is ordinary output that the terminal wraps and keeps. Only the lines at the bottom are redrawn. `--plain` and everything that is not a terminal keep the questions line by line.

## Alternatives
- Turbo Vision: made for windows on the whole screen; needs ncurses; the licence of Borland's part is unclear.
- FTXUI: good for the layout of a whole screen, which is not needed yet.
- pi's way of drawing, which keeps the whole conversation and prints it again after a resize: clears the scrollback, with what was there before the program.

## Consequences
The terminal's own scrollback, search and selection work. Lines that were written cannot be changed, so tool output cannot be expanded later. Widths of characters come from the C library and can differ from the terminal's: that can misplace the cursor in a row, but not the rows. Lists, menus or a full-screen mode would be a reason to look at a library again; the session does not depend on the terminal code.
