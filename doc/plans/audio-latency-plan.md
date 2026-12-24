# Audio latency: keep it simple

Status: implemented on `codex/audio-latency`, based on cleanup commit `fa5cccd7453525b5ca744e54f296db65154ba2c5`. See the [testing handoff](audio-latency-testing.md) for build/test evidence and the remaining hands-on hardware matrix.

## Behaviour

- Add input and output latency rows to Audio settings, each with **Auto / Manual**, samples, and read-only milliseconds. Show active values/source separately from pending edits or errors; use the existing committed-edit/debounce flow, not intermediate numeric text.
- **Auto is the default.** Use a fresh report from the accepted device stream after rate (`fs`), buffer, or device changes. Never scale an old report or guess from buffer size.
- **Manual uses exactly the entered sample count.** Rate, buffer, device, restart, and driver-report changes leave the number and Manual mode unchanged. Only the user changes it. Milliseconds may change with `fs`; samples do not. Input/output choices are independent; manual zero and successful reported zero are valid.
- On selecting Manual, seed the editor from the current valid report; if unavailable, require an explicit number. Returning to Auto removes the override and uses a current report without reopening hardware just for a mode change.
- Validate nonnegative whole sample counts and the resolved pair against safe history/mixer/round-trip limits **before allocation or state mutation**. Reject invalid edits visibly, preserving accepted state. Never admit an active Auto direction with an unavailable report: restore a freshly verified previous setup if possible, otherwise stop safely with a clear error and settings editable for Manual recovery. A direction with no channels contributes zero without erasing saved intent.
- Persist explicit intent, not device observations. An optional integer per direction suffices: absent = Auto, present = Manual, including zero. Read existing rigs without explicit intent as Auto, ignoring legacy numeric latency fields with a brief diagnostic; never infer Manual from them. Loading does not rewrite the file. Read old versions into the current in-memory schema and write the current version on explicit save; malformed explicit overrides are errors, not Auto. Cover the older UserConfig/import reader too.

No device bindings, calibration records, context matching, reuse prompts, or migration wizard.

## Implementation workflow

Start from the current cleanup branch in a separate `codex/audio-latency` branch/worktree; record the base SHA and leave unrelated work alone. If cleanup has merged, use its resulting mainline.

Use **small Luna subagents for focused research**, citing source files/lines. Use **Sol subagents for implementation and review**. Make small coherent changes; run relevant checks, review, and **commit each change once confident it is passing**.

1. **Settings/persistence:** add the model and Audio-page controls through existing draft/accepted settings. Update strict rig parsing, generated rigs, config equality, hardware merges, and ordinary/default-rig saving so observations cannot overwrite intent or revive numeric defaults.
2. **One effective pair:** keep raw reports separate and publish resolved input/output values/source coherently with accepted stream state. Replace independent fallback rules in AudioHost, Station, StationTriggerActions, Trigger, output recording, and NINJAM handoff. Preserve VST delay semantics and recorded material.
3. **Reliable observation:** **no RtAudio/upstream edits and no new thread**. Add a small owner-side `ASIOGetLatencies` method in Jamma's existing `AsioStream` wrapper, which already calls the ASIO SDK. Retain native success/failure and validate signed values before conversion. Query the opened stream before compensation preparation/first admitted block, and refresh through existing safe resume/recovery/configuration paths. Do not let Start overwrite verified observations with cached getters. RtAudio already queries during open, but its getters expose no success status: valid zero and query failure cannot be distinguished from that cache alone. No warning-text scraping, polling, or new live-notification machinery.
4. **Safe application:** distinguish physical changes from latency-only edits and true no-ops. Existing full reconfiguration closes the device; latency-only edits must instead use the existing quiescent admission pattern, prepare affected mixer/history state and NINJAM values, and accept intent/effective state together without reopening hardware or reloading plugins. Defer while capture/pending actions or output recording are active, showing why. Preserve sample-rate-with-takes restrictions. Failed application restores a verified setup or stops safely; reopened rollback streams get a new query. Keep driver queries, allocation, and logging out of callbacks.
5. **Verification/review:** add the diagnostics and checks below; have Sol review consumer consistency and real-time safety before handoff. Read the glossary and relevant real-time/timing docs before engine changes.

Source anchors to recheck: [AsioStream.cpp](../../JammaLib/src/audio/AsioStream.cpp) (existing owner/SDK boundary); [AudioDevice.cpp](../../JammaLib/src/audio/AudioDevice.cpp) lines 52-62 and 357-375 (cached reads/start/preparation); [AudioHost.cpp](../../JammaLib/src/audio/AudioHost.cpp) lines 449-505 and 655-722 (compensation and reconfiguration); [SessionControl.cpp](../../JammaLib/src/engine/SessionControl.cpp) lines 291-292, 380-386 and 624-631 (intent copying, recording, scheduling). RigFile has strict keys/version and generated latency constants; UserConfig supplies legacy defaults. Upstream RtAudio.cpp lines 3283-3293 confirm query failure only warns; inspect it read-only.

## Verification

Log off the callback for each accepted change or failed attempt: reason, stream/settings revision, actual device/rate/buffers, query result and raw input/output samples, mode, effective samples/source, and milliseconds. Correlate observation and engine application by revision; a driver-report line alone does not prove use.

Use existing [run.log diagnostics](../diagnostics.md). Test the exact new worktree binary on **this machine's real ASIO device**, with disposable defaults/rig via `JAMMA_DEFAULTS_PATH`; leave existing sessions alone. Record binary/base identity, device, log path and pass/fail evidence. Logs suffice to verify selection/application; they do not measure driver accuracy or physical alignment. Screenshots and loopback measurement are not required.

| Test | Expected result / log evidence |
| --- | --- |
| Local Auto startup | Successful wrapper query; effective input/output equal reports, source = Device; no manual/default constants. |
| Auto: 44.1 -> 48 -> 44.1 kHz (or supported rates), buffer change and back | Fresh queries at each accepted configuration; effective values match reports and ms uses actual rate. Reports need not differ; injected tests use non-proportional values to catch scaling. |
| Device change, resume/recovery, failed change/rollback | Fresh observations from the accepted stream, no stale previous-device values; inject two devices and failures where hardware cannot reproduce them. |
| Manual input 321/output 654; zero; mixed modes | Exact Manual samples/mode survive rate/buffer/device changes and save/reload/restart; Auto alone follows reports. Returning to Auto obtains a current report without a hardware reopen. |
| Failed/invalid reports and invalid overrides (injected) | Successful zero stays zero; unavailable Auto restores a verified setup or stops safely with Manual editable; Manual wins over a conflicting/failed report. Reject negative/fractional/overflow/excessive values before allocations. No-channel directions contribute zero. |
| Persistence, UI and safe edits (native) | New/legacy rigs start Auto; explicit intent round-trips. Invalid edits preserve accepted state; pending edits survive until capture/output recording finishes. Latency-only edits update all consumers without device/plugin restart; existing material is unchanged. |

Extend existing device negotiation/recovery, rig/config, GUI, timing and output-recorder fixtures with injected reports; no new test framework. Before every build/native-test run, read the worktree's local `.vscode/tasks.json` and follow [build.md](../build.md); report missing commands instead of guessing. Incrementally build affected projects and run relevant suites per change; run the full native test target and build the app before final local verification.

Finish the disposable local session in **Auto**, retaining logs proving final effective values equal successful reports. If hardware checks cannot run, mark them unperformed and local verification incomplete; fake reports do not establish this machine's behaviour.
