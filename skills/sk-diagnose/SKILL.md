---
name: sk-diagnose
description: Find out why a running single-player game with Special K hangs, freezes, deadlocks, starts slowly, stutters, uses too much CPU time, conflicts with another program's hooks (overlays), or has stuck or missing input (keys, mouse, gamepad), using stacks of its threads, its modules and their loads, a timeline of its start, its hooks, input state and frame times. Use when a game freezes or misbehaves with Special K and the logs don't say why. Not for Special K's settings (use sk-console), its own functions (use sk-probe) or finding game addresses (use sk-memory). Never for online games.
---

# Diagnosis

Paths are relative to the repository root, two folders above this file. Read `CLAUDE.md` there for the shared rules.

1. Read `docs/diagnose.md`. The tools are those of the `special-k` MCP server.
2. `sk_attach` at level `memory`, with a reason. Read Special K's log (`sk_log`) as well: the order and the gaps of the first seconds say a lot.
3. Hang, or slow start: `sk_timeline` first. A `loader_lock` owner or a module `not_ready` in `now` is a lead: `sk_stacks` with that thread.
   `longest_gaps` and `sk_modules` say what was loaded, when and by whom.
4. Hang: `sk_stacks` twice, some seconds apart. Same stack: follow what it waits for. Different: the game is running, so look at
   `sk_frames` and at what it presents. Frames in Windows without names: `symbols` `server` (it downloads; say so).
   To keep the state for later or for a developer, `sk_dump` (kind `stacks`); tell the user that it holds the game's memory. For a 32-bit game, open it with the
   `x86_script` it returns (`cdb -z <dump> -cf <script>`).
   A hang that comes now and then: `sk_watch` with `hang` and a long `seconds`, while the user plays; it dumps by itself, and `read` lists the
   dumps. Choose `hang` `seconds` above the longest loading screen.
5. Stutter: `sk_frames` with `times`, then `sk_stacks` with `slow_ms` (a bit above the normal frame time) while it happens: `functions`
   says what slow frames do that others do not. Waiting is not working: see `cpu_percent`. If they read files, or loading is slow:
   `sk_files` (level `full`) while it happens, and look at `slow_frames` and `slowest`.
6. Input: `sk_input`, with the game's own state in `items` if it is known.
7. Something else in the game (an overlay, a mod) may be involved: `sk_hooks`, and compare its owners' functions with Special K's.
   Swap chain, fullscreen or HDR trouble: `sk_trace` (level `full`) while the user does what goes wrong, and `sk_screenshot` for what it looks
   like and how bright it is.
8. A cause that was only read from code or fits in time is a guess. Say so, and test it: compare with another build, or change one thing.
9. `sk_detach`. Report what was measured, what is a guess, and what was not tested.