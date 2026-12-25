# Stereo channel linking

Implementation handoff for `codex/stereo-channel-linking`, based on local
`codex/reaper-export-plan` at `c0a1c541`. Planning only. Leave REAPER export,
including its project capture and WAV rendering, for the return trip.

## What links mean

Keep two mono signal paths, two recorded Loops, two meters and two physical
sockets. Linking changes the controls and the legal outgoing routes. The lower
index is L. Any neighbours can pair, including channels 2 and 3. No overlap,
chains, wrapping, implicit odd/even pairing or automatic links inferred from
equal levels, adjacent cables, channel counts, file versions or plug-in layouts.
The toggle in each gap starts split. Disable both adjoining gaps while linked.

| Where | Pair identity | Effect | Saved by |
| --- | --- | --- | --- |
| HUD audio inputs | Physical ADC indices across all Triggers | Both inputs to the same Trigger in L/R order, inherited by new recordings | Rig |
| LoopTake channel panel | Adjacent audio Loop slots within that take | One fader and pan, paired routes to Station buses | JAM take |
| Station channel panel | Adjacent Station bus indices | One fader and pan, paired routes to DAC | JAM Station |
| DAC | None | Accept consecutive destinations, no link switch or fader | Existing Station routes |

The take's channel panel **is** the child Loop gain control. There is no extra
Loop rack to build. Keep masters, individual Loops' audio data, timing, mute,
selection, FX, MIDI, spectral editing and plug-in pin layouts independent.
No stereo conversion of the ADC stream or media files. Do not infer stereo
from two-channel NINJAM or instrument output. Apply the shared rack controls
where actual editable audio strips exist.

## Source map at the branch point

Paths below are relative to `JammaLib/src`. Read `doc/glossary.md` and
`doc/realtime-audio.md` first. Use the named methods if line numbers drift.

* `gui/GuiRack.cpp:239-245,532-568,657-669,787` lays out one slider per input
  and decodes control actions. `gui/GuiRouter.cpp:224-266,300-437,585-673`
  owns socket resizing, bidirectional toggles, same-socket clears and drawing.
  ADC cables instead go through `gui/GuiHud.cpp:528-594,850-865,958` and
  `gui/CableInteraction.cpp:240-268,341-382`.
* `engine/LoopTake.cpp:1768-1791,4424-4441` routes take rows through output
  mixers but binds channel faders and VUs to child Loops. Index zero is the
  master. `SetMixerLevel` on the **take** at 2285 and restored `BusLevels`
  at 3717 affect another gain stage. `engine/Loop.cpp:348-375,1141-1177`
  preserves each Loop's level and wire or pan behaviour. Existing
  `audio/AudioMixer.cpp:345-370` pan distributes one source across destinations.
* `engine/Station.cpp:385-405,966-1010,1465-1530` handles playback, monitor,
  rack actions and bus/DAC changes. Bus resize currently rebuilds mixers with
  unity and identity routes. `engine/RackAudioRoutes.h:15-46` restores active
  and staged banks. `audio/StationOutputRoutes.cpp:10-55` publishes playback
  and monitor views. `audio/AudioMixer.cpp:107-151` separates unmuted target,
  audible fade and meter.
* `io/RigFile.cpp:177-199,226-235,441-451,507-541,687-755` handles strict
  keys, ordered capture, monitoring and route edits. `engine/RigCoordinator.cpp:22-24,80-99,119-135,152-157`
  reuses Triggers and maps live monitor buses by capture ordinal.
  `audio/AudioHost.cpp:1016,1054` gates and applies prepared changes.
* `engine/Trigger.cpp:159,1048-1061,1606,1686-1695` carries capture routing
  into a session and action. `engine/StationTriggerActions.cpp:230-248`
  chooses Record or Overdub. `engine/LoopTake.cpp:2219-2236,2265-2282,2311-2329,2408-2439,3274-3292`
  assigns local slots, stages default routes, resizes outputs and preserves
  source slots for overdub. Physical ADC numbers are never Loop ordinals.
