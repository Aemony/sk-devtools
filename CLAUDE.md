# Working with skcon

Read [docs/console.md](docs/console.md) before issuing commands. It replaces searching SK's source.
[README.md](README.md) has setup.

Rules:

1. **Look up before you run.** `!info <name>` or `-Probe` never execute anything. A bare command name does.
2. **Record the old value and restore it.** Changes persist to INI. `OSD.*` and `Platform.*` persist to
   the user's *global* config, even when testing with a throwaway app and a local SK DLL.
3. **Ask the user before** anything in "Avoid unless you mean it" in the docs, and any `mem` write.
4. **Verify effects separately.** Compare the returned value, then check the behaviour (fps, log, screenshot).
5. Names are case-sensitive. `kind=-` with `status=0` is usually a typo or a feature not yet initialised.
6. `skcon-attach64.exe <pid or exe>` (or `32`) attaches to a running game. Ask the user first, and never use it
   on online games or ones with anti-cheat. It cannot be undone until the game closes.
7. The game may run on another machine. Then give the user the command file and ask for `skcon.out.txt`.
8. Probes hook SK's own functions: read [docs/probes.md](docs/probes.md) first, and ask the user before loading one.
   Start enter-only and observing; use `-Leave`, `PROBE_SKIP` or argument changes only when needed. Stop the probe when done.
9. SK changes: if a lookup fails for a documented name, check the `AddVariable`/`AddCommand` calls in
   SK's source, and update `names.txt` and `docs/console.md`.

After changing anything under `probe`, run `probe\test\run.cmd`.
If you change `skcon.cpp`, keep the structs in step with SK's `include/SpecialK/command.h` and test both architectures.
