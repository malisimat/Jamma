# MIDI performance controls — implementation plan

Supersedes the control count, wiring, setup and FX keyboard sections of [the FX bus plan](fx-bus-plan.md). This is a staged implementation plan, not a description of shipped behavior.

## Performer contract

- A new JAM has no assignments. A rig can have zero or many physical controls across multiple devices. Support the existing 7-bit MIDI CC encodings for knobs and faders. No numbered bank, required hardware or default send.
- In MIDI settings, **Learn** collects distinct eligible controls until **Apply** or **Cancel**. Show count and last input. Apply appends new controls to the rig. Keep normal rig save and advanced JSON settings.
- Touch an eligible VST parameter or strip send, press **Ctrl+W**, then move a learned control. Replace that input's assignment and any other bindings to the same VST parameter on that instance. Preserve shared targets when loading a JAM. Repeat Ctrl+W or wait ten seconds to cancel. No selection reset.
- **Ctrl+Alt+W** (proposed) restores just the wirings from the latest successful JAM save or load. **Insert** records the actual target. Restore never rewinds sound, selection or automation.
- Save and Save As persist the current map. To borrow a send fader for a LoopTake cutoff sweep, wire it, record with Insert, release Insert and restore **before** saving. Saving first makes cutoff the new restore point.

## Delivery and review gates

Implement in order. Build and review each stage with its tests before continuing. Develop new codecs and runtime paths behind the existing entry points until stage 4. Switch readers, writers, UI and routing together. Never truncate a map to fit an old caller.

### 1. Define identities and migrate files

