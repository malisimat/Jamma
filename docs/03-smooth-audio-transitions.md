# 3. Stop and resume cleanly across Save, Load and Pause/Play

**Goal** — One smooth fade to silence, a quiet interval for the operation, then one smooth fade up only when playback is safe and wanted. Prevent clicks, partial restarts and repeated bursts. Keep this work separate from the [prolonged dropout investigation](audio-investigation-learnings.md).

## Reuse the current owners

- [SessionControl](../JammaLib/src/engine/SessionControl.cpp) owns operation admission, the lifecycle writer, MIDI suspension and restoration. Route manual pause/resume and file operations through a common transition policy. Preserve capture restrictions, output recording stop behaviour and existing error reporting.
- [AudioHost](../JammaLib/src/audio/AudioHost.cpp) owns callback admission, drain, device state and final output. Reuse its quiescence state and callback leases. Keep the [ASIO device](../JammaLib/src/audio/AudioDevice.cpp) responsible for hardware start/stop.
- [IoSessionExporter](../JammaLib/src/io/IoSessionExporter.cpp) currently resumes before serialization. [Main.cpp](../Jamma/src/Main.cpp) coordinates replacement on Load. Ensure each operation has a single restoration owner, including early returns and exception cleanup. Keep app wiring thin.

## Sequence

1. **Capture intent.** Record whether playback was running, admission was open, and the requested final state. Associate requests and acknowledgements with an operation and device generation. Reject conflicting operations or coalesce repeated commands. A newer Pause, reset, device loss or shutdown must invalidate pending automatic playback.
2. **Fade out before closing admission.** Publish a bounded request to the audio owner. Apply one sample-continuous envelope to every physical output after the final live monitor mix. Check [InterpolatedValue](../JammaLib/src/audio/InterpolatedValue.h), [Hanning](../JammaLib/src/audio/Hanning.h) and existing monitor fades for reusable code. Keep user mixer levels, loop fades and recorded assets intact. Start with a 5–10 ms rate-scaled ramp, carry it across blocks and reach exact zero. Reverse from the current gain if intent changes.
3. **Acknowledge silence.** Zero the rest of the block and subsequent outputs. Stop musical advancement at the agreed boundary. Let the control owner observe the acknowledgement, close admission, drain readers and safely stop the device. A stopped or offline device requires no fade acknowledgement. Bound waits off the callback and fail closed on missing callbacks or uncertain teardown. Audit RtAudio's blocking drain separately before claiming a timeout guarantee.
4. **Perform the operation quietly.** Retain existing exclusion while capturing mutable data. Keep the output silent through the disruptive work. Separate protection of engine state from time spent waiting for file I/O. Avoid holding the Scene mutex across disk operations. Use [plan 2](audio-investigation-learnings.md) to decide whether keeping the backend running with zero output is safer than restarting it for short pauses. Preserve the user's physical device pause semantics.
5. **Prepare muted.** Validate the active scene, routing, prepared plugin chains, stream parameters and device generation. Clear stale MIDI and monitor state using the existing lifecycle paths. Start the backend only when safe, with silence guaranteed from the first callback. Verify successful start, fresh callbacks, valid buffers and no pending reset. Require a short bounded run of healthy muted blocks before releasing output. Measure the threshold at several buffer sizes. Do not advance transport during silent device priming or wait for unrelated cloud activity.
6. **Release once.** Recheck intent, generation and restoration success. Reopen engine processing at a block boundary and fade from zero to unity. If readiness is uncertain, remain muted, show the reason and provide explicit retry. Avoid automatic stop/start loops. Keep I/O, waits, plugin lifecycle calls and diagnostics formatting off the callback.

## Resume decisions

| Situation | Required outcome |
| --- | --- |
| Save while playing | Default to waiting for local export completion and readiness. Measure the added silence. Shorten only if playback stays clean during the remaining work. |
| Save fails | Report the file failure separately. Resume the original scene only if restoration is positively confirmed and playback is still requested. |
| Load succeeds | Transfer intent to the committed replacement. Prevent startup audio leaking from the candidate or late callbacks reactivating the old scene. |
| Load fails | Keep the original scene. Apply the same readiness checks before restoring it. |
| Already paused or offline | Stay silent across Save and Load. No implicit device start. |
| Explicit Play | Resume only the current prepared scene after the readiness checks. |
| Reset, timeout, ambiguous ownership or failed restoration | Stay silent with actionable status. Ignore stale acknowledgements. |

## Reuse saved assets safely

Each numbered Save currently creates a fresh set of sidecars. Reduce the file burst and time spent muted without compromising older versions.

1. Start with unchanged WAV and MIDI sidecars in the same destination. Reuse only immutable, verified assets. Use reliable material revisions or compare encoded content and format, including sample rate, physical tail and MIDI serialization version. Never infer equality from names, loop length or playback position.
2. Resolve references relative to the new manifest. Save As into another directory must remain portable and self-contained. Missing, altered or uncertain assets require a fresh write. Keep validation, hashing, copying and encoding off the callback.
3. Publish new assets before committing the manifest with existing durability and collision protections. Roll back only files created by this attempt. Never overwrite or delete assets referenced by prior versions. Defer garbage collection until references across all manifests are known.
4. Test unchanged and edited takes, repeated saves, external deletion, failed commits, Save As and reloading old and new versions independently. Measure bytes written, peak memory and silent duration with a large session.

## Verify the transitions

- Use a fake backend and deterministic multichannel signals to test nonzero stop points, blocks shorter and longer than a fade, rapid toggles, late acknowledgements, failed starts, absent callbacks, device resets and scene replacement. Assert exact silence throughout the hold, continuous gain, no stale output and one authorized resume.
- Extend exporter and ASIO recovery tests under [JammaLib_Tests](../test/JammaLib_Tests). Check MIDI note release, recorder behaviour, paused state and separate file and audio outcomes. Follow [real-time guidance](../doc/realtime-audio.md) and [build instructions](../doc/build.md).
- On hardware capture the physical output independently, including monitored inputs. Inspect waveforms and listen across repeated Save, Load, failed Load and Pause/Play cycles. Require no audible clicks, unexpected bursts, clipped starts or stutters. Record fade length, total silence and time to stable playback. Repeat the extended post-save control from plan 2.
