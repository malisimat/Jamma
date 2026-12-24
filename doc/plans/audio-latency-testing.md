# Audio latency testing handoff

Branch: `codex/audio-latency` in `Jamma.worktrees/Jamma-audio-latency`.
Implementation base: `fa5cccd7453525b5ca744e54f296db65154ba2c5` from the cleanup branch.
The source plan is [audio-latency-plan.md](audio-latency-plan.md).

## Test build

Release executable: `Jamma/bin/x64/Release/Jamma.exe`.
Portable testing folder: `publish/Jamma-5.0.10-windows-x64`.
The publisher checks PE dependencies and includes the app-local Microsoft runtime.
`release.json` records the final source commit, and `SHA256SUMS.txt` identifies its files.
This is a testing build, not a public release/version bump.

Release binary SHA-256:
`ded134224a94c42284fd1a5b9825b5fe0f0892f01373298afdc58ff2c9040b11`.

For a fresh isolated session, run this PowerShell from the worktree root:

```powershell
$env:JAMMA_DEFAULTS_PATH = Join-Path (Get-Location).Path 'publish/manual-latency-test/defaults.json'
& .\publish\Jamma-5.0.10-windows-x64\Jamma.exe
```

The app keeps that session's generated rig, defaults and `run.log` under
`publish/manual-latency-test`. Use a fresh directory name to start over without
changing a previous test session. Keep the full folder when reporting a failure.

## Automated evidence

- Incremental Debug native test build and Release app build completed.
- Four new cases in the existing ASIO recovery suite cover raw report validity,
  resolution limits/inactive channels, quiescent Manual/Auto edits/rollback and
  unsafe Auto stopping. Existing GUI, rig/import, hardware-merge, recorder and
  resume fixtures were extended; no new test framework was added.
- Full native suite: all 2434 enabled tests passed (254 suites; one pre-existing disabled test).
  The three initially failing recovery tests passed after their shared helper was
  updated to supply the same availability callbacks as production; the full suite
  was rerun after that correction.
- Independent Sol source review and the Jamma static checker found no remaining
  blocking source findings, policy violations or whitespace errors.
- Build and test logs, Google Test XML and static review evidence are under `publish/`.

## Local ASIO startup smoke

The exact worktree Release binary above was launched with fresh disposable
`publish/latency-smoke/defaults.json`; its executable path and hash were verified.
It opened ASIO4ALL v2 at 44100 Hz, 512 frames, two buffers, two inputs/two outputs.
Native query status was 0 (success), with raw input/output 512/512 samples.
`startup-applied` uses the same stream/settings/latency revisions (1/0/1), reports
Auto for both directions and Device sources, and applies 512/512 samples (11.61 ms).
The session stayed in Auto and was closed through its main window. The retained
log is `publish/smoke-logs/run.log`; process/build identities are in
`publish/session.json` and `publish/build-record.json`.
The log also contains an upstream driver-reset notification; this startup check
does not establish hot-plug/recovery behavior or audible continuity.

Visual checks were unavailable because the required `pywin32` preflight failed;
no packages were installed and no alternative screenshot mechanism was used.
The maintained publisher supplied the successful binary build record because
the older self-validation build-record helper only supports shell-form tasks,
whereas this machine uses valid process-form tasks. The remaining identity,
launch and log-collection checks used the worktree's self-validation scripts.

## Hands-on matrix still to run

The startup smoke and injected native tests do not establish physical alignment,
driver accuracy, subjective sound, or the full local hardware matrix.

- Auto: supported rate and buffer changes and back, then device changes/recovery.
  Match fresh successful query values to the accepted/application revision.
- Manual input 321/output 654, Manual zero and mixed modes: change rate/buffer,
  save/reload/restart; samples must stay exact. Milliseconds follow actual rate.
- Return either direction to Auto: current device report, without reopen/plugin reload.
- Edit during capture/pending trigger actions and output recording: a visible wait,
  then acceptance after the operation finishes. Existing material stays unchanged.
- Invalid numeric text/oversized values: visible rejection and accepted state retained.
- Finish in Auto and paste the full `run.log` plus any reproduction steps.

See [diagnostics](../diagnostics.md#audio-latency-selection) for the log fields.
