# Verification and commit plan

The user authorized branch fixes, iterative review, and verified commits. The target remains local master. No merge, push or external publication.

1. Verify the existing foreground-only patch with the Debug test binary, drawing trace and independent GUI review. Commit its five files separately.
2. Fix AR-4 and AR-2 together. A verified reorder must preserve equivalent live routes and refuse unsafe controls before any fence. Split engine admission and MIDI work between Sol implementers. Run the rig, scene, manual and MIDI suites and request independent Sol review.
3. Resolve AR-1 / SAV-01 and investigate AR-3 with explicit tie cases. Keep persisted user order and the existing rig format. Check frozen Station save/reload for SAV-02 and address any confirmed input defects separately. Serialize overlapping owners.
4. Rerun independent branch review, static checks, native suite and applicable runtime checks. Record any gaps in brief.md.

Each numbered patch is individually reversible. All builds use the copied local task file and incremental x64 MSBuild outside the sandbox. Native logs stay under ignored obj/move-review-1229. Recheck the actual diff, binary and test outcomes after any correction.

## Decisions and checks

The foreground patch was committed first. The independent GUI work landed next while rig corrections went through a second pass. AR-1/2/4 shared the rig snapshot, Scene workflow and callback, so the corrected paths were verified and committed together. At c579c45b the native filter `RigTriggerInputGate.*:ManualTriggerRoutingTest.*:MidiRouterRigReorder.*:SceneRoutingIntegrationTest.SimultaneousCapture*:SceneRoutingIntegrationTest.StationGrip*:SceneRoutingIntegrationTest.RestoresDistinctHistories*:RigSnapshotTest.AudioBoundaryPublishesFreshTriggerTransition:AudioCallbackRealtime.*` ran five times with `--gtest_repeat=5 --gtest_shuffle --gtest_random_seed=1229`. All 250 executions passed, including the existing heap checks. This is stress evidence under the test workload, not a formal race or real-time proof.

SAV-03 raised a real legacy tie change. RigFile.cpp rejects unknown keys. The user explicitly chose the existing format with stable ID tie-breaking, including on legacy rigs, over adding priority metadata. SAV-04 uncovered a future-device monitor conflict. A separate Sol patch compares the capped unique monitor set for each input count where eligibility changes. An independent persistence pass accepted its priority and deduplication rules. AR-3 fixes automatic recorded-master choice before an identity is pinned. A second review required a secondary key for duplicated imported Station IDs. Those owners now have a stable in-session tie-break and unique IDs remain persistent.

The local Build Solution task uses a process entry. The checkout validation helper expects a shell string. For this run an ignored copy at `obj/move-review-1229/build-validation-record.ps1` validates the exact process executable and arguments including VcpkgEnableManifest. The normal task, binary and log checks remain in use and the tracked helper and local tasks were left unchanged.

## Integration evidence

Committed 50455a83 after the independent audio and persistence reviews and a Debug x64 Build Solution with zero warnings and errors. Ran JammaLib_Tests.exe with `--gtest_filter=*RecordedReferenceUsesStationId*:*AutomaticRecordedMaster*:*DuplicateStation*:*IntermediateInputWidths*:*RecordedMaster*:*StationId*:AudioHostLocalMasterSafety.*:QuantiserLocalMasterSafety.*:AudioCallbackRealtime.*:RigSnapshotTest.*` and all 75 passed. The final cross-feature pass checked the chain from gesture admission to publication, rejected revisions, MIDI continuity and automatic master selection. The callback takes its borrowed Station pointers from the same retained snapshot as its membership. Route comparison and priority allocation stay off the callback.

The cumulative policy check used `python .agents/skills/jamma-review/scripts/review_changes.py --base 827acf9c2a2aac33c2e13616e064d3dc66c284be --working-tree` immediately before the final code commit. Fingerprint `be59da02dba7b832e3e3c5ab2a5715af95e6973b5b90a1bbf634ef2fccee29da` returned 178 review candidates and zero policy or whitespace violations. Five checker regression tests passed. The final branch check substitutes `--head HEAD` to include the review records.
