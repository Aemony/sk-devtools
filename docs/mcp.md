# sk-mcp

An MCP server that connects an AI assistant to a game running Special K (SK), through the [bridge](bridge.md).
The Claude Code plugin starts it by itself; `build.cmd` must have been run where it is installed.
For other clients: run `bin\sk-mcp.exe` without arguments (stdio). It must run on the machine the game runs on, on the
user's desktop.

## Tools

| Tool | Does | Level |
|---|---|---|
| `sk_games` | Lists processes that have SK loaded | none |
| `sk_attach` | Connects to a game, or asks for a higher level | asks the user |
| `sk_snapshot` | Process, SK, window, display and HDR, device, swap chain, frame rate, overlays, changes | observe |
| `sk_get` | Console names: type, exact value or help. Never runs anything | observe |
| `sk_frames` | Frame rate over a time, and how evenly frames came | observe |
| `sk_log` | Lists SK's logs, or reads the end of one | observe |
| `sk_config` | SK's INI files on disk: which exist, what `master_` and `custom_` override, a key in each file, or differences with another INI | observe |
| `sk_set` | Changes a variable; journaled | settings (some: full) |
| `sk_restore` | Puts changed settings and memory back, also settings an earlier session left | settings |
| `sk_run` | Runs a console command; not undoable | full |
| `sk_read`, `sk_capture`, `sk_diff`, `sk_watch`, `sk_code`, `sk_signature` | Find addresses in the game's memory; see [memory.md](memory.md) | memory |
| `sk_breakpoint` | Which instructions write, read or run an address (hardware breakpoints); see [memory.md](memory.md#which-code-writes-it) | full |
| `sk_patch` | Puts code into the game in a stub, without looking for room; see [memory.md](memory.md#changing-code) | full |
| `sk_stacks`, `sk_input` | Show what the game's threads do, and what input there is; see [diagnose.md](diagnose.md) | memory |
| `sk_modules`, `sk_timeline`, `sk_hooks` | Show how the game was put together: modules and their loads, one timeline of the start, and hooks; see [diagnose.md](diagnose.md) | memory |
| `sk_dump` | Writes a minidump of the game for cdb or WinDbg; see [diagnose.md](diagnose.md) | memory |
| `sk_screenshot` | A picture of the game's window as on screen, and in HDR how bright it is; see [diagnose.md](diagnose.md) | observe |
| `sk_trace` | Records the game's calls to its DXGI swap chain and factory; see [diagnose.md](diagnose.md) | full (to start) |
| `sk_files` | Records which files the game opens and reads, and in which frames; see [diagnose.md](diagnose.md#files) | full (to start) |
| `sk_write` | Writes to the game's memory or code | full |
| `sk_live` | Replaces functions of a development build of SK with edited ones, or takes that back; see [live.md](live.md) | full (to change) |
| `sk_notify` | Shows the player a notification in the game; see [Notifications](#notifications) | observe |
| `sk_detach` | Disconnects, and puts changed settings and memory back unless told to keep them | none |

Each level includes the ones before it: observe, memory, settings, full.
[console.md](console.md) lists the names. One game at a time, and one assistant per game.

Full is also needed to set `Memory.WorkingSet`, `Input.Gamepad.PowerOff`, `Display.RefreshRate`, `Window.Monitor`,
`Window.PreferredMonitor` and `Platform.AchievementTest`.

## Permission

`sk_attach` opens a window on the desktop that names the game and the level. No answer within two minutes is a no. A yes
lasts until the game, or the assistant's connection to it, ends.

It protects against mistakes, not against malice: a program that runs as the user can do all of this without asking.

`--allow level:game.exe` on the server's command line skips the window for one exe. Only the user decides that.

## Notifications

`sk_notify` shows text in the game, e.g. what to do next. `triggers` of `sk_watch` show text when a value changes, and `guide` of
`sk_capture` leads the player through steps; both work while the assistant is not active.

- They need a Special K that exports `SKX_CreateNotification`. Others are told apart by the result, which must then be said in
  the chat instead.
- They are shown where Special K's overlay is drawn, at the place the user chose for notifications. They are not shown if
  the user silenced notifications.
- The title always says that they come from the assistant. Text is plain, at most 400 bytes, and at most 20 in 10 seconds.
- `shown` means that Special K took it, not that the player saw it.

## Anti-cheat

Attaching is refused, without an override, while a known anti-cheat is running: a module in the game, or any process,
service or driver on the machine. Files next to the game only give a warning, as many such games can be started without it.

The list cannot be complete, and VAC is not detected. **Never use this on online games**, whatever it says.

## Undo

Every change made with `sk_set`, `sk_write` or `sk_patch` is undone when the assistant disconnects, in whatever way, and a
breakpoint is taken out. Exceptions:

- It was told to keep them (`sk_detach` with `keep_changes`).
- Something else has changed the value since. It is then left alone; `sk_detach` and `sk_restore` report it.
- **The game closes first.** SK then saves the changed value. The old one is in `sk-bridge.journal.json` in SK's config
  folder, the next `sk_attach` reports it, and `sk_restore` puts it back.
- Memory changes end with the game, and are not saved.
- Console commands (`sk_run`), and text that was empty before, cannot be undone.
- Live patches (`sk_live`) stay until its `undo`, or until the game closes.

## By hand

```powershell
.\bin\sk-mcp.exe call game.exe sk_snapshot
```

Arguments are `key=value`, e.g. `call game.exe sk_log file=dxgi.log filter=swap lines=20`. This asks like `sk_attach`, and
can only observe.

## Tested

`mcp\test\memory.ps1` tests the memory tools; see [memory.md](memory.md). `mcp\test\test.py` (Python) tested the rest, in
version 0.2.0, with SK 26.11.26 (x64) and 26.11.4.1 (32-bit) as a local `dxgi.dll` in a small D3D11 app: the
protocol, the tools, the levels, the permission window (answered no), undo in all the ways above except a value that
something else changed, a memory fault, and the game closing. By hand, x64 only: loading as a plug-in, and anti-cheat by
process name and by file (with stand-ins).

In use with one real game (NieR: Automata, 64-bit, global injection, in Claude Code): attaching, snapshots, logs, all memory tools,
notifications, and undoing writes.

`sk_live`: all of its actions, by hand, in the small app only.

Not tested: other real games, other render APIs, games running as administrator, and real anti-cheat.

SK can restart the game's process on its first run, so a process id seen just after the start may be gone. That may be what
an earlier 32-bit test saw as an early exit with code 0.
