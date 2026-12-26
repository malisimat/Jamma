# Rack freeze

## Playing a frozen rack

Close the target plug-in editors. While the material is playing at its
recorded speed, select the **square snowflake** in the rack. Confirm the
scope and the controls that will lock. The status bar names the current
rack and reports progress or a reason for skipping it.

| Control or badge | Meaning |
| --- | --- |
| Square snowflake | Freeze this scope, or retry the remaining racks |
| Coral X | Cancel pending work and keep completed switches |
| Sun | Restore the whole scope, one rack at a time |
| Waveform with return arrow | Restore just the parent FX and keep the children frozen |
| Round cyan snowflake | Frozen audio is available. Hover or click for the status. |
| Cyan padlock | Unfreeze the indicated parent FX first |
| Round amber snowflake | Hover or click to see how to recover a missing plug-in or print |

A **Loop** request prints the selected audio Loop FX or dedicated recorded
MIDI stream. **Take** visits its children before the take rack. **Station**
visits the takes before the Station effects. Plain audio can feed a parent
without a separate print. A shared or live instrument stays live even
between notes. A bypassed slot, an open editor or an unsettled source can
also prevent capture. Independent racks can still finish.

For example, freeze a recorded guitar and keyboard separately to keep their
take faders and the Station delay editable. Freeze the Station to include
the delay and bake those faders into a separate print. The Station level and
mute still work. Use the waveform button to restore just the delay when you
want to rebalance the takes.

## Timing and recovery

- Each print contains one lap of the rack's normal output at its existing
  point in the mix. Capture counts prior continuous playback and needs a
  fresh seam window of up to 16 frames before the wrap. A request too close
  to the wrap can wait another lap. A timing gap discards the pass and gets
  one retry. A changed transport or detected xrun ends the attempt.
- For a parent mix, shorter periods must divide the longest one. Frozen audio
  follows source phase and speed. Speed changes affect pitch and effect
  timing, including a printed MIDI performance. Grid changes affect those
  notes after Unfreeze. An evolving instrument repeats the chosen lap.
- The session budget for new captures is 512 MiB including retained sample
  buffers and seam windows. Thirty seconds of stereo at 44.1 kHz takes
  about 10.1 MiB. Original loaded plug-ins can still occupy memory.
- Unfreeze checks for recent callback work below 80% of the block duration.
  The print plays while the original warms silently for up to one period
  or 88,200 frames, whichever is shorter, rounded to block boundaries.
  A processing failure or low headroom keeps the print selected. Reduce
  load and retry. These defaults have not been calibrated on a live rig.

## Local JAM files

Keep the JAM, original media and `.jamfreeze` files together. The exporter
writes each lossless float print before publishing the manifest. If a
rack is switching, wait for the operation to finish and retry Save. Frozen
sessions use version `1.0.1` so older readers reject them. Sessions without
prints still save as `0.3.0`.

On reopen the print can play without loading the original VST. If the
plug-in is missing, you can resave intact prints. Restore the plug-in at
its saved path and reopen the JAM to unfreeze. Activation checks sample
rate, layout, role and latency. A missing or damaged print silences the
affected path unless a valid parent print covers it. Restore the files and
reopen the JAM before saving again. A parent cannot restore into incomplete
children.

## Serial reference

Run the native tests with `--gtest_filter=RackFreeze.*` as described in
[the build guide](build.md). The fixture constructs two fresh Stations in
separate runs of the same 64-frame input sequence. Each has three instruments
listening on MIDI channel 1. Each lap has a different impulse level and onset
for each instrument, so a missing voice, fallback or duplicate is audible in
the sample comparison.

| Fixture owner | Accepted input | Candidate |
| --- | --- | --- |
| Keys MIDI stream | Only its captured stream | Yes |
| Bass take | Only its captured stream | Yes |
| Shared Station instrument | Immediate input, even between notes | No |

Check the accepted Station snapshot. A captured rack moves from the live
group into exactly one lane in [StationLiveRacks](../JammaLib/src/engine/StationLiveRacks.cpp#L787-L797).
[Station](../JammaLib/src/engine/Station.cpp#L2120-L2173) identifies the owning
stream and marks dedicated routes recorded-only. [MidiDelivery](../JammaLib/src/midi/MidiDelivery.cpp#L104-L149)
resolves live winners independently of [recorded winners](../JammaLib/src/midi/MidiDelivery.cpp#L224-L277).
A retained binding with zero accepted channels is not a winning route.
A general take or Loop rack may still receive a keyboard. Never decide from
rack depth, the last note, or the plugin filename.

The previous hardware investigation attributed 44% of callback work to two
Serum instances together and 16% to Kontakt. The surviving totals do not
identify the owning racks. A live or shared instance contributes **zero**
recoverable work. The fixture exercises routing and signal equivalence only.
No hardware capacity improvement has been measured here.

## Verification and limits

The x64 Debug solution built with zero errors and warnings. The full native
run passed all 2,444 enabled tests across 256 suites. One test was disabled.
The eight new tests cover the most failure-prone parts of the workflow.
To repeat them, use the native runner with
`--gtest_filter=RackFreeze.*:Loop.Freeze*:RecordedPlaybackLatency.Freeze*:IoSessionExporter.FrozenRack*:NinjamTimingIntegration.Freeze*`.

| Check | Observed result |
| --- | --- |
| Live copy and wrap | Uneven blocks and loops from 1 to 127 frames preserved cursors. The Debug allocation probe saw no allocations or frees in the measured render sequence. |
| Serial comparison | The printed private sources matched the reference while live MIDI continued. The frozen target's process counter stopped advancing. |
| Nested FX | The compensated impulse stayed aligned through Loop, take and Station capture and parent-only restore. Station mute silenced the bus. |
| Recovery | Failed processing, cancellation and denied headroom kept playback on the print. The MIDI release test covered a rejected release followed by a successful retry. |
| Transport | The synthetic timing test exercised fractional playback and a bounded retry. |
| JAM | The round trip retained nested sample data without installed plug-ins. A damaged asset produced silence on the affected read. |

A disposable JAM with two missing plug-ins reopened on ASIO4ALL at
44.1 kHz and 512 frames. The saved slot name and amber badge were visible.
A native GUI test checks hover feedback and parent-only command dispatch.
Automated desktop clicks missed their targets in the disposable session,
so the full mouse workflow still needs a manual pass.

The tests use deterministic processors. Real third-party instrument recovery,
an independently monitored NINJAM receiver, loopback latency and callback
percentiles under load remain unverified. The headroom check cannot predict
the cost of waking an arbitrary plug-in. Test with the intended rig before
relying on a spare live instrument during performance.
