# Release x64 performance control check

Use a disposable JAM and rig, a MIDI controller and three local Stations A,
B and C. Keep the monitor level low. Use left Alt on AltGr keyboards.

1. Start fresh. Enable the controller in **Settings → MIDI**. Confirm the separate performance Learn, Apply and Cancel controls are gone. Press **Ctrl+W** before touching a target and check for a hint to touch one.
2. Load a delay on **Global FX** and set it fully wet. Clear Station selection, move A’s send, then press **Ctrl+W**. Look for **Waiting for MIDI CC input** and **follow selection**.
3. Play a note and press a sustain pedal. Both should work and leave wiring armed. Move a new fader. Check that it wires silently and the send stays put.
4. Select A. Cross its current send level, then move again. Select B and repeat. Only the selected Station should respond. For a closed send, reach the bottom first.
5. Select only A, touch a Station send and press **Ctrl+W**. Select B before moving the fader. Pick up the level and verify only A responds.
6. Select A and B, touch a Station send and press **Ctrl+W**. Move the fader, then select C. Verify A and B move together and C stays put. Save both the rig and JAM.
7. Open a VST editor and touch cutoff. With editor focus, press **Ctrl+W** twice to cancel. Arm once more and wait ten seconds. Verify the group still works.
8. Wire cutoff to a second new control from the editor. If available, try the same CC and channel on a second device. Check pickup and confirm the first fader still controls the group. Save the rig.
9. Select a completed MIDI timeline. Wire the first fader to cutoff, hold **Insert** during a sweep, then release it. Press **Ctrl+Alt+W** before saving. The group should return and the recorded cutoff sweep should keep playing.
10. Wire cutoff again and **Save As**. Rewire to a send and restore. Cutoff should return. Reload the saved rig and JAM, then verify pickup and the recorded sweep.
11. Zero parent sends. Wire a Take or audio Loop send on an independent route. Change selection and confirm the child stays fixed. Disconnect and reconnect the controller and check fresh pickup.
12. Check Shift-click bypass on Global FX and Master. Arrows and Enter should have no FX actions. If possible, change plug-in latency while playing and listen for automatic alignment with the click.
13. Save a VST3 effect with a separate controller (for example, Places) on Master. Wire a parameter whose saved value differs from its default. Reload without opening the editor, pick up the saved value and move the CC. Save and verify the new value in the reloaded patch. Repeat on a Station loaded in the background.
14. Touch a parameter in another editor. Open the first editor and press **Ctrl+W** without touching anything. Check that the other editor’s parameter cannot be armed. Drag the desired parameter, check its name in the waiting message and wire a different CC. Only the new CC should move that parameter.
15. Remove the final slot from each program rack in turn. Save and reload with the other rack still populated, then with both racks empty. Add a new effect and verify it starts enabled.
16. Save a bypassed rack with two effects. Reopen a disposable copy with one module unavailable. Check the notice, cancel a relink, and confirm the saved state is intact. Relink and check bypass before the first block. Alt-click should remove only one slot.
17. Hold **Insert** while moving a send, pause, and try Save. If a recorded edge is pending, resume with the source and FX A enabled and retry. Clear its lane with **Ctrl+Shift+X** and verify the old movement cannot recreate it.
18. Compare **Stereo performance** and **All device channels** recordings with an input on DAC 1/2, a second on an auxiliary output and a third unmonitored. Fade the stereo monitor to zero. Verify no duplicate on the audible route and raw fallback at zero in the all-channel recording.
19. Turn the hardware monitor down before switching JAMs. Check the Master out fader with a saved mute, an older JAM without a saved level and a fader-only resave. Check both Add buttons and the visible level at the smallest window size and at high display scaling.
20. With an enabled Master or FX A rack, cancel the REAPER omission warning and verify the destination stays empty. Repeat and export. Check playback level before listening without the program processors.
21. Verify a frozen local rack after reopening, with and without its original processor. Check native automation and pickup after waking the rack. Reconnect the audio device, pick up the controller again and check that closing a send takes effect immediately.
22. With hardware gain low, open a disposable JAM offline, then select a stereo device whose format only one rack supports. Verify playback, the short status message after dismissing any dialogs, and the console reason. Check that the other rack still runs and that a resave keeps the parked slots. A parked Master removes any limiter.
23. Switch the test session from stereo to mono. Check the suspension message and return to stereo. Confirm both compatible racks resume with their saved bypass settings.
