---
name: sk-memory
description: Find and test memory addresses in a running single-player game with Special K - what tells game states apart (menu, loading, gameplay, cutscene), which code uses a value, what changing it does - and make byte patterns that find them again after a game update. Use when a Special K game plug-in needs an address or broke after an update, or to narrow down what a value in the game's memory means. Not for Special K's settings (use sk-console) or its own functions (use sk-probe). Never for online games.
---

# Game memory

Paths are relative to the repository root, two folders above this file. Read `CLAUDE.md` there for the shared rules.

1. Read `docs/memory.md`. The tools are those of the `special-k` MCP server.
2. `sk_attach` at level `memory`, with a reason. Ask for `full` only to write, and say what will be written.
3. Something is known (an old offset, a pattern): start with `sk_code` and `sk_read`. Check old hard-coded offsets against the
   exe before trusting any of them.
4. Nothing is known: `sk_capture` with `guide`, steps that visit each state more than once. If its `notification` is not `shown`, also
   tell the user the steps in the chat. Then `sk_diff`.
   Don't label by time.
5. Check the meaning with `sk_code` `refs`, and the behavior with `sk_watch` over a longer play.
6. Test with `sk_write`, one change at a time, and have the user say what they see. `sk_detach` puts it back.
7. For use in Special K: `sk_signature`, with every build of the game there is. Use only patterns that are unique everywhere and
   agree with the others, and leave a feature off when its pattern is not found.
8. Report what was found, the evidence, what is only a guess, and which builds it was checked on.
