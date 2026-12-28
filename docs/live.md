# sk-live

Replaces functions of Special K (SK) in a running game with edited ones, a second or two after saving the source, without
restarting the game. SK keeps its state. For 64-bit and 32-bit games, and for SK's development only.

It needs an SK checkout with `tools\livepatch.bat`, whose development build includes the other half of this, and Visual Studio to build that. SK's
`docs\live-patching.md` explains the design.

`sk-live.exe` is one file that needs nothing else from here: [download it](https://github.com/Aemony/sk-devtools/releases/latest/download/sk-live.exe), or build it with
`build.cmd`. A DLL that was built on another PC, or in another folder, can't be patched: `sk-live` uses what that build left behind.

## Use

Build SK once, then start a game with that DLL, as a local `dxgi.dll` or by global injection:

```powershell
.\tools\livepatch.bat
```

For 32-bit games, build with `.\tools\livepatch.bat 32`. With both built, the game decides which one is patched.

Then let it patch on every save. Run this in the checkout, or give it the folder, and leave it running:

```powershell
C:\path\to\sk-live.exe watch
```

| Command | Does |
|---|---|
| `sk-live check <file>` | Shows which functions changed, or why it can't be patched. Needs no game |
| `sk-live check all` | Compiles and compares every file, to test `sk-live` itself. Takes about a minute |
| `sk-live patch <file>` | Applies it to the running game. A file that is as it was built goes back to the original code |
| `sk-live watch [folder]` | Does that on every save |
| `sk-live undo [all \| <file.cpp>]` | Takes back the last patch, all of them, or those of one file |
| `sk-live redo [<file.cpp>]` | Takes back that undo, for all files or one |
| `sk-live status` | Lists running games that can be patched, and their patches |

| Option | Does |
|---|---|
| `--pid <process ID>` | Chooses the game when more than one is running |
| `--full` | After a change to a header: compiles every file that uses it, see [Headers](#headers) |
| `--32` | For `check`: uses the 32-bit build |
| `--new-state` | Goes ahead when it can't tell which static variables existed before. Those start over, and once-only code runs again |

The exit code is 0 if it worked. `check all` fails if a file could not be compared, after the others are done. SK also shows a notification and writes to its log, under `Live Patch`.

To build your edits in, **close the game first**, then run `tools\livepatch.bat` as usual. SK keeps its PDB open, so
building fails while a game uses it, and that game can't be patched any more.

### Watching

- The game follows the source. Reverting a file, or changing only comments, takes its patch back.
- A game that starts gets all edits since the build, so nothing is lost by restarting it.
- More than 10 files at once look like another branch. They are not patched, but later saves are.
- Files saved together, such as a header and what uses it, become one patch. If that fails, each is tried alone.
- If a file can't be patched, the reason is also shown in the game.
- **While the compiler reads a file, the editor can't save it:** 0.2 to 0.8 seconds, shortly after the save before. Save again.

### Headers

After a change to a header, every file that the change can reach is compiled again, and the game gets one patch for all of them, or none.
65 of SK's headers, such as `config.h` and `framerate.h`, are in the precompiled header, and nearly every file uses those. There it takes (16 cores):

| Change | Time |
|---|---|
| Comments only | Under a second |
| New function, constant, enumeration or macro that nothing uses yet | 4 to 5 seconds |
| Function or class that a few files use | 8 to 15 seconds |
| Something that is used everywhere, such as `SK_ComPtr` or the constructor of `sk_config_t` | Up to 55 seconds |

- What a change can reach is worked out from the names in the source: `live\affected.h` explains how. When it can't tell, it compiles all files and says why.
- **`--full` compiles every file that uses the header.** Try it if a file seems to run old code after a change to a header, and please report that.
- The compilers run below normal priority, and fewer of them when memory is short: each needs up to 900 MB, and is stopped at 8 GB.
- Adding a member to a class in the precompiled header is refused within 5 seconds, before anything else is compiled.
- A `.cpp` file that starts to use another header is remembered, so later changes to that header reach it too.
- What a header shares between files, such as an `inline` variable or a static variable in an `inline` function, stays one variable.

### In the game

SK's control panel has a section **Live Patches**. Its checkboxes switch a file between the patch and the original code, to compare
them. The [console](console.md) has `LivePatch.Status`, `LivePatch.Undo` and `LivePatch.Redo`.

### From an assistant

`sk_live` of [sk-mcp](mcp.md) does the same as the commands above, except `watch`.

## What can change

| Change | Result |
|---|---|
| Code in functions, lambdas, `__try`, exception handlers | Applied |
| New functions, variables, `SK_RunOnce` blocks, Windows functions | Applied |
| New classes and structs, new methods that are not virtual | Applied |
| Headers, and functions or variables that one file adds and others use | Applied |
| Initial value of an existing variable | Ignored with a warning: the variable keeps its value |
| Type of an existing variable | Applied, but the variable starts over, with a warning |
| Value of an existing `enum` constant | Applied with a warning: values stored before keep the old one |
| What a lambda captures | Applied to new uses. One that is still in use, such as a running thread, keeps its old code |
| **Members of an existing class or struct**, length of an existing array | Refused, needs a new build: what exists keeps the old layout |
| Virtual functions, new `thread_local` variables, files outside of `src` and `include` | Refused, needs a new build |

- Every patch is made against the original build, not the previous patch.
- A variable that a patch adds keeps its value in later patches, also after an `undo`. To start it over, rename it.
- `undo` of the last patch takes all of its files back. Give a file name to take back only that one.
- Variables inside functions are matched by where they are used. If all those lines are gone, a variable starts over, with a warning.
- Several `SK_RunOnce` blocks inside one macro call, such as a lambda passed to a macro, are all on the same line for the compiler. Adding one there is
  refused.
- A function that never returns, such as a thread's loop, keeps running its old code. The functions it calls are replaced.
- Start-up code is replaced but does not run again.
- Adding a line can change a few functions below it too, because some macros contain the line number. That is harmless.

## What it guards against

| Problem | Handling |
|---|---|
| The game runs another build | Timestamp, size and PDB GUID must match, on both sides |
| Object files and DLL from different builds | All code that is used is compared with the DLL |
| Source changed before the build copied it | Its checksum must match the one in the object file |
| Something else hooks the function, such as a [probe](probes.md) | Refused |
| Patch too far from SK for 64-bit code | SK keeps an address nearby reserved, and refuses if Windows used another one |
| A static variable that could be either of two | Refused and named, unless you add `--new-state` |
| Half a patch | Everything is checked first, then switched between two frames. If none is drawn for two seconds, it is switched at once |
| Game running as administrator | SK turns live patching off, because any program could put a file in the folder it reads |

**Never use it in online games or games with anti-cheat.**

## How it talks to SK

SK creates `%TEMP%\SK\LivePatch\<process ID>\session.json`, with its exact build and a free address near it. `sk-live` links
the patch for that address into the same folder and writes `request.json`; SK answers in `result.json`. The next `sk-live`
command deletes folders of games that have ended. The patch format is in `live\patch.h`.

Beside each patch are what it added (`.json`) and its sources (`.txt`), for later patches to find that again, and its PDB.

If SK crashes, its crash log starts with the patches in use and their functions. The stack names patched functions, with file and line, if
`SpecialK64.pdb` is beside SK's DLL.

The compiler, its options and the exact source are read from the object file that the build left, so there is nothing to
configure. Intermediate files go to `build\LivePatch\obj\<platform>\patches` in the SK checkout: a few MB for each edited file,
and 390 MB once a header in the precompiled header was edited. They can be deleted at any time.

## Not possible yet

- More than 256 patches in one run of the game.

## Tested

- SK's development build of 26.12.28.2 as a local `dxgi.dll` in a small D3D11 app, MSVC 14.44: a second or two from
  saving `framerate.cpp` to running code, about 13 seconds for `config.cpp`. Patching and undoing the frame limiter changed the measured
  frame rate each time. Six other large files, exceptions in patches, and refusing broken patches, patches for another
  build and functions that something else hooks.
- `sk-live check all`, without edits: none of 40,924 functions in 210 files was reported as changed, and none of 37,922 in 195 files in 32-bit.
- Static variables added at about 5,700 places in those files, with other lines around them: all existing variables were matched right. Then two patches in a row:
  about 4,000 added variables found again, 2,900 new ones, none wrong. Several rounds with other random edits, in both versions.
- Headers: used by a few files and by nearly all, saved with and without the files that use them, with errors, undone and restored.
- Which files a change reaches: a different marker in each of the 1,159 `inline` functions and at 905 numbers in SK's headers, all compiled into every file, then
  compared with what was worked out for each change alone. No file that needed it would have been left out.
- 14 large files with an edit in every function, patched at once: over 1,050 functions, in 64-bit and in 32-bit.
- 25 changes to classes, structs, enums and lambdas: those that change a layout were refused.
- Switching took 4 to 17 ms for a function's first patch, and twice 454 and 703 ms, both while compilers kept all cores busy. In 32-bit 16 to 72 ms, which makes one frame longer.
  Later patches of the same function: 0.1 ms or less.
- One real game, Helltaker (Unity 2019). In 64-bit 45 patches in one session of 8 minutes, eight files active at once while playing, including
  functions that up to 9 threads were sleeping in. No stutter, no crash, exit code 0. Later three sessions of 14 to 20 patches, with variables that
  carried on from patch to patch, and a crash on purpose for the log.
- `watch`, in the small app: editors that save through a second file, saves during a compile, compile errors, 12 files at once, a new build while
  watching, and games that start and end. In Helltaker: 31 saves in two minutes while playing, 1.8 seconds from saving `framerate.cpp`
  to running code, and no longer frame than usual at a switch. Then a session of 13 to 14 patches with headers in 64-bit and 32-bit, at 60 FPS even
  while 209 files were compiled.
- `undo` and `redo` from here, SK's console, its control panel and `sk_live`.
- Crashes in patched code, for the log. Once in nine, a 32-bit app hung while SK wrote it, for reasons unknown.
- Global injection instead of a local `dxgi.dll`: Helltaker in both versions, and Celeste (32-bit, .NET, D3D9, title screen only), where 1,266 functions in 17
  files were replaced at once. Exit code 0 each time.
- Normal release builds with SK's half of this in the source: nothing of it is in the DLL, and both games run.
- **Not tested:** D3D12, Vulkan and OpenGL games, a 64-bit game other than Helltaker, a game running as administrator, and other compiler versions.
