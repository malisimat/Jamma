# Freeze a VST rack

Click the snowflake on the top edge of a rack to freeze it. Keep playing.
The original plug-ins still process live notes. The print supplies the recorded
part, including the effects shared by its instruments. Freezing a Station or
LoopTake preserves the freeze choices on the racks below it.

| Snowflake | Click to | What happens |
| --- | --- | --- |
| Teal ring | Freeze | Queue the selected rack for a lap of ordinary playback. |
| Advancing orange arc | Cancel | Drop the request. A waiting request can also be cancelled before the arc starts. |
| Orange with a closed ring | Unfreeze | Bring recorded playback back through the original plug-ins. |

Hover for the action or recovery advice. The status bar reports capture,
retry and failure. The console logs capture start and completion. The frame
encloses the visible slots and the + button. Faders outside it remain available.

## While playing

- A held note, sustain pedal or new input feeding the rack interrupts capture.
  The arc resets. Release the notes and pedal and let playback run. The rack
  tries again at a wrap after half a second of quiet input. Further interruptions
  double that delay up to four seconds. Other queued racks can run in between.
- Let the playback speed settle before freezing. Jamma measures each part at
  its current playback speed and captures one lap of the longest contributor.
  If the parts have different periods, the whole mix repeats at that length.
  Recorded automation plays through the lap. Live playing over
  a print can sound different through compression, distortion and long tails.
  Entry and wake use a short crossfade. A rough wrap can still be audible.
- Inspect a plug-in as usual. An edit to a baked parameter, source, route or
  upstream mix wakes the affected rack. A take fader changes the mix after
  its own print and wakes a Station that captured that mix. The Station master
  and output routes stay downstream. Select the Station and press Backspace
  to silence its frozen mix without changing the child mutes. Press Backspace
  again to hear the same print. Muting an individual contributing take
  changes the mix and wakes the Station rack.
- Record, Overdub and Punch proceed on their usual timing. Surviving racks
  woken for recording can freeze again after recording settles. Cancel a
  pending retry or make a manual edit to leave the rack live.

## Saving and recovery

Save the JAM together with its `.jamfreeze` files. Only adopted prints are
saved. Each asset contains planar float samples and a checksum. The
`JAMF32LE 2` descriptor records grouped paths, slot order, routing and source
dependencies. Version 1 assets remain readable. Capture uses a session
budget of 512 MiB. Shorten the source or unfreeze another rack to free space.

On reopen, Jamma restores mute and overdub state and applies the saved MIDI
grid before recording the rack's input revisions. The first upstream edit
can wake the print immediately, even before the first playback block.

An intact print can play without the original plug-in. Restore the plug-in
at its saved path and try Unfreeze again. Failed manual wake keeps the
backing. An edit can invalidate that backing, leaving unavailable processing
silent. Restore missing or damaged media and reopen the JAM before resaving.

## Listening check

Use two MIDI channels with distinct instruments and shared FX. Interrupt
capture with notes and sustain, let it retry, then play over the print.
Listen through entry, wrap and wake. Drag a take fader, change a plug-in
parameter, overdub, Ditch and reopen the saved JAM. Check the snowflake,
frame and scrolling at each display scale in use.

FX A receives the audible Station mix after print substitution. A send or
return change leaves the print intact. The shared tail stays outside prints.

A parent print covering the mix suspends sends from the hidden children.
Their saved levels remain intact. A source's own printed output can still
feed its send. The shared return and Master never enter a freeze capture.
