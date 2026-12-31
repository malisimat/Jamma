# FX bus and Master rack design history

> [Revised performance knob plan](performance-knob-plan.md) supersedes the knob defaults, wiring, selection reset, setup and FX keyboard UX described below. The original design remains here for context.

See the [MIDI guide](doc/midi-trigger-mapping.md#performance-controls) for
one-step Ctrl+W wiring, Station groups, Ctrl+Alt+W and sparse bindings. See [program timing](doc/loop-alignment-and-ninjam-sync.md#program-output-timing)
for automatic delay changes. The four-control examples and manual rack
commands below are historical.

<details>
<summary>Original proposal</summary>


Proposed implementation plan for Jamma. Ship the shared stereo return and Station throws first. The master rack is a separate output stage. Neither rack belongs to a Station.

[Quick decisions](#decisions-at-a-glance) · [Setup](#1-set-up-once-then-play) · [Knob behaviour](#2-the-four-knob-contract) · [Signal flow](#3-audio-architecture) · [Latency](#4-latency-and-the-master-rack) · [JAM format](#5-save-the-music-separately-from-the-hardware) · [Code map](#6-implementation-map) · [Milestones](#7-delivery-order-and-exit-tests)

## The performance in ten seconds

1. Select **Keys**. Turn K1 up for the last two live notes, then down. The notes repeat while the next phrase stays dry.
2. Select **Drums**. Flick K1 over a recorded snare. Next lap, leave it alone. No throw repeats unless you play it again.
3. Turn K2 to stretch both tails. Sweep K3 to darken the repeats. K4 adds resonance.
4. Touch the synth's attack in its editor. Press **Ctrl+W** once, then move K3. K3 now controls attack. The other three knobs are parked.
5. Hold **Insert** and turn K3 to record attack automation on an eligible MIDI loop. Release Insert. Rewire K3 to another parameter if you like. The recorded attack curve still plays.
6. Click **Drums** again, select **Keys** or click **Back to FX**. K1 controls the selected send again. K2–K4 return to feedback, cutoff and resonance. No parameter jumps.

**Ctrl+W keeps your selection.** The next knob you turn controls the last VST parameter you touched. **Insert records what that knob controls.** Selecting a source returns all four knobs to their JAM defaults. **Esc never changes a binding.**

## Decisions at a glance

| Question | Proposed default | Why |
| --- | --- | --- |
| Which source? | All explicitly selected local Stations. K1 is idle without a selection. | A hover or a recording starting elsewhere cannot steal a throw. |
| What about Take and Loop depth? | Initially resolve selected children to their unique parent Stations and label the result **Whole Station**. Add true child sends as a separate milestone. | Most live instruments and some recorded MIDI share a render path. Selection alone cannot split that audio. |
| What happens when I change selection? | Only the destination of future knob movements changes. Each source keeps its own send level. | Turn K1 down before switching for a short throw. Leave it up for continuous delay. |
| Does Ctrl+W clear selection? | **No.** Keep selection, depth, rack and editor intact. Wait for one knob movement. | The parameter and recording context stay visible. |
| Can I wire more than one? | Yes. Repeat Ctrl+W for each parameter. Turning a previously wired knob replaces only its live assignment. | Unwired knobs do nothing while using these assignments. |
| How do I get the four defaults back? | Click the same source again, select another source or click **Back to FX**. | Esc has no binding function. [Exact gestures](#returning-to-the-four-defaults). |
| Does rewiring edit a recording? | **Never.** Only hold Insert and move a control to record. | Playback follows the recorded target even after the hardware is reassigned. |
| What gets saved? | JAM stores the sound and four default jobs. Rig stores the physical controls. Temporary gestures disappear. | Change controller without editing songs. Change songs without relearning hardware. |
| Where does it play? | One stereo program pair, initially DAC 1/2. The FX return joins it before Master. | Avoid spraying wet audio into headphones, stems or every hardware output. |

## 1. Set up once, then play

### Hardware in Settings → MIDI → Performance knobs

- Enable the controller. Choose **Learn four** and turn K1 through K4 in order. Display device, physical channel, CC number, direction and a live position bar. Accept one distinct CC per slot, ignore further ticks of the same knob, reject duplicates and offer Back, Cancel, Test and Save rig. No dependency on the example channel or CC numbers below.
- Start with absolute 7-bit CC. Since the controller model is unknown, show the raw values during Test. A slow sweep through 0…127 indicates absolute mode. Repeating small deltas in either direction suggests a relative encoder. Allow per-knob absolute, relative two's complement and relative offset-64 decoding, invert and sensitivity. Ask the player to verify direction in Test. Do not guess from one event. Report unsupported protocols explicitly.
- Bind by configured device registry ID plus original MIDI channel and CC. A keyboard on the same channel stays independent. Match before Station channel override. Work even if the controller feeds no Station or trigger. Warn and resolve conflicting trigger, sustain or channel-mode assignments during setup.
- Save the accepted hardware profile with **Save rig as default**. Start with no reserved CCs for existing rigs. Disconnect parks the affected controls, preserves send levels, cancels pending learn and resets pickup. Reconnect by registry identity, never by port number or nearest name.

### Sound in the session's FX panel

1. Open **FX** beside the output controls. Click **+** on the **FX A** return and load a stereo VST2/VST3 delay. Set the plug-in to **100% wet / dry off**. Start return trim around −12 dB and bring it up by ear. Keep the return muted until the first usable chain is ready and the user confirms the wet setup.
2. In the plug-in, enable its feedback-path filter. For a starting patch try a quarter-note repeat, modest feedback, low-pass around 5 kHz and low resonance. Some delays only filter the output. Verify the plug-in's topology. A filter inserted after the delay colours the summed tail once. It cannot filter each trip around the internal feedback loop.
3. In **Edit defaults**, choose K1 → **Selection send**. For K2–K4 touch the relevant editor control, then click **Use last touch** on the desired row. Show plug-in, parameter name, value, limits and polarity. Audition and save the JAM. Offer **Off** and **Return trim** too. Never infer a parameter from slot order or a fuzzy name.
4. Select a Station, play a note and raise K1. Look for input and return meter activity. Turn K1 back to zero. The dry level must stay constant and the echoes must decay. Repeat on an existing take. With Insert released, no movement should appear in a recorded automation lane.

| Knob | Suggested job | Starting range |
| --- | --- | --- |
| K1 | Selection send | Exact silence at 0, unity at 127. Start with gain = (CC / 127)². |
| K2 | FX A delay feedback | Set a verified musical ceiling below self-oscillation. Start around 60–70% feedback if the plug-in displays it. |
| K3 | FX A feedback filter cutoff | Start around 300 Hz–12 kHz if supported. Use the plug-in's frequency mapping. |
| K4 | FX A resonance | Start conservative. Substitute damping, time or return trim if resonance is absent. |

Percentages and Hz above are patch suggestions. VST normalized units do not imply those physical values. Let users capture both endpoints from the editor, preview formatted values where available and invert a range. Never assume 0.7 normalized means 70% feedback. Keep a visible **Kill FX** control that immediately ramps down the return, closes sends, clears the delay safely off the callback and stays muted until explicitly re-enabled. Turning K1 down is the ordinary musical release.

### What the performer sees

```text
[ FX A  •  Stereo 1/2 ]  [ Master  •  Off ]   [ Kill FX ]
[ FX  |  Keys + Drums  |  Whole Stations  |  2 sources ]
 K1 Send       K2 Feedback     K3 Cutoff      K4 Resonance
    0% ↓           34%             5 kHz ↑         12%
    pickup         Delay           Delay           Delay
```

Keep this strip visible when racks collapse. Show live input position versus target, direction to pickup, unavailable controls, active source names/count, return meter and clipping. Provide mouse equivalents for each control. Clicking rack chrome, a knob or the FX panel must not count as reselecting a source. Give the two global racks independent handles, meters, editor and latency readouts. Never steal the current source just to inspect the delay.

## 2. The four-knob contract

### Default knob assignments and selection

- Use committed selection at the active depth. Resolve under the existing Scene lock off audio, publish stable IDs and a selection revision. Cover single clicks, Shift edits, painted selection on commit, select-all, group recall, depth changes, undo, deletion and session replacement. Ignore hover, camera moves, mute previews and stale paths. Exclude remote Stations and deduplicate parents. Display the actual resolved scope before turning K1.
- Each source owns **one send level**, initially zero. K1 edits the selected sources' levels. The audio engine keeps using those values until the player changes them or recorded automation drives them. Switching sources, wiring a knob, restoring defaults and unplugging the controller never write a gain value. Show each nonzero send on its source and provide a mouse fader and **Zero send** action.
- **Example** — Keys is at 40%. Select Drums, whose send is at 0%. Keys keeps sending at 40%. Moving K1 now controls Drums after pickup. To catch only one chord, turn K1 up for the chord and back to zero before switching. Zero stops new input. The existing echo decays naturally.
- For several selected sources, show **Mixed** if values differ. An absolute knob picks up at the most recently selected source's value, then writes the same value to all on deliberate movement. For group recall use the first in stable display order as the reference. A relative encoder applies the same clamped delta to each. Selection alone never equalizes levels. No normalization by group size. Show the return peak.
- Reassign any default knob to Off, selection send, return trim or an explicit parameter on a supported rack, including Master once available. Allow just one selection-send binding. If two knobs would control the same parameter, offer to move the assignment. Empty FX A disables its sends and trim. Independent valid parameter bindings keep working.

### One shortcut to wire a knob

1. Touch a VST editor parameter. Press **Ctrl+W** once. Jamma remembers that exact parameter and shows **Move a knob → Synth / Attack**. Selection does not change. Wait for movement without sending anything to the old targets.
2. Turn any configured knob. That knob now controls Attack. Consume the first movement for wiring, then use pickup. On the first wire, suspend all four FX defaults. The three unwired knobs do nothing.
3. Touch Decay, press Ctrl+W and move K2. K2 controls Decay, the earlier Attack knob still works. Now touch Release, press Ctrl+W and move K2 again. K2 controls Release instead. Decay retains its current value and any recorded Decay automation keeps playing. No rack position or automation lane is selected by this operation.
4. If the same parameter was already assigned to another temporary knob, move the assignment to the new knob and park the previous one. Show the four actual assignments in the strip. Keep the JAM defaults intact unless the player chooses **Save as default** for a particular knob.

Reject Ctrl+W without a valid editor touch and show why. A second Ctrl+W while waiting or a ten-second timeout cancels the pending request without changing any assignments. Closing an editor leaves an existing wire working while its instance is alive. Unloading the instance parks affected knobs and cancels pending wires to it. A new session starts on defaults.

### Returning to the four defaults

**Click a source to go back to FX.** A source is a Station, Take or Loop in the performance view. If Drums is already selected, simply left-click Drums again. Handle the completed selection click even when the selected IDs did not change. No need to click blank space first.

- A new selection, a committed Shift/paint selection edit, selection group recall or deliberate depth change also restores defaults. **Back to FX** does the same without disturbing a multi-selection. Cancel any pending wire and forget the temporary live assignments. Display the JAM's four defaults and reset pickup. Never move an audio control or edit a lane as part of this transition.
- Deliberately clearing selection returns to defaults with K1 idle. Global knobs still work. Hover, camera motion, mute, plugin touches, rack clicks, selection refreshes and programmatic changes such as deletion never count as a selection gesture. Revalidate removed targets independently.
- **Esc keeps its normal UI meaning.** Do not bind it to this feature. In particular, cancelling a selection drag with Esc cannot restore defaults. When already on defaults, clicking the same source has no extra effect.

### Input and pickup rules

- The first eligible CC **after arming** wins. Ignore buffered events, knob jitter, other devices, notes and pedals. Use an ingress sequence fence. For absolute controls compare with the pre-arm position, require a cumulative two-tick movement, or establish a baseline if unknown. A valid relative detent suffices. Consume the winning value without jumping the target. Other knobs stay parked until resolution. Ignore keyboard auto-repeat.
- Absolute pickup engages within one CC step or when crossing the current value in mapped coordinates. At a zero send require the bottom stop. Reset pickup on target, range, assignment, reconnect or external value change, excluding echoes of our own writes. Relative knobs start at the current value and clamp. If the target cannot be read safely, show unavailable. Smooth host gains over about 5 ms across block boundaries. Preserve fast send-up and send-down events even within one block.
- **Retire Ctrl+Shift+L and Ctrl+Shift+W.** Remove the old VST CC learn toggle, learned-CC state, wire command, stale mutual-exclusion checks, help entries and tests for that workflow. Replace them with Ctrl+W and its pending-wire state. Keep trigger learn, Insert, lane navigation and explicit lane clear. Trigger learn, controller setup and pending wiring are mutually exclusive.
- Never hijack text editing, modal dialogs, the loop editor or unrelated applications. Handle Ctrl+W in the performance window and through Jamma-owned VST window message handling where safe. Provide a clickable **Wire last touch** and main-window fallback when a plug-in owns keyboard focus. No system-wide hook.
- Only deliberate editor-originated gestures qualify. Do not learn playback, preset restore, parameter feedback or our own CC writes. Reject stale, ambiguous, read-only or unsupported touches. For a VST2 host that cannot prove gesture origin, constrain capture to a visible active editor and show the name before binding. Prefer refusing ambiguous touches over moving the wrong parameter.
- Reserve the four configured CCs even while parked. Do not duplicate them into triggers, synth MIDI, raw loop capture or the legacy channel/CC automation writer. Unconfigured inputs and existing recordings must still work.

### Insert records the destination, independently of the knob

| Action | Effect on automation |
| --- | --- |
| Touch a parameter with Insert up, wire, rewire, change selection or return to FX | No lane creation, deletion, retargeting or point edits. |
| Turn a knob with Insert up | Live control only. Let the existing automation resume at current phase after the touch cooldown. |
| Hold Insert and turn a knob after pickup | Record the actual mapped values on the destination's timeline. Preserve untouched regions and other lanes. |
| Release Insert | Finish the gesture, publish the edit and continue playback. Keep the knob wired. |

**Example** — record a cutoff sweep with K3, then wire K3 to attack. Cutoff still sweeps on every lap. Hold Insert and turn K3 again to record attack separately. Rewiring itself never moves the cutoff curve to attack.

- Add a bounded, timestamped writer for resolved targets. Reuse lane, phase and anchor primitives from the [editor recording path](JammaLib/src/midi/MidiRouter.cpp#L1113). Its latest-touch slot and cooldown overwrite cannot represent this gesture. For block-rate parameters record the final applied value per target per block, matching [playback dispatch](JammaLib/src/midi/AutomationPlayback.cpp#L106). For sends retain ordered frame offsets through capture and add matching within-block playback before enabling Insert. Compare rapid up/down replay against live output at the same block size. Carry the event timestamp, Insert state at ingress, target identity, resolved value and gesture generation. Do not synthesize an editor touch or rediscover the target from the latest CC. Ignore learn/pickup movements and pending pre-Insert events. Finish an active recording gesture on retarget. If Insert remains held, require release and a fresh press before writing to a different target.
- For local plug-ins use the existing [owner-based recording destination](JammaLib/src/midi/AutomationPlayback.cpp#L174). Show the destination Take and MIDI loop before writing. For global parameters use the uniquely selected MIDI loop, or the existing last-recorded MIDI loop of a single selected Take or Station. Pin that timeline for the gesture. If absent or ambiguous, show **Live only — select a MIDI loop to record**. Live use always works. Do not invent a silent MIDI loop or write into every selected Station.
- Resolve by exact target on that loop, then use a free lane as in [MidiLoop.cpp:2146](JammaLib/src/midi/MidiLoop.cpp#L2146). Preserve existing lane identity and CC metadata when reusing it. Never repurpose an occupied unrelated lane. If full, leave playback and data untouched and report **No free lane**. Write only the performed interval using existing phase, anchor correction, wrap and suppression rules. No new wire or Insert release may clear previously recorded points.
- Keep old JAM CC lanes playing. The [legacy CC writer](JammaLib/src/midi/MidiRouter.cpp#L1382) matches channel and CC across loops. Bypass it for the four controls so a reassigned K3 cannot write to its former targets. Existing unreserved legacy CC input can continue recording into existing mappings. New knob recordings are target-based and remain playable with the controller absent.
- Extend the target resolver for FX A and Master parameters and source sends. A recorded send targets the actual source ID, never “whatever is selected on playback”. For group sends record one lane per source only if all targets share an unambiguous timeline and capacity is available for the whole edit. Otherwise perform live only and explain. Reject conflicting simultaneous automation writers to one shared target. Dispatch shared targets once before processing that rack. Keep sends live-only through slice 2. Enable Station send Insert in slice 3 and child sends in slice 6 only after the matching playback path passes.

## 3. Audio architecture

```text
Loop → Take → Station racks, live VSTi and frozen playback
                       ↓
             Station master + routed bus fades
                       ├── dry program L/R ───────── dry alignment ──┐
                       └── source send gain ─┐                       │
Other eligible sends ────────────────────────┴→ FX A → return trim ─┤
                                                                     ↓
                                                            program sum
                                                                     ↓
                                                       Master rack → DAC 1/2
Other DAC pairs ─────────────────────────── matched delay only → other DACs
```

### Tap and mix once

1. Prepare a stereo send accumulator, wet scratch, dry alignment lines and master scratch for the negotiated maximum block size. AudioHost owns and zeros active spans once per DAC render, before the first Station. End the borrow after the last Station writes and mix the return before downstream program consumers. Pass a borrowed send context through the existing DAC render context. Empty chains and zero sends with no running return must leave today's render path intact.
2. Tap local Station playback **after** Station rack, print substitution, Station master and actual bus fade, **before** different Stations become indistinguishable. Use the same bus samples, gain envelope and accepted playback destinations as the dry write. A tap in `AudioMixer::WriteBlock` can reuse both the steady scalar and already-scaled fade chunks. Each call handles one source channel. Accumulate once per accepted 1/2 destination using the already-applied fade or steady gain exactly once. Verify asymmetric routing and multiple buses alongside mono duplication. A mono source routed to both sides contributes once per side. Ignore copies to other pairs. Show **Not routed to 1/2** for stem-only sources. Do not advance fades, source cursors or plug-ins twice. Apply one common send envelope per frame across all selected channels.
3. Include ordinary Station VSTi, live template groups, recorded audio, rendered MIDI and the audible frozen print. At Station depth tap only the post-substitution result. Disable covered child taps while a parent print is active. Follow the exact dry path's mute/fade semantics, including existing live exceptions. No new wet input from silenced samples. Tails continue. A send change must not wake a Station print. An actual upstream plug-in edit must follow existing freeze invalidation.
4. After all Stations, process FX A **once per block** on the summed signal, even with zero input while enabled. One delay instance means one shared tail. K2–K4 affect every repeat in that instance. No rack output can route back to its own input, a Station, a trigger or the capture buffer.
5. Add wet to aligned dry once, then process the independent Master serially on the complete program pair. Keep interleaving at the DAC boundary. An initial implementation can use the interleaved program pair just after `ChannelMixer::ToDac`, with prepared planar scratch and explicit read/write strides. Leave untouched channels alone except deliberate alignment. If fewer than two DAC channels are available, park both racks visibly and retain settings.
6. **No dry doubling.** Empty, disabled, failed, fully bypassed or audio-disabled FX A must emit silence. A serial effect bypass can pass its input through. Mute the return before bypassing/removing the wet generator, even when a downstream EQ is still active. Designate the first active slot as the wet generator, show it, require reconfirmation after replacing/reordering it, and fail closed on any incomplete render. The host cannot reliably detect a plug-in's internal dry mix or internal bypass. Warn on the rack. Master bypass instead preserves aligned input.

### Protect existing destinations

| Destination | First release policy |
| --- | --- |
| Local playback | Program pair hears dry + wet through Master. Remote playback on that pair goes through Master but does not feed FX A. Other pairs remain separate. |
| Live VSTi | Included in its audible Station mix. No new recording path or per-voice processing. |
| Raw ADC monitor | Preserve the existing low-latency separate monitor added after program processing. Label **Monitor bypasses FX / Master**. This is distinct from live VSTi. |
| ADC capture, bounce, overdub, freeze | Keep original inputs and print boundaries. Do not bake the shared return or mastering into a new loop. Verify timing separately. |
| NINJAM | Preserve the current pre-global-FX DAC export tap, raw ADC lanes and remote timing. Feed the existing export call the original buffer before modifying it. Do not export wet tails, Master, click or local monitor accidentally. |
| Metronome | Keep outside Master and export. Align the click to the processed program using the accepted additional output delay. |
| Output recording | Stereo performance hears processed 1/2 plus the existing click and monitor once. All-device mode retains processed DACs and its existing separately aligned raw ADC policy. No second monitor mix. |

Review actual sequencing at [AudioHost.cpp:1595–1600](JammaLib/src/audio/AudioHost.cpp#L1595) and [1862–1888](JammaLib/src/audio/AudioHost.cpp#L1862). Preserve the export call's timing side effects and existing order relative to metronome generation. Keep monitor bookkeeping even when no return is active. Do not move `LiveInputMonitor::EndBlock` ahead of recording. If adding monitored guitars later, tap their per-Station contribution before monitor summation with explicit opt-in and a dry-monitor policy. Never inject the whole monitor sum into every send.

### True Take and Loop sends, after Station sends

- Add a JAM choice **Follow depth** versus **Whole Station**. Default older sessions to Whole Station. When following depth, tap a Take's final independently rendered output before it joins the Station, or an audio Loop's output before it joins the Take. Apply its own level and effective ancestor mute/routing gains once. Indicate **Before parent FX**. A nonlinear parent effect cannot be separated after mixing.
- Precompute the remaining compensated path to the Station tap for each child. Delay the child send by its missing downstream processing time before summing with Station sends. Verify stereo mapping and intentional parent FX differences with impulse tests. No re-render of instruments or copies of parent effects.
- A MIDI Loop is events, not an isolated audio channel. If its audio exists only inside a shared parent instrument, offer **Use whole Station** explicitly. Same for children hidden by a parent freeze print, ambiguous shared template output or unavailable independent channel routing. Show why. Never silently send siblings. Whole Station always remains available when routed.
- Share the same selection resolver, per-owner gain, pickup, Ctrl+W and Insert logic across all three depths. Only the audio tap, identity and path compensation vary. Reuse the existing Take/Loop render output before adding new buffers. Prototype one stereo Take and one audio Loop first. Measure extra copies and delay memory before generalizing. The control changes should be small. Isolated audio paths can be more work.
- Deduplicate by source ID. Keep existing send levels when changing depth. Reject opening a second overlapping ancestor/child send and identify the other active source. Always allow lowering a send to zero. Reject mixed ineligible groups atomically. A topology change that hides a tap suspends it visibly without rewriting its saved level.

## 4. Latency and the master rack

**Master** is an independent, optional stereo insert for a mastering suite or limiter. It must work with FX A empty, receive the entire dry + wet program, and have its own bypass, editor, saved states and latency display. No feedback path, no send knob required. Master receives audio even when all sends are zero.

Use sample frames at the active device rate. Let `R` be the existing recorded Station alignment reference, `F` the active serial return's reported processing latency and `M` the Master's reported processing latency. Count only plug-in processing delays, never a delay's musical repeat time or decay.

| Path | Additional host delay | Total after Station tap |
| --- | --- | --- |
| Dry program | F before summing | F + M |
| FX A | None beyond the wet rack | F + M, plus intentional echoes |
| Other synchronous DAC stems and click | F + M | F + M |
| Direct ADC monitoring and original network export | None | Intentionally outside this program delay |

Example at 48 kHz with F = 128 and M = 960. Delay the dry branch by 128 frames. The mastering suite adds its own 960 once. An impulse through a unity wet test processor and the dry impulse coincide 1,088 frames later, about 22.7 ms. A 350 ms echo still arrives 16,800 frames after the aligned dry hit.

- Leave the existing recorded audio, MIDI suffix and freeze reference `R` intact. A recorded route already aligned to R now reaches the program output at `R + F + M`. Do not also increase every Station delay by F + M. Keep F active when K1 is closed. Never change latency per gesture.
- Maintain an accepted **program processing delay** separate from physical ASIO input/output values. For capture actions referenced to what the performer hears, account for the extra F + M exactly once in the output-side reference. Trace first capture, overdub, punch, bounce, MIDI timing and playback-rate history individually. Do not change raw ADC age, Timer, local master phase, remote-follow policy or hardware calibration to hide it. OutputRecorder already sees processed samples. Its raw ADC alignment is to the actual DAC buffer, so never blindly add processing delay there again. Require impulse and loopback evidence for each consumer before shipping nonzero latency.
- PDC aligns paths. It cannot make a live note arrive before the player hits it. Show the extra samples/ms and a **Live** option to drain/bypass high-latency processing and reclaim delay at a safe boundary. Ordinary bypass holds the current latency using a matched dry line for Master or silence for FX A. Live mode must also deal with F if nonzero, with clear indication of which racks are suspended.
- Preflight latency sums with checked arithmetic, `PlaybackDelay::MaxDelaySamps`, actual buffer capacities and an aggregate memory budget across DAC channels. Do not allocate per possible Station × maximum delay. Reject unsupported edits before adoption, keep the last coherent graph and explain the limit.
- On load, removal, oversampling, lookahead, format change or reported latency restart, prepare fresh buffers and a compatible alignment revision off audio. Adopt all dependencies together at a block boundary. Prime history and crossfade aligned outputs where possible. For latency changes that cannot be seamless, defer to a safe fade-out/re-prime/fade-in transition outside capture, print and recording. Never run one shared plug-in instance twice during transitions. If a running plug-in spontaneously invalidates its latency, quarantine the affected chain behind its previous matched fallback pending reprepare. Do not keep processing it with stale compensation.
- Stage delivery. Initially admit only verified zero-latency FX A processors while the PDC work is incomplete. Shipping Master or admitting nonzero latency requires the full tests below. No silent uncompensated fallback.

## 5. Save the music separately from the hardware

| Store | Contents |
| --- | --- |
| Rig | Logical K1–K4 → configured input ID, physical channel, CC, encoding, inversion, sensitivity. Program pair hardware assignment, initially 1/2. |
| JAM | FX A and Master slot order, state blobs, IDs, bypass, wet-generator identity, return trim/mute, Master enable, targeting policy, send levels on owners and four default mappings with ranges. |
| Runtime only | Pickup, last touch, pending wire, temporary assignments, pending messages, audio tails, measured latency and meters. Plug-in parameter changes still save as ordinary plug-in state. |

Proposed optional JAM fragment. Example parameter IDs, normalized limits and empty state are illustrative. Real saves use the plug-in's IDs and captured blob.

```json
{
  "performanceFx": {
    "version": 1,
    "targeting": "wholeStation",
    "returnA": {
      "muted": false,
      "trimDb": -12,
      "wetSlotId": "194760cb-49c8-4aa4-8598-4337a6f96c31",
      "slots": [
        {
          "id": "194760cb-49c8-4aa4-8598-4337a6f96c31",
          "path": "ExampleDelay.vst3",
          "state": "",
          "bypass": false,
          "audioEnabled": true,
          "midiEnabled": false
        }
      ]
    },
    "master": { "enabled": false, "slots": [] },
    "knobs": [
      { "kind": "selectionSend", "curve": "square" },
      { "kind": "parameter", "scope": "returnA", "pluginId": "194760cb-49c8-4aa4-8598-4337a6f96c31", "vst3ParamId": 81, "min": 0, "max": 0.62 },
      { "kind": "parameter", "scope": "returnA", "pluginId": "194760cb-49c8-4aa4-8598-4337a6f96c31", "vst3ParamId": 93, "min": 0.12, "max": 0.94 },
      { "kind": "parameter", "scope": "returnA", "pluginId": "194760cb-49c8-4aa4-8598-4337a6f96c31", "vst3ParamId": 94, "min": 0, "max": 0.4 }
    ]
  }
}
```

- Define a tagged union for `off`, `selectionSend`, `returnTrim` and `parameter`. A source-owned fixed target also carries the stable Station/Take/Loop owner path. Save send gain as optional `fxSendA` on that owner. Support an empty return, a different effect, multiple serial effects, all knobs off or Master alone. K1–K4 are array order. A missing block means empty racks, no added latency, K1 ready for selection send and K2–K4 off.
- Reuse `JamFile::VstEntry` and existing state capture/restore. Scope plus stable instance ID survives reordering. Persist VST3 ParamID, translating through the current host-index map. For VST2 use parameter index with plug-in unique ID, parameter count and name guard where available. Check plug-in class identity as well as instance identity on recovery. Never silently rebind by display name or row. Transient template instances can be wired for the current lifetime only unless a durable owner exists.
- Assign new identities on replacement or duplication. Preserve missing plug-in slots, original state and orphaned mappings for recovery. Restore state before resolving parameters. Recheck on asynchronous load, restart and parameter-list changes. A missing FX chain stays silent, a failed Master falls back to aligned dry + wet. Display **Unavailable → Relink**. An unavailable hardware device must not prevent playback or change the JAM.
- Stage a complete candidate before session replacement. Validate fixed knob count, finite limits, legal scopes, IDs, owner relationships, unique writers, chain length, total state bytes and supported layouts. Reject malformed data before allocating processors. Keep unresolved well-formed identities. Prevent save during inconsistent transitions or snapshot the last accepted revision. Capture each plug-in state once under the existing non-audio save discipline.
- Version deliberately. Current output writes `0.3.0` or `1.0.1` for sessions with prints. Reserve a new explicitly supported version such as `1.1.0` for non-default FX data after auditing compatibility. Update reader admission, writer branch and print validation together. Preserve the two old outputs when no new data is needed. Older builds should reject a new mix rather than silently strip it on resave. Live wiring needs no MIDI sidecar data.
- **Recorded targets need a format extension.** [NativeMidiSidecar.cpp:46](JammaLib/src/io/NativeMidiSidecar.cpp#L46) currently encodes Station, Take and Loop plug-in scopes only. Version the sidecar when writing new shared-rack or source-send targets. Add explicit target tags, stable owner/plug-in and parameter IDs as applicable, plus bounded reader validation. Extend loader, exporter and playback together. Never serialize a new scope as a Loop by fallback. Preserve legacy sidecars and test controller-free playback after save/reload.

## 6. Implementation map

Keep all behaviour in JammaLib. Names below for new components are proposals. The links identify existing integration points.

| Owner | Change |
| --- | --- |
| Scene and Workspace | Scene coordinates a session-owned pair of output racks. Workspace presents them and commits selection snapshots, using [Workspace.cpp:1494](JammaLib/src/gui/Workspace.cpp#L1494), [depth changes](JammaLib/src/gui/Workspace.cpp#L1992) and [HierarchySelection.cpp:15](JammaLib/src/engine/HierarchySelection.cpp#L15). Parent selection currently fans out. Resolve by depth, never a union of every selected flag. |
| VST rack state | Compose two serial effects-only owners from the reusable slot, load, editor and staging parts of [RackState.cpp:343](JammaLib/src/vst/RackState.cpp#L343) and [VstRackControls.cpp:782](JammaLib/src/gui/VstRackControls.cpp#L782). Use `GuiVstRack` and `VstChain`. No dummy Station, instruments, generators, child captures, freeze, sidechains or arbitrary feedback graph. Start with a bounded eight slots per rack and supported stereo layouts. |
| Performance controls | One non-audio controller owns live assignments, pickup, target validation and rig learning. Route exact Ctrl+W before generic triggers in [Scene.cpp:2430](JammaLib/src/engine/Scene.cpp#L2430). Coordinate with [VST window focus](JammaLib/src/graphics/VstEditorWindow.cpp#L372) and replace [existing lane learn](JammaLib/src/midi/MidiRouter.cpp#L165). |
| MIDI ingress | [MidiRouter.cpp:645–665](JammaLib/src/midi/MidiRouter.cpp#L645) forks physical and live queues. Classify reserved controls **once before the fork** using a prepared per-endpoint lookup. Emit bounded timestamped knob events, never call a VST there. Preserve all unrelated events, release ownership and current channel override. Prevent learning setup from swallowing arbitrary notes. |
| Touch and parameter delivery | [IVstPlugin.h:419](JammaLib/src/vst/IVstPlugin.h#L419) exposes a raw pointer and separate atomics. Introduce a coherent gesture record with registered instance token, lifetime generation, parameter identity, origin and sequence. Never dereference a stale pointer. Resolve off audio. Apply bounded live values before the owning chain processes, through existing [VST2](JammaLib/src/vst/Vst2Plugin.cpp#L480) and [VST3](JammaLib/src/vst/Vst3Plugin.cpp#L1310) parameter paths. Respect [automation suppression](JammaLib/src/midi/AutomationPlayback.cpp#L119) and deliberate edit invalidation. |
| AudioHost and Station | AudioHost advances the global output stage. Station contributes once through [Station.cpp:440–475](JammaLib/src/engine/Station.cpp#L440) and [AudioMixer.cpp:142–189](JammaLib/src/audio/AudioMixer.cpp#L142). Preserve [recorded path compensation](JammaLib/src/engine/Scene.cpp#L881), [bounce](JammaLib/src/engine/Station.cpp#L1676), [overdub](JammaLib/src/engine/StationTriggerActions.cpp#L407) and [output recording](JammaLib/src/engine/SessionControl.cpp#L453). |
| Session IO | Extend [JamFile.h:98](JammaLib/src/io/JamFile.h#L98), [version checks](JammaLib/src/io/JamFile.cpp#L405), [writer](JammaLib/src/io/JamFile.cpp#L1024), [identity reservation](JammaLib/src/io/IoSessionLoader.cpp#L131) and [export](JammaLib/src/io/IoSessionExporter.cpp#L758). Keep hardware profile in Rig IO. |

**Real-time invariants**

- Prepare routing, rack chains, target dispatch, latency buffers and pinned lifetimes off callback. Publish immutable, revision-matched views using the existing snapshot pattern. Adopt at an audio boundary only with compatible session, Station inventory, rig, stream and plug-in revisions. Keep the last valid view on failed read. Precompute per-source membership, no hierarchy scans per CC. Retire old chains outside audio and destroy plug-ins on the proper UI thread.
- Separate structural publications from movement. Use bounded event storage per producer with source timestamps and generations. Consume ordered send edges with frame offsets. For parameters, start with one latest value per target per block where the wrapper only supports offset zero. Give fast gestures a dispatch route independent of GUI frame rate. Drop stale events on assignment or target change. On overflow retain the latest validated value per target, including an explicit zero, count drops and report off audio. Never generate a zero merely because selection changed.
- No callback allocations, locks, exceptions, logging, file access, editor calls or unbounded retry. Prepare on stream changes. Guard against invalid output values and failed processors. Keep master fallback audio available before destructive in-place processing. No extra project-wide synchronization mechanism. See [real-time rules](doc/realtime-audio.md), [freeze](doc/vst-freeze.md), [timing](doc/loop-alignment-and-ninjam-sync.md) and [NINJAM export](doc/ninjam.md#export-lane-latency-compensation).

## How to land each stage

1. Work in this checkout on `feature/fx-bus`. Before each stage, record HEAD and the intended observable change. Send a small Luna subagent to trace the affected callers and existing tests with file and line references. Give one implementer ownership of the stage. Read [ownership](doc/glossary.md), [real-time rules](doc/realtime-audio.md) and relevant subsystem docs first, including [sync](doc/loop-alignment-and-ninjam-sync.md) for timing changes.
2. Use the checks below as a risk list. Run existing coverage first. Add only the absolute minimum of high-quality hermetic unit tests needed for uncovered behavior and likely edge cases. Extend a fixture when possible. Check observable results, combine related cases and skip redundant tests, UI snapshots and assertions about private wiring. Keep listening, hardware and load checks separate.
3. Read local `.vscode/tasks.json` before every build or native run. If the file or applicable command is missing, report the limitation and pause build/test work until the local command is available. Never guess tool paths. Follow [build.md](doc/build.md), use incremental affected-project MSBuild outside the sandbox with normal symbols and run the relevant native suites. Record commands, outcomes and outstanding live checks.
4. After **every** stage spawn a fresh read-only adversarial reviewer. Give them the checkout, starting SHA, acceptance criteria and test evidence. Require [jamma-review](.agents/skills/jamma-review/SKILL.md), including `python .agents/skills/jamma-review/scripts/review_changes.py --base HEAD --working-tree` while HEAD still matches the stage start. Trace changed callees from callback roots. Check writer serialization, immutable snapshot publication, bounded borrow failure, stale readers and off-thread reclamation. No locks, waits, allocations, destruction of owned resources, I/O, exceptions or unbounded work on audio hot paths. Challenge double mixing, tail loss, MIDI leakage and latency counted twice.
5. Fix findings, rerun affected checks and have the reviewer inspect the revised diff until no actions remain. Only then commit that verified stage alone to `feature/fx-bus` before starting the next one. Finish with a cumulative jamma-review from the verified merge base and use [jamma-self-validation](.agents/skills/jamma-self-validation/SKILL.md) for applicable app checks. Report any unverified release checks explicitly.

## 7. Delivery order and exit tests

Each slice should leave an independently testable build. Test with deterministic fake processors and simulated MIDI first. No paid plug-in, real sound card or controller required for native tests.

| Slice | Deliverable | Exit test |
| --- | --- | --- |
| 1. Program routing | Preallocated stereo FX A, one tap per participating Station, mouse send and return trim. Zero-latency processors only. | Empty chain is sample-identical. Two Stations feed one processing call per block. Close the send mid-block and hear a tail. No dry doubling on missing slots or bypass. |
| 2. Playable rig | FX panel, four hardware inputs, default assignments, group selection, pickup and panic. | Select Keys, throw a live note, switch to Drums and throw a recorded hit. Switch at 40% and verify Keys stays at 40%. Return it to zero for a one-off throw. No CC leakage or jump on Drums. |
| 3. Wiring and recording | Ctrl+W replaces both old learn shortcuts. Rig/JAM persistence, default editing, Insert by target, global FX and Station send automation. | Record cutoff, rewire to attack, record attack, reselect and reload without hardware. Both curves play independently. Replay a short Station send pulse within one block on its original source after reselection. Switching songs restores their own defaults. |
| 4. Compensated return | Nonzero F, timing ledger, matched bypass and device rebuilds. | Sweep reported latency around block boundaries. Impulses align, deliberate echoes retain time, and capture remains aligned. |
| 5. Master | Separate serial mastering rack with real PDC, latency readout, Live option and failure recovery. | Test Master parameter recording, Master alone and with return, including live lookahead change, wet tails, other DACs, recorder, click and monitor. |
| 6. Depth extension | True Take/audio Loop sends, depth-aware K1, Insert targets and eligibility cues. | Isolate one guitar layer, prove no sibling leakage, reject ambiguous shared MIDI and parent prints, verify one send per source. |

### Regression matrix

- **Audio** — 44.1/48/96 kHz, odd and variable block lengths, fades crossing blocks, mono duplication, asymmetric routes, no input/output, muted and frozen sources, live templates, all sends zero, impulse tails, bypassed wet generator followed by EQ, plug-in failure, panic and rate changes. Compare against an unmodified dry reference with a null test.
- **Control** — same CC on two devices, absolute jitter and relative detents, forced Station channel, no trigger wiring, rapid up/down across one block, simultaneous knobs, conflicting learns, hover versus commit, Shift selection, group recall, same-source click, Esc preserving assignments, timeout, focus loss, reconnect, undo, arm during plug-in unload, lane suppression and release. Stress overflow and session replacement while twisting.
- **Automation** — compare lane IDs, target metadata and point sets before and after rewiring with Insert up, during learn with Insert held, after returning to defaults and after Esc. Test pickup, missing/full timelines, legacy CC collisions, group capacity failure, changing targets mid-record, replay through wrap and new scoped target round-trips.
- **Persistence** — legacy, print-bearing, empty, Master-only and full JAMs. Round-trip ranges, stable IDs, changed VST3 indices, missing VST2, malformed blobs, duplicate identities, absent devices, repaired slots and failed load rollback. Verify older supported formats still open.
- **Timing** — impulse at F/M = 0, 1, block−1, block, block+1, maximum and over-budget. Verify no second R adjustment. Check record, overdub, punch, bounce, freeze, remote follow, click and both recorder modes against known sample positions. Measure physical loopback before declaring live accuracy. Keep NINJAM export compensation policy unchanged.
- **Performance** — compare callback headroom and dropouts at the smallest supported ASIO block with FX off, one return, then Master. Confirm constant plug-in invocation count as senders increase, bounded scratch, no audio-thread destruction and no allocations during CC storms. Record measured extra latency and controller-to-audio response.
- **Repo checks** — reuse focused coverage in `test/JammaLib_Tests`. Read local `.vscode/tasks.json` before each build or native test run. Use incremental affected-project MSBuild outside the sandbox with normal debug symbols. Update in-app help, glossary, routing, freeze and save-format docs as the features land.

**First demo worth playing** — one delay, a live synth, a drum loop and four knobs. Throw the final chord, turn K1 down, switch to the snare without cutting the chord's repeats, darken both tails, borrow a knob for synth attack, then click back to Keys. Save, reopen and do it differently on the next lap.

</details>
