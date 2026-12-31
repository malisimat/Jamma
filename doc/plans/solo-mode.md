# Hold to Solo or Peek

| Proposed key | While held |
| --- | --- |
| **F11 · Solo** | Hear only the current selection. Adding, removing or recalling a selection changes the mix immediately. |
| **F12 · Peek** | Hear only what’s under the pointer. Move between objects to audition them without clicking or changing selection. |

Both follow the current selection depth. With the pointer over a loop, Peek plays its whole station at Station depth, its take at Take depth and just that loop at Loop depth. Changing depth updates either mode even with the pointer still.

Proposed defaults are silence for an empty target and respect for existing mutes. Peek takes priority while both keys are down. Release Peek to hear the latest Solo selection. Release the last key to hear the current mix, including any mute edits made during the hold.

## Keyboard capture

F11 and F12 are adjacent, leave the mouse hand free and have no built-in Jamma binding in the code searched. PerformanceGroupController uses F1–F9, Insert controls automation and Page Up/Down override channels. Home/End already move the text caret. Check the active rig for learned bindings and give those precedence. Other apps can still act on F11/F12 because Jamma’s hook passes keys through.

- Extend [IoInputSubsystem](../../JammaLib/src/io/IoInputSubsystem.cpp)’s existing Insert path. The Windows hook observes down and up globally, stores held state and lets the UI pump dispatch changes. Keep the hook free of selection and audio work.
- Update the three-key pump limit in [Main.cpp](../../Jamma/src/Main.cpp) and the matching key table in [GlobalKeyGate](../../console/GlobalKeyGate.h) together. Treat native window messages and hook reports as one physical hold. Ignore repeats and preserve console, text, modal and trigger-learn handling for new presses.
- Allow a hold to start or continue with a VST editor or another app focused. [Scene::OnInputFocusLost](../../JammaLib/src/engine/Scene.cpp) synthesizes releases for Insert and Page Up/Down. Keep globally tracked Solo and Peek alive across that transition and always accept their real key-up. Clear on capture teardown or session replacement. If the hook fails, use focused input and clear on focus loss.

## Live targets

Keep one temporary audition state in JammaLib. Resolve targets on press and whenever the relevant input, depth or hierarchy changes. Publish only changes to the effective set. Distinguish an active empty set from an inactive hold.

- **Peek** follows [Workspace::SetHover3d](../../JammaLib/src/gui/Workspace.cpp) and SceneSelector’s depth and overlay checks. Re-evaluate the full pick on depth changes. [Window](../../JammaLib/src/graphics/Window.cpp) currently only logs mouse leave, so clear the Peek target on exit and refresh on re-entry. A stale hover must never keep playing behind another window.
- **Solo** follows committed selection, including group recalls. Reuse the traversal in [PerformanceGroupService::CaptureSelectionConfiguration](../../JammaLib/src/engine/PerformanceGroupService.cpp). It records all levels and skips remote stations, so filter by active depth and check remote eligibility against normal picking. Use stable target IDs for stations, takes, audio loops and MIDI loops.

## Playback

Follow AudioHost’s published snapshot pattern. Resolve membership outside the callback and apply the latest complete set at the next block. Keep parent buses open for included children. A selected station or take includes its descendants.

Use [AudioMixer’s fade target](../../JammaLib/src/audio/AudioMixer.cpp) to silence excluded playback smoothly. For MIDI, follow [LoopTake::ReadPreparedMidiBlock](../../JammaLib/src/engine/LoopTake.cpp) and flush held notes per excluded stream, including when siblings remain audible. Keep playback advancing. Leave recording, saved mutes and performance groups untouched.

## Verification

Extend ConsoleSession and SceneRoutingIntegration tests for duplicate events, blocked presses and releases after focus changes. Cover both holds at all depths, group recall, empty targets, pointer exit and overlapping keys. On Windows, audition audio and MIDI siblings across a VST focus change and listen for clicks, stuck notes or timing jumps.