* `io/JamFile.cpp:68-91,900-935,977-992,1231-1232,1306-1307` reads and
  writes levels and route rows. `io/IoSessionExporter.cpp:508-530,548-595,643`
  filters media and destinations. `io/IoSessionLoader.cpp:81-95,172-186,258-316`
  restores JAM entities alongside the current rig.

## Agreed behaviour

Channel examples here use one-based labels. Pin these cases in tests before
wiring the UI.

* **Balance.** Centre passes both sides at unity relative to the fader. Hard
  left silences R and keeps L. No crossfeed. In linear gain, for fader
  `g` and balance `p` in [-1,1], use `L = g * (1 - max(0,p))` and
  `R = g * (1 + min(0,p))`. On link take the unmuted targets, set
  `g = max(L,R)` and `p = (R-L)/g` or centre at zero. Thus 0.75/0.375
  gives 0.75 at half left with no jump. Keep pan when fading to zero.
  Unlink leaves current individual gains, routes and monitor flags intact.
  Never clamp or rewrite an unsupported legacy gain just to enable linking.
* **Existing wiring.** Accept two empty rows or complete corresponding sends
  only. For every L destination d there must be an R destination d+1 and
  vice versa, regardless of row order. Preserve fan-out. Disable the link
  toggle wherever wiring is incompatible, including any Trigger with just
  one ADC member or reversed or separated capture slots. Recompute on every
  accepted edit. Recheck on commit in case the view is stale. Never disable
  unlink on an existing pair because of its wiring. No confirmation or
  automatic rewiring. Unlink before changing partners.
* **Drop.** Match the grabbed side to the pointed socket. R on 4 wires 3/4,
  L on 4 wires 4/5. Keep L below R even on reverse drags. Reject an
  out-of-bounds pair and preview both sockets before commit. Destination
  links govern their own outgoing strips only. A mono source can still
  target one linked bus. A stereo source can use any two adjacent buses.
* **New recording.** Default each linked Loop pair to the same two bus
  ordinals. If they do not fit, use buses 1/2 when available, otherwise
  leave both unwired and warn. Do not resize a Station.
  Apply defaults once, never on general refresh or explicit empty restore.
  Manually linking two intentionally unwired strips leaves them unwired.
* **Station default.** On successful new stereo recording, try to link the
  actual destination buses, including a fallback to 1/2. Use the same
  compatibility check and gain-preserving conversion as a manual link.
  Leave an existing matching pair alone. Skip conflicts, unsupported gains,
  incompatible DAC wiring or a remembered manual unlink. Keep the stereo
  take and its adjacent sends either way. Never steal a neighbour or change
  DAC cables. No cascade on manual take edits, load, punch or playback.
* **Manual unlink wins.** Remember the exact Station gap across recordings
  and JAM reloads until the user explicitly links that same gap. This
  suppresses automatic linking only. It never disables the manual toggle
  or prohibits pairing a channel with its other neighbour. No opt-out is
  created by an incompatible default, device change or missing file field.
* **Capture first.** Keep monitoring independent using today's per-input
  flags and signal path. Different flags are compatible. For overdub retain
  source links on existing slots and inherit input links on wholly new
  slots. Punch uses the target layout. A mismatch falls through to today's
  slot mapping without rejecting the recording, extra mixing or channel
  conversion. A matching stereo punch writes L to L and R to R. Never
  re-pair existing recordings when a rig changes.

## Implementation sequence

### 1. Make pair edits testable without graphics

Add small value types and pure operations in JammaLib. Use sorted zero-based
left indices and implicit right = left + 1. Check bounds before incrementing,
reject duplicates and overlaps. Keep the layout with its owning rig, take or
Station. Keep balance with each mix pair. Derive membership and side for
drawing, capture and routing from that same layout. Use existing channel
limits. A mixed layout can contain several disjoint pairs and mono gaps.

