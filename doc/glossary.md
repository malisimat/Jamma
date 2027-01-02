# Jamma architecture and ubiquitous language

This is Jamma's canonical short reference for core concepts, ownership, and terminology. Use these meanings consistently in code, tests, documentation, and discussion. For detailed timing algorithms and invariants, see [Loop alignment and NINJAM sync](loop-alignment-and-ninjam-sync.md).

## Core model

| Term | Exact meaning |
| --- | --- |
| Scene | The running session's job/UI orchestrator and top-level composition. It owns subsystem lifecycle and session membership/publication, coordinates presentation and cross-subsystem workflows, and supplies context to collaborators. It does not absorb audio-block advancement, loop state, remote timing policy, persistence reconstruction, or detailed UI-control behavior. |
| Station | A performance/mixing channel and the owner of an ordered set of LoopTakes - typically a single instrument like drums, guitar, etc. It fans audio/timing operations to its takes and can host station-level routing and VST effects/instruments. |
| LoopTake / take | One recorded performance layer within a Station. It can contain multiple loops in cases where content is multichannel, like stereo keys, drum mics, etc. It owns its recording/playback state, MIDI/audio Loop material, effects, and entity timing anchors. |
| Loop | One audio or MIDI recording/playback entity within a LoopTake. It owns its audio buffers (or array of events in the case of MIDI Loops), logical length, read/write positions, offsets, fades, and loop-local playback phase. |
| `Station -> LoopTake -> Loop` | The ownership and processing hierarchy. Operations flow down this hierarchy; child-specific state and geometry stay with the child rather than being collapsed into a shared cursor. |
| Trigger | The engine state machine that applies input bindings, orders admitted edges at the audio boundary, and schedules record, play, overdub, punch, ditch, and related actions. |
| TriggerInputQueue | The bounded input-edge queue used by Trigger for UI and job producers. On overflow it retains the latest legacy edge per binding and control in each input lane. Manual batches stay in the ring. Trigger owns edge ordering, validation, and action decisions. |
| Record | Capture new audio/MIDI material into a take/loop according to the active action and latency/quantisation scheduling. |
| Overdub | Construct a new Loop consisting of a prior loop plus some amount of new material. It is a recording state/action and does not establish a new master interval. |
| Punch in/out | Temporarily replace or add material over a bounded part of a Loop being Overdubbed. |
| Ditch | Discard or cancel the relevant current recording/performance state associated with a Trigger. |
| AudioDevice | The ASIO device discovery, stream negotiation, and lifecycle owner. Its accepted stream parameters describe the physical sample rate, block size, channel counts, and reported latency. |
| AudioHost | The audio-block owner. It applies published engine state, advances the shared Timer, processes the selected station snapshot, and maps device frames to source progress through the applied playback rate. |
| Timer | The shared musical clock used by the audio engine. It tracks the master interval length, position within that interval, completed interval count, and a separate continuity counter. It does not own per-loop cursors. |
| Quantiser | The engine service that chooses quantisation geometry and event boundaries from local or remote grid inputs. |
| QuantiserController | The Workspace-owned editor controller for Ctrl overlay state, target selection, and phase or fraction drags. It uses the engine Quantiser for grid and boundary calculations. |
| NINJAM | The remote collaborative-jamming subsystem. Its job-side integration owns connection lifecycle and observations; its serialized timing coordinator owns remote timing authority and publishes complete desired state. A UI prompt presents typed tempo decisions, and audio application remains with AudioHost. |
| Workspace | The window-owned session GUI composition, presentation resources, camera, and layout owner. Synchronous operations borrow the caller-locked station view. Scene coordinates the domain and lifecycle. |
| MuteMarquee | The Workspace-owned rectangle gesture, preview targeting, and cancellation handling. PerformanceGroupController owns the mute baseline and publishes mute applications under the caller-held Scene lock. |
| SceneSettingsControls | The GUI-side owner of Scene settings widgets, entries, command identities, and typed decoding of accepted control actions. Workspace presents controls and forwards complete value candidates to SessionControl; Scene applies accepted domain settings to their subsystem owners. |
| HierarchySelection | The engine-side operation that applies committed hierarchy selection and mute state to a caller-provided, caller-locked station view. Workspace retains gesture/picking coordination and editor/rack consequences using caller-scoped station access; Scene owns the shared lock lifetime and domain coordination. |
| IoSessionLoader | The persistence-side owner that reconstructs stations, takes, loops and racks from saved session data and produces validated restoration values for Scene to install. |
| IoSessionExporter | The persistence-side owner that captures saved session state and writes the JAM manifest and media sidecars. Scene supplies capture admission and the session view. |
| MidiRefreshPolicy | The value-based policy for MIDI refresh cadence, inventory comparison, and retry decisions. Device operations remain in IoInputSubsystem; Scene/Rig owners retain lifecycle and publication consequences. |
| NinjamTempoPrompt | The UI-owned tempo proposal popup and displayed proposal identity. It emits typed decisions; the serialized NINJAM coordinator validates proposal identity and owns the decision outcome. |
| NinjamTimingDiagnosticPresenter | The job-side presentation helper that formats and deduplicates coordinator diagnostics. The coordinator owns diagnostic records; Scene drains and routes them off the audio callback. |
| PointerInteraction | The GUI-side owner of weak pointer capture, panel dispatch, focus completion and hover paths. Workspace chooses GUI dispatch order and owns scoped target locking; Scene supplies physical-input admission and the shared mutex lifetime. |
| Window | The Win32 window and WGL context owner. It initializes and tears down rendering on the window thread. |
| Compositor / Camera / StationModel | Graphics owners of frame composition, view geometry and framing, and station overlays and motion, respectively. Scene and Station supply presentation inputs. |
| TakePresentation | The graphics owner of the decorative take core, child model layout, camera bounds, and quantisation overlay geometry. LoopTake supplies material, published playheads, and grid settings. |
| SessionControl | The non-audio workflow owner for device changes, MIDI and file requests, writer leases, hardware effects, audio quiescence and restoration, and rig-save handoff. Scene controls admission, publishes accepted changes, and orders top-level replacement. |
| LocalTiming | The job-side local-master preparation/retry handshake, called under the caller's Scene lock. AudioHost retains audio-boundary timing application and authority; Quantiser retains geometry decisions. |
| MidiDelivery | The MIDI delivery owner for prepared destinations, bounded delayed events, note and pedal ownership, and recovery. Station publishes structural changes and orders audio-block work. Physical input routing stays in IO. |
| MidiOverdubSession | The take-owned MIDI overdub state for live events, held notes, punch windows, and preview and final merge state. LoopTake chooses the source and controls recording. |
| CaptureHistory | The non-audio physical MIDI history, held-note/pedal and source-loss tracking owner. Station retains recording admission, timing and take creation. |
| AutomationPlayback | Resolves automation targets and publishes a dispatch from caller-supplied takes and rack chains off the callback. Audio borrows the dispatch and MidiLoop-owned lane point sets to advance cursors and apply parameter values. |
| RackState | The VST-side owner of the station rack, including slots, load jobs, saved state, channel routes, and staged chains. Station publishes the prepared audio routing. |
| ChildRackState | The VST-side state owner for the serial racks on Loop and LoopTake. It manages slots, jobs, staged chains, and MIDI channel allowances and routes. It also retains the captured stream identity for both Loop and LoopTake racks. |
| StationLiveRacks | The structural owner of live rack preparation, capture reservations and handoffs, successor jobs, and Ditch return. Station owns take membership, MIDI routing and audio publication. |
| Snapshot | An immutable published view used to cross an ownership/thread boundary safely. Publishing a snapshot does not transfer ownership of the underlying subsystem's decisions. |

