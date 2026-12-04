# VST MIDI routing and per-plugin controls

1. Verify the current routing with a MIDI-generating plugin followed by an instrument. Include a generator that also exposes audio outputs, and look at both live input and recorded playback.
2. Route generated MIDI to the next plugin in the same chain during the current processing block. Preserve event timestamps and ordering alongside existing audio routing. Treat MIDI and audio capabilities independently and retain the audio thread's bounded processing and ownership rules.
3. Give each applicable plugin independent audio and MIDI controls. In a MIDI FX box, Ctrl reveals the controls and gives the box priority for gestures over the Station and Loop underneath. Preserve normal gestures outside the box, use existing rack conventions, and keep existing sessions sounding the same on load.
4. Verify the hybrid plugin chain and independent toggles with at most two new tests. Run the native suite and build the x64 Debug and Release app. Keep routing and control changes in separately verified commits.
