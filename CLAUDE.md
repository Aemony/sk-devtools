# Working with sk-devtools

[README.md](README.md) lists the tools. The docs replace searching Special K's (SK's) source; read the one you need first.

## Rules

1. **Ask the user before** attaching to a game, loading a probe, writing memory (`mem` with a value), or using
   anything in "Avoid unless you mean it" in [docs/console.md](docs/console.md).
2. **Never** attach to online games or games with anti-cheat.
3. **Look before you change.** `!info <name>` and `-Probe` never execute anything; a bare console *command* name does.
   Start probes enter-only and observing.
4. **Record and restore.** Console changes persist to INI. `OSD.*` and `Platform.*` go to the user's *global* config,
   even when testing with a throwaway app and a local SK DLL. Use read-only tests where possible.
5. **Verify effects separately** from the returned value: fps, log, screenshot. `status=1` is not proof.
6. **Say what is untested.** Real games and global injection have not been tested; see each document.
7. The game may run on another machine. Then prepare files for the user to copy there, and ask for the output.
8. Stop probes when done.

## Changing the tools

- `build.cmd` builds everything into `bin`. A DLL loaded in a running game cannot be overwritten.
- After changing anything under `probe`, run `probe\test\run.cmd`.
- Keep the structs in `console/skcon.cpp` in step with SK's `include/SpecialK/command.h`, and test both architectures.
- Keep the results in `common/common.h` and the messages in `attach/attach.cpp` in step.
- If a documented console name is gone, check SK's `AddVariable`/`AddCommand` calls, and update
  `console/names.txt` and `docs/console.md`.
- Every skill: `skills/<name>/SKILL.md`, a short procedure that points to the docs rather than repeating them.
  Keep private paths and user details out of this repository.
