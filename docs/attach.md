# sk-attach

Loads the [bridge](bridge.md), or a [probe](probes.md), into a game that is already running with
Special K (SK). Nothing is added to any INI.

```powershell
.\bin\sk-attach64.exe game.exe
```

```powershell
.\bin\sk-attach64.exe game.exe 'C:\path\to\probe.dll'
```

Use `sk-attach32.exe` for 32-bit games. The first argument is an exe name or a process id. Without a DLL it loads
`sk-bridge64.dll` or `sk-bridge32.dll`, which must be next to it (`build.cmd` puts them there). On success it
prints SK's config folder for the game.

| Exit code | Meaning |
|---|---|
| 0 | Attached |
| 1 | Bad arguments, no single matching process, wrong bitness, or the DLL is missing |
| 2 | Could not access the game, or a remote thread failed |
| 12 | It is already running there |
| 13, 14 | Could not list modules; SK was found but it could not start (retry later) |
| 15 | SK is not loaded in the game |
| 16 | More than one SK DLL is loaded, so it refuses to guess |
| 17, 18, 19 | Probes only: other SK build, function already hooked, hardware shadow stacks |

- Unlike `sk_attach` of [sk-mcp](mcp.md), it neither asks nor checks for anti-cheat.
- It uses a remote thread, which **anti-cheat treats as an attack** and some DRM may too. Never use it on online games.
- If the game runs as administrator, so must sk-attach.
- There is no detach. What was loaded, and SK's own DLL, stay loaded until the game closes, so SK cannot
  be fully ejected from that game any more. SK ejecting itself while attached is untested.

## Tested

x64 and 32-bit, with SK as a local `dxgi.dll` in a small D3D11 app. The refusals (no SK, two SK DLLs, already
running, wrong bitness, other build, already hooked) and keeping SK's DLL loaded were tested too, the
first two and the last with stand-in DLLs. Not tested: real games, global injection, 19.
