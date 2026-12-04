# VST MIDI routing and per-plugin controls

## Route generated MIDI

Capture generated events at the VST2 and VST3 host boundaries. Process each active plugin in rack order, delivering generated events in the same block to the next eligible MIDI input with sample offsets and order intact. Preserve existing direct MIDI targets. A source-only cable should let the next instrument receive only generated events. Cover Station, LoopTake and Loop racks, including live input and recorded playback, while preserving instrument skip behavior in mono bounce.

Keep audio and MIDI capabilities independent for instruments that generate both. Check zero-audio processing for each plugin format and support valid MIDI-only configurations. Keep event storage bounded on the audio thread and handle held notes and pedals when links stop delivering.

## Expose independent controls

On Ctrl hover over an applicable MIDI FX box, show a per-plugin Audio toggle and MIDI toggle. Give the box priority over Station and Loop Ctrl gestures for the entire interaction. Keep existing popup and editor priorities.

Audio Off suppresses an instrument's contribution or passes dry audio around an effect, while MIDI processing can continue. MIDI Off stops generated output to the next plugin while allowing incoming MIDI to trigger enabled audio. Use existing rack controls and publication boundaries. Save and restore toggle values with compatible defaults for older sessions.

## Verify and commit

Use at most two new native tests. Exercise a timed hybrid generator feeding a downstream instrument and independent stream gates, including note release when a link is disabled where practical. Verify direct routing and existing playback behavior with the native suite. Build x64 Debug and Release. Check Ctrl interaction, session reload and real VST2 and VST3 behavior where plugins are available. Commit the verified routing and control stages separately, then review the complete diff.
