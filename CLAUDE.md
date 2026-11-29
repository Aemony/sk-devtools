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
6. The game may run on another machine. Then give the user the command file and ask for `skcon.out.txt`.
7. SK changes: if a lookup fails for a documented name, check the `AddVariable`/`AddCommand` calls in
   SK's source, and update `names.txt` and `docs/console.md`.

If you change `skcon.cpp`, keep the structs in step with SK's `include/SpecialK/command.h` and test both architectures.
