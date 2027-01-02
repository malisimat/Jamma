# MIDI channel routing at Station, LoopTake and Loop depths

Each rack has its own channel buttons and cables controlling live and recorded MIDI reaching that rack. UI and saved channel numbers are 1-16; event channels are 0-15. Take/output indices identify playback sources, not MIDI channels.

- Disabled: admit no new events to that rack on that channel. Existing recorded material stays stored.
- Enabled with no cables: broadcast direct MIDI once to every MIDI-capable plugin in the receiving rack.
- Enabled with cables: send only to the selected identities. Unavailable identities remain cables and are silent until recovered; they do not cause broadcast.

Disabling clears the channel's cables. Re-enabling starts in broadcast mode and does not replay suppressed attacks or reconstruct held physical notes. Removing the last cable also returns to broadcast. A cancelled, invalid or stale cable gesture leaves the prior state intact.

New Station, LoopTake and audio Loop owners enable all 16 channels without cables. Loading restores saved channel choices, including an empty enabled set. The supported JAM representation is `allowedmidichannels` plus `midiChannelRoutes` (16 objects containing `plugins` identity lists). Obsolete output-index/live-plugin maps and the separate explicit-empty mode are no longer supported or migrated. Recorded material on a saved disabled channel is silent at that rack until enabled. Child masks and routes are saved on their owning take or audio Loop. New owners use all channels; this feature adds no legacy migration mode.

Each rack applies its channel selections independently. Device wiring determines which Station hierarchy receives input. Within it, live MIDI selects one eligible rack per channel. The active template has priority, then eligible deeper racks take precedence. A parent rack's disabled channel does not prevent a deeper rack from receiving that channel. Rack selection leaves physical input history and recording admission intact.

At LoopTake depth, the modern MIDI expander beside the take fader opens that take's grid and VST rack. At Loop depth, select one audio Loop to use its grid and rack; multiple or no selected audio Loops leave the target unavailable. The right expander still opens audio channel faders and routing. All/None and plugin cables work on the currently named rack owner.

Recorded MIDI selects one eligible rack per source stream and channel, preferring deeper destinations. A Take rack is eligible for its own streams, an audio Loop rack for streams of its containing Take, and a Station rack for its takes. A rack dedicated to a source has priority over a general rack at the same depth. Shared template playback follows the source's retained template route. A pure MIDI Take can render instruments without an audio recording.

Rack routing is published with the enabled mask in one immutable audio snapshot. Per-destination/channel retirement counters preserve removal history across skipped publications, so disable/re-enable cannot revive a queued recorded attack. Delivery retires only obsolete ownership and retains bounded release retries to the old processor. Recorded MIDI retains destination suffix latency compensation and non-realtime flags; live MIDI stays immediate. Trigger routing and external MIDI output remain independent of rack routing.

Live ingress rejects attacks/controllers with no destination in the accepted whole-hierarchy snapshot before they consume queue capacity or the 64-event block budget. Note-offs and sustain-up remain admitted to release existing ownership. Queued attacks/controllers carry the accepted graph generation and wait if an in-flight callback still holds an older graph; a bounded producer snapshot-read failure conservatively admits input using the published generation floor. Physical history and recording observation remain independent of this playback admission.

Whole-hierarchy delivery is admitted off the audio callback with bounded rack, destination, source and binding counts. If a proposed update exceeds those limits, Rack info explains that it has not been applied; the previous complete render/routing topology continues until the configuration is reduced. Pending edited configuration can still be saved. Input forwarding itself shares prepared destination/source views rather than copying event queues per hierarchy level.

Ordinary note edits preserve the articulation actually accepted by each playback source. MidiLoop assigns transient loop-local tokens to raw attacks; sort, trim and undo carry those sidecars, while saved MIDI bytes and flags remain unchanged. A covered start/end extension keeps its sounding voice; deletion, changed channel/pitch or lost current coverage releases only that voice. Velocity affects future attacks. A new onset already behind the source cursor waits for its next occurrence. Source/grid replacement and explicit relocation retain full recovery, including skipped publications; canceled grid preparation cannot become an ordinary edit's recovery lineage.

