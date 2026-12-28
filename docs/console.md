# Special K's command console

Reference for the console inside Special K (SK), so nobody has to read its source first.

- **Source read:** SpecialK commit `94a5a244b` (2026-11-29).
- **Live check:** SK 26.11.26 (x64) and 26.11.4.1 (32-bit) as a local `dxgi.dll` in a small D3D11 app.
  Every name below was looked up there. Types are from that check; names marked † did not
  exist in that app, so their type is from source only.
- **Not checked:** global injection, real games, other render APIs. Apart from `TargetFPS`
  and `mem` reads, *effects* of settings are described from source, not tested.

SK changes over time. Trust `sk_get` without arguments over this file when they disagree.

## What it is

A table of named **commands** (do something) and **variables** (read or set a value) inside the
game process. Most variables point straight at SK's settings. The same table is used by:

| Route | Notes |
|---|---|
| In-game console | Toggle with Ctrl+Shift+Tab by default (`ConsoleToggle` in `[OSD.System]` of the global `osd.ini`). Needs the game window active and SK's control panel closed. Shows only the last result. Opening it also sets the platform overlay state, which may pause the game. |
| Key macros | Any INI section whose name contains `Macro.`, with `Key=command` lines, e.g. `Ctrl+Shift+F=OSD.FPS.Show toggle`. Per-game INI, or `Global\macros.ini`. Results are discarded. |
| `source <file>` | Runs each line of a file. Results are discarded. |
| C++ / plug-ins | `SK_GetCommandProcessor` export; what the [bridge](bridge.md) uses. |

There is **no** pipe, socket or other remote channel in SK, and nothing is written to SK's logs.
SK loads plug-ins only during start-up; `sk-attach` is the way into a running game (see [attach.md](attach.md)).

## Syntax

`name` alone, or `name arguments`. Names are **case-sensitive** (`targetfps` fails).

> A bare *variable* name reads it. A bare *command* name **executes it**.
> `sk_get` of [sk-mcp](mcp.md) finds out which it is without running it, and `sk_set` and `sk_run` only take the right kind.
> `sk_set` also refuses text that SK could not parse.

| Type | Accepts |
|---|---|
| Boolean | `true`/`1`/`on`, `false`/`0`/`off`, `toggle`/`~`/`!` |
| Int | number (decimal or `0x` hex); `++`/`inc`/`next`; `--`/`dec`/`prev`; `+++`/`cycle` (wraps within the range); `~` (negate); `+= n`; `-= n` |
| LongInt | as Int, unsigned 64-bit; `~` is bitwise NOT |
| Short | as Int |
| Float | number; `++`; `--`; `~`; `+= n`; `-= n`. `TargetFPS` and `BackgroundFPS` also take a fraction of the refresh rate, e.g. `1/2` |
| String | the rest of the line |

Double and Byte exist in the enum but cannot be created.

## Reading results

`ProcessCommandLine` returns word, arguments, result text, status, and the variable or command hit.

- **Unknown name:** status 0, empty result.
- **Status 1 does not mean the value was accepted.** Compare the returned value with what you sent:
  - Boolean, unrecognised text: ignored, status 1, old value returned.
  - Int or Float, unparsable text: becomes 0 (`OSD.Red abc` set it to 0).
  - Out of range: ignored, status 1 (`HDR.Preset 9` kept 0).
- **Status 0 does not mean it failed.** `SK::Framerate::ResetLimit` and `GetUpdate` run and report 0.
- Variables have a listener (extra code on change) or are written directly. A direct write
  changes the setting only; whether it applies at once depends on the code reading it.

## Before changing anything

- **Changes are saved.** Values backed by SK's settings are written to INI on a clean exit
  (confirmed for `TargetFPS`). Note the old value, and put it back.
- **Some are global.** `OSD.*` is stored in `Global\osd.ini` and `Platform.*` in
  `Global\platform.ini`, shared by every game using that SK install, *even when SK is loaded as a
  local DLL* (confirmed for `OSD.Red`). `Input.*`, `Window.*`, `TargetFPS` and most others go in
  the game's own INI.
