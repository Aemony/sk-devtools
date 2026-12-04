# Memory tools

Tools of [sk-mcp](mcp.md) that find addresses in a game's memory and code, test what they do, and find them again in
other builds of the game. **Never use them on online games**, whatever the anti-cheat check says.

| Tool | Does | Level |
|---|---|---|
| `sk_read` | Reads typed values | memory |
| `sk_write` | Writes values or code; undone on disconnect | full |
| `sk_capture` | Takes labelled snapshots of a module's data | memory |
| `sk_diff` | Finds data that tells the labels apart | memory |
| `sk_watch` | Records in the background when values, or SK's console variables, change | memory (variables alone: observe) |
| `sk_code` | Finds patterns and references, and disassembles | memory |
| `sk_signature` | Makes patterns that find an address in other builds | memory |

## Addresses

Numbers are **always hexadecimal**, with or without `0x`. (Values in `sk_write` are decimal unless they start with `0x`.)

| Text | Means |
|---|---|
| `exe+1029F88` | An offset in the game's exe |
| `sk+CC0DF0`, `dxgi.dll+10` | In Special K, or any other module |
| `7ff640f50000` | An absolute address |
| `[exe+1000]+18` | Follows the pointer at `exe+1000`, then adds 18 |
| `[[exe+1000]+18]+4` | Follows two |

A module name that could be read as a number needs quotes or its extension: `"add"+10` or `add.dll+10`.

Types: `u8 i8 u16 i16 u32 i32 u64 i64 f32 f64 ptr`. An item is `address:type:count`, where the type defaults to `u32`.

## Finding what tells two states apart

1. `sk_capture` with action `guide`, which tells the user in the game what to do and which key to press, step by step, or with
   `arm`, e.g. `{ "F9": "menu", "F10": "gameplay", "F11": "pause" }`. **Let the user press the keys.**
   Guessing from the time which state a snapshot is of is what goes wrong most: one wrong label hides the right address.
2. Have the user visit each state **more than once**, in a different order, and press the key each time. Include states
   that look alike but must differ, and loading screens.
3. `sk_diff`, with states that must have the same value in one group: `[["boot menu", "menu"], ["gameplay", "pause"]]`.
4. Too many matches: `small` and `referenced`, or better, more captures. None: a label may be wrong or in the wrong group, the
   type may be another, or the value may not be in the exe's data.
5. **A match only correlates.** `sk_code` with `refs` shows what the code does with it. Good signs are a comparison
   with a constant, or a function that only returns it. Counters and array sizes that were filled once look like flags.
6. `sk_watch` it while the user plays, for longer than the captures, and through states that were not captured.

## Comparing over time

`sk_watch` with `keys` lets the user mark what starts, e.g. `{ "F9": "uncapped", "F10": "capped" }`; `mark` does it from here. Then `read` with
`summary`: per mark, the least, most and average (by time), changes, seconds at each value, and the fastest change per second, over
a tenth of a second. That answers most questions, e.g. whether something moves as fast in both, without reading thousands of events.
`save` writes all of it to a CSV file in the temporary folder, with a column per value, and returns its path.

`variables` adds Special K's console variables, e.g. `FPS.Target` or `TargetFPS`, next to the addresses: then "the limit was 60, and the
game's own counter did this" is one record. They are read through the bridge, at most every 50 ms, so a change that is undone within that
time can be missed. With variables alone, `observe` is enough. If the bridge stops answering, they stop being read, and `read` says why
in `variables_stopped`; addresses go on.

`hang` writes a dump when the game stops drawing frames or its window stops answering; see
[diagnose.md](diagnose.md#when-it-hangs). It needs level memory.

Only a module's writable sections are captured (default: the exe's). What is on the heap has to be reached through
a pointer in there.

## Testing what an address does

`sk_write` puts everything back on `sk_detach`, `sk_restore`, and when the assistant disconnects in any way.

- Read first. Nothing is written unless everything in the call can be read.
- A value that the game writes every frame cannot be held this way.
- What the game changed in the meantime is left alone, and reported as skipped.
- Writes of 1, 2 and 4 bytes (and 8 in 64-bit games) happen in one step if aligned. The game's threads are not paused, so
  **longer changes to code that is running can crash it**.
- Changes end with the process; unlike settings, nothing is kept for the next time.

## Surviving updates

`sk_signature` makes patterns from the instructions that refer to an address, with the parts that change between builds
hidden, and proves that each matches exactly once. Pass other builds of the exe in `files`.

- `agreement` counts where the patterns lead in each file. **Trust an address that many patterns agree on.**
- `match + end_offset + value at (match + disp_offset)` is the address in 64-bit games.
- An address without references is probably a field. Find the object's start, and add the field's offset yourself.
- A file that is encrypted on disk (some DRM) cannot be checked.

## How it works

- Reading, captures and searches happen in sk-mcp, through a handle that can only read. Nothing runs in the game, and a
  wrong address cannot crash it.
- Writing happens in the [bridge](bridge.md), which keeps the old bytes.
- Disassembly uses the debugger engine that comes with Windows, on a temporary copy of the module. No debugger is attached.
- Armed keys, also of a guide, are checked with `GetAsyncKeyState`, only those keys, and for at most 30 minutes. The game sees them too.
- In 64-bit games, function starts come from the unwind data, so functions without any (leaf functions) have none.

## Tested

`mcp\test\memory.ps1`, with SK 26.11.26 (x64 and 32-bit) as a local `dxgi.dll` in a small D3D11 app: every tool, the levels,
the refusals, undo in all the ways above, a killed server, the game closing, and signatures against another build.

The same script tests [notifications](mcp.md#notifications); `-Screenshots` saves pictures of them to look at.

Not tested: games that protect or encrypt their code, games running as administrator, and very large modules.
