# Make selection useful at the mixer

Fix the single-Loop bin first. Use that same operation for selected Loops once it passes the safety checks below. Station batches have a separate rig transition prerequisite. The behavior below is proposed unless marked as existing. Paths under `engine/` and `gui/` are relative to `JammaLib/src/`.

## What the performer gets

At LoopTake depth, select Station 1 / take 2 at 0 dB and Station 2 / take 1 at −6 dB. Drag the second fader up. Halfway through a 3 dB move the handles should read +1.5 and −4.5 dB. Before mouse-up they should read **+3 and −3 dB**, and both changes should already be audible. Release keeps the mix. One Ctrl+Z restores 0 and −6 dB, even if the selection has changed.

**The control you grab determines whether the selection participates.** Expand only when its owner is selected at the current depth and the control matches that depth. Otherwise keep the existing single-control action. Grabbing a fader must preserve the selection. Include eligible local peers across Stations, even with collapsed racks. Never expand through hover, marquee preview, or a stored group that hasn't been recalled.

| Active depth | Linked gain | Bin action |
| --- | --- | --- |
| Station | Selected Station masters | Confirm removal of all selected local Stations |
| LoopTake | Selected take masters | Confirm ditch of all selected local takes, including their Loops |
| Loop | Selected audio Loops' channel gains on their owning takes | Confirm deletion of selected audio and MIDI Loops. Ditch each take that would lose its last Loop |

**Only gain drag, unity reset, middle-click mute and bin actions gain selection behavior.** Existing shortcuts and explicit selection tools keep their own rules. Never broadcast arbitrary rack commands or child clicks.

- Link or unlink channels only in the rack being edited. Changing balance or routing also stays local. An existing stereo pair shares a gain, but never shares a delete target.
- Freeze or unfreeze only the clicked VST rack. Normal invalidation of a print whose source actually changed still applies. Selection alone never wakes a rack.
- Selecting a take on one of two selected Stations never selects its counterpart on the other. The same holds for Loops under selected takes. Keep the existing hierarchy bookkeeping within the clicked branch.

Station output buses, monitor, input/output/overdub controls, plug-in parameters and balance stay independent. MIDI Loops have no equivalent audio fader. A linked stereo pair counts as one gain if either side is selected. Preserve its balance and show that both channels move. Never link the balance handle. Keep remote controls on their existing individual paths.

Show transient feedback such as **3 take faders · +3.0 dB · 1 at limit** during a drag. Count distinct gains. Report skipped MIDI targets and linked pairs where relevant. Reuse the scope feedback pattern in [overlay controls](doc/overlay-controls.md). No new persistent group or session setting.

## 0. Prerequisite — fix the single-Loop bin

