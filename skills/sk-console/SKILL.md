---
name: sk-console
description: Inspect or change Special K's state in a running game (snapshot of swap chain, display, HDR, frame rate and overlays; logs; settings such as the frame limiter, HDR, OSD, window, input and texture cache). Use when troubleshooting Special K or a game running with it, to read live settings, test a setting without a restart, or narrow down which Special K feature causes a problem. Not for Special K's internal functions (use sk-probe) or for crashes (use logs and dumps).
---

# Special K console

Paths are relative to the repository root, two folders above this file. Read `CLAUDE.md` there for the shared rules.
The tools are those of the `special-k` MCP server (`docs/mcp.md`).

1. Find out where the game runs. If it is another machine, or the tools are missing, give the user `bin\sk-mcp.exe call`
   commands to run there. Missing tools usually mean that `build.cmd` was not run where the plugin is installed.
2. `sk_games`, then `sk_attach` at level `observe` with a reason. The user is asked; after a no, do not retry.
   Tell the user about `leftover_changes` and warnings.
3. `sk_snapshot` as the baseline, then `sk_log` for what the snapshot raises.
4. Before changing anything, read `docs/console.md`: "Syntax", "Before changing anything" and the names you need. Look names
   up with `sk_get`. A setting is not what the user expects: `sk_config` with `filter` shows which INI file sets it.
5. Ask for `settings` only when needed, and `full` only for a specific command. Prefer settings that are not global
   (`OSD.*` and `Platform.*` are shared by all games).
6. Change one thing at a time. Compare `after` with what you sent, and check the effect some other way (`sk_frames`,
   `sk_log`, `sk_screenshot` or the user). To see a variable change over time, e.g. while the user plays, `sk_watch` with `variables`.
7. `sk_detach` before the game closes, and check that everything was restored. Use `keep_changes` only when the user asks.
8. Report what you saw, what you changed and restored, and what you could not verify. If the bridge was added to the
   INI, remind the user to remove it.
