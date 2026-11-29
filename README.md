# skcon

Runs [Special K](https://github.com/SpecialKO/SpecialK) console commands inside a running game from
a script, and returns the results. Meant for troubleshooting Special K.

- [docs/console.md](docs/console.md): what the console is, every known command and variable, and its quirks.
- [CLAUDE.md](CLAUDE.md): short working rules for AI assistants.

> Special K has no remote console. skcon is a small plug-in that reads commands from a text file
> next to the game's SK config and writes the results to another, so it also works when the game
> runs on a different machine and files are copied across.

## Setup

1. Build (needs Visual Studio with the C++ tools):

   ```powershell
   .\build.cmd
   ```

   This makes `skcon64.dll` and `skcon32.dll`.

2. With the game closed, add this to the game's SK INI (`skcon32.dll` and `Win32` for 32-bit games):

   ```ini
   [Import.SKCon]
   Filename=C:\path\to\skcon64.dll
   When=PlugIn
   Role=PlugIn
   Architecture=x64
   ```

3. Start the game. SK's log should say `Plug-In Init Success (skcon64.dll)`.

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

## Be careful

- Sending a bare **command** name runs it. Use `!info` first.
- Changed values are **saved to INI** on exit, and `OSD.*` and `Platform.*` are shared by **all** games.
- Check the returned value; `status=1` does not prove a value was accepted.
- Anyone who can write to that folder can run commands, including memory writes into the game.
  Remove `[Import.SKCon]` when done. Don't use it in games with anti-cheat or online play.

## Tested

x64 and 32-bit, Release builds of SK (26.11.26, 26.11.4.1) as a local `dxgi.dll` in a small D3D11 app.

Not tested: global injection, real games, other render APIs. Debug builds of SK are not supported.

Two early 32-bit runs misbehaved, with an earlier version of this code: one exited early with code 0
before any command was sent, and one frame rate change never showed up. The cause is unknown, and
later 32-bit runs were clean. If a 32-bit game misbehaves, retry without skcon.

## License

GPL-3.0, like Special K, whose interface declarations this mirrors. See [LICENSE](LICENSE).
