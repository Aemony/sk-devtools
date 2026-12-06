# Bridge

The DLL inside the game that [sk-mcp](mcp.md) talks to. Normally `sk_attach` loads it.

To have it from the start, put this in the game's SK INI with the game closed (`sk-bridge32.dll` and `Win32` for 32-bit
games), and remove it when done. The file can be UTF-16: use an editor that keeps its encoding.

```ini
[Import.SKBridge]
Filename=C:\path\to\sk-devtools\bin\sk-bridge64.dll
When=PlugIn
Role=PlugIn
Architecture=x64
```

SK's log should then say `Plug-In Init Success (sk-bridge64.dll)`.

## How it works

- Pipe `\\.\pipe\sk-bridge-<pid>`, one client at a time. Both ways, a message is a 32-bit little-endian length and that
  many bytes of JSON.
- Only the user running the game can open it, not over the network, and not from a lower integrity level than the game's.
- Requests run one at a time on the bridge's own thread, as SK's console does not lock; see "Threads" in
  [console.md](console.md).
- Every request and the start of its reply are written to `sk-bridge.log` in SK's config folder, apart from requests with `quiet` true
  (`get`, `frames`, `code`, `guard`) that succeed.
  Delete it when you like.
- `sk-bridge.journal.json` there holds the old values of changed settings; it is written before each change.

| `op` | Arguments | |
|---|---|---|
| `hello` | | Protocol version, process, SK DLL, config folder, window, changes, and `features` that older bridges lack |
| `get` | `names`, `quiet` | Types and exact values. With `quiet` true, a successful `get` is left out of `sk-bridge.log` (for repeated reads) |
| `set` | `name`, `value` | Changes a variable. Refuses text that SK would turn into 0, and text values over 31 characters |
| `run` | `line` | Runs a command; refuses variables |
| `frames` | `ms`, `times`, `now`, `record` | Frames drawn over a time; with `times` also how long they took. With `now` true, only SK's frame count, at once. `record` `start` (with `ms`) records when each frame began, on a thread of its own; `stop` returns those times in QPC units |
| `guard` | `on` | Before sk-mcp pauses threads: notes how often each thread is suspended, and resumes any that are more so if sk-mcp's process ends while it is on. Returns the guard's own thread, which must not be paused |
| `files` | `action` (`start`, `read`, `stop`), `seconds`, `slow_ms`, `all`, `limit` | Hooks ntdll's file functions and records opens and reads with frame times; see [diagnose.md](diagnose.md#files). Disabled on `stop` and on disconnect |
| `code` | `addresses` (at most 4096), `names` | For addresses outside modules (JIT code): on 64-bit the unwind data Windows has for them (`RtlLookupFunctionEntry`), and in a game with Mono, the method's start, size and name. Mono is asked from another thread for at most 2 s; after that the reply is `busy` until that call ends |
| `graphics` | | Device and swap chain |
| `restore` | `names` (optional) | Undoes changes |
| `keep` | | Forgets the old values, also of memory |
| `poke` | `writes`: `address`, `bytes` (both hex), `code` | Writes to the game's memory, after checking that all of it can be read. Keeps the old bytes. With `code` true, while the game's other threads are paused and none is inside the bytes |
| `stub` | `action` `place` (`near`, `size`), `apply` (`site`, `before`, `bytes`, `stub`, `stub_bytes`, `size`) | For sk_patch: where a stub would go, within 2 GB of `near` (it allocates memory for it); then writes the stub, and the jump at the site as `code` above. Undone like `poke` |
| `breakpoint` | `action` (`start`, `read`, `stop`), `address`, `kind`, `size`, `seconds`, `depth`, `max_hits`, `equals` or `changes_by` and `type` | A hardware breakpoint in every thread; see [memory.md](memory.md#which-code-writes-it). Taken out on `stop`, when the time is up, and on disconnect |
| `unpoke` | | Puts all of it back |
| `notify` | `id`, `type` (0 success, 1 warning, 2 error, 3 info), `title`, `text`, `ms` | Shows a notification, if this Special K can |
| `trace` | `action` (`start`, `read`, `stop`), `seconds`, `from`, `limit` | Replaces entries of the method tables of SK's swap chain and its factory, and records calls; see [diagnose.md](diagnose.md#trace). Put back on `stop` and on disconnect |

The bridge does not check permission levels; sk-mcp does. Memory is put back when the client disconnects, unless something else has
changed it since. It is not in the journal file, as it ends with the process.

`graphics` uses SK's pointers to the device and swap chain, which the game can destroy at that moment. That is a small risk
of a crash, and only `sk_snapshot` uses it.

Debug builds of SK are not supported. [mcp.md](mcp.md) says what was tested.