- **Threads.** Commands run on the caller's thread and the processor takes no lock while
  executing (the lock is commented out). Render-related commands issued from another thread may
  race. SK itself uses a queue, `SK_DeferCommand`, for commands that would deadlock the render
  thread; it is not exported.
- **Which file wins.** `sk_config` shows SK's INI files on disk: the game's, `custom_` next to it and `Global\master_`, both of which
  override it, and the global ones. `filter` with a key, e.g. `FrameRate/TargetFPS`, gives its value in each and which is in effect.
  These are files, not live values: compare with `sk_get`.
- **Boot-time settings** (`RenderHooks.*`, probably `BufferCount`, `UseFlipDiscard` and similar)
  are read when hooks or swap chains are created. Changing them live mostly affects the next launch.

### Avoid unless you mean it

| Name | Why |
|---|---|
| `GetUpdate` | Contacts SK's update server and starts an update, even without arguments |
| `mem` with a value | Writes into the game process |
| `Memory.WorkingSet` with any value | Empties the working set (trims the game's memory) |
| `Input.Gamepad.PowerOff` † | Powers off Bluetooth controllers |
| `Display.RefreshRate` | Changes the desktop display mode |
| `D3D11.ShaderMods.Store` | Overwrites `d3d11_shaders.ini` |
| `Window.Monitor`, `Window.PreferredMonitor` | Move the game window; selection may be saved immediately |
| `Platform.AchievementTest <n>` | Shows a *fake* unlock popup. On Steam it does not store stats; GOG path not reviewed |

## Commands

| Command | Arguments | Does |
|---|---|---|
| `source` | file | Runs every line of the file. A last line without a newline loses its last character (from source) |
| `mem` | see below | Reads or writes memory |
| `GetUpdate` | [product] | Starts an update. See above |
| `SK::Framerate::ResetLimit` | none | Resets the frame limiter. Reports status 0 |
| `LivePatch.Status` | none | Lists the functions that [sk-live](live.md) replaced, and the result of the last change. Development builds only, as are the next two |
| `LivePatch.Undo` | [all \| file] | Takes back the last patch, all, or those of one source file. Returns before it is done: read `LivePatch.Status` after |
| `LivePatch.Redo` | [file] | Takes back that undo, for all files or one. Returns before it is done |
| `D3D11.ShaderMods.Load` | [ini] | (Re)loads `d3d11_shaders.ini`, or the named file |
| `D3D11.ShaderMods.Unload` | ini | Unloads a shader INI |
| `D3D11.ShaderMods.ToggleConfig` | ini | Loads it, or unloads it if loaded |
| `D3D11.ShaderMods.Store` | none | Saves the current state to `d3d11_shaders.ini` |
| `D3D11.ShaderMods.Clear` | none | Clears all shader mods |
| `D3D11.ShaderMods.Set` / `Unset` / `Toggle` | stage hash state | Stage: `Vertex`/`VS`, `Pixel`/`PS`, `Geometry`/`GS`, `Hull`/`HS`, `Domain`/`DS`, `Compute`/`CS`. Hash: hex CRC. State: `Disable`, `Wireframe`, `OnTop`, `TriggerReShade`, `HUD` (missing from its help text) |

Shader stage names are case-sensitive, states are not. `Toggle` reports status 1 even for an invalid stage or state.

### mem

`mem <type> <hex offset> [value]`

To find or test addresses, use the [memory tools](memory.md) instead: they read many values at a time, and undo what they write.

- The offset is relative to the **game EXE's base**. For an absolute address, subtract the base
  (unsigned wrap-around works).
- Types: `b` 8-bit, `s` 16-bit, `i` 32-bit, `l` 64-bit, `f` float, `d` double, `t` text.
- Integers **print in decimal** but are **written in hex**. `mem s 0` prints 23117 (0x5A4D, `MZ`).
- A bad address raises an access violation. SK does not guard it; the bridge does.
- From source, untested: `b` writes store a *character* rather than a hex number; `t` reads up to
  the terminating NUL into a 512-byte buffer, so long text overflows it; `t` values stop at a space.

## Variables

### Frame rate and presentation

| Name | Type | Meaning |
|---|---|---|
| `TargetFPS` | Float | Frame rate limit, 0 = off (applies live; tested) |
| `BackgroundFPS` | Float | Limit while in background, 0 = same as foreground |
| `LimitSite` | Int | INI `LimitEnforcementPolicy`: where the limiter waits. 2 = low latency, 4 = normal |
| `WaitForVBLANK` | Boolean | Limiter waits for VBLANK |
| `SwapWaitRatio`, `SwapWaitFract` | Float | Limiter busy-wait tuning |
| `Undershoot` | Float | Limiter undershoot percentage |
| `PresentInterval`, `PresentationInterval` | Int | VSYNC interval; both are the same setting, -1 = game decides |
| `PreRenderLimit` | Int | Maximum frames rendered ahead |
| `BufferCount` | Int | Back buffers in the swap chain |
| `SwapChainWait` | Int | Milliseconds to wait for the swap chain |
| `UseFlipDiscard` | Boolean | Flip discard |
| `MaxDeltaTime` | Int | Maximum frame delta time |
| `LatentSync.TearLocation` | Int | Scanline offset of the tear line |
| `LatentSync.ResyncRate` | Int | Resync frequency, in milliseconds or negative frames |
| `LatentSync.ShowFCATBars` | Boolean | Shows FCAT bars |
| `Streamline.TargetFPS` † | Float | Streamline limit; exists only once Streamline is hooked |
| `Streamline.PacingMode` † | Int | Frame generation pacing |
| `Render.FrameRate.SleeplessRenderThread`, `...SleeplessWindowThread` | Boolean | Removes sleeps from that thread |
| `FramePacing.DisplayPercentiles`, `.PercentilesAboveGraph`, `.ShortTermPercentiles` | Boolean | Frame pacing widget. `Framepacing.DisplayPercentiles` (lower-case p) is a separate entry |
| `FramePacing.Percentile[0].Cutoff`, `[1]` | Float | Percentile cut-offs |

### Render hooks and HDR

| Name | Type | Meaning |
|---|---|---|
| `RenderHooks.D3D9`, `D3D9Ex`, `D3D11`, `D3D12`, `OpenGL` | Boolean | Whether SK hooks that API |
| `RenderHooks.Vulkan` | Boolean | 64-bit SK only |
| `RenderHooks.D3D8`, `RenderHooks.DDraw` | Boolean | 32-bit SK only |
| `HDR.Enable` | Boolean | Off clears scRGB and HDR10; on enables scRGB if neither is on |
| `HDR.EnableSCRGB`, `HDR.EnableHDR10` | Boolean | Mutually exclusive |
| `HDR.Preset` | Int 0-3 | Activates a preset |
| `HDR.Visualization` | Int 0-11 | Debug visualization |
| `HDR.Tonemap` | Int 0-2 | Tone map |
| `HDR.HorizontalSplit`, `HDR.VerticalSplit` | Float 0-100 | Split-screen coverage |
| `HDR.AdaptiveToneMap` | Boolean | Adaptive tone mapping |
| `HDR.ContentEOTF` | Float -2.2 to 2.6 | Content EOTF |
| `HDR.Luminance` | Float 1-125 | Luminance, where 1.0 is 80 nits |

### Textures and memory

| Name | Type | Meaning |
|---|---|---|
| `TexCache.Enable`, `TexCache.IgnoreNonMipped` | Boolean | D3D11 texture cache |
| `TexCache.MinEntries`, `MaxEntries`, `MinEvict`, `MaxEvict` | Int | Cached textures, and textures to evict |
| `TexCache.MinSize`, `MaxSize` | Int | Data size, in MiB |
| `Textures.Remap`, `.Purge`, `.Trace`, `.ShowCache` † | Boolean | D3D9 only |
| `Textures.MaxCacheSize` † | Int | D3D9 only |
| `VRAM.Purge` | Int | Amount of texture memory to purge; SK itself sends 9999 and 0 |
| `DXGI.VRAMBudgetScale` | Float 0.1-5 | VRAM budget scale |
| `Memory.WorkingSet` | LongInt | Reads the working set in bytes (updated about every second) |

### Window, display, cursor, sound

| Name | Type | Meaning |
|---|---|---|
| `Window.Borderless`, `.Fullscreen`, `.Center`, `.TopMost` | Boolean | `Fullscreen` is borderless only; it can be turned on only while borderless |
| `Window.OverrideRes` | String | `WIDTHxHEIGHT`, above 320x240; `0x0` = off |
| `Window.OverrideX`, `.OverrideY` | Int | Ignored unless borderless and not fullscreen |
| `Window.OverrideMouse` | Boolean | Recompute mouse coordinates for resized windows |
| `Window.XOffset`, `.YOffset` | Int | Pixels |
| `Window.ScaledXOffset`, `.ScaledYOffset` | Float | Between -1 and 1 |
| `Window.ConfineCursor`, `.UnconfineCursor` | Boolean | Cursor clipping |
| `Window.BackgroundRender`, `.BackgroundMute` | Boolean | Background behaviour. `BackgroundRender` cannot be turned off in fake fullscreen |
| `Window.StaticRects` | Boolean | Hide client-rectangle changes from the game |
| `Window.Monitor`, `Window.PreferredMonitor` | Int | Monitor selection; `++`/`--` step and wrap |
| `Display.RefreshRate` | Float 0-1000 | Refresh override; 0 removes it |
| `Display.MultiMonitorFocus` | Boolean | Multi-monitor focus mode |
| `Cursor.Visible`, `.Manage`, `.KeysActivate` | Boolean | Cursor visibility management |
| `Cursor.Timeout` | Int | Milliseconds |
| `Sound.Volume` † | Float 0-100 | Game volume; unmutes if non-zero |
| `Sound.Mute` † | Boolean | Both need a game audio session |

### OSD and control panel

| Name | Type | Meaning |
|---|---|---|
| `OSD.Show` | Boolean | Whole OSD |
| `OSD.Red`, `.Green`, `.Blue`, `.PosX`, `.PosY` | Int | Colour (-1 = default) and position |
| `OSD.Scale` | Float | Scale |
| `OSD.FPS.Show`, `.Shaders.Show`, `.Memory.Show`, `.SLI.Show`, `.CPU.Show`, `.CPU.Simple`, `.GPU.Show`, `.GPU.PrintSlowdown`, `.Disk.Show`, `.Pagefile.Show`, `.IOPS.Show`, `.DLSS.Show`, `.DLSS.ShowPreset`, `.DLSS.ShowFrameGen` | Boolean | Individual lines |
| `OSD.Disk.Type` | Int | Disk counter type |
| `OSD.Memory.UpdateFreq`, `.CPU`, `.GPU`, `.Disk`, `.Pagefile`, `.IOPS` (each `.UpdateFreq`) | Float | Update interval |
| `GPU.StatPollFreq` | Float | Same setting as `OSD.GPU.UpdateFreq` |
| `ImGui.Active` | Boolean | Opens or closes the control panel (sets both below) |
| `ImGui.Visible`, `ImGui.NavActive` | Boolean | Panel visible; navigation active |
| `ImGui.AllowToggleKeybind` | Boolean | Whether the toggle key works |
| `ImGui.FontScale` | Float | UI scale |

SK's default `macros.ini` binds Ctrl+Shift+T to `OSD.Clock.Show`, but no such variable is registered.

### Input

`*.DisableToGame`: 0 = enabled, 1 = disabled, 2 = disabled in background.

| Name | Type |
|---|---|
| `Input.Keyboard.DisableToGame`, `Input.Mouse.DisableToGame`, `Input.Gamepad.DisableToGame` | Int |
| `Input.Keyboard.EnableAltTab`, `.EnableWinKey` (block, unblock or game behaviour) | Int |
| `Input.Keyboard.AltTabPace` (minimum ms between Alt-Tabs) | Int |
| `Input.Gamepad.DisableRumble`, `.SwapSticks`, `.InvertLX`, `.InvertLY`, `.InvertRX`, `.InvertRY` | Boolean |
| `Input.XInput.HideAllDevices`, `Input.XInput.EnableEmulation` | Boolean |
| `Input.XInput.UIController`, `Input.Steam.UIController` | Int |
| `Input.Gamepad.PowerOff` † | LongInt |
| `Input.Gamepad.DualSense.ImpulseStrL` / `R` (0-255), `.ResistStrL` / `R` and `.ResistPosL` / `R` (-1 to 1), `.RumbleStr` (12.5-100) | Float |
| `Input.Gamepad.DualSense.ImprovedRumble` | Boolean |

### Platform (achievements, overlay)

`Platform.X` and `Steam.X` are registered at start-up even without Steam. `Epic.X` † and `GOG.X` †
appear with those stores. All refer to the same settings:
`TakeScreenshot`, `ShowPopup`, `ShowPopupTitle`, `PopupAnimate`, `PlaySound` (Boolean), `PopupDuration`
(Int, ms), `PopupInset` (Float), `PopupOrigin`, `NotifyCorner` (String; GOG lacks these two).

Also `Platform.OverlayPause` (Boolean, spoofs the overlay being open, which can pause aware games)
and `Platform.AchievementTest` (Int).

### Game-specific †

`EldenRing.fClockMultiplier`, `FAR.GIWorkgroups` (Nier: Automata), `Shenmue.ClockFuzz`,
`Shenmue.NoCrops`, `Shenmue.BypassLimiter`.

## What it is useful for when debugging

| Question | Try |
|---|---|
| Is the frame limiter or VSYNC override involved? | `TargetFPS 0`, `PresentationInterval -1`, then compare |
| What does SK think its state is? | `sk_snapshot`, or `sk_get` without arguments |
| Is the texture cache at fault? | `TexCache.Enable false` |
| Is HDR processing at fault? | `HDR.Enable false` |
| Which shader draws the broken thing? | `D3D11.ShaderMods.Toggle PS <hash> Disable`, with hashes from SK's shader tools. May race; untested |
| Is input blocking at fault? | Read `Input.*.DisableToGame` |
| Is a window override at fault? | Read `Window.*` |
| What is at this address in the game? | `mem i <offset>` |
| Is memory growing? | Poll `Memory.WorkingSet` |

It **cannot** show call stacks, hook state, swap chain details or crashes. Use SK's logs and dumps for those.

## Using it from C++

Only inside the game process, and only with Release builds of SK (the `std::string` layout differs in Debug).

- `SK_ICommandProcessor* __stdcall SK_GetCommandProcessor (void)`, exported undecorated.
- Virtual function order: destructor, `FindCommand`, `AddCommand`, `RemoveCommand`, `FindVariable`,
  `AddVariable`, `RemoveVariable`, `ProcessCommandLine`, `ProcessCommandFormatted`.
- `SK_IVariable`: destructor, `getType`, `getValueString`, `getValuePointer`. Types in order: Float, Double, Boolean, Byte, Short, Int, LongInt, String.
- `SK_ICommand`: `execute`, destructor, `getHelp`, `getNumArgs`, `getNumOptionalArgs`, `getNumRequiredArgs`.
- `SK_ICommandResult` is returned by value: variable pointer, command pointer, three `std::string`
  (word, arguments, result), `int` status.
- `AddCommand` and `AddVariable` take ownership of the pointer and return null if the name exists.
  Plug-ins can add their own (not tried). `SK_CreateVar` is exported for this.
- There is no way to enumerate names. `console/names.txt` lists the known ones.
- Names are registered during start-up, some only when a feature is first used, so a lookup can fail early on.
