# Diagnosis tools

Tools of [sk-mcp](mcp.md) that show what a game is doing, and how it was put together. They need level memory, run outside of the game, and only read. They also work while
the game is hung, if it was attached before, or its bridge can still be reached.

## Stacks

`sk_stacks` shows where each thread is.

| Question | Call |
|---|---|
| It hangs | Once, without arguments. Look at the thread with `window` first, then at whom it `waits_for` |
| It hangs at the start, or for a moment | Several times, some time apart: the same stack twice is where it stays |
| It stutters, or uses too much CPU time | `samples` 200, `interval_ms` 10, while it happens |
| It stutters now and then | `slow_ms` (e.g. 25 at 60 FPS) and `seconds` 10, while it happens: only what threads did in slow frames |
| Is Special K involved? | `filter` with `SpecialK` (or the DLL's name) |

- Special K's functions have names and lines if the PDB of exactly that build is next to its DLL; otherwise the result says so.
  Functions of Windows have names if they are exported. Others are `module+offset`, in 64-bit code with the start of the function they are in,
  e.g. `exe+0x1106 (in exe+0x10f0)`, which `sk_code` can disassemble. `functions` counts by that start. Nothing is downloaded.
- `symbols` `server` also names Windows' functions, and the game's if its PDB can be found, from `_NT_SYMBOL_PATH`, or else Microsoft's
  symbol server with a cache in `%LOCALAPPDATA%\sk-devtools\symbols`. **It downloads** what is not cached, so the first time can take
  minutes. Downloading needs the Windows SDK's debuggers (Debugging Tools for Windows): Windows' own `dbghelp.dll` cannot, and without
  them only PDBs already in the cache are used. `symbols` in the result lists the modules with and without a PDB.
- In a Unity game, `UnityPlayer.dll`'s PDB is also asked of **Unity's symbol server** (`http://symbolserver.unity3d.com/`, plain HTTP, cached
  in `%LOCALAPPDATA%\sk-devtools\symbols`), unless the symbol path already has it. Only for that module, so Unity's server is not told which
  other modules the game has. Unity has the PDBs of its released players, with lines, about 210 MB for each Unity version and architecture;
  `unity_path` in `symbols` says when it was asked. The game's own scripts (Mono's compiled code, or `GameAssembly.dll` with IL2CPP) have no
  PDB there, nor does a player that a studio built itself, nor one built into the exe (before Unity 2017.2).
- `deadlock` and `waits_for` come from Windows, which knows mutexes, critical sections and sent messages. **It does not know events and slim locks
  (SRW locks)**, and not much about 32-bit games.
- Samples count time, also while a thread waits. `cpu_percent` tells working from waiting. `functions` counts all shown threads together.
- Each thread is paused while its registers and up to 128 KB of its stack are copied (how long was not measured). If sk-mcp is
  killed in just that moment, the game's bridge resumes the thread: before pausing anything, sk-mcp has it note how often each
  thread is suspended, and a thread of the bridge that is never paused watches sk-mcp's process. With a bridge from before 0.9.0,
  or none, `unguarded` in the result says that this is not so.
- `slow_ms` samples for `seconds` (default 10, at most 60; `interval_ms` default 2) while the bridge records when each frame began,
  and keeps only the samples taken in frames longer than `slow_ms` (a frame still going at the end counts too). `slow_frames` lists the
  longest, `stacks` per thread are of those samples only, and `functions` compares: `slow_percent` of the samples in slow frames have
  the function in their stack, against `other_percent` of the others. What is high in the first and low in the second is what
  slow frames do differently. A frame's start is known to about half a millisecond.