## Ownership boundaries

- The NINJAM job-side integration owns connection lifecycle and validated observations. Its serialized timing coordinator owns session epoch, remote timing authority, tempo proposal identity and resolution, follow policy, remote grid, and production of one complete desired transport value. The UI-owned `NinjamTempoPrompt` displays proposals and sends typed decisions; neither it nor Scene creates timing authority. The coordinator never mutates Timer or loop cursors directly.
- Scene owns top-level composition, session membership/publication, subsystem lifecycle ordering, and coordination between subsystem and UI owners. Specialized collaborators own settings controls, committed hierarchy selection, session reconstruction, MIDI refresh decisions, and tempo-prompt presentation. Scene keeps the orchestration decisions that join them and does not duplicate their internal state or behavior.
- AudioHost owns the audio-block application and advancement boundary. It accepts the latest complete desired value, replaces or disciplines the shared Timer, owns the legacy remote-to-local map calculation and supplies complete neutral timing boundaries, ticks the clock, processes stations from the selected snapshot, and sends neutral timing operations down the engine hierarchy.
- Scene installs the values prepared by `IoSessionLoader` and handles rig acceptance, timing setup, and recovery. `SessionControl` coordinates save and load workflows. `IoSessionExporter` captures and persists the saved state.
- `MidiRefreshPolicy` decides when an inventory refresh is due and whether a retry is warranted. `IoInputSubsystem` performs enumeration/router operations; Scene and rig owners handle confirmation and resulting input/audio/HUD publication.
- `HierarchySelection` applies selection/mute changes only through a station view whose locking is owned by the caller. Workspace keeps target locking scoped to the synchronous operation and coordinates dependent editor/rack presentation; Scene retains mutex lifetime, membership and publication.
- `SceneSettingsControls` constructs settings UI and decodes control actions into typed changes. Scene forwards accepted changes to the subsystem that owns their effect; GUI classes do not own engine policy.
- `NinjamTimingDiagnosticPresenter` formats and deduplicates job-side presentation. Diagnostics are owned and recorded by the coordinator; formatting/output never runs in the audio callback.
- Timer owns the shared musical clock and its continuity counter. It does not own any loop's cursor or remote-follow policy.
- `Station -> LoopTake -> Loop` owns membership and each entity's length, anchor, audio phase, MIDI event cursor, and automation origin. LoopTake retains the accepted recording baseline and maps neutral remote timing into its source units; its child Loops keep their own lengths and anchors. These objects do not own NINJAM follow policy.
- Quantiser uses local grain-based inference or an accepted authoritative remote grid. The NINJAM timing coordinator owns remote follow policy. AudioHost applies transport mapping.
- Cross-thread timing travels as complete coherent values through the established mailbox/snapshot patterns. Diagnostics may mirror timing identity for correlation but never become authority.

