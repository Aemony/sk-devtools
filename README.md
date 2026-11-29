# sk-devtools

Tools, reference docs and assistant skills for troubleshooting and developing
[Special K](https://github.com/SpecialKO/SpecialK). Not for playing with it.

| Tool | Does | Docs |
|---|---|---|
| `skcon` | Runs Special K's console commands in a running game from a script | [docs/skcon.md](docs/skcon.md) |
| `sk-attach` | Loads skcon or a probe into a game that is already running | [docs/attach.md](docs/attach.md) |
| `sk-sym` | Looks up functions and globals in Special K's PDB | [docs/probes.md](docs/probes.md) |
| Probes | Hook one of Special K's own functions in a running game, to log or change it | [docs/probes.md](docs/probes.md) |

Reference: [docs/console.md](docs/console.md) describes Special K's command console, with every known
command and variable.

## Build

Needs Visual Studio with the C++ tools. Everything goes into `bin`:

```powershell
.\build.cmd
```

## Safety

- **Not for online games or games with anti-cheat.** Attaching and hooking look like an attack to it.
- Console changes are saved to INI, and `OSD.*` and `Platform.*` are shared by **all** games.
- These are debugging aids, tested only in a small D3D11 app so far; each document lists what was and
  wasn't tested.

## Skills for AI assistants

`skills` has one folder per skill, and the repository doubles as a Claude Code plugin and marketplace.

Install it once, in a terminal, from a clone of this repository:

```powershell
claude plugin marketplace add C:\path\to\sk-devtools
```

```powershell
claude plugin install sk-devtools@sk-devtools
```

With the GitHub repository, use `<owner>/sk-devtools` in place of the path in the first command. New sessions then have the
skills. An installed copy from GitHub has no `bin`; run `build.cmd` in it, or build a clone and use that.

To try it for one session without installing, run this from your project's folder:

```powershell
claude --plugin-dir C:\path\to\sk-devtools
```

| Skill | For |
|---|---|
| [sk-console](skills/sk-console/SKILL.md) | Inspecting or changing Special K's state in a running game |
| [sk-probe](skills/sk-probe/SKILL.md) | Extracting or changing what one Special K function does |

[CLAUDE.md](CLAUDE.md) has the rules shared by all of them.

## Layout

| Folder | Content |
|---|---|
| `console`, `attach`, `symbols`, `probe` | Source and scripts per tool |
| `common` | Code they share |
| `docs`, `skills` | Documentation and skills |
| `bin`, `obj`, `probe/out` | Build output, not in git |

## License

GPL-3.0, like Special K, whose interface declarations this mirrors. See [LICENSE](LICENSE).
