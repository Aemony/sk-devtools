# skcon

Runs Special K (SK) console commands inside a running game from a script, and returns the results.
[console.md](console.md) describes the console itself.

> Special K has no remote console. skcon is a small plug-in that reads commands from a text file
> next to the game's SK config and writes the results to another, so it also works when the game
> runs on a different machine and files are copied across.

## Setup

Build with `build.cmd`, then load the bridge in one of two ways.

### Through the INI

1. With the game closed, add this to the game's SK INI (`skcon32.dll` and `Win32` for 32-bit games):

   ```ini
   [Import.SKCon]
   Filename=C:\path\to\sk-devtools\bin\skcon64.dll
   When=PlugIn
   Role=PlugIn
   Architecture=x64
   ```

2. Start the game. SK's log should say `Plug-In Init Success (skcon64.dll)`.

### Into a running game

```powershell
.\bin\sk-attach64.exe game.exe
```

See [attach.md](attach.md). It prints the folder to use as `-Dir`.

## Use

`-Dir` is SK's config folder for that game: where its INI is.

```powershell
.\console\skcon.ps1 -Dir 'C:\path\to\config' 'TargetFPS' 'OSD.Show'
```

```powershell
.\console\skcon.ps1 -Dir 'C:\path\to\config' -Probe
```

```powershell
.\console\skcon.ps1 -Dir 'C:\path\to\config' '!info GetUpdate'
```

`-Probe` looks up everything in `console/names.txt` without changing anything. `!info` looks up one name.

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
  Remove `[Import.SKCon]` when done (an attached bridge goes away when the game closes). Don't use it in games with anti-cheat or online play.

## Tested

x64 and 32-bit, Release builds of SK (26.11.26, 26.11.4.1) as a local `dxgi.dll` in a small D3D11 app,
with both ways of loading.

Not tested: global injection, real games, other render APIs. Debug builds of SK are not supported.

Two early 32-bit runs misbehaved, with an earlier version of this code: one exited early with code 0
before any command was sent, and one frame rate change never showed up. The cause is unknown, and
later 32-bit runs were clean. If a 32-bit game misbehaves, retry without skcon.
