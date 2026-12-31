# Plan
1. Verify incoming rack visibility independently. Preserve its original patch identity. Fix linked undo, then hidden capture in separate Sol assignments. Require retry, skip, exact stereo and late release regression tests. Independent Sol rereview found no remaining issue in either UI patch.
2. Preserve routing metadata through compaction. Resolve live edit admission separately. Require old and new reader assertions, callback safety review and native coverage before acceptance.
3. Build Tests (Debug x64) with references using master checkout machine task and this SolutionDir. Run the resulting JammaLib_Tests.exe, review combined diff and report outstanding hardware and configuration gaps. Each commit is a separate rollback boundary, with visibility fixes depending on the rack changes.

A2 attempt one was rejected. Copying inspection metadata does not preserve actual render behavior and independent route updates could leave those copies stale. Replace with render-owned wiring and a behavioral test. FEAT-02 was reproduced with the quieter channel rounded through float balance and resolved in f9e59bc7.

## Verification record
Machine task source was C:/Users/matto/source/repos/Jamma/.vscode/tasks.json read before each build/test invocation with this checkout as workspace. The separate worktree has no local tasks.json. The commands used the incremental Build Tests (Debug x64) task, normal debug symbols and the doc/build.md duplicate-Path preflight. Later builds added /MP8 to bound compiler fan-out. The executable was test/JammaLib_Tests/bin/x64/Debug/JammaLib_Tests.exe (final SHA256 C845C17289BC09991E2B1B3CE3CAC977D8396CBCC548BEEEF6CD4DC74E564D85).

The final focused set included ordinary and linked gain, suppression, child reload, held releases, failed publisher handoff, late punch protection and retained graph rendering. The following command passed all seven tests on each of ten runs.

```powershell
& .\test\JammaLib_Tests\bin\x64\Debug\JammaLib_Tests.exe '--gtest_filter=Trigger.EndOverdubPreservesDelayedPunchActions:AsioStreamRecovery.LiveEdit*:AsioStreamRecovery.Adopted*:SceneRoutingIntegrationTest.SelectedLoopBin*:StationMidiInstrument.RemovalBacklog*:StationFlipBuffer.RetainedMaterial*' --gtest_repeat=10 --gtest_brief=1
python .agents/skills/jamma-review/scripts/review_changes.py --base 827acf9c2a2aac33c2e13616e064d3dc66c284be --head 40615dafb2a5bbbe1b9c8e798dcb60a02eae1a2a
```

The committed scanner returned zero policy and whitespace violations. Scope fingerprint f7000736e62eaaf2dce2a3227e82a036146f28ac1bb54d45e55c1f6cb28430e2. Untracked review notes excluded. Scene.cpp grew 223 lines and Station.cpp grew 198. Scene coordinates cross-Station consent and the writer lock. Station stages and adopts its graph. The dedicated LoopTakeRemoval implementation handles leaf compaction and editor reconciliation. The callback paths use pinned data and atomics. The mutex reservations, waits, allocation, normal snapshot transfers, and editor teardown reviewed here are owner operations.

The final run of test/JammaLib_Tests/bin/x64/Debug/JammaLib_Tests.exe --gtest_brief=1 passed all 2558 enabled tests. LoopPlaybackRateTest.DISABLED_FixedFilterCpuBenchmark remained disabled. No residual review finding required a code change. No physical ASIO, external controller, live NINJAM, or interactive third-party editor test was performed.