Recorded destination queues carry the same transient articulation provenance through the existing source-to-device mapping. An unrelated edit retains queued short-note attacks/releases even when the source cursor has passed their end. A deleted or moved queued attack is discarded; a queued release follows the accepted articulation's revised endpoint, including circular start extensions, after the source has already accepted its old release. Delivery adjusts endpoint deltas in the already mapped clock and retains destination ownership and partial-release retries. Preparation is off callback; adoption is bounded by 4096 source articulations and 2048 output slots, and each of at most 1024 scheduled entries per destination uses a bounded binary token lookup. No snapshot pointer escapes its reader lease.

Plugins with **MIDI out** enabled can send generated events to the next available MIDI-capable plugin further down the same rack. To feed an instrument from a MIDI generator, put the generator first and cable the input channel to the generator alone. Without that cable, broadcast can also send the original input directly to the instrument. If both paths play the same pitch on the same channel, releasing one path can cut the other note short. The **Audio** and **MIDI out** controls are independent where supported by the plugin.

For instruments you can set both controls before the plugin reports any MIDI output. **MIDI out** only forwards events the plugin generates. It leaves incoming note delivery unchanged.

An armed template sends live input to its first instrument. If an upstream MIDI generator is classified as an effect by the host, use an explicit cable in a Station, Take or Loop rack to feed it.

## VST rack order

Drag a row's `=` handle onto another row to move it to that final slot position.
Slot buttons still open editors; sockets and cables still edit MIDI routing.
Release outside the visible rack, press Escape, right-click, or lose pointer
capture to cancel. A changed owner or rack revision also cancels the gesture.
Take racks show the take's slots, or the single selected loop's slots at Loop
depth. The order is saved with each owning station, take or loop.

Moving a slot retains its plugin instance, editor, state and automation identity.
Explicit MIDI cables continue to address the same identities, including unavailable
slots. Multiple instruments remain additive; effects process the accumulated bus
in slot order. Intermediate or non-producing arrangements are allowed. A failed
slot remains silent and recoverable; unsupported layouts are never reinterpreted.

## MIDI editor edge timing

With the MIDI editor open, Alt+primary (without Ctrl/Shift) captures a highlighted note edge while the time grid stays enabled. The other endpoint stays fixed. Release Alt while holding the mouse to snap only that edge to the nearest valid local/remote rational boundary and continue snapped dragging. Press Alt again to resume free movement from the current preview. Release the mouse first to commit the free edge; later Alt release does not change it. A stationary edge click is a no-op. Tiny notes choose an edge on the first drag direction and retain it.

Free edge edits convert both paired endpoints to ExactTiming after resolving the original source pair. Display/source phase conversion, channel, velocity and transient attack identity remain intact. The accepted mouse-up publishes one revision and undo entry; modifier transitions affect detached preview only. Escape, input/focus loss, channel/viewport changes and stale source identity cancel through the existing editor path. Ctrl+primary remains snapped note move and right-button editing retains velocity behavior. Off-grid notes retain their normal hit/delete/move behavior.

## Retained station mute

Station mute retains intent even when the station is empty. On a frozen Station, a station mute click or Backspace on the selected Station toggles the parent gate and preserves the printed child mix. On a live Station an explicit station click changes existing take/loop user flags. Recording a new take, finishing overdub/punch or auditioning a replacement source cannot defeat the retained parent condition. New takes inherit the condition before membership publication. Recorded audio is gated at the final take mixers (including take-plugin output), and recorded MIDI uses normal held-note/pedal cleanup with retries. An already-muted parent initializes a new final mixer at zero so its first block is silent. Capture, playback phase, bounce source samples and the Station live monitoring/rack route continue independently. Empty-station display includes retained intent. Deleting all takes retains it, while explicit Station reset clears it.

JAM Station `muted` saves retained intent, defaults to false when absent, and is installed before restored takes. It is not Rig configuration. Child exports exclude inherited parent mute. Groups save Station raw intent separately from child user/source state: recording source suppression remains persistently recallable under the existing policy, while inherited Station mute never becomes a child user flag. All mute previews combine the parent gate. Global mute changes existing child flags while preserving current/latest desired retained Station intent; it does not invent a parent barrier that would prevent selected-take inversion/audition. Global unmute clears parent and child intent, including empty stations; recall includes empty stations; the existing prepared application carries pinned Station/take/loop owners with the same version/topology admission and target bound. Pending desired flags, including Station owners, govern group stores and repeated selected inversion before an audio receipt.

## Saved takes and overdubs

