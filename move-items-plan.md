# Move Stations, Triggers and LoopTakes

Hold **Ctrl** and drag a dedicated grip. As the pointer crosses each insertion threshold, show the new order immediately. Neighbours slide out of the way. Release to keep the order, or press **Esc** to put everything back. A drag changes where the performer finds an item. It must preserve the item's sound, routing, selection and history.

## Interaction contract

| Grip | Direction and bounds | What moves on a selected grip |
| --- | --- | --- |
| Station header, at any selection depth | Left/right among local Stations, before the remote section | At Station depth, all selected local Stations. At other depths, only the grabbed Station |
| Trigger card in the right rail | Up/down in the scrollable Trigger list | The existing applied manual Trigger selection for this rig revision |
| LoopTake, **only** at LoopTake depth | Up/down in its own local Station, counting from the bottom | Selected sibling takes in that Station. Selections in other Stations stay put |

An unselected grip always moves just its owner and leaves the existing selection alone. Never transfer takes between Stations. Never offer a Loop grip, including on MIDI streams. No remote grips, empty placeholders, new selection gestures or changes to how selection propagates.

### Boundary with selection enhancements (`feature/select-enhance`)

- Follow its grabbed-owner and active-depth rule. At pointer-down, read committed flags from the caller-locked view in display order. A selected descendant can mark its parent and a selected parent can mark descendants ([HierarchySelection.cpp](JammaLib/src/engine/HierarchySelection.cpp#L15)). Inspect only the relevant level. Ignore hover, marquee preview and unrecalled groups.
- Keep the read in a small move-specific adapter. It can use today's `IsSelected()` directly. After merge, the other plan's depth-filtered query can supply the same IDs, filtered to siblings for a take move. Keep display order here even if the query returns a different traversal order. Neither branch needs the other's implementation.
- Trigger cards already highlight [applied manual selection](JammaLib/src/gui/GuiHud.cpp#L1319). Read those IDs once. Never toggle manual routing to start a move. Keep the [existing revision fence and ID reconciliation](JammaLib/src/engine/ManualTriggerRouting.cpp#L12) on rig publication.
- Give grips their own hit regions and commands. Leave selection writes, bins, gain, mute, confirmation, batch deletion and their undo policies to the other plan. In particular, do not reuse the take-bin visibility test, which also admits Loop depth.

## One insertion rule for all three lists

Implement a pure permutation helper with no GUI or audio dependencies. Capture the original ordered identities, moving subset and grabbed identity once. Use positive displacement toward the right, toward the top for takes, and toward the bottom for Trigger cards. Convert pixels to signed whole slots using the original projected centres and the press offset within the grip. Never use an animated neighbour as the next threshold.

For **N** real items, let **s[i]** be the ascending original slots of **k** moving items. With zero-based indices and signed displacement **d**, reserve

```text
target[i] = clamp(s[i] + d, i, N - k + i)
```

Use signed arithmetic. Place movers in their reserved slots, then fill every remaining slot from the original non-movers in order. The bounds leave room for each other mover, so no two collide. Recompute from the press snapshot on every change, even after compression. Never pack the selection into a block at drag start.

**Eight takes, original takes 2 and 4 selected.** Positions below are one-based, bottom to top. Each row belongs to the same drag.

| Displacement | Positions of 2 and 4 | Displayed take identities |
| --- | --- | --- |
| 0 | 2, 4 | 1 2 3 4 5 6 7 8 |
| +3 | 5, 7 | 1 3 5 6 2 7 4 8 |
| +4 | 6, 8 | 1 3 5 6 7 2 8 4 |
| +5 or farther | 7, 8 | 1 3 5 6 7 8 2 4 |
| Back to +4 | 6, 8 | 1 3 5 6 7 2 8 4 |
| Back to 0 | 2, 4 | 1 2 3 4 5 6 7 8 |
| −2 or farther down | 1, 2 | 2 4 1 3 5 6 7 8 |

Allow continued displacement after the grabbed item reaches the edge. Extrapolate the end spacing until **all** movers saturate, even when grabbing take 4. At a viewport edge, scroll available content first, then allow held-edge steps for the remaining compression. Discard excess travel at saturation so reversing one slot works immediately. Release at 7, 8 makes those adjacent positions the next drag's baseline.

## How to land each stage

1. Work in this checkout on `feature/move-items`. Before each stage, record HEAD and the intended observable change. Send a small Luna subagent to trace the affected callers and existing tests with file and line references. Give one implementer ownership of the stage. Read [ownership](doc/glossary.md), [real-time rules](doc/realtime-audio.md) and relevant subsystem docs first, including [sync](doc/loop-alignment-and-ninjam-sync.md) for timing changes.
2. Use the checks below as a risk list. Run existing coverage first. Add only the absolute minimum of high-quality hermetic unit tests needed for uncovered behavior and likely edge cases. Extend a fixture when possible. Check observable results, combine related cases and skip redundant tests, UI snapshots and assertions about private wiring. Keep listening, hardware and load checks separate.
3. Read local `.vscode/tasks.json` before every build or native run. If the file or applicable command is missing, report the limitation and pause build/test work until the local command is available. Never guess tool paths. Follow [build.md](doc/build.md), use incremental affected-project MSBuild outside the sandbox with normal symbols and run the relevant native suites. Record commands, outcomes and outstanding live checks.
4. After **every** stage spawn a fresh read-only adversarial reviewer. Give them the checkout, starting SHA, acceptance criteria and test evidence. Require [jamma-review](.agents/skills/jamma-review/SKILL.md), including `python .agents/skills/jamma-review/scripts/review_changes.py --base HEAD --working-tree` while HEAD still matches the stage start. Trace changed callees from callback roots. Check writer serialization, immutable snapshot publication, bounded borrow failure, stale readers and off-thread reclamation. No locks, waits, allocations, destruction of owned resources, I/O, exceptions or unbounded work on audio hot paths. Challenge grip capture loss, rig revision changes and accidental changes to recording chronology.
5. Fix findings, rerun affected checks and have the reviewer inspect the revised diff until no actions remain. Only then commit that verified stage alone to `feature/move-items` before starting the next one. Finish with a cumulative jamma-review from the verified merge base and use [jamma-self-validation](.agents/skills/jamma-self-validation/SKILL.md) for applicable app checks. Report any unverified release checks explicitly.

## Implementation sequence

### 1. Capture and preview in JammaLib

1. Add a Workspace-owned move gesture with idle, pressed, dragging and awaiting-acceptance states. Store pointer identity, axis, press geometry, ordered IDs with weak owner checks, parent, depth, order revision and accepted rig revision where relevant. Never retain a borrowed Scene view. Resolve identities again under the Scene lock on drop.
2. Add projected grips beside the bins in [GuiStationControls.h](JammaLib/src/gui/GuiStationControls.h#L51) and a clipped grip in [GuiHudTriggerCard.cpp](JammaLib/src/gui/GuiHudTriggerCard.cpp#L225). Share Ctrl visibility and availability with the existing controls in [Workspace.cpp](JammaLib/src/gui/Workspace.cpp#L538). Keep labels, sockets, bins and SHFT/DIV independently hittable. Suppress grips in text entry, the E editor, modal dialogs and conflicting captures.
3. Route primary press on a grip before ordinary selection, label rename, cable and background handling in [Workspace](JammaLib/src/gui/Workspace.cpp#L746) and [GuiHud](JammaLib/src/gui/GuiHud.cpp#L1474). Capture move/up outside the grip. Consume a click without moving. Follow [Ctrl overlay capture](doc/overlay-controls.md) if Ctrl comes up first. Cancel before submission on Esc, capture/focus loss, depth change, session replacement or stale membership. Clear capture and refresh hover on every exit.
4. Cross the halfway point between slots with a small hysteresis band. Support skipped slots in one event. Offset scrolling in content coordinates. Animate toward the latest targets from current drawn positions with a short, frame-time-based ease-out, initially about 100 ms. Keep the grabbed grip responsive. No fling or extra insertion after release. Use the same transforms for models, racks, grips, picking and cable endpoints. Keep camera movement from feeding back into slot decisions.
5. Preview only in presentation state. On release use the last logical permutation, even mid-animation. Skip unchanged orders. Submit once and hold the final preview until acknowledged. On rejection, ease back to the current accepted order and show the reason. A pending submission follows the existing completion path even if Ctrl is released. Never save a preview or accept a second conflicting drag.

### 2. Stations — change the local inventory order

- Extract the slot layout and [existing Station presentation motion](JammaLib/src/gui/Workspace.cpp#L2070) for preview and settlement. Avoid calling the full membership completion routine per frame. It releases capture and currently reports an addition when there is no removal.
- In Scene, validate the exact original inventory and local permutation, retaining the remote suffix and all existing owners. Follow the [inventory submission and input gate](JammaLib/src/engine/Scene.cpp#L2031) with one [SubmitInventory](JammaLib/src/engine/RigCoordinator.cpp#L320) and no removed owner. Verify every Trigger retains the same receiver, including unbound and ambiguous targets. Preserve the rig's target strings for a pure reorder if the inventory helper would normalize them.
- Distinguish reorder from add/remove in [StationManagement](JammaLib/src/engine/StationManagement.h#L10) and [Scene completion](JammaLib/src/engine/Scene.cpp#L2111). Use the existing transition, reindex Stations, update camera registration, reconcile group targets, publish audio membership once and reopen input. Skip removal, retirement, add feedback and empty-session reset. Keep the previous inventory on failure. This path needs no batch-removal support.
- Save through the existing JAM Station array in [IoSessionExporter](JammaLib/src/io/IoSessionExporter.cpp#L758). Verify reload preserves local order and identity-based bindings.

### 3. LoopTakes — persist visual order without changing recording chronology

The source-less overdub fallback reads [the last stored take](JammaLib/src/engine/StationTriggerActions.cpp#L198). Station freeze data also depends on [child order](JammaLib/src/io/FreezeFile.cpp#L184) and [an anchor index](JammaLib/src/io/IoSessionExporter.cpp#L986). Moving a grip must not silently choose a different overdub source or break a frozen print.

1. Give Station a committed display order of take IDs and a display revision. Derive the ordered view from existing members under the Scene lock. Keep `GetLoopTakes()` in storage order for processing, implicit overdub, JAM emission and freeze indices. Add a presentation-only `GetLoopTakesInDisplayOrder()` for Station layout and Workspace traversal. Default to storage order. Append newly recorded takes, prune discarded or cancelled IDs with the [committed membership change](JammaLib/src/engine/Station.cpp#L2624) and clear on reset. Never prune during preview. Leave the staged child buffers, audio snapshots, Loop order and Trigger histories untouched.
2. Factor [Station::_ArrangeChildren](JammaLib/src/engine/Station.cpp#L2447) to assign slots by display order. Audit [StartCapture](JammaLib/src/engine/StationTriggerActions.cpp#L237) → [AddTake](JammaLib/src/engine/Station.cpp#L1298) → `_ArrangeChildren` during stage review. Make the UI the sole owner of the display table, revision and layout writes. Split presentation work out of capture and removal calls to `_ArrangeChildren`. They never read or mutate display state. Use the existing membership revision and committed snapshot to schedule a UI refresh. Do not rely on the Scene lock to exclude audio. On the UI thread reconcile a stable membership generation before drop, layout or save. Append new IDs and compact missing ones there. Reject any pending reorder for a changed generation, retry unstable reads on the next UI pass and keep the last accepted view until then. A later change reconciles against the accepted order. Export a value copy paired with the same membership generation. Keep capture work bounded and allocation-free. No temporary vectors, sorting, map construction or new locks on capture. Use that order for [projected rack spacing](JammaLib/src/engine/Station.cpp#L1701), grips and display traversal. During crossings, space racks by actual projected Y so a negative gap cannot collapse them. Keep selection paths and picks mapped to the original owners. On drop validate parent, membership revision, display revision and exact identities, then install the permutation and refresh layout once. Exercise append and removal during a pending drag and verify stale drops cannot resurrect or omit a take.
3. Add an optional Station-level `takeDisplayOrder` array of take IDs to [JamFile](JammaLib/src/io/JamFile.h#L275), its [writer](JammaLib/src/io/JamFile.cpp#L1075) and [reader](JammaLib/src/io/JamFile.cpp#L1499). Export only emitted takes, omitting the field for storage order. Restore after [identity normalization](JammaLib/src/io/IoSessionLoader.cpp#L172) and child creation. Bound the array by the take limit. For absent, duplicate, unknown or incomplete IDs, use storage order for the whole Station. Never drop material to repair layout. In one reorder and reload scenario assert that the display changes while stored IDs in order, the freeze anchor identity and the implicit overdub source stay identical.

### 4. Triggers — commit one rig edit

- Preview card positions in the [scrolling rail](JammaLib/src/gui/GuiHud.cpp#L421). Keep the accepted card-to-Trigger mapping intact during the drag. Include offscreen cards, clip hit tests, preserve scroll and keep sockets attached to their owners.
- At drop, check displayed and accepted revisions, ordered Trigger IDs and edit availability. Permute whole records in a copy of `RigFile::Triggers`. Submit through the [existing rig edit path](JammaLib/src/engine/Scene.cpp#L1070). Let [RigCoordinator](JammaLib/src/engine/RigCoordinator.cpp#L61) match runtime instances by ID. Rebuild indexed card actions from the accepted revision. Clear stale press indices and verify manual selection, bindings, receiver, overdub choice and history by ID.
- Use normal **Save Rig / Save Rig As** for card order. JAM stores [Trigger histories by ID](JammaLib/src/io/IoSessionExporter.cpp#L995). Do not duplicate card order there or overwrite a rig on each drop.

## Acceptance checks

| Candidate coverage under `test/JammaLib_Tests/src/` | Evidence required |
| --- | --- |
| Pure permutation tests | Exercise the table from either grip, both axes, opposite edge, disjoint groups of three, single, all selected and no-op. Exhaust small lists and subsets. Assert exact membership, stable order of each subset, reversible gaps and identity at zero. |
| `engine/SceneInteraction_Tests.cpp` | Check live insertion before release, fast jumps, threshold jitter, edge scroll, Ctrl-up first, Esc, lost capture, stale owners and no click-through. Test every depth, unselected grips, cross-Station take selection, manual Trigger selection and remote exclusion. |
| `engine/SceneRoutingIntegration_Tests.cpp`, `engine/RigSnapshot_Tests.cpp` | One transition per changed drop. Exercise busy/rejected edits, input reopening, old snapshots, duplicate names, held inputs and active playback. Verify each moved card still activates the intended Station and selection survives revision changes. |
| `io/IoSessionExporter_Tests.cpp`, `io/RigFile_Tests.cpp`, `engine/RackFreeze_Tests.cpp` | Round-trip JAM and rig separately and together. Cover legacy/malformed display order, append and ditch after moving, audio/MIDI takes, frozen anchor, implicit and explicit overdub sources, group recall, routing, media and unchanged Loop order. |

Register new files in the affected Visual Studio projects. Before each incremental build and native run, read local `.vscode/tasks.json` and follow [build.md](doc/build.md). Keep permutation, animation and serialization off the audio callback. Finish with a live eight-take reversal, a Station move and a scrolled Trigger move during playback. Save both files, reopen, record again and verify the same targets. Document the grips and save destinations in [performance-console.md](doc/performance-console.md#L156).
