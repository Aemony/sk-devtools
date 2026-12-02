---
name: sk-diagnose
description: Find out why a running single-player game with Special K hangs, freezes, deadlocks, stutters, uses too much CPU time, or has stuck or missing input (keys, mouse, gamepad), using stacks of its threads, input state and frame times. Use when a game freezes or misbehaves with Special K and the logs don't say why. Not for Special K's settings (use sk-console), its own functions (use sk-probe) or finding game addresses (use sk-memory). Never for online games.
---

# Diagnosis

Paths are relative to the repository root, two folders above this file. Read `CLAUDE.md` there for the shared rules.

1. Read `docs/diagnose.md`. The tools are those of the `special-k` MCP server.
2. `sk_attach` at level `memory`, with a reason. Read Special K's log (`sk_log`) as well: the order and the gaps of the first seconds say a lot.
3. Hang: `sk_stacks` twice, some seconds apart. Same stack: follow what it waits for. Different: the game is running, so look at
   `sk_frames` and at what it presents.
4. Stutter: `sk_frames` with `times`, then `sk_stacks` with samples, both while it happens. Waiting is not working: see `cpu_percent`.
5. Input: `sk_input`, with the game's own state in `items` if it is known.
6. A cause that was only read from code or fits in time is a guess. Say so, and test it: compare with another build, or change one thing.
7. `sk_detach`. Report what was measured, what is a guess, and what was not tested.