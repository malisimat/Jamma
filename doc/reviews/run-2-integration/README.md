# Run 2 integration · Solo, Peek and Arpeggiator

Only `integration/run-2-musical-interaction` was pushed. Both merges preserve history with `--no-ff`. The feature tips and baseline matched the fetched remote refs.

| Input | Exact revision | Integration |
| --- | --- | --- |
| Run 1 foundations | `166dfabd0c1dd1d5e1c3316070bfcb230d1a95e2` | First parent of Solo merge |
| Solo and Peek | `2a9bfa08af5bebd915633919dada75bdd09c0325` | `05a84947a2ed6f56394dd61a405957e9af9d7373` |
| Reviewed ARP | `b9e126818c70dc3ad866220ab6696fc4d6284acc` | `bfc2f685f85657800b0a1be9788acf9068b170e9` |

The reviewed tip contains `36934854953ad1b165ea624ad94772f6f6c5a57d` and 21 further commits. Only the reviewed tip was merged, after Solo passed at `2383ce86c05504901637224602c396a073c1054f`.

## Integration decisions

- **Audition.** F11 solos the selection. F12 temporarily overrides it with the item under the pointer at the active depth. Audition uses a separate audio-boundary mask. Fades use the selected wiring, retain mutes and leave recording and export data intact. Shared MIDI routes retire just the excluded binding. Private instruments keep playing behind the output fade.
- **Controls.** F10 starts or finishes Quick Learn in the performance window. Windows system-key dispatch consumes both edges and filters repeats. Existing Rig bindings win on either edge. F1–F9, global F11/F12, the ARP button and footswitch keep separate ownership.
- **Capture and playback.** Raw notes, device identities, physical CC values and paired punch ownership stay separate from generated playback. Live and recorded playback use the existing master trajectory and phase. Snapshot readers pin take-wide grid changes. MIDI delivery shares a 256-event instrument block with 64 slots reserved for releases, including delay and recovery traffic.
- **Lifecycle.** Render snapshots retain generation tags and chronological master candidates. Audio adopts changes at block boundaries and retirement runs off the callback. Moves preserve identities, links and receivers. Affected bus and MIDI-fed audio Loop prints retry after temporary exclusion. A previously frozen mixed print cannot isolate individual children. Persistent print identity excludes audition flags.

## Seven acceptance fixes retained

| Revision | Evidence checked |
| --- | --- |
| `0395c1be` | JAM keeps empty streams, IDs, routes, rack and ARP data. Only populated streams require sidecars. The legacy reader remains available. |
| `2f012ea1` | Expanding a VST strip can move a template socket without cancelling the same assignment. |
| `228487eb` | Instrument audio and MIDI controls are available before the first generated output. Actual forwarding still requires output. |
| `326e4cd6` | Ctrl retains strip visibility. Hits, pointer misses, quantiser feedback, bins and grips remain distinct. |
| `724abb83` | An unseen pedal seeds up only for a new recording that needs it. Genuine sample-zero values, untouched channels, exact lifts and overdub source state survive. |
| `d3a57f5e` | Restored print baselines use committed takes, including active rack templates. |
| `166dfabd` | Startup Rig application still reaches the audio boundary before Station movement tests. The targeted `/bigobj` remains in place. |

## Integrated review

Three independent read-only reviewers covered `166dfabd..bfc2f685` and rechecked the corrections through `41c67372`. Corrections and regression coverage include the following.

- **Audio and MIDI.** Preserve physical pedal and key-up order at equal timestamps. Restore a pedal-only tail after excluded ARP bypass, except when the pedal lifts at that sample. Retry refused delayed reconstruction on its own binding without flushing healthy siblings or cancelling queued releases. Keep the release for a later retrigger of the same pitch. Test master replacement and a playback-rate ramp together.
- **Interaction.** Clear unbound F10 suppression on focus loss. Track Ctrl+Peek independently of edit hover. Give existing captures, bins and grips priority. Keep saved grids open across compatible reorder, use display numbers in feedback, discard obsolete rest drafts on undo and skip deleted edit targets.
- **Persistence.** If a saved phrase is too dense, the original notes play on the committed grid. Raw timing and ARP settings survive both load phases. Interactive edits still reject incompatible sibling grids. A mixed round trip covers ARP metadata, empty and populated streams, CC64, automation, reordering and partial removal. Frozen rack restoration has separate coverage.

