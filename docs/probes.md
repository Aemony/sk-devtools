# Probes: hooking Special K's own functions

The console only reaches what SK registered with it ([console.md](console.md)). A **probe** hooks one
of SK's internal functions in a running game, to log arguments, callers, timing or state, or to
change what it does. It needs no SK rebuild and no game restart.

**First consider a log line in SK's source.** It is simpler and safer if a rebuild and restart are
possible. Probes are for when the state cannot be reproduced, or a rebuild hides the problem.

**Never use probes on online games or games with anti-cheat.** A bad probe can crash the game.

## Steps

1. Build the tools once with `build.cmd`. Probes need Visual Studio with the C++ tools, and the **PDB
   matching the exact SK DLL the game loads**, next to the DLL. Only an exact match is accepted.

2. Find the function. `*` is a wildcard:

   ```powershell
   .\bin\sk-sym.exe 'C:\path\to\SpecialK64.dll' '*Limiter*'
   ```

   No line with `tag=5` means the function was inlined or removed: hook one that calls it.

3. Copy an example from `probe\examples` and edit it: `trace.inl` (first calls, then calls per second)
   or `time.inl` (duration; needs `-Leave`).

4. Build the probe:

   ```powershell
   .\probe\new-probe.ps1 -Dll 'C:\path\to\SpecialK64.dll' -Symbol 'SK::Framerate::Limiter::wait' -Callbacks .\my.inl
   ```

   | Option | Use |
   |---|---|
   | `-Leave` | Also call `probe_on_leave`. See below first |
   | `-Also '__target_fps'` | Adds `RVA___target_fps` for that symbol: `*sk_at <float> (RVA___target_fps)` reads the global |
   | `-Rva 62ee20` | Picks one when several functions match (overloads) |
   | `-StackBytes 8` | 32-bit with `PROBE_SKIP`: bytes of stack arguments the function itself pops (stdcall, thiscall) |

5. Load it with the command that prints, e.g.:

   ```powershell
   .\bin\sk-attach64.exe game.exe 'C:\path\to\probe-wait-....dll'
   ```

6. Read `skprobe.log` in the printed config folder. It is flushed every second.

7. Stop it by creating the `skprobe.<id>.stop` file named by `new-probe.ps1` there. The log then says
   `unhooked`. The DLL stays loaded but does nothing.

To change a probe, stop it, edit, build again and load the new one. Every build gets a new name, so the
game can keep running. Only one probe at a time can hook a function; different functions are fine.

## Callbacks

| Function | Runs |
|---|---|
| `void probe_on_start ()` | Once, before hooking |
| `ProbeAction probe_on_enter (ProbeCall&)` | On each call, on the calling thread. Return `PROBE_CALL`, or `PROBE_SKIP` to return without running SK's function (set `call.result ()` first) |
| `void probe_on_leave (ProbeCall&)` | When it returns; only with `-Leave` |
| `void probe_every_second (long calls)` | Every second, with the number of calls since the last |

`ProbeCall` has `arg (i)` (writable), `result ()`, `caller`, `user` (storage shared by enter and leave of
one call) and the raw `regs`. On x64 also `arg_float`, `arg_double`, `result_float`, `result_double`.

- **x64:** `this` is argument 0. A struct returned by value adds a hidden pointer: argument 0 for a free function, 1 for a member function.
- **32-bit:** `arg (i)` is the i-th *stack* argument; `ecx ()` is `this` for most member functions.
  Float results are not available.
- **Either:** SK is built with link-time code generation, so an internal function may use another
  calling convention than its declaration. Check values against something known first.

Rules for callbacks:

- Use `probe_log` (never blocks; drops lines if the buffer is full). No file access, locks or waiting.
- Assume several threads at once: use `Interlocked*`.
- Check pointers before following them. A crash in a callback is caught and turns the probe off,
  but a lock or an invariant it broke stays broken.
- Calls a callback makes itself into the hooked function are not reported.

## What it guards against

| Problem | Handling |
|---|---|
| Wrong SK build | Timestamp, image size and first code bytes must match, or it refuses (exit code 17) |
| Function already hooked | Refuses (18). `SK_CreateFuncHook` would silently remove the other hook. Only a jump at the first instruction is noticed |
| Callers relying on "volatile" registers (LTCG) | The stubs preserve general and XMM registers, and x87 on 32-bit. Not the upper halves of YMM, nor the flags |
| Crash in a callback | Caught and logged; the probe unhooks itself |
| SK unloaded while hooked | SK's DLL is kept loaded |
| Stopping while threads are inside | Disables, waits, then frees |

## Leave callbacks: limits

They replace the return address, which is riskier than entering:

- **x64: a C++ or structured exception leaving the function through the stub cannot be unwound, and
  ends the game.** Don't use `-Leave` on functions that may throw. Enter-only probes have no such limit.
- Stack walks during the call are cut short or wrong.
- Processes with hardware shadow stacks are refused (19).
- Beyond 64 nested calls per thread, calls run without a leave callback.

## Too late, or not possible

- Start-up code that already ran. A probe cannot be loaded through `[Import.*]` yet.
- Inlined code, and the middle of a function.
- Builds without their PDB.

## Tested

- Real SK (26.11.26 x64, 26.11.4.1 32-bit) as a local `dxgi.dll` in a small D3D11 app, on
  `SK::Framerate::Limiter::wait`: tracing, timing, leave callbacks, reading a global, skipping the function
  (the frame limit stopped working while skipped and came back), a crashing callback, replacing
  probes in the running process, and the refusals for another build and for an existing hook.
- `probe\test\run.cmd`: the stubs alone, both architectures, with and without leave callbacks: many, float and
  struct arguments, float, 64-bit and struct results, stdcall, thiscall, recursion, skipping, and
  exceptions where supported.
- **Not tested:** real games, global injection, other functions, several threads in one hooked function,
  ReShade or other hooks, and the hardware shadow stack refusal.
