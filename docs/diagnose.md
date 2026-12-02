# Diagnosis tools

Tools of [sk-mcp](mcp.md) that show what a game is doing. They need level memory, run outside of the game, and only read. They also work while
the game is hung, if it was attached before, or its bridge can still be reached.

## Stacks

`sk_stacks` shows where each thread is.

| Question | Call |
|---|---|
| It hangs | Once, without arguments. Look at the thread with `window` first, then at whom it `waits_for` |
| It hangs at the start, or for a moment | Several times, some time apart: the same stack twice is where it stays |
| It stutters, or uses too much CPU time | `samples` 200, `interval_ms` 10, while it happens |
| Is Special K involved? | `filter` with `SpecialK` (or the DLL's name) |

- Special K's functions have names and lines if the PDB of exactly that build is next to its DLL; otherwise the result says so.
  Functions of Windows have names if they are exported. Others are `module+offset`, in 64-bit code with the start of the function they are in,
  e.g. `exe+0x1106 (in exe+0x10f0)`, which `sk_code` can disassemble. `functions` counts by that start. Nothing is downloaded.
- `deadlock` and `waits_for` come from Windows, which knows mutexes, critical sections and sent messages. **It does not know events and slim locks
  (SRW locks)**, and not much about 32-bit games.
- Samples count time, also while a thread waits. `cpu_percent` tells working from waiting. `functions` counts all shown threads together.
- Each thread is paused while its registers and up to 128 KB of its stack are copied (how long was not measured). If sk-mcp is
  killed in just that moment, the thread stays paused.
- Code without unwind data (hook trampolines, code made while running) and 32-bit code can end a stack too early.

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

## Tested

`mcp\test\memory.ps1`, with SK 26.11.26 (x64 and 32-bit) as a local `dxgi.dll` in a small D3D11 app: a busy thread, a hung window, a deadlock (64-bit),
names from the PDB, an open menu, values next to input, marks, summaries, CSV, and a slow frame.

In NieR: Automata (64-bit, global injection, SK 26.11.26 with its PDB): stacks once, with Special K's names and lines, and sampled while
the game kept its frame rate; `sk_input` with a key, the middle mouse button and a gamepad button held, next to the game's own mouse
buttons; and frame times at 144 FPS.

Not tested: other games, games that protect themselves, and games running as administrator.
