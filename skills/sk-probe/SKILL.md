---
name: sk-probe
description: Hook one of Special K's own internal functions in a running game to log its arguments, callers, timing or state, or to change or skip it, without rebuilding Special K or restarting the game. Use when the console and logs don't show enough and the state can't easily be reproduced. Needs the PDB of the exact Special K build.
---

# Special K probe

Paths are relative to the repository root, two folders above this file. Read `CLAUDE.md` there for the shared rules.

1. Consider a log line in Special K's source first: simpler and safer when a rebuild and restart are possible. If the game runs
   a live patch build of Special K, `sk_live` adds it without either; see `docs/live.md`.
   Consider the console (sk-console skill) for settings.
2. Read `docs/probes.md` in full.
3. Get the exact DLL the game loads, with its PDB. Find the function in the source, then in the PDB:
   `bin\sk-sym.exe '<dll>' '<name or * pattern>'`
   No `tag=5` line: it is inlined; pick a caller. If `bin` is missing, run `build.cmd`.
4. Check in the source: which thread calls it and how often, its parameters, whether it can throw
   (then no `-Leave` on x64), and whether SK or another tool hooks it.
5. Copy `probe\examples\trace.inl`, keep it enter-only, and build it with `probe\new-probe.ps1`.
6. Ask the user, then load it with the printed command. Check `skprobe.log` for `hooked`, and that the arguments
   make sense, before relying on them: link-time code generation can change calling conventions.
7. To go further (globals with `-Also`, `-Leave`, skipping, changing arguments): stop the probe, edit, build
   and load again, one step at a time.
8. Stop it: create the `skprobe.<id>.stop` file, and check for `unhooked` in the log.
9. Report the findings with the log lines behind them, and what could not be verified.
