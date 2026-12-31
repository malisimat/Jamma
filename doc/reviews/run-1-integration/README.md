# Run 1 integration review

Branch `integration/run-1-foundations` starts at master `827acf9c2a2aac33c2e13616e064d3dc66c284be`. All four remote tips matched preparation and had this master as an ancestor. Each row represents a separate no-fast-forward merge in first-parent order.

| Feature | Second parent | Merge |
| --- | --- | --- |
| VST rack icons | `5a8b7788ee2154bee5a909748d48e74f593f0fd5` | `23419d18da41e5b2400f8a5227255fa29b15289a` |
| MIDI controller capture | `77420fcea3194dc2af4c659019311b7ac1bceb55` | `4e1463d0a1be90aaaaa5d97f533175358ad41852` |
| Selection enhancements | `69e2bc5e146701f7f8bf3de304780855a38b8894` | `e8b43e72cb66e3e86faeee7a3aab52c72b11f61f` |
| Move items | `393f102a78c453ebe6acec4812a52b0f40f0d819` | `b291c9ba78be17ae528ebfdd3dbc74e4f0cdfb3a` |

## Integration decisions and findings

The first two merges were clean. The third had two conflicting files and the fourth had ten. Three independent read-only passes reviewed audio and MIDI, GUI and undo, and rig and persistence against master. The following decisions include corrections to automatically merged code.

- **Pedals and delayed playback.** CaptureHistory clears lost sources under the existing reservation and retains pending releases on queue pressure. It uses each device's down mask alongside exact channel values. MidiDelivery marks obsolete bindings at the block boundary and commits ownership off audio. All delayed heap operations use the same ordering comparison. Fixed loss of the actual CC64 lift during queue pressure, skipped processing and final Station retirement. Binning a whole take no longer clears unrelated physical input. Trigger ditch and actual source loss keep their own release paths.
- **Timing and lifetime.** Both normal and deletion inventories carry material generations and ordered local master candidates. The candidate list was missing after deletion. AudioHost uses the candidates from the selected inventory or rig and skips outgoing Stations. The callback now checks completion on the pinned take render to avoid racing owner-side Loop compaction. Quantiser preserves suspended and accepted identity, pending timing and removal exclusions before choosing by Station ID and recording chronology.
- **Order and persistence.** A removal now stages a generation-tagged chronological snapshot even for a partial edit. The old vector and independent revision increment could leave display and export unable to see a coherent generation. Confirmation labels now follow display order while validation uses actual owners and inventory. Loading filters skipped takes out of saved display order. JAM stores Station and take presentation order, Rig stores Trigger order.
- **Rig transitions.** SubmitInventory accepts multiple removals and a distinct reorder flag. A pure permutation must preserve receivers and Trigger instances. Scene waits for each outgoing receiver and uses ascending Trigger IDs for processing even in the stopped pump. A reorder bypasses deletion cleanup and completes the gesture on acknowledgement. Cancellation and completion clear reorder state.
- **Controls and undo.** Workspace visits racks in display order with owner identity, preserves linked fader capture, and gives existing presses and bins priority over new grips. A suppressed Station keeps its position in the drag calculation without receiving hits. Pending moves stay on the undo stack until accepted or obsolete. Stale gain and removed MIDI edits can be skipped. Partial deletion permits move undo only if the original take identities and order still match. Deletion remains irreversible.

## Verification

The existing [Windows workflow](../../../.github/workflows/windows-native.yml) builds the app and native tests in Debug x64. Each run below was checked against its head SHA and native log.

| Checkpoint | Run | Ran | Passed | Skipped | Disabled |
| --- | --- | ---: | ---: | ---: | ---: |
| Icons merge | [52988344661](https://github.com/malisimat/Jamma/actions/runs/52988344661) | 2535 | 2525 | 10 | 1 |
| Controllers merge | [52991244280](https://github.com/malisimat/Jamma/actions/runs/52991244280) | 2545 | 2535 | 10 | 1 |
| Selection merge | [52993153963](https://github.com/malisimat/Jamma/actions/runs/52993153963) | 2571 | 2561 | 10 | 1 |
| Moves `8be23c87` | [52998565911](https://github.com/malisimat/Jamma/actions/runs/52998565911) | 2592 | 2582 | 10 | 1 |

[The move merge](https://github.com/malisimat/Jamma/actions/runs/52996683866) built the application but failed compiling SceneRoutingIntegration_Tests.cpp with MSVC C1128 and D8040. No tests ran. Commit `8be23c8718cd21645c68ff17bee9598cdfcded10` enables /bigobj only for that translation unit.
All four successful checkpoints had zero failed native tests. The repository review scanner reported zero policy violations. The new source and header entries appear in the Visual Studio project and filters, and all 18 new textures are registered.

The runner lacked OpenGL 3.3 for four SpectralMeshGlTest and six TextureTintGlTest cases. LoopPlaybackRateTest.DISABLED_FixedFilterCpuBenchmark remained disabled. See the handoff for the separate final documentation commit and its workflow run.

Regression coverage includes the following cases.

- StationMidiPlayback_Tests exercises a delayed controller crossing removal while a sibling retains its ordered pair, a live pedal held through whole-take deletion, exact release retries after skipped blocks, fanout pressure and quiescent retirement.
- SceneRoutingIntegration_Tests checks reverse undo after moving linked Stations and changing selection. Retained material leases now also check master candidates. LocalMasterPromotionSafety_Tests exercises a departing candidate with both inventory and rig publications.
- SceneInteraction_Tests covers suppressed grips, reordered deletion labels and stale MIDI and linked gain entries ahead of valid undo. IoSessionExporter_Tests reopens reordered mixed material after partial removal and checks same-sample pedal ordering, exact values and automation.

## Manual acceptance

Use disposable JAM and Rig files. Check narrow and wide Ctrl-hover strips, clipping and template saving from a later slot. Test linked dB travel, stereo balance, Escape, unity and undo after moving a group. Drag Stations and takes with Ctrl and Triggers with Alt, including edge scrolling and releasing the modifier first. Confirm the displayed deletion targets and check the surviving mix, timing, MIDI and routes after reopening both files.

Exercise the intended ASIO buffer, physical MIDI, sustain across punch boundaries, editor stalls, freeze, NINJAM reconnect and device changes under load. Native tests cannot establish worst-case latency, race freedom, real plugin behaviour or visual correctness. Imported duplicate Station IDs have a session-only tie-break. Simultaneous Trigger priority now follows ascending ID even for older rigs. Physical pedals sharing one live destination and channel still share one live ownership flag. Separate recorded ownership and per-device capture history do not provide independent live pedal mixing.
