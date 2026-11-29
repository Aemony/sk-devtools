# skcon

Runs [Special K](https://github.com/SpecialKO/SpecialK) console commands inside a running game from
a script, and returns the results. Meant for troubleshooting Special K.

- [docs/console.md](docs/console.md): what the console is, every known command and variable, and its quirks.
- [docs/probes.md](docs/probes.md): probes, which hook Special K's own functions in a running game.
- [CLAUDE.md](CLAUDE.md): short working rules for AI assistants.

> Special K has no remote console. skcon is a small plug-in that reads commands from a text file
> next to the game's SK config and writes the results to another, so it also works when the game
> runs on a different machine and files are copied across.

## Setup

1. Build (needs Visual Studio with the C++ tools):

   ```powershell
   .\build.cmd
   ```

   This makes `skcon64.dll`, `skcon32.dll`, an attacher for each, and the symbol tool.

2. Load the bridge in one of two ways.

### Through the INI

1. With the game closed, add this to the game's SK INI (`skcon32.dll` and `Win32` for 32-bit games):

   ```ini
   [Import.SKCon]
   Filename=C:\path\to\skcon64.dll
   When=PlugIn
   Role=PlugIn
   Architecture=x64
   ```

2. Start the game. SK's log should say `Plug-In Init Success (skcon64.dll)`.

### Into a running game

For a game that is already running with SK. Nothing is added to any INI. Use `skcon-attach32.exe`
for 32-bit games, and keep it next to its DLL.

```powershell
.\skcon-attach64.exe game.exe
```

It takes an exe name or a process id, and prints the config folder to use as `-Dir`.

| Exit code | Meaning |
|---|---|
| 0 | Attached |
| 1 | Bad arguments, no single matching process, wrong bitness, or the DLL is missing |
| 2 | Could not access the game, or a remote thread failed |
| 12 | The bridge is already running there |
| 13, 14 | Could not list modules; SK was found but the bridge could not start (retry later) |
| 15 | SK is not loaded in the game |
| 16 | More than one SK DLL is loaded, so it refuses to guess |
| 17, 18, 19 | Probes only: other SK build, function already hooked, hardware shadow stacks |

- It uses a remote thread, which **anti-cheat treats as an attack** and some DRM may too. Never use it on online games.
- If the game runs as administrator, so must the attacher.
- There is no detach. The bridge, and SK's own DLL, stay loaded until the game closes, so SK cannot
  be fully ejected from that game any more. SK ejecting itself while attached is untested.

## Use

`-Dir` is SK's config folder for that game: where its INI is.

```powershell
.\skcon.ps1 -Dir 'C:\path\to\config' 'TargetFPS' 'OSD.Show'
```

```powershell
.\skcon.ps1 -Dir 'C:\path\to\config' -Probe
```

```powershell
.\skcon.ps1 -Dir 'C:\path\to\config' '!info GetUpdate'
```

`-Probe` looks up everything in `names.txt` without changing anything. `!info` looks up one name.

Without PowerShell: write commands (one per line) to a file in that folder, rename it to
`skcon.in.txt`, and read `skcon.out.txt`. A finished batch ends with `--end--`.

Output looks like this; `kind=-` means nothing was matched, or the command didn't say:

```
> TargetFPS 30
  status=1 kind=var result="30.0"
```

## Probes

The console only reaches what SK registered. To log or change one of SK's internal functions in a
running game, build a probe for it: see [docs/probes.md](docs/probes.md).

## Be careful

- Sending a bare **command** name runs it. Use `!info` first.
- Changed values are **saved to INI** on exit, and `OSD.*` and `Platform.*` are shared by **all** games.
- Check the returned value; `status=1` does not prove a value was accepted.
- Anyone who can write to that folder can run commands, including memory writes into the game.
  Remove `[Import.SKCon]` when done (an attached bridge goes away when the game closes). Don't use it in games with anti-cheat or online play.

## Tested

x64 and 32-bit, Release builds of SK (26.11.26, 26.11.4.1) as a local `dxgi.dll` in a small D3D11 app,
with both ways of loading. The attacher's refusals (no SK, two SK DLLs, already running, wrong bitness)
and keeping SK's DLL loaded were tested too, the SK DLL cases with stand-in DLLs.

Not tested: global injection, real games, other render APIs. Debug builds of SK are not supported.

Two early 32-bit runs misbehaved, with an earlier version of this code: one exited early with code 0
before any command was sent, and one frame rate change never showed up. The cause is unknown, and
later 32-bit runs were clean. If a 32-bit game misbehaves, retry without skcon.

## License

GPL-3.0, like Special K, whose interface declarations this mirrors. See [LICENSE](LICENSE).