- **Code made while running** (JIT), outside every module, is asked of the game's bridge, once per function and in one batch per stack:
  - 64-bit: the unwind data the code's maker registered with Windows (`RtlAddFunctionTable` and the like), so the stack goes on below it.
  - In a game that runs Mono (Unity's Mono games, not IL2CPP), the method's name: `mono!UnityEngine.EventSystems.EventSystem:Update+0xd1`.
    Mono is asked from a thread of the bridge, for at most 2 seconds; if Mono's own locks are held (it may be what hangs), the bridge says
    it is busy and the stack goes on without names, with a `note`. Code that is not Mono's shows as `0x… (in 0x…)`.
  - `code_outside_modules` in the result says how many functions were found and whether Mono was there. A bridge from before 0.8.0 does
    not know this (restart the game).
- Code without unwind data (hook trampolines, JIT code that did not register any) and 32-bit code can end a stack too early.

## Input

`sk_input` shows, over a time, what is down according to Windows and XInput, where the window gets its input, and Special K's input settings. With
`items`, also what the game itself believes, e.g. `exe+179D8E8:u32`. Find those addresses as in [memory.md](memory.md).

| Seen | Means |
|---|---|
| Down in the game, not in Windows | It missed the release. Pressing it once more usually helps |
| Down in Windows, not in the game | Something blocks it, e.g. Special K's input settings, or the game ignores it |
| `capture` or `focus` is not the game | Another window gets the input |
| A note about a menu, or moving | The window's thread is in a loop of Windows until that ends |

- **Keys are only looked at while the game is in front**; mouse buttons, shift, ctrl and alt always. Text cannot be recorded with it:
  only how long each key was down.
- What Special K hides from the game is not known, only its settings.
- A key sent to the game by another program in other ways than the system's input is not seen.

## Frame times

`sk_frames` with `times` gives percentiles and the ten slowest frames. The bridge looks at Special K's frame counter every half a millisecond or so
(`accuracy_ms`), so differences smaller than that mean nothing. If a `note` says that frames came too fast, only long ones count.
It is the time between presents as Special K counts them, not when they were seen on the screen.

## Modules

`sk_modules` lists the game's modules in the order Windows loaded them, from what Windows' loader keeps in the game's memory:

- `ms`: when, since the process started. `reason`: `static` (an import), `dynamic` (LoadLibrary), `delay-load`, `static (forwarder)` and so on.
  `for`: the module that needed it, if Windows knows. A Special K loaded as `dxgi.dll` shows here which module made Windows load it.
- `special_k_saw`: what Special K's log says about the load: the API (`LoadLibraryA`, `LoadLibraryExW`...), the module that called it, and the
  path it asked for, exactly as passed. Special K logs these unless its debug option for loads is off. The first load of a name only.
- `loader_lock`: the thread that holds Windows' loader lock, if one does. `not_ready`: modules whose DllMain has not run yet, or failed. Either one
  that stays is where a hang at the start or at a load usually is; `sk_stacks` with that thread shows what it does.
- `windows: false` leaves out modules of Windows that are fine; `filter` picks by path.

## Timeline

`sk_timeline` puts on one clock, in ms since the process started: threads (with their names, and where they start, e.g.
`dxgi.dll!SK_..._Thread (thread.cpp:77)` with Special K's PDB), modules (as in `sk_modules`) and the lines of all of Special K's logs of this run.

| Question | Call |
|---|---|
| Why does the start take so long? | Without arguments; `longest_gaps` says where nothing happened |
| What happened around 2.5 seconds? | `from_ms` 2000, `to_ms` 3000 |
| When did that DLL arrive, and what came after? | `filter` with its name, then `from_ms` |
| Only Special K's own threads | `kinds` `["thread"]`, `filter` `[SK]` |

- `now` says what holds things up at the moment: the loader lock's owner and modules that are not ready.
- **Threads that have ended are not listed**: Windows keeps no record of them. Nor are waits on events and slim locks: `sk_stacks` shows those.
- Special K writes the time of a log line in UTC (local time on Windows 7); the tool finds out which from the first line. Lines without a time
  get the one before them.

## Hooks

`sk_hooks` compares the code of modules in the game with their files on disk, and follows each change that is a jump, through relays, to the
code it leads to. Its module is the `owner`: `Special K`, an overlay (RivaTuner, Steam, Discord...), `the game`, or `no module` for code made
while running. It also checks the import tables of the game and of its other modules that are not part of Windows.

| Question | Call |
|---|---|
| Who hooks what? | Without arguments: Windows' graphics, input and system modules; `by_owner` counts |
| Does an overlay hook the same functions as Special K? | `owner` `RivaTuner` (or its kind), then compare `at` with Special K's |
| Is a hook of Special K missing? | `modules` `["dxgi.dll"]`, `owner` `Special K` |
| Everything | `modules` `["*"]`; slower |

- `to` lists every step: usually a relay outside any module, then the function that does the work, with Special K's names and lines if its PDB is
  next to it. Functions of Windows have names if they are exported.
- **Only the first hook of a function shows.** If two programs hook it, the second one's jump is reached from the first one's code, which this
  does not follow.
- `changed` (not a jump) is a change of another kind: a patch, or a module whose file changed on disk after it was loaded. A module changed in more
  than 300 places is only counted: it is packed, or made while running.
- Windows 11 rewrites the `fothk` section of its modules when it loads them; those are left out. Special K's own code, and writable code, are not
  checked. Delay-loaded imports and hooks in COM tables (vtables) are not seen; hooks on the functions those tables point to are.

## Dumps

`sk_dump` writes a minidump to the temporary folder (`%TEMP%\sk-devtools`), for a hang or a state to look at later in cdb or WinDbg, or to
send to whoever can read it.

| Kind | Holds | Size |
|---|---|---|
| `stacks` (default) | Threads and their stacks, modules, handles, and the memory that stacks point to | megabytes |
| `full` | All of the game's memory | as big as the game's memory; it checks for free space first |

- `threads` keeps only some threads, by id or part of their name. `comment` is stored in the dump; cdb shows it when it opens it.
- It is written from a snapshot of the game (Windows' `PssCaptureSnapshot`, a copy-on-write clone of its memory): the game is paused
  only while Windows makes that, a few milliseconds (`paused_ms`), and nothing stays paused if sk-mcp is killed. If no snapshot can be
  made, the game is paused while the dump is written, and `paused` says so. The clone shows as a second process of the game for a
  moment; `sk_dump` waits until it is gone.
- **A dump holds the game's memory**: it can hold names, paths, chat and account tokens. It stays on this machine unless the user sends it.
  Delete it when done.
- A 32-bit game is dumped by the 64-bit sk-mcp. A `stacks` dump adds each thread's 32-bit stack (up to 1 MB), its 32-bit TEB and the
  32-bit registers WOW64 saved, and writes `x86_script` next to it, a cdb command file: cdb finds those registers by itself only in a
  `full` dump, so the script points `.cxr` at each thread's. Open it with `cdb -z <dump> -cf <script>`, and delete it with the dump. In
  a `full` dump, `.effmach x86` (or `!wow64exts.sw`) is enough.

### When it hangs

For a hang that comes now and then, `sk_watch` with `hang` (`{ "seconds": 5 }`) writes a dump by itself when no frame was drawn, or
the window did not answer, for that long (level memory). It checks four times a second.

- `kind` `stacks` (default) or `full`; `dumps` (default 1, at most 3): once per hang, until that many were written.
- `read` lists them in `hangs`, with `why`, the dump, `x86_script` for a 32-bit game, and how long the game was paused; each is also a mark
  in the events. `hang_note` says when frames could not be counted (a bridge from before 0.8.0, or none), so only the window counts.
- A minimized window draws nothing and is not a hang. **A loading screen that draws nothing for that long is one**: choose `seconds`
  above the longest load.
- It can go with `items` and `variables` or alone, for as long as the watch runs (`seconds`, default 60, at most 1800); give a long
  `seconds` and `stop` it when done.

## Trace

`sk_trace` records calls to the game's DXGI swap chain and its factory for `seconds` (default 10): `ResizeBuffers`, `ResizeBuffers1`, `ResizeTarget`,
`SetFullscreenState`, `SetColorSpace1`, `SetHDRMetaData`, `SetMaximumFrameLatency`, `SetSourceSize`, `MakeWindowAssociation`, `CreateSwapChain`
and `CreateSwapChainForHwnd`, each with its arguments, result, time, thread and caller. `Present`, `Present1` and `GetBuffer` come every frame, so
they are only counted, by sync interval and flags, with how long they took and what they returned.

| Question | Do |
|---|---|
| What happens when the game goes fullscreen or changes resolution? | `start`, have the user do it, then `stop` |
| Does the game or Special K set HDR? | `start` before HDR is switched on: `SetColorSpace1` and `SetHDRMetaData`, and who calls them |
| Which present flags really reach DXGI? | `start` for a second or two, `read`: `counts` |

- It replaces entries of the **method tables** (vtables) of the swap chain that Special K reports and of its factory. Those are DXGI's own, shared by
  every swap chain of the kind, so the trace shows what reaches DXGI after Special K: callers are usually Special K's wrapper, named with file and
  line if its PDB is next to it. A flag that Special K adds, e.g. `ALLOW_TEARING`, shows in `counts`.
- `stop` and disconnecting (`sk_detach`, or sk-mcp ending) put the entries back. An entry that something else has changed since is left, and
  `left_in_place` names it; the call then still goes through the bridge, which only passes it on.
- Starting needs level `full`, as it writes to the game's memory. D3D10, D3D11 and D3D12 only: not D3D9, OpenGL or Vulkan.
- A game that is already running needs its bridge restarted (restart the game) after an update of sk-devtools, or it says it does not know `trace`.

## Files

`sk_files` records, for `seconds` (default 10, at most 120), which files the game opens and reads, how long each call took, on which
thread and from where, and which frames were slow meanwhile.

| Question | Do |
|---|---|
| Does it stutter because it reads files? | `start`, have the user play where it stutters, `read`: `slow_frames` and what was read in them |
| What does a load read, and from where? | `start` before the load, `stop` after: `files`, the most time reading first, and `slowest` with callers |
| Is it Special K or the game? | `caller` of the calls: the first frame outside Windows and Special K |

- It hooks ntdll's `NtCreateFile`, `NtOpenFile` and `NtReadFile` through Special K's own hook functions, so every way of opening or
  reading a file is seen (`CreateFileW`, `CreateFile2`, `fopen`, `ReadFile`...). Special K hooks `CreateFileW` and `ReadFile` itself, for
  HID input; those are left alone. A function that something else hooked first is not hooked, and `not_hooked` says so.
- `stop` and disconnecting disable the hooks; they stay in Special K's list, disabled, until the game closes, as a game thread may be in
  one. The first `start` takes about 12 MB of the game's memory for the records, kept for later traces.
- `slow_frames` are over `slow_ms`, default twice the median frame. Each has its opens, reads, bytes and time spent in calls, the five
  files that took the most time in it, and its first ten calls.
- `files` are files on disk only; `all` also shows pipes, devices, and handles the game opened before the trace whose file is not known
  any more. A read of a file opened before the trace is named from its handle, as it is now: `(opened before the trace)`.
- Paths are as the game passed them: `(relative)` ones are relative to a folder it had open, usually the current one.
- `ms` is how long the call took in the game's thread. A read that returns at once and finishes later (overlapped) took its time
  elsewhere. Memory-mapped files are not seen at all, nor reads through `NtReadFileScatter`.
- Starting needs level `full`, as it changes ntdll's code in the game.

## Screenshot

`sk_screenshot` returns a picture of the game's window as it is on the screen, overlays included, captured from outside the game with desktop
duplication. On a monitor in HDR it reads the screen as scRGB (16-bit floats) and reports `light`: average, median, 99th percentile and highest
brightness in nits, and how much of the picture is above SDR white (Windows' setting for that monitor), above the display's maximum, and
outside Rec.709 (wide gamut).

- The picture is SDR. `brightness` `sdr` (default) shows SDR white as white and cuts off what is brighter; `peak` shows the brightest part as white.
  `save` also writes it at full size to `%TEMP%\sk-devtools`, as PNG, and in HDR as JPEG XR with the scRGB values.
- **What is on the screen, not the swap chain**: other windows in front of the game are in it (`warning` says how much), and an exclusive
  fullscreen game may not be capturable. Windows' own colour handling (HDR, SDR white, night light) is applied.
- Needs only level `observe`.

## Tested

`mcp\test\memory.ps1`, with SK 26.11.26 (x64 and 32-bit) as a local `dxgi.dll` in a small D3D11 app: a busy thread, a hung window, a deadlock (64-bit),
names from the PDB, an open menu, values next to input, marks, summaries, CSV, and a slow frame.

In version 0.5.0, with SK 26.11.4.1 (x64 and 32-bit) the same way, on Windows 11: the order, times, reasons and parents of modules, a dynamic load, a
thread that holds the loader lock and lets go, Special K's log on the same clock as threads and modules, Special K's hooks with names and lines,
and a hook of the app's own through a relay, and one in its import table. Not tested: real games, other overlays' hooks, Windows 10, and
games without Special K's PDB.

In version 0.6.0, the same way: symbols of Windows' modules from the symbol path (with the Windows SDK's debuggers installed), dumps of both
kinds and of one thread, and that the app goes on after them. Not tested: a symbol download that is slow or fails, and opening the dumps in cdb
(they were only checked to be minidumps).

In version 0.7.0, the same way: a trace with the app's own `ResizeBuffers`, `SetColorSpace1` and a `SetMaximumFrameLatency` that fails, and
Special K's own calls, all named; `Present` counted with the flag Special K adds; the method tables put back on `stop` and on detach; and a
screenshot with the colour the app draws, on an SDR monitor. Not tested: HDR monitors (the brightness in nits, and JPEG XR), exclusive
fullscreen, D3D12, and swap chains made while tracing.

After 0.7.0, in Helltaker (a Unity game, 64-bit and 32-bit, SK 26.11.4.1 as a local `dxgi.dll`): a screenshot, a trace with Unity's
`ResizeBuffers` and Special K's `SetColorSpace1`, both named; `sk_config` with the global folder found through the registry; `sk_watch`
of SK variables while the frame limit changed; Windows' modules named from the symbol server, and later `UnityPlayer.dll` (64-bit) with names and lines from Unity's; and dumps
opened in cdb, with their comment and stacks. That test found, and these were fixed: the taskbar in front of the game was not counted as
covering it; `stop` said the trace was still recording; `sk_watch` missed a variable's last change; its reads of variables filled the
bridge's log (they are now left out of it); and a 32-bit `stacks` dump had no 32-bit stacks (now checked in cdb by `memory.ps1` too).

In version 0.8.0: in `memory.ps1`, a stack walked through code made at run time with its unwind data registered (64-bit), and one that ends
there without it (32-bit); a dump written by `sk_watch` while the window was hung, and none while it ran. In Helltaker (64-bit): sampled
stacks of the main thread through five of Mono's methods (`EventSystem:Update`, `StandaloneInputModule:ShouldActivateModule`...) and on to
`RtlUserThreadStart`, and a hang watch that wrote nothing while the game ran. Not tested: Mono in a 32-bit game, Mono while it is hung, and a
real game's hang.

In NieR: Automata (64-bit, global injection, SK 26.11.26 with its PDB): stacks once, with Special K's names and lines, and sampled while
the game kept its frame rate; `sk_input` with a key, the middle mouse button and a gamepad button held, next to the game's own mouse
buttons; and frame times at 144 FPS.

In version 0.9.0, in `memory.ps1` (x64 and 32-bit): slow frames of the app, in which it reads a file and waits, found by `slow_ms`
with the app's function only in them; the file, its reads and bytes, the slow frames it was read in and the app as caller in
`sk_files`, and the hooks disabled by `stop` and by a disconnect; dumps from a snapshot; and a thread held paused by sk-mcp resumed by
the bridge when sk-mcp was killed. Not tested in a real game: `slow_ms`, `sk_files`, and snapshot dumps of a big game.

Not tested: other games (apart from those above), games that protect themselves, and games running as administrator.
