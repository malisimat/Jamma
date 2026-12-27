# Reversible VST freeze from live playback

**Capture one clean lap of a playing rack, then substitute that recording (the print) at the same point in the mix.** Keep the original for Unfreeze. The goal is room for another live instrument without interrupting the jam.

Start in memory. Save prints locally in a separate stage. Once another synth uses the freed CPU, the session may no longer manage a clean pass on reopen. Saving also preserves the exact performance of an evolving patch. Sharing is deferred.

## What the musician gets

Use **Freeze / Cancel / Unfreeze** in the [rack header](../JammaLib/src/gui/VstRackControls.cpp#L309-L347). Name the scope and show which controls will lock before starting. One print covers one complete rack, including FX-only racks. Capture its [existing output in slot order](../JammaLib/src/vst/VstChain.cpp#L178-L248), with all instruments already summed and effects applied. Preserve channels and level. Never add dry audio or print individual slots.

| Action | Attempt in order | Leave alone |
| --- | --- | --- |
| Freeze Loop | The one selected audio Loop or recorded MIDI stream rack | Siblings, take rack and Station |
| Freeze Take | That take’s Loop and MIDI stream racks, then its own rack | Other takes and Station FX |
| Freeze Station | Each take as above, then the eligible Station FX rack as a separate print | Other Stations, live and shared instruments |

Skip empty racks but still visit their children. Plain audio needs no print of its own and can feed a parent effect.

### Keyboard, guitar and a shared delay

```text
Take A   keyboard VSTi or print → take fader ─┐
                                              ├→ Station delay → Station level
Take B   guitar + FX or print   → take fader ─┘
```

- With **New rack per take**, freeze A and B independently in either order. B can be a guitar VSTi or recorded audio through an amp sim. Both faders and the shared delay stay editable. Changing feedback during capture must leave the request and delay tail intact.
- **Freeze Station** also tries to print the delay. Its print includes both fader settings and the delay tail. Lock take faders, individual mutes and routing until the bus is live again. Station level and mute still work. Offer **Unfreeze Station FX** to restore the delay and independent mixing while keeping A and B frozen. Use the same rule for take FX over child Loops.
- With **Shared Station**, [several takes](../JammaLib/src/midi/MidiDelivery.cpp#L224-L256) or a [live keyboard](../doc/midi-channel-routing.md) can play one synth. Its audio has no separate A signal. Leave that instrument live, explain why, and never rewire it automatically.

### Progress and partial results

- Fix the target list at click time. Prepare it off-thread, process one rack at a time, children first, and recheck each before arming. Reuse already frozen racks. Skip ineligible racks with reasons. Continue independent targets after failure. Skip a parent if a required processor remains live.
- Show rack name, count and progress through waiting for wrap, capture (%), checking and switching. Switch automatically in phase. Cancel stops pending work and keeps prints already adopted at the audio boundary. Mark frozen parts even when collapsed. For partial results show e.g. “2 racks frozen · Station reverb live (incompatible lengths)” with **Freeze remaining** and **Unfreeze**.
- Unfreeze a scope in reverse order, warming one rack at a time. Offer parent-only restoration alongside the whole scope. For a child covered by a frozen parent, name the parent to unfreeze first. Keep remaining prints if cancelled or unsafe. Never wake an entire hierarchy at once.

## Which signal to print

[Trace the actual owners](../JammaLib/src/engine/StationLiveRacks.cpp#L787-L797) of the Serum and Kontakt instances from the [investigation](audio-investigation-learnings.md). Check accepted routes and cost, including potential live inputs even when no keys are down. Report any ineligible load before building UI.

| Target | Capture and replace | Still live |
| --- | --- | --- |
| Audio Loop FX | [After ProcessRackMono](../JammaLib/src/engine/Loop.cpp#L937-L973) | Output delay and Loop mixer |
| Dedicated MIDI stream | [After lane ProcessRack](../JammaLib/src/engine/LoopTake.cpp#L1120-L1136) | Lane delay, summing and take FX |
| Private take instrument or take FX | [After take ProcessRack](../JammaLib/src/engine/LoopTake.cpp#L1132-L1160) | Output delay, take fader and output mixers |
| Station bus FX | [After Station ProcessRack](../JammaLib/src/engine/Station.cpp#L353-L405) | Station level, output routing and downstream monitoring |

**Eligibility.** Require finished local material, settled routes and one repeatable period. Admit private instruments driven by recorded MIDI and FX-only racks over recorded audio or completed child prints. Exclude live input into the rack, shared synths, pending handoffs, suppressed source material and draining or live [Station groups](../JammaLib/src/engine/Station.cpp#L516-L548). Downstream monitoring can stay live.

**Parent timing.** Use the longest contributing source as phase reference only when every shorter period divides it exactly, including automation, and all share a stable rate and relative phase. Preserve individual offsets. Skip incompatible parents and keep separate prints playable. No guessed master period or unbounded common cycle.

**Mix locks.** A parent print replaces the whole processed mix. Retain child prints and advance their clocks silently. Keep downstream controls live and gate the print itself on mute. Preserve [Station mute intent](../doc/midi-channel-routing.md#retained-station-mute) without leaking the print through bypassed take mixers.

Require closed target editors to arm. While pending, honour edits and mutes, cancelling affected work if the signal changes or an editor reopens. Once frozen, show **Unfreeze to edit** for baked controls, source, routing, automation, grid, punch, bounce, overdub or new inputs into a frozen bus. Guard triggers, group recall, undo and bulk edits too. Keep independent parts playable. Ditch, reset and close retire affected prints safely.

## Capture and playback contract

1. **Prepare off-thread.** Allow one operation at a time and multiple frozen racks per session. Bind each request to owner and operation IDs, source/settings revisions, accepted rack, automation, routes, format and timing. Check sizes against a session budget including retained prints and scratch. Reserve and touch buffers upfront. Stereo float at 44.1 kHz costs 10.1 MiB per 30 seconds.
2. **Copy once.** Start at the next target wrap after a stable lap, counting prior playback. Copy exactly one logical length per channel, splitting inside blocks even for multiple wraps. Use normal DAC playback only. No ADC, second read, extra plugin call or [overdub bounce](../JammaLib/src/engine/LoopTake.cpp#L1169-L1246). Keep the original audible through validation.
3. **Validate.** Rack calls can silently skip busy processors. Track successful processing and reject skipped work, gaps, detected xruns or changed dependencies. A single writer signals completion through a bounded handoff. Check coverage, finite samples and seam off-thread. Invalidate on cancel, deletion or reset. Ignore stale results and reclaim only after all users release storage.
4. **Switch.** Prepare off-thread. At a block boundary after timing corrections and before [MIDI delivery](../JammaLib/src/engine/Station.cpp#L320-L378), recheck identity and adopt playback, routing, automation and compensation together. Use current phase even many laps later. Keep the previous selection on failure. Acknowledge the actual switch to the UI.
5. **Advance once.** Replace only captured reads and DSP. Preserve cursors, [EndMultiPlay](../JammaLib/src/engine/Loop.cpp#L975-L1025), meters, summing and output. Skip edits, grid timing, fades and offsets already baked in.

Follow [real-time rules](../doc/realtime-audio.md). Use immutable publication, bounded borrows and off-thread collection. No callback waits, locks, allocation, destruction, exceptions, logging, I/O or unbounded scans. No idle copies.

## Sound, timing and recovery

- **Two joins.** Compare the repeating seam against short windows of continuous playback around the same wrap. Reject added clicks or gaps. Test deliberate attacks, evolving pads and broken seams. For handoff, blend the final normal render with the aligned print if needed, using complementary gains to avoid a level bump.
- **Phase.** Capture only at a stable 1:1 source-to-device rate with a settled offset. Use [Loop body phase](../JammaLib/src/engine/Loop.cpp#L703-L720) or [MIDI source phase](../JammaLib/src/engine/LoopTake.cpp#L673-L687) modulo the target’s length. Store the fractional phase at the first sample on or after wrap. Read relative to that origin with wrap interpolation. Follow recorded audio’s [anchors and trajectory](../doc/loop-alignment-and-ninjam-sync.md#why-each-loop-keeps-its-own-phase). Explain before Freeze that speed changes affect pitch and effect timing, even for MIDI. Global grid changes affect printed notes only after Unfreeze. Keep parent and child phases coherent through corrections and resume.
- **Latency.** Start at zero delay. Preserve the rack’s [compensation contribution](../JammaLib/src/engine/LoopTake.cpp#L920-L958). Count baked material or MIDI delay and intrinsic latency once. Retain downstream delay history. Check alignment against dry siblings across handoff and rate changes. Reject incompatible layout or latency edits with a reason. Never change ASIO latency.
- **MIDI.** Reserve the [recorded route](../JammaLib/src/engine/Station.cpp#L2100-L2161) without fallback or broadcast. Suppress delivery and automation only into printed processors. Preserve external sends. Settle queued events, held notes, pedals and generated MIDI. [Release retries can process audio](../JammaLib/src/midi/MidiDelivery.cpp#L1320-L1375). If bounded release cannot be prepared, stay live. Count release retries as handoff work. Report Frozen only when target DSP calls have ceased.
- **Unfreeze.** Keep the original loaded but idle. Check rack availability and CPU headroom. While the print plays, warm the muted rack for a bounded interval from the original source or retained child mix. Restore compensation and chase notes, controllers and automation at current phase. Switch only after successful processing and recovery. Retire the print after acknowledgement. On failure, cancellation or unsafe load, return the rack to idle, keep the print audible and explain how to retry. Never pause, stop recording or interrupt monitoring to switch.

## Connected playback and persistent sessions

**NINJAM.** Tap the local rack upstream of [monitoring, returns and final export](../JammaLib/src/audio/AudioHost.cpp#L1772-L1803). Preserve existing DAC/ADC export once per block. Exclude metronome, direct input and remote audio. A server interval may contain several laps or part of one. Revalidate pending work on tempo, follow, epoch or device changes.

**One automatic retry per rack.** If a timing correction skips or repeats samples, discard the entire pass. Recheck eligibility and show **Retry 1/1** with Cancel while waiting for the next clean wrap. A second interruption ends that rack’s attempt with a reason. Leave it live and continue independent targets. Never stitch passes, retry stale requests or reset transport.

**Local JAM.** Save only acknowledged selections. During a transition, report busy and offer retry. Keep original audio, MIDI, automation and recoverable rack state. Add a separate versioned, lossless float sidecar per print with stable owner, child dependencies and versions, sample rate, channel order, frame count, phase origin, recording baseline, musical length and compensation metadata. Use [saved offsets and manifest-last commit](../JammaLib/src/io/IoSessionExporter.cpp#L631-L837). Validate relative paths, sizes and identity. Existing sessions load unchanged. Ensure [older readers](../JammaLib/src/io/JamFile.cpp#L318-L326) reject incompatible frozen sessions safely.

Restore children before parents, activating only the outermost print on each path, even without the VST. Bypass [eager original rack loading](../JammaLib/src/engine/LoopTake.cpp#L144-L160) and queued stream restoration for frozen owners. Prepare them on explicit Unfreeze. Preserve unavailable original slots on resave and disable Unfreeze until recoverable. For missing or corrupt prints, report the affected scope. Keep a valid parent playing, and block restoration into incomplete children. Silence only an affected audible path pending explicit recovery. Never wake a costly rack automatically.

**Out of scope.** No duplicate instances, offline host, parallel DSP or sharing work. Keep immutable capture separate from playback selection so a future explicit Share could reuse a matching print without freezing locally. Nothing leaves the machine through Freeze.

## Implementation stages

**Make surgical changes.** Work in [existing owners](../doc/glossary.md), keep Jamma wiring thin and avoid unrelated refactors, formatting, dependencies or telemetry. Each row is a separate review and commit. Include focused hermetic tests with each behavior change. Run the affected [build and native tests](../doc/build.md) per AGENTS.md, then review the scoped diff, hot paths and indicated risk. Fix and rerun before committing only that stage. Stop on a failed gate. Keep unfinished behavior inaccessible to users.

| Stage and commit scope | Evidence required at review |
| --- | --- |
| 1. Attribute racks and establish baseline | Record eligibility and cost of each heavy instance. Build a replayable fixture with fixed inputs, fresh state, callback counters and a serial reference. Review what CPU can actually be saved. |
| 2. Capture and discard one audio Loop | [Loop tests](../test/JammaLib_Tests/src/audio/Loop_Tests.cpp) cover impulses, stateful FX, nonzero start, tiny and uneven lengths. Prove exact coverage, unchanged output, calls and cursors, zero callback allocations/frees. Exercise cancellation, stale results, exhaustion and reset. Measure copy cost before substitution. |
| 3. Substitute one print | Compare exact samples on deterministic fixtures, first stopped, then at varying phases with delayed validation. Review both joins, gain, mute and zero frozen calls. Change a shared Station delay during capture and playback. Verify one pass, continuous tails and unaffected siblings. Compare callback tails before continuing. |
| 4. Add private MIDI targets | Cover a dedicated lane and an isolated MIDI-only take. [Routing tests](../test/JammaLib_Tests/src/engine/StationMidiChildRacks_Tests.cpp) cover two additive instruments with interleaved FX, multichannel order, pedal across wrap, generated events, automation, release retries, no fallback and unrelated live input. Reject a shared synth even between live notes. |
| 5. Restore live playback | Test muted warm-up, held voices, stale effects, cancellation, CPU refusal and repeated freeze cycles. Review recovery and ensure only one signal reaches the mixer. |
| 6. Admit compensated paths | [Latency tests](../test/JammaLib_Tests/src/audio/RecordedPlaybackLatency_Tests.cpp) compare impulses through different delays, dry siblings and exports. Review dynamic latency changes and refusal paths. |
| 7. Follow transport and NINJAM | [Sync tests](../test/JammaLib_Tests/src/ninjam/NinjamTimingIntegration_Tests.cpp) cover fractional playback, two-interval loops, retry success/exhaustion, tempo changes, NoSync and reconnect. Review phase and remote isolation against identical events without Freeze. |
| 8. Add take FX and nested prints | Test audio-only guitar through a take reverb, two independent instrument takes and Loop FX feeding take FX. Check locks, common periods, muted warm-up and no duplicate summing. |
| 9. Add Station FX | Verify shared delay stays editable after either take freezes. Print the bus separately, exercise Station mute, then restore only the delay. Reject live groups and incompatible periods. |
| 10. Coordinate scoped actions | Exercise empty parents, already frozen children, serial processing, one retry per rack, partial success, cancellation and reverse restoration. Review dependency checks and memory bounds. |
| 11. Persist and recover | [Round-trip tests](../test/JammaLib_Tests/src/io/IoSessionExporter_Tests.cpp) cover nested prints, parent-only Unfreeze after reload, shifted phase, save races, interrupted writes, missing plugin/media, resave and older files. Also reopen with insufficient CPU for a live pass. Verify failed saves leave the prior JAM playable. |
| 12. Expose controls and guard edits | Test scope labels, partial results, Cancel races, group mute, blocked edits, [overdub](../test/JammaLib_Tests/src/audio/Overdub_Tests.cpp) on an independent part and recovery messages. Review the live workflow with the rack open and collapsed. |
| 13. Validate capacity and document limits | Run the matrix below, verify a connected jam with an independent receiver and commit measured results and supported cases. Review with probes disabled before claiming a win. |

**Capacity test.** Alternate at least three five-minute runs per condition on the affected Focusrite setup at 44.1 kHz / 64 frames and a stable control. Compare untouched serial, feature idle, capturing, frozen and restored with identical inputs and all test instruments audible. Measure callback work p50/p99/p99.9/max separately from arrival gaps, overruns, failures, memory and loopback latency. Inspect independent output for clicks, gaps, doubled or missing parts. Repeat with probes off and on a modest multicore machine.

Start within clean capacity, freeze, then add a comparable live instrument. Also try the original overloaded session and report any failure to get a clean pass. Claim a capacity win only if the extra instrument runs cleanly, the print stays audible and timing and callback tails remain within baseline variation. Stop and diagnose regressions before expanding scope.