Build a complete candidate for link, unlink, route toggle, unplug, replacement
and resize. Validate before touching the rack, mixer banks or rig. Toggle an
existing pair off as a unit. Clearing a source removes all its sends. Clearing
a destination removes every touching send including its mate, preserving
unrelated fan-out. Shrinking a destination bank drops whole invalid sends.
Shrinking a source bank dissolves a cut pair and keeps the surviving mono
gain and valid routes. Growth never infers a link or restores a removed cable.
Cover edge indices, overlapping candidates, order-independent fan-out,
reverse drag, conflict rollback and master versus channel indexing first.

### 2. Carry ADC links through the whole rig transaction

* Add optional `devices.audio.stereoLinks` to the rig JSON, e.g. `[1,4]`
  means ADCs 2/3 and 5/6. Own this once on the rig, including unwired pairs.
  Extend the strict key list, reader, normalization, equality, writer and
  candidate copies. Validate against configured channel capacity separately
  from temporary hardware availability. Check Trigger rows after existing
  normalization. A pair appears zero times or once as consecutive L,R entries.
  Preserve unrelated cable order and existing monitor defaults.
* Extend `RigFileRouting` and `CableInteraction` together. Add, move, replace
  or detach both entries in one candidate. A Trigger has one receiving
  socket for both wires. Preserve each side's monitor flag and the pair's
  place on replacement. Reject cable edit width mismatches,
  duplicates or insufficient room before mutation. Keep MIDI and
  Trigger-to-Station cables unchanged. Use existing rig edit admission,
  feedback and accepted HUD snapshot. Cancel stale drags on revision change.
* Resolve physical links to capture slot pairs when preparing each Trigger.
  Include these in `RigCoordinator` capture equivalence even if channel IDs
  are unchanged. Carry through new and reused Triggers, `RigSnapshot`,
  `AudioHost`, `ApplyCaptureRouting`, prepared capture session,
  `TriggerAction` and `StationTriggerActions`. Freeze the layout with
  `InputChannels`. Keep busy-edit gating, revision checks and the existing
  swap at the audio boundary. Audit direct/manual activation too.
* Preserve unavailable bindings and current device admission checks.
  Never silently prune one member from the Trigger. Keep existing monitor
  controls, capture-slot bus mapping, capacity and diagnostics unchanged.
  No new monitor DSP or pair lookup in the audio path.

### 3. Install Loop pairs and mix controls coherently

* Stage links alongside the back Loops before publishing the new take.
  Example capture order [ADC 8, ADC 2, ADC 3] with 2/3 linked creates
  mono Loop 1 and linked Loops 2/3 feeding buses 2/3. Keep independent
  buffers and source reads. Respect Overdub's missing-input sentinel,
  source slot count and bounce path. Clear staged links on reset, cancel,
  Ditch and reuse. Verify after flip and after bus count becomes known.
* Use the successful `Station::TriggerOperation::FinishCapture` path
  (`engine/StationTriggerActions.cpp:407-427`, after length admission)
  to identify a newly recorded pair. Have Station attempt the default link
  once with the committed take and routes, off the callback. Do not mutate the
  Station for a cancelled capture. Track manual opt-outs as a Station-owned
  set of gap indices. Distinguish explicit unlink, explicit link and
  automatic application at the edit boundary. Revalidate live routes and
  opt-outs before applying. Never run this from generic take attachment
  because reconstruction uses that path too.
* Route typed pair edits from `GuiRack` to both owners. Apply gain once at
  the existing channel fader stage, before take FX for child Loops and at
  the Station bus mixer for DAC/monitor. Keep Loop wire/pan coefficients,
  take output gains, master fades and per-side mute intact. Read meters
  separately. Reject linking non-corresponding legacy Loop wire/pan maps
  if they cannot provide two distinct ordered lanes. Never rewrite them.
