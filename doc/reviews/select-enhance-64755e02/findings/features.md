# B — Controls, recovery, persistence, numerics and tests
Sol review of 64755e02 plus rack changes.
- FEAT-01 medium, high confidence. Workspace.cpp line 2018 and ActionUndoHistory.cpp line 39 leave a failed composite blocking older undo after LoopTakeRemoval.cpp line 209 invalidates epochs. Distinguish stale identity from temporary unavailability.
- FEAT-02 low, initially uncertain. LinkedGain.cpp line 148 only compares the louder channel. Ordinary round trips restore the pair. Exercise balance rounding during a unity write.
- FEAT-03 medium, high confidence. Workspace.cpp line 390 and PointerInteraction.cpp line 61 lose active capture when hiding a rack. GuiSlider.cpp line 301 handles hidden release only if delivered. Finalize pending single and linked edits before dropping capture.
- IoSessionExporter_Tests.cpp lines 1041 and 1125 exercise mixed media and stereo sends on reload. SceneRoutingIntegration_Tests.cpp lines 3199–3348 cover consent and membership changes. No additional confirmed mapping, malformed input, VST state or format defect found. Physical UI and third-party plugins not exercised.

## Follow-up
- FEAT-04 medium. Ordinary slider undo could also wedge history. Detached sliders may stay alive through old graph pins. Receiver ownership and undo epoch distinguish expired, detached and rebound edits from a disabled control or transient drag. Independent review accepted the new test and receiver checks.
- SessionControl::PumpMidi passes the Scene mutex into IoInputSubsystem::PumpMidi. Project capture and export acquire the same mutex, excluding intermediate owner-side cleanup.
