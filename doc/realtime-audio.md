# Real-Time Audio Guidance

## Callback and hot-path rules

- No heap allocation.
- No exceptions.
- No blocking I/O or unpredictable locks.
- No heavy logging or system calls.
- Prefer the fastest safe read/write path.
- Pre-allocate and reuse buffers and resources.

## Hot-path review checklist

After edits in audio-thread code, manually inspect these callback-owned functions before finishing a change:

- `Scene::OnTick`
- `AudioHost::AudioCallback`
- `AudioHost::_OnAudio`
- `AudioHost::AdvanceBlock`
- `Loop::WriteBlock`
- `LoopTake::Zero`
- `LoopTake::WriteBlock`
- `LoopTake::EndMultiPlay`
- `LoopTake::EndMultiWrite`
- `LoopTake::_InputChannel`
- `Station::Zero`
- `Station::WriteBlock`
- `Station::EndMultiPlay`
- `Station::OnBlockWriteChannel`
- `Station::EndMultiWrite`
- `Station::OnBounce`
- `Station::_InputChannel`
- `Trigger::OnTick`
- `NinjamConnection::ProcessAudioBlock`
- `NinjamConnection::ConsumeStereoPair`

Reject any addition of blocking or lock-based primitives inside those bodies, including `std::mutex`, `std::scoped_lock`, `std::lock_guard`, `std::unique_lock`, `std::condition_variable`, `EnterCriticalSection`, `WaitForSingleObject`, `SleepConditionVariableCS`, and `SleepConditionVariableSRW`.

## General C++ guidance

- Prefer value semantics, pure transformations, and explicit inputs/outputs.
- Isolate side effects such as I/O, audio device access, rendering, filesystem work, and threading.
- Use `std::vector`, `std::array`, `std::string`, RAII, and smart pointers when performance allows.
- Prefer `std::optional`, `std::variant`, and strong enums over sentinel values.
- Use algorithms and ranges only when they improve clarity without hurting hot paths.
- Use `const` aggressively; pass large objects by `const&`.
- Use `constexpr` and `noexcept` when correct.

## Avoid

- Raw owning pointers or manual `new` and `delete` unless measurably better in hot paths.
- Hidden global mutable state.
- Monolithic functions mixing state changes, I/O, and control flow.
- Exception-driven control flow in real-time paths.

## Published audio snapshots

`PublishedAudioSnapshot<T>` keeps `shared_ptr` ownership on non-callback
threads and gives the audio reader a bounded, move-only borrow. Keep
`load`, `store`, `exchange`, and `collect` off the callback; serialize writer
calls to `store`, `exchange`, and `collect`. Each snapshot publisher supports
eight simultaneous leases across all readers, and each `borrow` makes at most
four publication attempts.
Check `ReadSucceeded()` to distinguish a successfully read empty publication
from a bounded read failure; a successful empty lease has no value.

Keep published topology and ownership immutable while a lease can reference
them. Mutable processor state still requires its own thread ownership or
atomic publication rules; a lease protects lifetime only. Before
destroying the snapshot owner, stop its audio reader and release all leases.
Call `collect` from a writer or another non-callback pump so retired objects
whose leases ended can be reclaimed even when no further publication occurs.


### Live take and Loop deletion

Scene holds the structural writer lock while it prepares survivor graphs,
leaf wiring, MIDI releases and automation. Each publisher gets a lifetime pin
through `PreparedAudioAdoptions` before AudioHost offers the edit. A running
callback claims the edit once, validates capture state and adopts the prepared
pointers before rendering the block. Callback admission stays open. A stopped
engine can perform the same operation while quiescent.

The writer may withdraw an unclaimed edit on timeout. After a claim it must
keep the edit and all its inputs alive until the callback acknowledges it.
During the handoff, `borrow()` sees the adopted graph while `load()` still
returns the previous owner publication. The writer completes each transfer
with the same pointer before releasing the Scene lock. This also serializes
save and export against the transition. Retained graphs preserve their own
leaf routing. They still share processors and require a single audio reader.

Recorded MIDI releases run against their original bindings with a per-block
budget that reserves room for live input. Presentation changes, native editor
teardown and reclamation stay off audio.

### Session reset and rack retirement

Both session reset modes share SessionControl's existing lifecycle writer and
callback drain. Reset Session retains Global FX, Master and Station VST instances and exact pending
requests. Reset Session + VSTs closes native editors outside the Scene lock,
invalidates all original rack requests, clears every slot and its plugin routes,
and publishes operational empty audio, MIDI delivery and automation state.
It does not use Station's shutdown-only force-unload path. Removed takes use their
existing terminal retirement path; surviving stations remain editable.

