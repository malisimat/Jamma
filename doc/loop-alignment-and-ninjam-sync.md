# Loop alignment and NINJAM sync

Global playback rate adds a continuous audible source trajectory to the timing
maps described here. A map supplies target
geometry and alignment; it does not overwrite an active fractional cursor on
every callback. Accepted authority can therefore be **Aligning** before audible
phase reaches **Following** tolerance.

This document explains the timing model used when Jamma follows a NINJAM
transport.

## Overview

When sync is active:

1. NINJAM provides a remote interval, tempo, beat count, and current phase.
2. The audio callback applies accepted remote timing and maps elapsed time into
   each recording baseline.
3. Each local audio or MIDI loop follows its baseline using its own length and
   saved phase.
4. A timing update changes phase and tempo; it does not resize or rewrite
   local loops.

This means loops of different lengths, such as `M`, `2M`, and `3M`, remain
related to one another while following the same remote transport.

## Three timing domains

Keep these values separate:

- **Device sample**: the audio callback's monotonic sample counter. Remote
  observations are anchored to this counter.
- **Scene sample**: Jamma's monotonic elapsed-audio counter. It continues through a
  remote timing replacement.
- **Loop sample**: a position inside one audio buffer or MIDI event sequence.
  It wraps at that loop's own length.

A device sample is not a loop position, and a remote phase is not a cursor that
can simply be copied into every local loop.

