# Run 3 · FX bus integration

`integration/run-3-fx-bus` starts at the fetched Run 2 tip. Both tips matched
the requested pins. The merge commit is
`90c95b9e29301bcafda36b4cc51644aaf02ed819`. The merge simulation found
73 paths changed on both sides and 22 conflicts.

| Input | Commit |
| --- | --- |
| Run 2 | `b0b033aaf57e6e9f3203b59b935a473263730368` |
| FX bus | `8ca5cf5d0da48f2ef32737219a9232b248d82e1a` |
| Common base | `827acf9c2a2aac33c2e13616e064d3dc66c284be` |

All nine Run 2 commits after `0c0e641c` are included. They cover Live ARP
defaults and velocity, channel-five captured-rack overdub and Ditch, cross-Station
moves, groups, ARP history, replacement detachment, rack layout and pointer
priority. Version 5.0.13 and the single-file `/bigobj` setting came from FX.

## Behavior and ownership

- Dry and wet taps share prepared routes, bounce channels and audition fades.
  F12 takes priority over F11. Excluded sources stop feeding the return as
  they fade, leaving existing tails. A mixed frozen print cannot isolate
  individual children.
- Local export precedes monitored DAC 1/2 input. FX A returns once, Master
  processes the stereo sum including remote playback, and the aligned click
  follows. Final output gain stays outside recording and network export.
  Accepted FX and Master latencies form the program delay. Returning overdub
  and bounce use heard latency once. First capture keeps its ADC history.
- Physical ARP and trigger reservations precede channel override and knob
  admission, including reconnect. F10 Quick Learn, F11/F12, Ctrl+W wiring,
  Ctrl+Alt+W restore and Insert retain separate roles. The Rig owns physical
  controls. The JAM stores assignments, sends, ARP, automation and display order.
- A fixed Station stays fixed. Confirmed moves update child paths and saved
  wiring, including offline controls. A captured processor follows its actual
  transfer and eligible Ditch. A split leaves the original take send in place.
  Unique send targets can follow the material while their MIDI clock stays
  behind. Ambiguous targets stay inactive. A move that would overlap parent
  and child sends or separate an active local VST curve from its processor
  or replacement chain is refused.

## Independent review

Three read-only reviewers examined the merge against both parents, including
clean merges. At `470dd9f75ad4608e4c224ac05fe812df6431bdf5`, fixes covered
path relocation, queued CCs, send exclusion, stale automation bindings,
rack spacing and hit priority. Edited graphs prepare bounded child delays
before adoption. MIDI rack slot indices include empty Station and template
slots. Published snapshots pin active owners and retire off the callback.

The reviewers swapped scopes for the second pass. Through `e880cdea`, fixes
kept existing curves on their original clock through repeated transfers,
blocked pickup for hidden sends and unavailable groups, fenced stale CCs
during registration, and corrected top caption clearance and Escape handling.
Input lookup no longer triggers a rack layout.

## Windows evidence

The unchanged workflow builds the app and native suite in Debug x64. Counts
come from the full GoogleTest logs. The final push combines the second review
fixes and this handoff. Its exact SHA and run are reported separately.

| Pushed revision | Run | Ran | Passed | Failed | Skipped | Disabled |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Run 2 | [53306151583](https://github.com/malisimat/Jamma/actions/runs/53306151583) | 2666 | 2656 | 0 | 10 | 1 |
| FX | [52911107126](https://github.com/malisimat/Jamma/actions/runs/52911107126) | 2609 | 2598 | 0 | 11 | 1 |
| Merge | [53307856198](https://github.com/malisimat/Jamma/actions/runs/53307856198) | 2742 | 2731 | 0 | 11 | 1 |
| First review fixes | [53308842865](https://github.com/malisimat/Jamma/actions/runs/53308842865) | 2742 | 2731 | 0 | 11 | 1 |

The merged inventory has 2,734 declarations including all 79 FX additions.
FX superseded three recording cases that assumed a separate monitor mix or
extra recorder delay. Their replacements check both modes, program-pair wrap
and no extra delay. All other parent case names remain. Four spectral and
seven tint cases need OpenGL 3.3. FX added the grayscale case. The inherited
`LoopPlaybackRateTest.DISABLED_FixedFilterCpuBenchmark` remains disabled.

No new cases, skips or disables. Three existing cases gained checks for a
Rig CC colliding with the ARP pedal, stale pickup across selection, and
send exclusion plus offline wiring restore after a move and split. A disposable
probe of the selection and receive handlers reproduced one stale movement
on the merge and none after the fix. Fresh movement worked on both. A second probe checked direct and chained
replacement links, including missing links, siblings and cycles.

## Manual acceptance

Use a disposable JAM and [the performance checklist](../../performance-control-checklist.md).
Release performance, real devices, hosted editors, OpenGL and listening remain
unverified. Fresh child delay buffers can interrupt in-flight delayed samples
during graph edits. The 64 MiB budget can make isolation unavailable. Check
freeze and reconnect with hardware gain low. A parked Master loses limiting,
and older JAMs can open at unity.