- Give each rig control a stable string ID separate from its physical (device registry ID, channel before override, CC). Generate fresh IDs on Apply, preserve on reorder/reconnect. Remove controls through rig JSON. Never recycle deleted IDs on relearn. A replacement rig can reuse IDs deliberately via JSON. Reject duplicate inputs, duplicate IDs and trigger/pedal conflicts.
- Replace positional [rig profiles](JammaLib/src/io/RigFile.h#L27) and [JAM jobs](JammaLib/src/io/JamFile.h#L140) with variable collections. JAM stores sparse logical ID → target descriptors, never hardware. Omit empty mappings. Preserve unknown/offline IDs across load, save and restore. Allow repeated target descriptors. Remove the [duplicate-target validator](JammaLib/src/io/JamFile.cpp#L118).
- Proposed schema: rig 2.2 `performanceControls` entries add `id` to existing CC fields. JAM 1.2.0 `performanceFx` v2 uses optional `bindings` entries such as `{"id":"legacy-1","kind":"selectionSend"}`. Update [version checks](JammaLib/src/io/JamFile.cpp#L490), [block detection](JammaLib/src/io/JamFile.cpp#L671), validators and writers together. Retain readers for rig 2.0/2.1 and older JAMs. Migrate explicit arrays to matching one-based `legacy-N` IDs, skipping off jobs. Missing assignments mean empty, including the former implicit first send. Preserve ranges, inversion, sensitivity and encoding. Clear by deleting binding entries.
- Keep selectionSend (Whole Station by default), Follow depth, returnTrim and custom min/max in JSON. Add fixed sends with stable Station / LoopTake / Loop owner paths. Keep persistent VST scopes and existing plug-in identity validation.

**Review** round trips for old/new JAM and rig versions, absent, sparse, repeated and invalid entries, reordered devices, no hardware and no FX rack. Check schema examples against actual serializers.

### 2. Remove fixed indexing from delivery and recording

- Audit [PerformanceKnobs](JammaLib/src/midi/PerformanceKnobs.cpp#L542), [VST control staging](JammaLib/src/vst/IVstPlugin.h#L207), VST2/3 and chain consumers, [FX refresh](JammaLib/src/gui/FxPanel.cpp#L599) and automation receipts. Replace reserved indices for direct send/trim with explicit sources. Remove control-index bit packing from tickets and update every producer, decoder and ring lookup together.
- Replace the [16 timing slots](JammaLib/src/midi/PerformanceAutomation.cpp#L138) indexed by ticket remainder. Pin timing for each in-flight movement with exact ticket/generation checks through acknowledgment. Count stale or overwritten receipts as missed, never credit another Take.
- Keep pickup per input. Resolve movements in ingress order. For the same VST parameter within a block use the latest accepted value. Share pending state by destination so detaching one input cannot cancel another's edit. Reflect pending/observed changes in sibling pickup. Preserve individual [send edges](JammaLib/src/audio/ProgramFx.cpp#L18) and their timing. Record only applied changes.
- Prepare bounded delivery storage off callback. Keep the existing snapshot publication and lifetime discipline. No callback allocation, locks, unbounded scans or resizing. Separate simultaneous event capacity from mapping count. Define overflow/coalescing and count drops without inventing recorded points.

**Review** stress more than 16 targets on one VST and separately across distinct Take timelines. Delay receipts through ring wrap. Test a within-block send pulse, duplicate targets in both orders, rapid remap and saturation. Verify callback allocation and receipt correctness. Preserve automation lane limits.

### 3. Generalize MIDI input and rig setup

- Retire the positional FX menu, keyboard simulation, endpoint editor, labels, polling and their call sites before exposing variable counts. Preserve Shift-click bypass independently of the menu dispatcher. Keep parameter refresh for every active target.
- Replace [packed port lookup](JammaLib/src/midi/PerformanceKnobs.cpp#L12), per-input overflow and [pump sequence tracking](JammaLib/src/midi/MidiRouter.cpp#L1263) with precomputed per-port channel/CC routing and bounded queues. Publish coherent revisions off callback. Fence stale events on reconnect, profile change and learn transitions. Only reserved inputs consume MIDI. No controls leaves normal routing unchanged.
- Replace the [17 setup actions](JammaLib/src/gui/SceneSettingsControls.cpp#L243) and Scene dispatch with Learn, Cancel, Apply. Draft edits are isolated. Ignore duplicates, retain existing advanced properties, default new controls to absolute. Explain when Ctrl+W has no available inputs. Remove positional labels.

**Review** zero, one and two 16-fader devices with identical channel/CC numbers, simultaneous motion, disconnect during learn, cancel, reconnect, trigger conflicts and forced-channel routing.

### 4. Wire and restore one current map

- Order [editor gestures](JammaLib/src/vst/IVstPlugin.h#L198) and [strip gestures](JammaLib/src/gui/FxPanel.cpp#L77) at origin. Ignore redraw, playback and MIDI feedback. Flush edits before arming and revalidate the frozen target on movement. Reject unavailable or transient targets without falling back to an older touch.
- Support automatable VST2/3 on Station, LoopTake, Loop, Global FX and Master. Resolve fixed sends by exact owner using [direct resolution](JammaLib/src/engine/SendSelection.cpp#L51) with `follow=true` even in Whole Station mode. Respect child routing and parent exclusions. Only selectionSend follows selection. Missing targets stay inactive.
- Consume the learn movement without applying or recording it. Drain applied gestures against original owners before rewiring. Prevent held Insert spilling into new targets. Remove parking, promotion, move-confirmation and restore-on-selection state.
- Keep one serializable current map and a pointer-free saved snapshot. Seed on new session/load. Carry the [captured map](JammaLib/src/io/IoSessionExporter.cpp#L661) through [save completion](JammaLib/src/engine/SessionControl.cpp#L1420). Advance only on successful JAM publication for the same session. Restore cancels pending wiring and re-resolves descriptors in memory.
- Share shortcuts across [Scene](JammaLib/src/engine/Scene.cpp#L2393) and [hosted editors](Jamma/src/Main.cpp#L1180). Check AltGr, text entry, repeat, setup conflicts and contextual commands. Show brief feedback even when collapsed.

**Review** switch to the new paths and remove positional adapters. Run the sweep both save orders, selection changes, repeated targets, removal, mixed touch order, timeout, failed/cancelled saves, session switches and asynchronous completion. Rig saves and exports must not advance restore.

### 5. Delete panel commands, preserve audio behavior

- Remove remaining arrow/Enter capture, obsolete hints and key-release bookkeeping. Keep slot click, Shift-click bypass, Alt-click removal and missing-slot repair. No replacement widgets. Remove Kill FX and its dedicated tail rebuild. Retain return gain, ramping, JSON and automation.
- Remove manual Live suspension, Resume and Re-align commands. Preserve [automatic alignment](doc/realtime-audio.md#L120) from 973758fb. Valid reported changes apply before the adopting block's playback/capture timing. A mid-process notification discards that wet block and retries next boundary without changing bypass. Preserve priming, crossfades, preallocated history and quarantine for invalid formats or excessive delays. Keep drained structural edits from 9d655137 separate.

**Review** preserve [latency regression coverage](test/JammaLib_Tests/src/audio/AudioFlow_Tests.cpp#L3720), including growth, shrink, zero, mid-block change, timing consumers, bypass, faults, VST2 auxiliary inputs and allocation checks. Exercise both buses. No manual action for valid changes.

### 6. Final integration review

Update the MIDI guide, performance console and stale FX plan references. Before each build or native test read local .vscode/tasks.json per AGENTS.md. Run affected incremental builds and native suites, report failures/skips, then verify the live sweep, editor focus, ordinary arrows/Enter, hardware pickup and multi-device behavior. Review the final diff for leftover positional assumptions, obsolete UX and unintended DSP changes.