* Prepare both target gains and route rows together off the callback.
  Reuse published immutable snapshots and borrow once per render boundary.
  Two unrelated atomic gain stores can tear across a block. Feed both
  resolved targets to the existing per-mixer fade logic from one revision.
  Keep UI/export unmuted targets consistent with the accepted edit.
  For take output, `LoopTake.cpp:1155` currently calls each mixer separately.
  Supply a coherent bank of output spans as Station does, avoiding changes
  to in-flight vectors in `AudioMixer::SetChannels`. Update active/staged
  banks and the rack from the same candidate. Preserve Station monitor
  revisions and destination limits. No callback allocations, locks,
  logging, destruction of retired state or UI traversal.
* Reconcile bus/DAC count changes before publication. Preserve surviving
  linked controls and custom sends across Station mixer reconstruction.
  Avoid the current zero-output initialization heuristic reconnecting a
  deliberately empty pair. Keep mono-only behaviour covered by regressions.

### 4. Round-trip JAM state without migrating old files

Use an optional `stereoLinks` array on each JAM take and Station. For example,
`"stereoLinks":[{"left":1,"balance":-0.5}]` links local slots 2/3.
Store effective individual unmuted levels in the existing Loop `Level` or
Station `BusLevels` fields. The larger target is the fader. Persist balance
even at zero gain. Leave take `BusLevels` alone. Keep ordinary `audioRoutes`
rows for both sides. No new WAV layout, duplicate routing table or rig data
in JAM.

Add a Station-only optional `"disabledAutoLinks":[0,1]` for remembered
manual unlinks at gaps 1/2 and 2/3. Missing means no exclusions. These
are gap preferences, so neighbouring exclusions are valid. Reject duplicate
or out-of-capacity gaps and a simultaneous active link at the same gap.
Keep dormant preferences on bus shrink within the supported capacity.
Write them even when there are zero active links. An explicit successful
relink clears only its own exclusion. No tri-state fields on ADCs or takes.

1. Add optional fields to `JamFile.h/.cpp`. Omit empty link lists in both
   formats. Missing or empty always means mono. Use presence checks,
   independent of version. Respect absent routes (existing defaults) versus
   present empty routes (silence). Old readers with strict key checks may
   reject new linked files. Test old files in the new app and avoid promising
   the reverse. Never rewrite an input file on load.
2. Validate pair indices, shape, count, finite balance, gain agreement within
   serialization precision, and paired route rows after owner dimensions are
   known. Reject malformed explicit state with path/owner diagnostics before
   replacing the working session or rig. Do not reject mono files because
   they contain asymmetric wiring. Validate against saved topology before
   applying current device limits.
3. In `IoSessionExporter`, snapshot links with the same gains and routes.
   Remap via `emittedLoopIndices` after filtering. If only one linked Loop
   survives, retain its existing mono gain and routes, omit the link and warn.
   Never pair it with a new neighbour. Filter out-of-range sends as pairs
   in numbered saves. Validate the manifest before publication.
4. Restore linked Station width from the complete saved Station `busLevels`
   count before attaching takes or restoring racks. Ensure linked saves
   always emit the full bank. Do not size a Station from a take or the
   highest linked index. Preserve the existing mono reconstruction path.
   Restore both owners' layouts, levels and routes before presenting them.
   A narrower device may disable a whole send with feedback. Never silently
   move saved outputs onto other speakers. Loading with another rig must
   leave previously recorded Loop links alone.

### 5. Finish both user interfaces

* In `GuiRack`, reserve the same two columns for a linked strip, with one
  standard dB fader, one rotary balance control, two channel labels and
  two visible VUs. Keep both sockets aligned. Support vertical drag,
  a centre detent and reset to centre. Refresh silently on restore and
  resize. Detach hidden sliders from hit testing, focus and callbacks.
  Keep master index 0 and original channel indices stable.
* Put the same gap toggle between audio cards in `GuiHud`. Keep HUD
  scrolling, clipping, hover, socket dragging and monitor hit areas usable.
  No input gain knob or DAC toggle. Use the repo's `tga-icon-gen` skill at
  implementation time. Make a small rectangular block with complementary
  triangular zig-zag edges, separated by default and touching when linked.
  Match existing hover/down/disabled treatment, register installed textures
  in `Jamma/resources/ResourceList.txt` and inspect alpha at actual size.