A JAM keeps every captured MIDI stream's identity, routing, timing and rack in the manifest. Streams with no events or automation lanes use `"empty":true` and need no `.jammidi` file. Existing sidecars, including empty ones, still load.

Punch-in releases the recorded source's notes and sustain pedal through their playback routes. On punch-out each route resumes the notes and pedal active at the current loop position. Those notes retain recorded ownership so their later note-offs reach the instrument. The live input path only sends releases for held live notes at punch-out.

Each take and audio Loop saves its own performer mute in `muted`. A take gates its recorded MIDI. Older JAMs without a take flag load that take unmuted. A legacy audio Loop's combined flag remains a performer mute because the file cannot distinguish why it was silent.

A completed replacement saves `replacementSourceTakeId`. The source saves `replacementMuted`, and an individually auditioned audio Loop saves `replacementAuditioned`. Loading restores all claims before applying auditions, even if the current Rig has different triggers. Trigger history alone never creates a claim. Ditch releases only the discarded replacement's claim and leaves performer mutes intact.

## Recording controllers

The ARP footswitch and wired performance controls consume their reserved
CCs before channel override. Other MIDI control changes follow the recording
rules below.

MIDI takes record physical control changes on the same configured input and effective channel as notes. Repeated values, controller pairs and channel-mode commands play through the instrument route. Commands such as All Notes Off can affect other music on that destination and channel. Trigger bindings, live monitoring and explicitly mapped parameter automation remain independent. Recording a controller creates no automation lane.

A recording starts with the last known CC64 value for its input and channel. With no prior value, the pedal starts up. A later press records that initial state so the final press cannot sustain the start of the next lap. A wildcard accepts all devices and seeds a known value only from a single pedal source. Playback can start in the middle of a pedal gesture, and stopping or muting releases the recorded pedal. A punch uses the live pedal inside the window and restores the source pedal on exit. Other controllers change only when a recorded message occurs.

Values of 64 and above hold sustain. Lower values reach the instrument unless another recorded stream or live input still holds that destination's pedal. The last owner to lift sends its actual release value. A physical release after the recording window affects live monitoring only.

Trigger history retains up to 4,096 events across inputs for up to 1.2 seconds. Each MIDI stream holds 4,096 events including notes and controllers. At 100 controller messages per second that allows about 41 seconds before accounting for notes. Overdub also buffers incoming controllers while waiting for punch edges. Missing trigger history rejects the start. Capture overflow cancels the take. Reduce controller traffic or record a shorter loop if this occurs.

## Stereo program return

Open the bottom panel and click **+** under **Global FX** to load a stereo
effect. Set the first effect to 100% wet with internal bypass off. **Master**
is a separate serial insert on DAC 1/2, including remote playback.

New racks start enabled. Shift-click a slot to bypass or enable its rack.
Click to edit or repair a missing plug-in, drag the handle to reorder, or
Alt-click to remove. Closing the panel leaves the sound alone. Reported
latency changes align automatically within the supported delay budget.

### Choosing the source

Expand a local Station's channel faders for its send. Expand a Take's
faders for its own send and one per audio Loop. Drag a knob vertically.
Double-click to zero it and let repeats decay. A knob always controls
its own source. An active parent blocks its children and vice versa.

Station sends tap final playback on DAC 1/2. Child sends tap before parent
FX, with parent routing and faders applied once. Monitored inputs on DAC 1/2
share one live send. Their dry mix and the return pass through Master. With
`monitorFallback` enabled, a selection send controls the monitor send when
nothing is selected. An unavailable selection keeps the control inactive.
Other DACs, the click, NINJAM export and loop capture bypass the return.
Performance recording includes the processed program pair.

When [wiring a Station send](midi-trigger-mapping.md#performance-controls),
press **Ctrl+W** with no Stations selected to follow future selections.
Selecting one or more Stations before pressing the shortcut fixes the
assignment to those Stations. Changing selection while waiting for a CC
leaves that choice intact. Take and Loop strips always wire their own send.
Follow depth in JSON lets a selection send follow the current hierarchy
depth. An ineligible member blocks the group.

Insert can record sibling audio Loops together on their Take's last completed
MIDI timeline when all lanes fit. If timing or capacity is ambiguous the
movement stays live. JAM 1.2 stores `targeting` as `followDepth` or
`wholeStation` and `fxSendA` on the individual source. MIDI sidecar 0.6
uses distinct `stationSend`, `takeSend` and `loopSend` tags and stable IDs.
