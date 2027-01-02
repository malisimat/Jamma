# Multi-Device MIDI Trigger Rig Configuration

Rig files support multiple configured MIDI input devices. MIDI activation and ditch bindings select their own devices, while MIDI loop recording can subscribe to one or more devices independently.

## Example Rig JSON

```json
{
  "version": "2.2",
  "name": "rig",
  "devices": {
    "audio": { "name": "HDMI", "samplerate": 44100, "bufsize": 255, "numbuffers": 4, "numchannelsin": 0, "numchannelsout": 10 },
    "midi": [
      { "id": "trigger-pad", "name": "TriggerPad", "enabled": true },
      { "id": "keys-a", "name": "Keys A", "enabled": true },
      { "id": "keys-b", "name": "Keys B", "enabled": true }
    ],
    "serial": []
  },
  "settings": {
    "loop": { "fadeSamps": 800, "midiSeamMergeWindowMs": 200, "seedGrainMinMs": 400, "seedGrainTargetMaxMs": 3000, "seedBpmMin": 80, "seedQuantisation": "power" },
    "trigger": { "debounceMs": 280 },
    "midi": { "channelOverrideTriggers": false, "channelOverrideLive": true }
  },
  "performanceControls": [
    { "id": "desk", "device": "keys-a", "channel": 1, "cc": 22, "mode": 0, "invert": false, "sensitivity": 1 }
  ],
  "triggers": [
    {
      "id": "trigger-1",
      "name": "Trig1",
      "target": "Keys",
      "controls": {
        "activate": [
          { "source": "midi", "device": "trigger-pad", "button": { "kind": "note", "channel": 1, "id": 60 } }
        ],
        "ditch": [
          { "source": "midi", "device": "trigger-pad", "button": { "kind": "cc", "channel": 1, "id": 64 } }
        ]
      },
      "capture": { "audio": [], "midi": ["keys-a", "keys-b"] }
    }
  ]
}
```

## Behavior and Configuration Reference