Audio-callback work must remain bounded, allocation-free, exception-free, lock-free, and free of waits, formatting, blocking I/O, and unbounded hierarchy traversal.

## Timing, synchronisation, and quantisation language

| Term | Exact meaning |
| --- | --- |
| Transport | A shared musical clock: it says how long the repeating master interval is, where playback is within that interval, and how many intervals have completed. Transport may be relocated or resynchronised; it is not the audio content or any individual loop's playback cursor. |
| Master interval | The top-level repeating span used by Timer. In local-only use it is normally established from the master loop; while following NINJAM it is the accepted NINJAM interval. Other loops may be longer, shorter, or offset from it. |
| Master length | The duration of one master interval, measured in audio samples. Changing it changes how master phase and master loop count are interpreted. |
| Master phase | The current sample position within the master interval, from zero up to but not including the master length. It may move forward normally or jump when the user or remote synchronisation relocates the transport. It is not a per-loop cursor. |
| Master loop count | The number of times Timer has crossed the end of the current master interval since the current timing setup began. Timing replacement may reset it, so it is not a permanent count for the whole Scene. |
| Local master transport | The current state of Jamma's shared musical clock: master length, master phase, and master loop count. `AbsoluteSamplePos` is a value derived from those three fields; `SceneSamplePos` is a separate continuity counter rather than part of the musical position. |
| Master absolute sample position | `AbsoluteSamplePos`: master loop count multiplied by master length, plus master phase. It is an unwrapped position on the **current master timeline**, not a count of all audio processed since the Scene began. It may jump or reset when master timing is replaced or relocated. |
| Scene sample counter | `SceneSamplePos`: the number of audio samples processed by Timer's `Tick` calls. The current implementation only increases it and does not reset it when Timer is cleared, phase-corrected, or given new remote timing. It exists so timing maps can measure elapsed audio across those changes; it is not the musical playhead and should not be used for UI seeking or scratching. |
| Phase | A position within one repeating interval or one entity's length. Phase wraps to zero at the end, so always name the interval or entity: master phase, remote-master phase, audio-loop phase, and so on. |
| Per-entity phase | A cursor wrapped by that audio/MIDI/automation entity's own logical length. Different entities may intentionally have different phases and lengths. |
| Remote timing | A validated NINJAM observation containing authoritative BPM, full BPI, interval geometry, phase, sample rate, and observation anchors. It is converted to device-rate units before application. |
| Local timing | Musical transport and source advancement owned locally, including intentionally different loop lengths and offsets. Applied playback rate changes source progress per device frame; physical device and Scene counters remain unchanged. It remains distinct from remote authority. |
| Applied playback rate | The audio-owned global multiplier after smoothing. Local take source progress is this multiplier divided by the take's recording playback rate. Remote follow owns its source ratio separately. |
| Recording playback rate | The frozen global-rate reference at an independent take's effective content start. Overdub and punch inherit it. The master keeps its own reference for interpreting its source interval and effective tempo. |
| Device frame | One physical sample-time step at the audio device rate. Latency, callback sizes, network cadence and MIDI hardware timestamps use this ruler. |
| Source coordinate | Unwrapped progress through recorded material before each child wraps by its own length and anchor. It has a wide integral part and a retained fractional part; it is not a device timestamp. |
| Rate history | Prepared, bounded metadata mapping accepted physical frame intervals to source progress and historical master positions. It contains trajectory descriptors, not a smoothing audio buffer. Capture consumers pin the history they still need. |
| BPM | Beats per minute: tempo, not interval length or phase. |
| BPI | Beats per NINJAM interval. Remote authority requires the full observed BPI; disconnected local inference is a separate Quantiser calculation. |
| Grain | The exact local audio construction unit used when deriving local loop geometry. It is not a remote beat and need not equal a quantisation-grid step. |
| Quantisation | Choosing or snapping to allowed event boundaries. It controls when an action occurs; it is not transport synchronisation or phase restoration. |
| Active quantisation grid | The current set of rounded boundaries across an interval, derived from its division count. Changing the grid does not itself move or restore loop phase. |
| Remote grid step | A remote-authority grid spacing derived from accepted remote interval/BPI information. It is distinct from local grain. |
| Sync phase map | An integer conversion between elapsed remote time and a recording source ruler. AudioHost retains the legacy shared map; a take recorded under remote authority retains its own source interval and map. A map stores interval lengths and origins, not a shared loop cursor. |
| Mapped elapsed time | Source progress derived from remote elapsed time in the receiving recording baseline. Entities recorded under the same baseline share progress and wrap it by their own lengths; recordings made at different accepted tempos use their own source units. |
| Anchor | A captured relationship between a coordinate and an entity-specific phase/source position. Anchors preserve relative offsets and are invalidated before an independent follow session. |
| Origin | The zero/reference point of a particular mapping or counter. Always name its domain; remote-grid origin, map origin, and automation origin are not interchangeable. |
| Correction | A signed adjustment applied within a named domain. A master-phase correction is not automatically a loop-phase replacement. |
| Timing geometry | The fixed measurements needed to interpret a position, such as interval length, sample rate, BPI, and grid divisions. It describes the scale being measured; it does not say where playback currently is or whether remote timing should be followed. |
| Session epoch | Identity of one physical remote-authority lifetime. Disconnect/replacement prevents stale state from crossing into a new epoch. |
| Desired version | Monotonically newer identity for complete desired transport publications within the lifecycle. It is the primary latest-value application order. |
| Command generation | Identity of accepted replacement, join-alignment, or phase-discipline work. Per-entity generation gates reject stale/repeated application. |
| Desired transport state | One complete, latest-substitutable job-to-audio value containing identity, intent, policy, geometry, and timestamped remote phase. It is not a sequence of partial commands. |
| Applied receipt | The audio boundary's coherent acknowledgement of the desired identity it accepted. It is diagnostic/correlation data, not new authority. |
| Follow policy | The choice of whether and how accepted remote authority disciplines local state. It is not a clock, cursor, or coordinate system. |
| `ContinuousSync` | Follow policy for compatible remote/local tempo, normally using smaller ongoing corrections. |
| `BlockSync` | Follow policy for materially different accepted tempo, using the same map/anchor model with potentially larger corrections. |
| `NoSync` / Stay local | No remote transport authority. It clears remote map, anchors, and generation gates without moving local audio, MIDI, or automation cursors. |
| Remote join | Session request/acknowledgement and follow decision followed by audio-boundary application of accepted desired state. It is not itself a coordinate system. |
| Loop alignment | Restoring each local entity from its own anchor plus elapsed time mapped into its recording baseline, preserving intentional relative offsets. |
| Mailbox | A bounded coherent cross-thread latest-value transport. A mailbox carries authority or observations owned elsewhere; it does not acquire ownership itself. |

Do not merge these concepts merely because their numeric units match. Any simplification must preserve behavior for unequal loop lengths, intentional offsets, reconnects, delayed observations, and `NoSync` invalidation.

### Program output

AudioHost owns the session's ProgramFx render boundary. FX A is a shared
stereo return. Each local Station owns its own send and taps only the audible
post-master, post-bus-fade contribution to DAC 1/2.

LiveInputMonitor merges monitored ADC routes after their existing gains and
fades. Its DAC 1/2 pair has a single shared send to FX A and joins the dry
program after network export. Higher monitor destinations stay direct.

Master is the independent serial stereo rack on DAC 1/2. It follows the
return sum, including monitored inputs and remote playback on that pair.
The click follows Master. The JAM stores both racks and their parameters.
The rig owns only physical knob bindings.
