---
name: sk-console
description: Inspect or change Special K's state in a running game through its command console (frame limiter, HDR, OSD, window, input, texture cache, shader mods, game memory). Use when troubleshooting Special K or a game running with it, to read live settings, test a setting without a restart, or narrow down which Special K feature causes a problem. Not for Special K's internal functions (use sk-probe) or for crashes (use logs and dumps).
---

# Special K console

Paths are relative to the repository root, two folders above this file. Read `CLAUDE.md` there for the shared rules.

1. Read `docs/console.md`, at least "Syntax", "Reading results" and "Before changing anything". Find the names
   you need in its tables.
2. Find out where the game runs. On another machine, give the user a command file and ask for `skcon.out.txt`
   (`docs/skcon.md`).
3. Load the bridge, after asking the user:
   - running game: `bin\sk-attach64.exe <exe or pid>` (or `sk-attach32.exe`), which prints the config folder;
   - next launch: the `[Import.SKCon]` INI section in `docs/skcon.md`.
   If `bin` is missing, run `build.cmd`.
4. Take a baseline without side effects:
   `console\skcon.ps1 -Dir '<config folder>' -Probe`
5. For one name: `console\skcon.ps1 -Dir '<config folder>' '!info <name>'`. Never send a bare command name to see what it does.
6. Change one thing at a time. Note the old value first, compare the returned value with what you sent, and
   check the effect some other way (fps, SK's log, a screenshot or the user).
7. Restore every changed value and read it back. `OSD.*` and `Platform.*` are global to all games.
8. Report what you saw, what you changed and restored, and what you could not verify. If the INI
   section was added, remind the user to remove it.