Rack completions must match the original staged request ID, slot identity and job
type before SDK load and installation. A stale request cannot decrement another
request's pending count. UI PreInit and job queueing preserve the original token;
compatibility producers explicitly stage before either step. Managed SDK failure
finishes its exact pending identity and retires the local processor on the UI
queue, then preserves Scene's existing fatal job failure policy.

Only the drained VST-removal reset makes a bounded final note/pedal release
attempt before removing destinations. Ordinary reset retains existing deferred
release retries on resume. Plugin destruction remains on the UI destroy queue
once all published-state/editor pins have been released. No reset preparation,
slot allocation, SDK lifecycle call or plugin retirement runs on the callback.

### Performance control recording

MIDI ingress stamps physical CCs before channel remapping and forks reserved
events into one bounded ring per port. Ctrl+W prepares eligible CCs per port
off the callback. The first new input claims capture across devices. Its
initial movement stays out of instrument and recording input. The UI submits
the rig edit and input acknowledgement commits the binding. Fixed Station
groups use one movement ticket per Station for independent recording clocks.
Scene serializes target resolution,
gesture ownership, lane writes and immutable route publication. An audio block
acknowledges opaque movement tickets through a single-producer receipt queue.
The acknowledgement time is the gain edge frame or the final frame of the
parameter block. The callback never edits curves or transfers owning handles.
Each movement pins its own timing by exact ticket in 2,048 slots. A stale
or overwritten receipt cannot borrow a different Take. On port overflow the FIFO drops the newest event and reports the loss.
Reserved absolute controls additionally retain their last position per route
revision for live pickup at the next pump, without an Insert ticket. Relative
deltas and unregistered controls have no synthetic recovery. Per plug-in, up to 64 distinct pending
native parameters coalesce to their last values. A full set rejects new
destinations. Send edges keep separate timestamps. Overflow retains the
latest live gain without recording a synthetic point.
Station sends use step playback with the same smoothing as live input.

JAM 1.2.0 stores sparse performanceFx bindings and owner gains. Native MIDI 0.6
carries explicit scope tags and native parameter identity for performance
curves. Saves without extended targets retain 0.5 sidecars. Legacy CC lanes
still dispatch independently of connected controllers.

### Master and shared return

AudioHost starts both rack snapshots before rendering Stations. After export
it taps the combined DAC 1/2 monitor pair once with a shared send envelope,
adds that pair to the dry program, finishes FX A, then processes Master on the combined pair. Each rack owns
a fixed planar scratch pair and a bounded, preallocated alignment history.
Master uses the shared performance automation snapshot even with FX A empty.
An ordinary bypass keeps the insert running with its matched dry line ready.
The callback adopts valid reported latency changes before that block's playback
and capture consumers read the program delay. History is reserved even at zero
latency, bounded by the existing half-second, sample and memory budgets. Dry
stems and click crossfade between delay taps over 5 ms; wet audio is primed and
faded back in. A latency notification during processing discards that wet block
and retries at the next boundary without changing the user's bypass setting.
Invalid formats and out-of-budget delays still quarantine the live rack.
Only a drained writer may reclaim history or rebuild stream geometry.
The shared 32 MiB history budget covers both dry and click rings, including
their extra frames. Live delay changes must fit the capacity reserved for
each rack. A drained edit can repartition the budget. During JAM load a
rack rejected by the negotiated device format keeps its saved slots for
repair and playback can proceed without it. Later Settings changes retain
the existing rollback path to preserve unsaved edits.
JAM 1.2 stores the optional `performanceFx.master` object with `enabled`
and ordered `slots`. The MIDI sidecar preserves a distinct `master` scope.
The JAM's `masterOutputGain` stores the final output fader (linear 0–1),
independently of rack enable. Older files default to unity. Loading seeds
both the gain and its callback ramp before audio starts.

### Isolated child sends

A Station and each independently rendered Take share one auxiliary sum
among their children. The mixer copies the existing post-fade sample into
that sum only for an active send. Its parent consumes the sum at the normal
fader, using the exact gain curve. No child or instrument is rendered twice.
The writer reserves one block plus the missing parent delay per actual
bus channel. At stereo width with 128 frames of parent time this costs
2 × (4096 + 128) × 4 = 33,792 bytes of sample storage. The process budget
is 64 MiB including retired histories. Exhaustion parks the affected isolated
path. Discontinuities invalidate old delay contents in constant time per bus.

### Pending performance edits

The single editor producer coalesces offset-zero VST3 changes by native
parameter ID. The callback keeps up to 256 distinct editor values for retry
if processing fails. It stages those values before the current performance
movement and only acknowledges a movement after successful processing.
A lane binding revision prevents an old render view from applying a reused
lane's new points. Map refresh invalidates the old parameter index under
exclusive access and signals the Scene to rebuild after release.

Save refuses pending performance controls and unprocessed global editor
edits. Resume processing before saving a paused edit. Repeated Loop wires that overwrite an earlier mix
suspend isolated Loop sends on that Take.
