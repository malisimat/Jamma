# Move items merge review

**Ready to merge against local master.** Reviewed `827acf9c2a2aac33c2e13616e064d3dc66c284be` through code revision `50455a8331a8dfc4ce552a37cc9e4d1c8bed90f4` on `feature/move-items`. The review record is a separate documentation change. Local master is an ancestor and matched the local origin/master reference. No fetch, merge or push was performed.

## What changed

- `bea28d3d` preserves the foreground layer of a dragged Trigger and its plugs. This was the five-file patch present at review start.
- `6ec8d5c9` gives visible panels priority over obscured grips and restores grip hover and press feedback.
- `c579c45b` protects active controls and recordings from disruptive rig transitions. Verified permutations keep live MIDI releases, capture history and automation continuous. Delayed releases can clear old quarantined holds without triggering new actions. Trigger processing uses ascending IDs even when an older rig lists cards in a different order. The user chose this change to simultaneous ties to keep the rig format unchanged.
- `50455a83` keeps automatic recorded-master adoption independent of Station display order and rejects moves that displace a monitor route at any device width. Callback readers use precomputed order and the matching published snapshot.

Save session stores Station order and optional LoopTake display order in the JAM. Save Rig stores Trigger order. Moving an item alone writes neither file. Take storage stays chronological for overdub, history and freeze anchors. Older software that ignores the optional display order can lose that presentation when resaving.

## Evidence and limits

Independent GUI, audio and persistence reviews and their follow-ups found no remaining actionable branch defect. See [findings](findings/initial.md), [verification plan](plan.md) and [run record](status.md). The Debug x64 solution built with zero warnings and errors. All 2,550 enabled native tests passed, including persistence, undo, frozen material, MIDI and callback checks. The existing CPU benchmark was disabled. A separate shuffled stress run passed 250 executions. Static review and these runs cannot prove race freedom.

The disposable app rendered the first-run workspace, published its files, started ASIO4ALL and closed normally. Before live use, check multi-item dragging and scrolling on the intended display, real MIDI and serial releases, plugin sound under load and NINJAM reconnect with the intended hardware. Imported duplicate Station IDs only have a consistent tie-break within a session. Confirm the target still matches the reviewed master before merging. If it advanced, review and rerun the integrated changes.
