# Knowledge-database lock and the script-thread question (2026-12-05)

Source: the local Ghidra project (Starfield 1.16.244), decompiles of ID_126655, ID_126668,
ID_126654, ID_126656, ID_52157, ID_52155, ID_114891, ID_118472. Written for review item M5.

## The lock

- `X = *(db + 0x238)` is a refcounted page-allocator object; the lock lives at `L = X + 0x10`.
- `ID_126655(L)` = **shared enter**. Returns a per-thread slot: `[0]` read depth, `[1]` write depth.
  Leave = `slot[0]--`, and when it reaches 0 an atomic `[X + 0x21c] += 4`.
- `ID_126668` = **exclusive write-scope acquire** (ticket lock). Sets the owner to the engine TLS
  thread index (`ID_46641`; `0x40` = none).
- `ID_126654` / `ID_126656` ("upgrade") is a complete no-op unless the calling thread already holds
  the exclusive scope.

## What the game's own writers do

- `ID_52157` (species scan) and `ID_52155` (trait known) wrap their writes in the **shared** scope
  only, and fire their events (`ID_83019`, `ID_97853`) **after** leaving it.
- The script natives `Planet.SetTraitKnown` (stub `ID_114891` -> `ID_52155(planet + 0x54, keyword,
  known)`) and `ObjectReference.SetScanned` (`ID_118472` -> `ID_83008` -> `ID_52157`) write
  synchronously, with no task queue, and are bound **not** tasklet-callable.

## What the mod does about it

- Every mod native that touches the knowledge database, the form map or game settings is bound not
  tasklet-callable too (`kEngineThread` in `Papyrus::Register`), so it runs wherever the game runs
  its own `SetTraitKnown` / `SetScanned`. The SFSE log pattern prints the thread id (`[%t]`); the
  `Native threading:` line at bind time and the session poller's lines give the comparison ids.
- **Not done:** taking the shared scope by hand around the mod's direct slot writes. The enter/leave
  pair has to be replicated exactly (a missed leave hangs every later exclusive acquire, i.e. the
  game), and events must be fired outside the scope, which means restructuring each write path.
  Left as a follow-up; binding to the game's own thread removes the cross-thread half of the risk.

## Related facts verified in the same pass

- `ID_83019` (ObjectScannedEvent) argument order ends `(percent, newly)`, not `(newly, percent)`.
  An older note (`real-scan-side-effects-2026-12-03.md`, local only) labels them the other way round.
- Aggregator (`ID_1016657`) buffer totals: `int scanned @ +0x1C0`, `int total @ +0x1C4`,
  `float fraction (0..1) @ +0x1CC` — read the same way by `ID_97853` and `ID_52157`.
- `ID_97853` sends survey-complete whenever `scanned == total`, with no "already sent" memory. The
  mod therefore reads the totals before each write and skips the call for a planet already at 100%.