The ARP gate indicator reads the open revision without registering a producer. Physical dispatch retains the job-thread assertion. Callback review followed ownership through prepared render leases, fixed-capacity queues, per-route release claims and grid handoff. Scene grew by 129 lines across header and implementation for shortcut and audition coordination, Station by 54 for rendering and print integration, and GuiHud by five for presentation. ARP editing and compilation stay in ArpControls and the MIDI subsystem.

## Automated verification

Every linked run used the unchanged **Windows native build and tests** workflow on Debug x64. Completed checkpoints built both projects. Counts are taken from job logs for the checked-out commit.

| Revision | Windows run | Ran | Passed | Skipped | Disabled |
| --- | --- | ---: | ---: | ---: | ---: |
| Existing baseline `166dfabd` | [53024655389](https://github.com/malisimat/Jamma/actions/runs/53024655389) | 2592 | 2582 | 10 | 1 |
| Solo and Peek `2383ce86` | [53027705748](https://github.com/malisimat/Jamma/actions/runs/53027705748) | 2596 | 2586 | 10 | 1 |
| Reviewed ARP and integration fixes `c801c369` | [53036191630](https://github.com/malisimat/Jamma/actions/runs/53036191630) | 2661 | 2651 | 10 | 1 |

- [First Solo merge](https://github.com/malisimat/Jamma/actions/runs/53025219898) had one failing new regression. The returning binding now receives the exact paired pedal lift on its first sample.
- [First ARP merge](https://github.com/malisimat/Jamma/actions/runs/53029823444) built, then stopped in the simultaneous capture test at the Rig producer assertion. Two new tests had also read their streams before the pending grid was published. The fix separates observation from producer admission and applies the grid before compiling the test phrases.
- [Review corrections](https://github.com/malisimat/Jamma/actions/runs/53032256387) caught a test compile error after adding a flag for synthetic seam releases. The fixture now reads the event member directly.
- [Full combined suite](https://github.com/malisimat/Jamma/actions/runs/53033517137) ran 2,661 cases. All 69 additions passed, but the existing punch-out regression detected two extra events. A returning audition route may reconstruct a pedal-only voice. Punch-out must restore only physically held notes and the pedal. The correction tags the synthetic pair and filters it per binding without changing the original test.

The ten OpenGL 3.3 skips are the same four SpectralMeshGlTest and six TextureTintGlTest cases as the baseline. The disabled test is `LoopPlaybackRateTest.DISABLED_FixedFilterCpuBenchmark`. The inventory retained all baseline cases, three Solo tests and 57 ARP tests, plus nine new integration cases. The final documentation commit and its exact Windows run are identified in the handoff.

The code checkpoint is `c801c3692b178d30e0b5a85cf6e5ec4dd59fc407`. The working tree was clean. The following checks passed.

- `git diff --check 166dfabd..c801c369` and `python -B .agents/skills/jamma-review/scripts/review_changes.py --base 166dfabd --head c801c369` reported no whitespace or policy violations. The 431 keyword matches guided review of call sites and ownership. Scope fingerprint `86692988a2b3eb63b4abb9191c155c2941ff9c086fc123d46584acd531b2cf01`.
- `python -B -m unittest discover -s .agents/skills/jamma-review/tests` passed all five scanner tests. Source inventory and Windows test-name comparison found no omissions or new skips.

## Manual acceptance on Windows

1. Hold F11, add or remove selections and change depth. Hold F12 over siblings and empty space. Expect Peek priority, silence on a miss, smooth return to the current selection, then the latest mix including intervening mutes.
2. Exercise F10, button and footswitch learning, repeats, focus loss, global capture and a Rig with bound function keys. Expect one action per press, correct ownership, no menu activation and no stuck holds. Check F1–F9 independently.
3. Try two keyboards, pedal-held notes and compensated shared instruments. Toggle ARP, Solo and Peek during playback, overdub and reconnect. Expect exact releases, stable sibling voices, correct gates and alignment through rate and master changes.
4. With Ctrl held, move off a retained strip, use grips and bins, cancel a drag, reorder, edit an ARP grid, undo and remove a stream. Check displayed take numbers, rack visibility, linked gains and selection follow the intended items.
5. Save and reopen mixed empty and populated MIDI with ARP and a frozen rack with an active template. Compare raw data, routing, prints, bounce and export. Verify that a phrase too dense to generate remains editable while the original notes play on the saved grid.
6. Check ASIO latency, actual plug-ins, MIDI traffic under load and the OpenGL picker on supported hardware. CI provides no Release executable or physical device evidence.
