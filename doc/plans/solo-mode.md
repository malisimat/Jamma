# Hold to Solo or Peek

- **Solo** plays only the current selection. Adding or removing objects changes what you hear immediately, even while the key stays down.
- **Peek** plays only what’s under the pointer. Move across objects to hear each in turn, without clicking or changing the selection.

Both start on key-down and follow the active selection depth throughout the hold. Over the same loop, Station depth lets you hear the whole station, Take depth its containing LoopTake, and Loop depth just that loop. Changing depth takes effect even with the pointer still.

Release the key or lose focus to return to the current mix. Proposed defaults are silence when there’s no target and respect for existing mutes within each target.

## Approach

1. Add two hold shortcuts through Workspace’s existing keyboard handling. Choose unused bindings that leave selection gestures and text entry available.
2. Share one target update path. Use SceneSelector’s depth-resolved hover for Peek and the committed hierarchy selection for Solo. Refresh on press and relevant hover, selection, depth or membership changes. Publish only when the effective targets or mode change.
3. Follow AudioHost’s existing snapshot pattern to apply the latest targets at the next audio block. Use a temporary playback filter with the existing gain smoothing. Keep loops advancing in sync and leave recording, saved mutes and mute groups untouched.

## Verification

Cover both modes at all three depths, including rapid pointer movement, live multi-selection, empty targets and depth changes mid-hold. Check that release and focus loss restore the mix without clicks, stuck MIDI notes or playback jumps, including when mutes change during the hold.