* In both cable systems give stereo a distinct shared colour and two
  visible strands during preview, hover, move and committed display.
  Distinguish L/R by position and endpoint highlighting too. Preserve the
  existing mono style, cable reveal and cancellation. A rejected edit must
  roll back both visible wires and both active socket indicators.

## Verification and definition of done

Add hermetic cases alongside these suites in `test/JammaLib_Tests/src`.
Register new files with the affected Visual Studio projects and filters.

| Suites | Evidence |
| --- | --- |
| `io/RigFile_Tests.cpp`, `engine/RigSnapshot_Tests.cpp`, `engine/RigTriggerInputGate_Tests.cpp` | Legacy rig stays mono, unwired links round-trip, pair-only edit reaches reused Trigger, invalid or busy edit changes neither side, multiple Triggers and device loss work. |
| `gui/CableInteraction_Tests.cpp`, `gui/GuiRack_Tests.cpp`, new GuiRouter cases | Both drag directions and sides, odd widths, first/last socket, fan-out, same-socket clear, cancel, conflicting links, hidden controls, resizing and restored indicators. |
| `engine/Trigger_Tests.cpp`, `engine/ManualTriggerRouting_Tests.cpp`, `audio/AudioFlow_Tests.cpp`, `engine/FlipBuffer_Tests.cpp` | Sparse ADC order, mixed mono and multiple pairs, compatible Station auto-link, conflict skip, fallback 1/2, one-bus warning, overdub with fewer inputs, matching and mismatched punch, Ditch, staging and explicit empty routes. |
| `audio/BlockApi_Tests.cpp`, `audio/LiveInputMonitor_Tests.cpp`, `audio/AudioFlow_Tests.cpp` | Distinct L/R impulses at centre, half and extremes after fades settle. No swap, bleed, doubled gain or one-sided block on rapid edits. Check both masters, monitor limits, channel mute and independent VUs. |
| `io/JamFile_Tests.cpp`, `io/IoSessionExporter_Tests.cpp` | Load a pre-feature fixture, compare gains, routes and rendered samples before/after save to a fresh directory. Round-trip silent non-centred pairs, multiple pairs, skipped Loops, custom bus width, narrower DAC, different rig and malformed input rollback. |

Before **each** build or native run read local `.vscode/tasks.json`. Follow
`doc/build.md` for incremental affected targets and native tests. Report a
missing local command instead of guessing. Review callback changes against
`doc/realtime-audio.md`. Run the relevant suites after each slice and the
native regression target after integration.

### Manual smoke test

Use distinguishable input signals, safe monitor levels, eight inputs and
at least four Station buses. Start with compatible bus wiring, for example
four one-to-one DAC sends.

1. Open an old JAM and rig. Check that every gap is split and existing
   custom mono wiring sounds unchanged. Link ADC 2/3, cable from 3 to a
   Trigger after mono ADC 8, and record. Verify three Loops and two strips.
2. Verify compatible buses 2/3 linked automatically. Manually unlink them,
   pan the take strip, check both meters, then drag R to bus 4. Verify
   buses 3/4. Link those buses separately and route to DAC 1/2. Exercise
   both pan controls and check the output with each input soloed at source.
3. Save JAM and rig separately, reopen, then disconnect the stereo send,
   save again and verify silence after reload. Unlink and move just one
   fader. Confirm that earlier recordings and the ADC links are independent.
4. On a fresh Station record a pair to 1/2, unlink the buses and record
   again. Save and reload with no active Station links. Record again and
   verify the buses stay mono both times. Manually relink, save and verify
   the exclusion is gone. Repeat with incompatible DAC routes and confirm
   the disabled toggle becomes usable once the cables are fixed.
5. Check a cramped rack and a scrolled HUD for usable gaps and legible art.
   Confirm no stuck drags, half-cables or clicks. Record any untested
   hardware cases in the handoff. Resume REAPER work separately.
