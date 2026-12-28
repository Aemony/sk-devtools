# sk-devtools

Tools, reference docs and assistant skills for troubleshooting and developing
[Special K](https://github.com/SpecialKO/SpecialK). Not for playing with it.

| Tool | Does | Docs |
|---|---|---|
| `sk-mcp` | MCP server: lets an AI assistant inspect and adjust Special K in a running game, with permission and undo | [docs/mcp.md](docs/mcp.md) |
| | Finds and tests addresses in the game's memory, finds the code that writes them, and patches code | [docs/memory.md](docs/memory.md) |
| | Shows what a game is doing: stacks, input, frame times, modules, a timeline of its start, hooks, dumps, swap chain calls, screenshots | [docs/diagnose.md](docs/diagnose.md) |
| `sk-bridge` | The DLL in the game that sk-mcp talks to | [docs/bridge.md](docs/bridge.md) |
| `sk-attach` | Loads the bridge or a probe into a game that is already running | [docs/attach.md](docs/attach.md) |
| `sk-sym` | Looks up functions and globals in Special K's PDB | [docs/probes.md](docs/probes.md) |
| `sk-live` | Replaces functions of a running Special K with edited ones, without restarting the game | [docs/live.md](docs/live.md) |
| Probes | Hook one of Special K's own functions in a running game, to log or change it | [docs/probes.md](docs/probes.md) |

Reference: [docs/console.md](docs/console.md) describes Special K's command console, with every known
command and variable.

## Download

The [latest release](https://github.com/Aemony/sk-devtools/releases/latest) has two files:

- [`sk-live.exe`](https://github.com/Aemony/sk-devtools/releases/latest/download/sk-live.exe), for live patching only. It needs nothing else from here.
- [`sk-devtools.zip`](https://github.com/Aemony/sk-devtools/releases/latest/download/sk-devtools.zip), this repository with all tools in `bin`.

The programs are not signed, so Windows can warn about them. Antivirus software can object to `sk-attach` and `sk-bridge`, which load a DLL into a
running game.

## Build

To make them yourself. Needs Visual Studio with the C++ tools. Everything goes into `bin`:

```powershell
.\build.cmd
```

## Safety

- **Not for online games or games with anti-cheat.** Attaching and hooking look like an attack to it.
- sk-mcp asks before attaching, refuses while it finds anti-cheat running, and undoes its changes when it disconnects.
- If the game closes before that, the changes are saved, and `OSD.*` and `Platform.*` are shared by **all** games. The
  old values are kept for the next time.
- These are debugging aids, tested only in a small D3D11 app so far; each document lists what was and
  wasn't tested.

## For AI assistants

`skills` has one folder per skill, and the repository doubles as a Claude Code plugin and marketplace. The plugin
also starts sk-mcp.

Install it once, in a terminal, from the unpacked `sk-devtools.zip` or a clone of this repository:

```powershell
claude plugin marketplace add C:\path\to\sk-devtools
```

```powershell
claude plugin install sk-devtools@sk-devtools
```

With the GitHub repository, use `<owner>/sk-devtools` in place of the path in the first command. New sessions then have the
skills and the server. A plugin installed from a folder runs from that folder: keep it there. A clone has no `bin` until you
build it, nor has an installed copy from GitHub: run `build.cmd` in it, or use the zip. The server cannot start without.

To try it for one session without installing, run this from your project's folder:

```powershell
claude --plugin-dir C:\path\to\sk-devtools
```

| Skill | For |
|---|---|
| [sk-console](skills/sk-console/SKILL.md) | Inspecting or changing Special K's state in a running game |
| [sk-memory](skills/sk-memory/SKILL.md) | Finding and testing addresses in the game's memory |
| [sk-diagnose](skills/sk-diagnose/SKILL.md) | Hangs, stutters, slow starts, conflicts between hooks, and stuck or missing input |
| [sk-probe](skills/sk-probe/SKILL.md) | Extracting or changing what one Special K function does |

[CLAUDE.md](CLAUDE.md) has the rules shared by all of them.

## Layout

| Folder | Content |
|---|---|
| `mcp`, `bridge`, `attach`, `symbols`, `live`, `probe` | Source and scripts per tool |
| `console` | The known console names |
| `common` | Code they share |
| `docs`, `skills` | Documentation and skills |
| `bin`, `obj`, `probe/out` | Build output, not in git |

## License

GPL-3.0, like Special K, whose interface declarations this mirrors. See [LICENSE](LICENSE).
`common/json.hpp` is [JSON for Modern C++](https://github.com/nlohmann/json), MIT.