Scene samples measure continuity, not the musical playhead. Musical transport
position can be relocated; the mapped local source coordinate converts elapsed
scene samples onto the ruler used by local loop buffers. The frozen
`MidiLoop::AutomationGlobalSampleOrigin()` is a separate automation anchor,
distinct from both the MIDI event cursor and the remote-grid origin. See the
[glossary](glossary.md#timing-synchronisation-and-quantisation-language) for the
coordinate and ownership definitions.

## How remote time becomes local time

The sync map stores two interval lengths and an origin:

- `M_local`: the local source-master interval;
- `M_remote`: the remote interval;
- the scene position where the map was established; and
- the local source coordinate at that position.

For scene elapsed time `d`, the mapped local source coordinate is:

```text
local = local_origin + round(d * M_local / M_remote)
```

The implementation performs this with integer arithmetic. It handles complete
remote intervals separately from the remainder, so an exact remote boundary
lands on an exact local boundary. It does not use a floating-point phase
accumulator.

This mapping preserves phase relationships. It is not sample-perfect time
stretching: when the rates differ, a source sample may be repeated or skipped.

## Why each loop keeps its own phase

A sync map describes timing geometry, not a common loop cursor. Takes recorded
under accepted remote authority retain their source-master interval and BPI.
Legacy recordings retain AudioHost's shared source map. Each loop stores an
anchor relating its current phase to the appropriate source coordinate:

```text
anchor = local_source_coordinate - loop_phase (mod loop_length)
loop_phase = local_source_coordinate - anchor (mod loop_length)
```

A correction moves entities recorded under the same baseline by the same source
amount; recordings from other baselines interpret the accepted remote phase in
their own source units. Each loop still wraps by its own length, preserving audio,
MIDI and intentional offsets without forcing lengths to match.

When a map is first established, playable loops capture anchors. Later timing
corrections and map rebases retain those anchors. A loop without an anchor may
capture its current phase when it is first restored.

## What happens at an audio boundary

`AudioHost` owns audio-boundary application of accepted timing. The NINJAM
timing coordinator owns remote authority, validation, and follow decisions.
At the start of an audio block, `AudioHost`:

1. consumes the newest complete remote timing publication;
2. clears remote authority on `NoSync` or a new session epoch;
3. projects the timestamped remote phase to the current device boundary;
4. restores the existing mapped source position before changing the map;
5. applies one source correction to local stations and takes;
6. rebases the map; and
7. applies the separate local transport offset, if one is set.

Normal station advancement happens after this boundary work. `Station` and
`LoopTake` apply the source correction to their own loops; they do not decide
NINJAM policy or replace the timer.

For join observations, the coordinator accepts phase errors up to half the
local master interval. For ongoing wrap observations, it rejects errors larger
than twice `DefaultBufferSizeSamps`. This is an observation acceptance limit,
not a clamp on the eventual source correction or a limit based on the configured
audio buffer size.

## Follow modes and loss of sync

- **ContinuousSync** follows a remote transport that is close to local timing.
- **BlockSync** accepts a materially different remote tempo and maps local
  source progress to the remote interval in the same way.
- **NoSync** returns to local timing.

`NoSync` clears remote authority, the sync map, anchors, and one-shot timing
 gates. It does not move audio cursors, MIDI cursors, or automation phase. The
local transport offset is separate and remains active while disconnected or in
`NoSync`.

A remote update is accepted only when its tempo, full beats-per-interval,
interval length, sample rate, and device observation anchors are consistent.
Incomplete or stale observations do not become timing authority.

## Remote MIDI grid

Remote timing also supplies a musical grid for MIDI quantisation. The grid has
an interval, authoritative beats-per-interval, quantisation fraction, and an
origin on the accepted transport ruler.

A boundary is calculated as:

```text
boundary(k) = origin + round(k * interval / divisions)
divisions = beats_per_interval * fraction_divisor
```

Rounded rational boundaries are calculated directly rather than by repeatedly
adding a rounded step. Playback, the loop-grid editor, and visual overlays use
the same boundary arithmetic. A loop-level quantisation setting overrides the
inherited setting for that stream; the loop's logical length does not change.

The local grain used to construct a loop is different from the remote MIDI
grid. Do not use a remote grid step as a local recording length.

## Local transport offset

The local transport offset is an independent control expressed as a fraction
of the current master interval. It is an absolute target, not a queue of
incremental deltas. Missing saved state means zero; finite values are clamped
to `[-1, 1]`.

Because it is independent of NINJAM authority, the offset can still be applied
while disconnected or after entering `NoSync`.

Negative **Local phase offset (loops)** values advance local audio and MIDI
playback into later recorded content, making events sound earlier; positive
values delay them. The source-cursor displacement is `-offset * master_length`,
also used for new-take alignment. Returning to zero restores the original
alignment. Local monitoring, NINJAM local audio export and editor playheads follow
that displacement, including the local master. The shared transport origin,
metronome, NINJAM timing, remote stations and MIDI editor's blue master-start
tick stay fixed. The displayed and saved control values retain their sign.

## Implementation boundaries

The main ownership boundaries are:

- [`NinjamLoopAlignment.h`](../JammaLib/src/ninjam/NinjamLoopAlignment.h):
  integer mapping, modulo arithmetic, and the sync-map data structure;
- [`AudioHost.cpp`](../JammaLib/src/audio/AudioHost.cpp): remote timing
  acceptance at the audio boundary, timer replacement, map correction, and
  rebase;
- `Station` and `LoopTake`: per-entity anchor capture, restore, and phase
  correction;
- `Quantiser` and `MidiQuantisation`: remote grid propagation and rounded
  event boundaries.

The audio callback must remain allocation-free, lock-free, exception-free, and
free of logging or blocking work. Membership and MIDI snapshots are prepared
outside the callback and published for callback-safe reading.

## Useful invariants when changing sync code

- Never assign one wrapped master cursor to every local loop.
- Never confuse device samples with scene samples or loop samples.
- Restore the mapped source before rebasing an existing map.
- Preserve anchors during ordinary corrections; clear them only when remote
  authority is invalidated.
- Keep remote desired transport and local transport offset as separate
  latest-value controls.
- Use one rounded rational boundary calculation for playback, editing, and
  visuals.

The core behavior is covered by the timing tests in
[`NinjamTimingIntegration_Tests.cpp`](../test/JammaLib_Tests/src/ninjam/NinjamTimingIntegration_Tests.cpp)
and
[`LoopTakeTiming_Tests.cpp`](../test/JammaLib_Tests/src/engine/LoopTakeTiming_Tests.cpp).

## Changing server timing while connected

Before any local take exists, accepted BPM/BPI changes replace both remote timing
and the empty session's source ruler. A first recording therefore uses the current
server tempo rather than the tempo observed at join. Recording or retained takes
prevent an empty-session ruler replacement.

**Reclock** now suspends local playback's remote follow without disconnecting.
Remote observations and the remote metronome continue. The next completed local
master establishes local timing; only after its audio activation is acknowledged
does Jamma request that BPM and full BPI using the existing server admin/vote path.
A tap sequence with one eligible completed take since fresh/reclock reinterprets
that master and requests its timing too. While a master change is Applying, further taps are busy and leave its preparation
and server intent unchanged. After acceptance a new tap sequence may request new timing. With additional eligible takes, taps continue to
select subdivisions instead of changing the server.

A fresh observation confirming both requested BPM and BPI resumes following.
Jamma aligns local playback with projected server phase; this may audibly jump
playback. The metronome always remains a reference to actual server timing, not
the proposed local timing. Other takes retain their own lengths and relative
offsets. A declined vote, exhausted retry, deadline or invalid/lost remote timing
leaves playback local; a sent request alone never means the server accepted it.
The Timing settings page displays whether playback follows the server, is local,
is waiting for a new master, or is waiting for a server request/observation.

**Sync to server** cancels a pending local tempo request and the previous follow
choice, including Stay local. It waits for a fresh validated observation even if
the server BPM/BPI is unchanged, then follows that timing. It does not request a
server tempo change or erase recorded material/source geometry. Reclock and Sync
to server therefore have distinct purposes: propose a new local master to the
server, or follow the server's current timing.

Follow revision and any explicit local source-master interval are retained in
every complete desired publication. A latest-value mailbox may skip intermediate
NoSync/replacement values without losing the need to reset stale map anchors.

## Recordings after an accepted remote tempo change

Accepting new remote BPM/BPI establishes the reference for future independent
recordings. It resets recorded-master eligibility like Reclock, while retaining
the live remote clock, beat grid and metronome. It does not clear Timer, infer
server tempo from the next take or send another server vote. The first completed
independent take becomes the new recorded-master reference; older takes and their
overdubs do not take that role. Acknowledgement of an explicit local reclock/tap
request retains the master just established locally.

When several Stations have eligible recordings at the same selection boundary,
automatic selection uses the lowest persistent Station ID. Within that Station,
the first eligible take in recording order wins. Moving a Station in the UI or
reopening a saved session with unique Station IDs preserves this priority.
Imported Stations that share an ID have consistent priority for the current
session.

At actual capture admission, each new take freezes the full accepted source
interval/BPI. A take recorded at 128 BPM plays at normal recorded speed while the
remote tempo remains 128 BPM, even if older 113 BPM material remains present.
It still consumes every accepted remote phase/drift correction; normal recorded
speed does not mean free-running playback. Subsequent remote changes discipline
it using the same integer map/anchor behavior as earlier recordings, expressed in
its own source units. This also works across repeated tempo changes and after
all previous takes are ditched, without needing another remote geometry change.

Overdub/punch retains the source take's baseline. NoSync clears active maps and
anchors without erasing source geometry or moving cursors. Optional JAM take
fields `recordingMasterLengthSamps` and `recordingBeatsPerInterval` preserve the
baseline across save/load; missing/invalid pairs use the legacy shared-map path.
Source sample counts follow the existing material loader's unchanged sample
counts when device sample rate changes; active follow maps are reset.

Remote recording lengths use rational boundaries from the full interval/BPI,
including complete intervals with odd BPI. Rounded beat samples remain a local
grain representation and cannot replace authoritative remote interval lengths or
beat counts. Disconnected local-grain inference and quantization-off duration
remain on their existing paths. BlockSync and ContinuousSync retain their existing
map/anchor advancement; this change does not introduce a new stretching algorithm.

Verbose PlaybackTake diagnostics include `recordingMaster` and `recordingBpi`.
Zero means the legacy shared source map applies; a nonzero value identifies the
take's own recording ruler, so the global PlaybackTrace map is not mistakenly
interpreted as the rate for every take.

## Metronome

The metronome defaults off locally. Once the first master establishes Timer's
interval, it accents the master start and divides that interval into local BPI
beats, using rounded rational sample boundaries. Reclock silences the local
click until the next master establishes timing. The Level slider below the
toggle scales monitor output from silence to the original click level.

An actual NINJAM session entry enables the metronome once, remembering the local
toggle; departure restores that choice. Changing the toggle while connected
lasts for that session. Remote observations and tempo retries do not enable it
again. Connected clicks always use actual server geometry and phase, including
Stay local and Reclock; unavailable remote timing remains silent. Clicks are
mixed after NINJAM export and are never sent to the server.

A completed local take (including muted MIDI material), or an explicit completed
audio leaf, can be chosen with **Use as master** or Shift-click. The same accepted
source with unchanged source geometry is a no-op even while a different remote
ruler/subdivision is active. The same pending choice is also a no-op; a different
choice is busy until activation or bounded cancellation completes. Assignment
suspends follow only after eligibility is accepted. Cancellation restores prior
follow intent and request deadlines; it does not rewind fresh server observations.

JAM saves retain the accepted Station/Take reference and optional explicit audio
leaf separately from the transport ruler. Missing or invalid references preserve
saved timing without guessing a chosen source from its length. Legacy audio
references remain supported. Saving waits while a master change is Applying;
Reset may still cancel it through the existing quiescent boundary.

## Pause and resume

The main settings panel opens on Timing. Its **Pause** button stops the audio
device stream, freezing local transport, loop playback and recording, monitoring,
and NINJAM audio processing. **Resume** restarts that stream from the retained
local position; server-follow timing may realign it to the live server.

Save holds playback until the local JAM and any requested startup-default update
finish. Press **Pause** during Save to keep playback stopped afterward.
Reset is unavailable until Save finishes. Check the save result before resetting.

Interactive Load checks the selected JAM and reads its media while the current
session remains active. A canceled or invalid Load leaves the current session in
place. A valid replacement retains the active rig and the latest playback
choice. If playback is paused, use **Resume** to start it. If audio was offline,
use the audio device recovery controls. If the driver fails to start after the
switch, the loaded session stays open with audio stopped.

For missing media, **Locate** opens the picker and **Skip** continues without
that item. Canceling the picker returns to the prompt. **Cancel Load**, Escape
at the prompt, or closing the prompt keeps the current session. Confirm the
replacement VST before Jamma gives it the saved state and automation. A located
module can still fail when the MIDI rack starts. Use **Retry VST** on the take.

### Program output timing

Recorded playback still lines up at the Station reference R. The stereo return
adds its reported processing latency F downstream. A single preallocated delay
holds every dry DAC channel and a separate mono line delays the click by F.
A musical echo stays late by its repeat time. Closing sends and muting the
return leave F in place. A plug-in restart or incomplete render mutes wet
audio and retains the accepted dry delay.

The stream exposes ProgramDelay separately from device latency. Returning
overdub and bounce use HeardOutputLatency (device output plus ProgramDelay)
once in their source-position queries. First capture, ADC history, punch
input age, MIDI event time, transport, freeze prints and R remain unchanged.
Export reads the original DAC block. The recorder receives the processed
block and still aligns raw ADC against the physical device. Direct input
monitoring follows program processing.

The callback checks both racks' reported delays together before publishing the
accepted total for playback, capture and control readers. A notification during
processing discards that wet block and retries at the next boundary. After an
FX A prime, a 5 ms fade brings in the wet signal while trim automation follows
its existing timeline.

The total delay must fit PlaybackDelay and half a second of rate-history
headroom. The two preallocated histories share 32 MiB across all output and
click lines, including one extra ring frame for each rack. Each rack can reserve
the full time-limited delay on typical narrow devices. Wide devices split the
reserve and can repartition it during a drained structural edit that requires a
larger share. Live changes must fit each rack's current reserve so the callback
can crossfade existing taps. A drained swap can prepare a new pair alongside
the old pair, using up to 64 MiB of ring storage across the two generations.
Recheck physical loopback on the target rig.

The optional Master adds M frames after the dry and wet sum. ProgramDelay
is F + M. The other DACs and click traverse both delays. The program pair
uses the Master's own delay during processing and a continuously primed
matched dry line during bypass or failure. Bypass crossfades over 5 ms.