Today [Workspace.cpp](JammaLib/src/gui/Workspace.cpp#L538) enables take bins at both lower depths. [GuiStationControls.h](JammaLib/src/gui/GuiStationControls.h#L65) creates one intent per take. A different dialog label alone would still delete the recording.

1. **Give the bin an exact target.** At Loop depth replace the take bin with a Ctrl bin for each identifiable local audio Loop or MIDI stream. Carry Station, take, kind and Loop identity through the intent and confirmation. Even for one Loop, pin the accepted rig revision and exact audio and MIDI child IDs with live identities. Recheck under the Scene lock before committing. A sibling can disappear without a rig revision change. Abort on any mismatch and require fresh consent, especially when the target becomes the last child. For overlapping MIDI models provide a labelled stream chooser with device/channel and a unique row per stream. Never guess the first child or fall back to a take bin. Keep take depth unchanged.
2. **Prepare a removal in LoopTake.** Resolve against current committed membership. Count audio Loops and MIDI streams together, including hidden or muted siblings. If this removes the last child, route directly through the existing confirmed [take ditch](JammaLib/src/engine/Scene.cpp#L2061). Explain that consequence in the original dialog. Extract the checked removal and teardown from `Scene::_ConfirmTakeDitch` for reuse after consent, retaining revision and owner guards. Never call `_RequestTakeDitch` again or open a second prompt. Never publish an empty take or remove its Station. Otherwise keep the same take, timing, rack and surviving child identities.
3. **Stage audio survivors.** Build an old-to-new channel map for Loop-indexed state. Preserve levels, mute, sends, input mapping and unaffected stereo pairs. Removing one side dissolves only that pair and retains the survivor's effective gain and routes. Do not delete a destination bus just because its index matches the removed source. Rebuild rack controls, meters and mix state together using [the staged child commit](JammaLib/src/engine/LoopTake.cpp#L3746). Invalidate stale slider undo and pick paths.
4. **Stage MIDI survivors.** Keep streams, channels, devices and stream-owned racks aligned ([LoopTake.cpp](JammaLib/src/engine/LoopTake.cpp#L3989)). Drain affected held notes and sustain through the old destinations before detaching them, including when an audio Loop hosts a MIDI instrument. Preserve surviving automation and routing. Refresh model selection rings, [MIDI and audio snapshots](JammaLib/src/engine/LoopTake.cpp#L4168) and automation topology. Verify audio-only and pure-MIDI transitions.
5. **Coordinate retirement in Scene.** Reject partial edits during recording, overdub, punch, pending capture or conflicting topology changes. Preserve existing explicit whole-take cancellation rules. Handle a removed quantisation master without disturbing a surviving master. Close only affected editors, prune obsolete selection and performance-group references, and retire removed resources after readers release them. Prepare off the callback and publish coherent replacement state through the existing snapshot paths.

Use [Station::_DitchLoopTake](JammaLib/src/engine/Station.cpp#L2624) as a retirement reference. For partial edits remap capture pairs and revalidate [stereo links and bus reservations](JammaLib/src/engine/LoopTake.cpp#L5067). Keep each surviving Loop aligned with its [render chain](JammaLib/src/engine/FreezeOperation.cpp#L111) and invalidate only prints dependent on removed material.

**Gate for group deletion.** Prove that deleting the first, middle or last-position Loop preserves every unrequested sibling through playback and save/reload. Cover an audio Loop plus a MIDI stream in both removal orders, a linked pair, held MIDI notes, a frozen ancestor and an actual last child. If a case cannot be handled safely, disable that operation with a reason. Never widen it to whole-take deletion.

## 1. Resolve the targets once

- Add a depth-filtered query alongside `HierarchySelection::SelectAllLocal` in [HierarchySelection.cpp](JammaLib/src/engine/HierarchySelection.cpp#L121). Use the caller's locked station view and committed flags. Selecting a Station also selects takes, and selecting a Loop can mark its take ([lines 15–57](JammaLib/src/engine/HierarchySelection.cpp#L15)). Walking every selected node would apply gain twice.
- In Workspace, identify the actual captured slider using rack master/channel accessors and the owning Station or take. Resolve a take channel to the corresponding audio Loop, then canonicalize stereo members to the gain control. Use `GroupTargetId` with owner IDs plus weak identity checks, following [PerformanceGroupService.cpp](JammaLib/src/engine/PerformanceGroupService.cpp#L215). Never retain a borrowed view, pick path, or channel index as lasting identity.
- Capture members and exact starting gains on accepted press, before any selection clearing. Keep the set fixed through release even if depth or selection changes. Validate membership, owner, stereo mapping and slider undo epoch before writes. A missing/replaced target ends the gesture. Never redirect to the new occupant of a slot. A single distinct control uses today's path.
- Test selection by click, paint, select-all and recalled selection group. Cover cross-Station takes, parent flags, an unselected initiator, the wrong depth, hidden peers, remote members and mixed audio/MIDI.

## 2. Link gain during the drag

Keep pointer tracking and double-click recognition in [GuiSlider.cpp](JammaLib/src/gui/GuiSlider.cpp#L319). Have Workspace own a short-lived linked edit around [capture, release and history](JammaLib/src/gui/Workspace.cpp#L992) and [move dispatch](JammaLib/src/gui/Workspace.cpp#L1215). Expose an explicit gesture result for move, reset, commit and cancel. A generic value notification also fires for programmatic writes and undo, so it cannot start a group gesture.

### Relative gain

Reuse `GuiSliderParams::ValueToFraction` and `FractionToValue` and the [existing drag math](JammaLib/src/gui/GuiSlider.cpp#L911). Rack travel spans −48 to +20 dB with exact zero **linear gain** at the bottom ([GuiSlider.h](JammaLib/src/gui/GuiSlider.h#L29)). Use the leader's actual clamped travel. For the current rack scale each move is equivalent to

```text
deltaDB = (fraction(leaderNow) - fraction(leaderStart)) * (maxDB - minDB)
peerNow = fromFraction(clamp(fraction(peerStart) + deltaDB / (maxDB - minDB), 0, 1))
```

- Always derive from press values. Apply the leader once. Clamp each peer independently. A +19 dB peer reaches +20 on a +3 move and returns to +19 at the starting point. Peers stop when the leader stops.
- At zero travel restore exact original values, including gains below the visible scale. Treat silence as the bottom travel position, so raising the group by 3 dB brings a silent peer to −45 dB. Lowering the leader to silence moves peers by the same finite travel. No `log10(0)`, infinite delta or implicit mute changes.
- Apply peer changes synchronously on each accepted move, including the final move back to baseline. Refresh handles and readouts in the same UI pass. Preserve normal mixer smoothing and publication. No requirement for a sample-atomic group transaction.

### Get the sound and the handles right

1. Keep the normal leader receiver path. Extract shared owner-level gain operations from [Station.cpp](JammaLib/src/engine/Station.cpp#L1132) and [LoopTake.cpp](JammaLib/src/engine/LoopTake.cpp#L1955) for peers and undo. Hidden controls can reject GUI actions. Apply the model change first and reflect it with `SetValue(value, true)` on peers. That setter alone bypasses the receiver ([GuiSlider.cpp](JammaLib/src/gui/GuiSlider.cpp#L841)).
2. Route Loop gain through [LoopTake::SetChannelControl](JammaLib/src/engine/LoopTake.cpp#L5077) and [RackAudioRoutes::Adjust](JammaLib/src/engine/RackAudioRoutes.h#L35). This already calls `SynchronizeValueFromOwner`, so skip a second slider write. For stereo use the left gain control's baseline. Dragging the right balance handle always stays local and never starts linked gain. Selecting the right member as a peer resolves to the left gain exactly once. Preserve stereo publication and [freeze behavior](doc/vst-freeze.md#L30). A take change can wake its parent print. Station master gain remains downstream. Avoid rebuilding the mixer bank per selected channel on every move by preparing once per affected take if profiling warrants it.
3. Keep selection traversal, allocations and history on the UI side under existing Scene access. Audio consumes existing mixer state and published snapshots. No callback traversal, locks or allocations. Verify live changes with a running stream and a large selection.

### Finish as one edit

- Replace the leader's single `GuiSliderUndo` with one composite entry containing exact before-values for changed controls. Preflight all identities and epochs on undo. Reject stale entries as a unit with feedback. Never replay through the current selection. No history for a round trip or plain click.
- Escape or capture loss restores surviving valid targets and discards the edit, matching [ClearPointerState](JammaLib/src/gui/GuiSlider.cpp#L528). If a receiver disappears and rollback is unavailable, retain published values as the [hidden-release path](JammaLib/src/gui/GuiSlider.cpp#L298) does, clear capture and report the interruption. Clear pending reset state on every exit.
- **Double-click a selected gain** to set every eligible peer to unity in one undoable edit. This is an absolute reset. Handle it even when the leader is already at unity and emits no value change. Dragging on the second press must still be relative.

## 3. Make mute predictable

Keep Backspace compatible. It already inverts selected takes, including takes reached via selected Loops, and handles frozen Stations specially ([PerformanceGroupController.cpp](JammaLib/src/engine/PerformanceGroupController.cpp#L29)). The Ctrl overlay already edits multiple selected targets. Leave its absolute timing semantics alone.

Add **middle-click on a selected item** to set all eligible peers to the clicked item's intended next mute state. Clicking an audible member silences a mixed set. Clicking a muted member unmutes it. At Loop depth affect audio Loop flags only. Leave MIDI-only clicks on their existing take route and never expand these to sibling takes. Preserve Station gates and frozen child mixes.

Resolve click versus paint before expanding. If the gesture becomes a paint stroke, use the original single-target paint behavior from the first hit. Preserve background marquee and group recall. In `PerformanceGroupController` prepare one application from pending desired state, apply deduplicated targets through `PerformanceGroupService::SetTargetMuted`, then publish once. Reject capacity overflow before changing anything. Test rapid opposite clicks before audio acknowledgement, frozen Stations, mixed mutes and paint cancellation.

## 4. Delete deliberately

Use the depth-specific Ctrl bins from step 0. Keep keyboard Delete available to existing editors.

- Capture the selected owners when the bin is invoked, in display order, with accepted rig revision and exact owner identities. For an unselected bin keep today's single-target behavior. Always confirm a multi-Station removal, even for empty Stations. Keep single-take and populated single-Station warnings.
- Show one dialog, e.g. **Delete 3 Stations and 7 takes?** List names with Station context, summarize overflow, warn about lost configuration, active recording cancellation and lack of undo. Use **Cancel** as the safe default and a count-bearing destructive button. At Loop depth list the exact Loops and identify any takes that will disappear.
- Revalidate the captured set under the Scene lock on acceptance. Reject busy, stale, remote or missing targets together. If the destructive scope grew, refresh consent. Never recompute from selection. Reject removal of every local Station before staging, even when remote Stations remain. Show **Keep at least one local Station**. Never silently choose a survivor.

### Loop batches

1. Clicking an unselected Loop bin targets just that Loop. Clicking a selected Loop bin captures the exact selected local audio and MIDI identities at Loop depth. Ignore parent selection flags. Never apply stereo gain deduplication here.
2. Partition by owning take across Stations. Compare each removal set with **all** its current children. Prepare one survivor edit per partial take and one whole-take ditch per exhausted take. Never delete one child at a time and infer scope from shifting indices.
3. Confirm the combined result once. For example, select both Loops in take A and only the audio Loop in take B, which also contains MIDI. Show **Delete 3 Loops? Take A will also be removed.** Take B keeps its MIDI stream. Neither Station disappears.
4. Recheck exact child membership and eligibility across every affected take after consent and before publication. A sibling disappearing could turn a partial edit into a whole-take ditch without changing the rig revision. Abort on any mismatch and require fresh consent. Prepare every replacement and retirement before committing any. Block the entire batch if any target is unsafe or the engine cannot commit the prepared set together.

### Take batches

Generalize [Scene's take confirmation](JammaLib/src/engine/Scene.cpp#L2043) to a collection of Station/take pairs. Preflight the whole set against each Station's actual staged membership under the same lock before the first ditch. Never loop over `Station::DitchTake` for a batch. [Each call publishes immediately](JammaLib/src/engine/Station.cpp#L2650) and the Scene lock cannot exclude audio. Extract preparation and retirement from the single-take path, preserving explicit recording cancellation and buffer retirement. For take and mixed Loop batches, stage all survivor lists and dependent state under one generation. Publish a single immutable batch snapshot for adoption at a block boundary across all affected Stations. Readers must see either the complete old set or the complete new set. Keep prior resources alive through reader release. If this cannot be guaranteed, reject the batch before cancellation or mutation. Verify a reader spanning the transition sees no intermediate subset. Detach affected quantisation masters, clear selection, collapse racks and close affected editors using existing lock boundaries. Refresh presentation once. Test two takes on one Station and one on another, including an active recording, a stale member and an untouched sibling.

### Station batches need one rig transition

Do not loop over the single-Station command. The first request stages a revision and makes the controller busy.

1. Generalize [StationManagement](JammaLib/src/engine/StationManagement.h#L15) to pin all outgoing owners. Build one survivor inventory in order. Extend [SubmitInventory](JammaLib/src/engine/RigCoordinator.cpp#L320) and [RigSnapshot](JammaLib/src/engine/RigSnapshot.h#L118) to carry all removed identities. Preserve the add-Station path. Compute trigger route changes against the final inventory.
2. In [Scene::_AdvanceRigPublication](JammaLib/src/engine/Scene.cpp#L928), close input once and recheck consent before cancellation. Detach masters, begin removal and flush held MIDI for each outgoing Station. **Trigger has one pending receiver slot** ([Trigger.cpp](JammaLib/src/engine/Trigger.cpp#L1102)). A trigger can reference several removed Stations through binding and take history. Process one outgoing receiver at a time, waiting for audio acknowledgement and job completion before advancing. Keep all outgoing Stations blocked throughout. Exercise the quiescent path too.
3. Request one rig transition after all acknowledgements. On success close affected editors, retire every removed owner, reconcile performance groups, reindex survivors, refresh Workspace and publish membership once, then reopen input ([Scene.cpp](JammaLib/src/engine/Scene.cpp#L2111)). On rejection clear all removal flags, release pins safely, reopen input and report failure. Preserve the old inventory. Do not promise recovery of recordings already cancelled.

## How to land each stage

1. Work in this checkout on `feature/select-enhance`. Before each stage, record HEAD and the intended observable change. Send a small Luna subagent to trace the affected callers and existing tests with file and line references. Give one implementer ownership of the stage. Read [ownership](doc/glossary.md), [real-time rules](doc/realtime-audio.md) and relevant subsystem docs first, including [sync](doc/loop-alignment-and-ninjam-sync.md) for timing changes.
2. Use the checks below as a risk list. Run existing coverage first. Add only the absolute minimum of high-quality hermetic unit tests needed for uncovered behavior and likely edge cases. Extend a fixture when possible. Check observable results, combine related cases and skip redundant tests, UI snapshots and assertions about private wiring. Keep listening, hardware and load checks separate.
3. Read local `.vscode/tasks.json` before every build or native run. If the file or applicable command is missing, report the limitation and pause build/test work until the local command is available. Never guess tool paths. Follow [build.md](doc/build.md), use incremental affected-project MSBuild outside the sandbox with normal symbols and run the relevant native suites. Record commands, outcomes and outstanding live checks.
4. After **every** stage spawn a fresh read-only adversarial reviewer. Give them the checkout, starting SHA, acceptance criteria and test evidence. Require [jamma-review](.agents/skills/jamma-review/SKILL.md), including `python .agents/skills/jamma-review/scripts/review_changes.py --base HEAD --working-tree` while HEAD still matches the stage start. Trace changed callees from callback roots. Check writer serialization, immutable snapshot publication, bounded borrow failure, stale readers and off-thread reclamation. No locks, waits, allocations, destruction of owned resources, I/O, exceptions or unbounded work on audio hot paths. Challenge stale confirmation, partial deletion, stereo double application and undo against replacement owners.
5. Fix findings, rerun affected checks and have the reviewer inspect the revised diff until no actions remain. Only then commit that verified stage alone to `feature/select-enhance` before starting the next one. Finish with a cumulative jamma-review from the verified merge base and use [jamma-self-validation](.agents/skills/jamma-self-validation/SKILL.md) for applicable app checks. Report any unverified release checks explicitly.

## Verification and rollout

Land step 0 first, then steps 1–2 together, followed by mute, take batches, Loop batches and Station batches as independently testable changes. Update [performance-console.md](doc/performance-console.md#L98) alongside each behavior change.

| Candidate coverage under `test/JammaLib_Tests/src/` | Required evidence |
| --- | --- |
| `engine/SceneInteraction_Tests.cpp`, `engine/FlipBuffer_Tests.cpp`, `engine/SceneRoutingIntegration_Tests.cpp` | Exercise step 0 and the mixed batch example. Verify no partial deletion on cancellation, stale sibling membership or one unsafe member. Hold an old snapshot across commit. Check surviving IDs, routes, levels, automation and playback after reload. |
| Scene interaction with two selected Stations or takes | Link/unlink, freeze/unfreeze and select a child on one owner. Verify the other owner's links, rack state and child selection remain unchanged. |
| `gui/GuiSlider_Tests.cpp`, `engine/SceneInteraction_Tests.cpp`, `engine/UndoHistory_Tests.cpp` | Check the opening example **before release** in both slider and mixer values. Repeat at Station and Loop depth. Cover bounds, silence, repeated moves, stereo deduplication, collapsed racks, unity leader reset, cancellation, stale undo and unrelated controls. |
| `engine/PerformanceGroupService_Tests.cpp` and Scene interaction | Click versus paint, pending mute state, Loop siblings, Backspace and frozen mix regressions. |
| `engine/SceneRoutingIntegration_Tests.cpp` (extend [stale confirmation coverage](test/JammaLib_Tests/src/engine/SceneRoutingIntegration_Tests.cpp#L2943)), `engine/FlipBuffer_Tests.cpp` | Cancel, changed revision, new recording while dialog open, all-empty selection, last local guard, failed transition, shared trigger history, running and stopped audio, survivor routes, MIDI cleanup and delayed retirement. |

Before each build and native test run read local `.vscode/tasks.json` and follow [build.md](doc/build.md). Incrementally build the affected native tests and run the relevant suites. Finish with a live cross-Station drag, reverse through a limit, undo, save/reload the resulting mix, then cancel and confirm a batch deletion in a disposable session. Check that surviving triggers still record and no held notes stick.