- **`devices.audio`** holds device settings and optional `inputlatencyoverride` and `outputlatencyoverride` sample counts. Omit a field for Auto. A count of zero selects Manual. Version `2.0` rigs load with Auto latency and save as `2.2` on the next explicit save.
- **`devices.midi`** is the registry of MIDI device IDs, hardware names and enabled states.
- **Enabled Devices**: Each enabled device gets its own MIDI callback endpoint and ingress queue.
- **`controls.activate[].device` / `controls.ditch[].device`**: Select the registry ID of the input device for each binding.
- **MIDI Channel Selection**: Recording channels follow each station's active MIDI channel toggles (`allowedmidichannels` in jam state).
- **`capture.midi`**: Selects the MIDI registry IDs recorded into MIDI loops. An empty list captures no live MIDI; the field must be present.
- With **both capture lists empty**, a local trigger records the duration of a [blank MIDI take](performance-console.md#record-midi-without-a-keyboard) for the note editor. It has one stream per channel, needs no MIDI registry entry and ignores live notes. An audio-only trigger still creates only audio loops.
- **Device Separation**: The same MIDI channel from different devices is recorded into distinct MIDI loop streams when both devices are listed.
- **`channel`**: Values in MIDI binding edges or button shorthand are one-based. Set `channel` to `null` to match any channel; the field must be present.
- **Button `kind`**: Supports `note`, `noteoff`, and `cc` shorthand; saved bindings use explicit `press` / `release` edges with `note` or `cc` kinds and state `1` / `0`.
  - `note` uses Note On as press and Note Off (or Note On with velocity 0) as release.
  - `noteoff` triggers on Note Off and releases on Note On—the inverse of `note`.
  - `cc` uses CC values greater than 0 as press and `0` as release.
  - Velocity is ignored for trigger purposes.
- **Matching**: Hardware names are matched exactly against MIDI input names; `default` selects the first unclaimed input. Startup logs report unavailable devices while retaining their configured selections.
- **Overlap**: Controls and capture may use the same registry ID. Shared bindings may reach multiple triggers; within one trigger, the earliest defined binding wins and a later conflicting binding is discarded with a warning.

## ARP footswitch

For an optional momentary [Quick ARP](performance-console.md#teach-a-midi-part-an-arpeggio)
switch, add both `"arpDevice": "keys-a"` and `"arpCC": 81` to the existing
`settings.midi` object. Use the input's registry ID and a free controller
number from 0 to 127, excluding sustain (64). A trigger using either edge
of that controller or a performance control using it on the same device
conflicts with this binding. The switch
works across channels. Values 64–127 press it once and 0–63 re-arm it.
Both edges are reserved. Omit both fields to remove the binding.

## Trigger predelay

Each trigger may specify signed fractional `preDelayMs` in `[-200, 200]`;
missing values mean zero. Positive values put content zero earlier than the
admitted trigger edge, so a coincident onset is that distance into the loop.
Negative values wrap that onset into the loop tail. The active audio stream
sample rate determines the rounded sample count, which is frozen at START and
retained through STOP. Trigger-to-trigger duration and live MIDI timestamps do
not change. Keyboard and serial edges without a coherent clock anchor use their
admitting callback boundary; their unknown physical press time is not sample exact.

A fixed 200 ms history reserve supplies earlier input independently of each
trigger's setting. It is not a rig field or the default content adjustment.
The final loop must be longer than the absolute adjustment and its selected
history window; too-short captures fail rather than silently clamp timing.
A positive adjustment admits up to 10 ms of additional earlier seam history,
bounded by the same 200 ms reserve. This guard changes source admission, not
content position or playback phase. Timing edits replace idle trigger instances
through the existing rig transition; already active takes keep frozen timing.

Legacy `settings.trigger.preDelaySamps: 0` is accepted with a deprecation warning
and omitted on save. Nonzero legacy values require explicit per-trigger
`preDelayMs`. Mixing that deprecated global field with per-trigger declarations
is rejected. MIDI device timestamp-offset configuration is unsupported.

## Learning trigger bindings

Alt-click either Activate or Ditch pedal to edit that pedal's bindings. Ordinary pedal clicks keep their existing action. The editor shows configured device names and IDs, availability, channel and input details. MIDI note labels use C4 for note 60.

An editor with fewer than four rows adds an empty learning row when opened. Use Learn to replace a row or + to add another. Only one row learns at a time. Its first fresh eligible MIDI, serial or unmodified application key event becomes a highlighted candidate; a paired release cannot replace it. MIDI uses the effective trigger channel when channel override is enabled. Note-off activation is supported; the inverse release is inferred. CC uses nonzero/zero edges. Reserved application shortcut keys cannot be learned.

Cancel or Stop learn on the active row restores that row's previous draft. Switching rows first restores the previous learning row. Delete removes an idle row. The four-row limit applies to adding rows: imported bindings beyond four remain available through scrolling and are preserved. Empty rows are ignored, and deleting every binding is allowed.

MIDI and serial controls remain active while learning. Learning does not consume or replay their normal trigger, instrument or recording input. Finish or cancel trigger learning before using Ctrl+W. Device or rig changes invalidate an attempt; cancel and reopen if prompted.

OK applies the complete valid changed pedal draft through the existing acknowledged rig transition. The other pedal, trigger identity/name, capture inputs and target remain unchanged. Conflicts are reported rather than silently dropping rows. A busy or rejected apply keeps the draft for retry; Cancel, Escape or outside dismissal before submission discards it. During submission the editor waits for the result. Accepted bindings are live in memory and are saved only by an explicit rig save.

## Explicit rig saving

Settings provides Save rig, Save rig as..., and Save rig as default.... Save rig overwrites the current editable user rig; generated, protected or unknown paths use Save As. Save As creates or explicitly overwrites a chosen user file and makes it the current path. Both ordinary actions leave startup defaults unchanged. Save rig as default is the separate explicit action that changes the startup selection.

Each request writes a detached accepted rig revision through the existing atomic writer. Pending edits require retry. Completion reports the captured revision; newer changes remain unsaved. A failed save retains the previous current path and saved-revision state. Replacing the running Scene invalidates revision comparisons while retaining the current user path. Hardware preference writes preserve the saved mappings rather than persisting unsaved runtime binding edits.


## MIDI loop boundary notes

`settings.loop.midiSeamMergeWindowMs` is an overall rig setting, default 200 ms,
accepting any nonnegative integer representable by the unsigned millisecond field.
The forward search stays within one loop repeat even for larger windows. Missing fields in older rigs use the
default. The MIDI owner converts milliseconds at the active stream sample rate,
rounding to the nearest sample with half-sample ties upward, and publishes the
resolved window with the immutable playback view. Accepted changes rebuild both
existing and subsequently created/restored streams through their existing owners.

A finite note merges with the next repeat only when their unwrapped spans really
overlap. A captured tail whose key remained physically held may instead bridge
to the earliest paired attack within the forward seam window (inclusive). Its
channel, pitch and stream must match; an orphan release cannot qualify. The
initial head stays audible, later duplicate heads are suppressed only while the
matching tail continues, and that head's own release ends the note. Zero disables
positive-distance matching while retaining exact-zero continuation and finite
overlaps. Editor-authored finite endpoints do not become physical holds.

An isolated held tail releases at the seam and attacks normally next repeat.
Case [3], a finite capture suffix that does not reach the next head, still releases
at the playable seam; this change does not retain its general post-wrap release.
Notes held throughout capture keep exact endpoints at 0 and L-1, leaving a
one-sample rest before the next repeat's fresh attack.

Both quantise modes pair in source order, translate the whole positive-duration
span by the attack's signed grid displacement, and compare spans before wrapping.
The paired release follows that same displacement; it is never independently
snapped or clamped to L-1. A 980/990 note in a 1000-sample loop snapped to 1000
therefore plays at 0/10. An unmatched 980 attack retains its inferred 20-sample
capture-window duration and cannot borrow an orphan release at 200 (or at 10).
Playback, drawing and editor targets share prepared spans and source identities.
Snapping may legitimately create/remove an overlap or move a head outside the
configured tolerance; equivalent geometry uses the same merge policy.

Native MIDI sidecar version 0.5 persists a flag on artificial capture closures.
Older assets retain their known semantics: an unmarked L-1 release is treated as
real because its physical origin cannot be recovered. Naturally unmatched legacy
tails can still use seam matching. Source persistence stays unquantised. Replacing
an endpoint in the editor clears obsolete held-boundary provenance.

## Live audio input monitoring

Use **M** on a wired ADC input card to hear the input through its local
Station even while the trigger is idle. The button lights when any binding
for that ADC has monitoring enabled. Toggling it applies to the existing
bindings for that ADC and keeps them available for loop capture.

Monitoring defaults to off in existing rigs. Keep the original rig if you
need to reopen it in Jamma 5.0.9. A rig saved with monitoring enabled uses
input entries that require the newer reader.

## Performance controls

Enable the controller in **Settings → MIDI**. A new JAM starts with no
assignments. The first time you wire a physical control, Jamma adds it to
the current rig. **Save the rig** to keep that hardware identity and **save
the JAM** to keep the assignment. Rewiring a known control only changes
the JAM.

### Wiring and recording

1. Touch an automatable VST2 or VST3 editor parameter or move a strip send.
   Global FX and Master are supported.
2. Press **Ctrl+W** in Jamma or a hosted editor. At **Waiting for MIDI CC
   input**, move a 7-bit CC knob or fader. The first movement assigns it
   silently. While waiting, press **Ctrl+W** again or wait ten seconds to
   cancel. Once **Wire submitted** appears, the new routing will finish
   applying. Its CC stays reserved until acknowledgement or rejection. Check
   the target name in the waiting message before moving the control.
   From a plug-in editor, the last recognized touch must belong to that editor.
   A successful wire replaces the incoming control’s previous assignment and
   removes other bindings to that parameter on that plug-in instance. A JAM
   can still load and play multiple bindings until you rewire the parameter.
   Verbose MIDI logging lists mapped CCs in run.log under [MIDI control].
3. For an absolute fader, meet or cross the current value first. Start at the
   bottom for a closed send. Relative controls start at the current value.
4. Hold **Insert** to record applied changes and release it before rewiring.
   A local parameter or fixed send uses its owner's MIDI timeline. For a
   shared parameter, select a single recorded MIDI loop or a Station or Take
   with a usable MIDI timeline. Without one the movement stays live.

For a Station send, the selection at **Ctrl+W** determines the target.

| Station selection | Result |
| --- | --- |
| None | Follow future selections. With no selection, the control is idle. |
| One | Keep controlling that Station even after selection changes. |
| Several | Keep controlling those Stations together. If one is unavailable, the group stays inactive. |

The Station strip you touch identifies the send function. A Take or Loop
strip always targets that specific child. A VST control stays tied to the
touched parameter. Fixed Station groups record each member on its own
available MIDI timeline.

Matching uses device registry ID, physical channel before overrides and CC.
Pedals (CC 64, 66 and 69), channel-mode messages and trigger conflicts
keep their normal routes. A registered CC stays reserved even when unwired.

**Ctrl+Alt+W** restores the wiring from the last successful JAM save or load.
It preserves sound, selection and automation. To borrow a send fader for a
cutoff sweep, restore **before saving**. Save first to make cutoff the new
restore point. Changing selection leaves fixed assignments alone.

### Advanced JSON

Rig 2.2 stores hardware in an optional `performanceControls` array. A sample
entry is `{"id":"desk","device":"keys-a","channel":1,"cc":22,"mode":0,"invert":false,"sensitivity":1}`.
Use an existing device registry ID. Mode 0 is absolute, 1 is two's complement
and 2 is offset 64. Relative sensitivity ranges from 0.25 to 4. Keep the ID
on reorder or replacement. Delete the entry to free the input. Learning it
again gives it a fresh ID.

JAM 1.2.0 stores the optional `bindings` array inside `performanceFx` version 2.
These entries illustrate the alternatives for different IDs.

```json
[
  {"id":"desk","kind":"fixedSend","scope":"take","stationId":"keys","takeId":"layer"},
  {"id":"aux","kind":"selectionSend","monitorFallback":true},
  {"id":"pair","kind":"stationGroup","stationIds":["keys","drums"]},
  {"id":"wet","kind":"returnTrim","min":0.8,"max":0.2}
]
```

Use stable IDs for fixed paths and at least two distinct Station IDs for a group. A Loop also
requires `loopId`. Only `selectionSend` follows selection. Set `targeting` to
`wholeStation` (default) or `followDepth`. Set distinct `min` and `max` between
0 and 1 to restrict or reverse travel. Keep generated plug-in identity fields
intact. Delete a binding to clear it. Offline IDs survive saves.

With no selection, the example aux knob controls one FX A send for the
combined M-enabled inputs routed to DAC 1/2. An unavailable selection blocks
the knob. Absolute knobs require pickup again when the target changes.
Omit monitorFallback to leave the knob inactive with no selection.
Set performanceFx.monitorSendA to the initial linear gain from 0 to 1
(default 0). The monitor send is live only and creates no automation lanes.
The dry monitor and wet return both go through Master, including rack latency.

Reset Session restores the last loaded or successfully saved Station sends,
monitor send, return trim and surviving bindings. Both global racks remain.
Reset Session + VSTs also removes the racks. Both modes discard Takes and
Loops and their fixed bindings.
