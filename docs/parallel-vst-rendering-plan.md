# Plan: Parallel VST rendering

**Branch:** `codex/parallel-vst-rendering`
**Worktree:** `C:\Users\matto\.codex\worktrees\parallel-vst-rendering\Jamma`

## Goal

Reduce sustained callback work at 64 frames for sessions with independent, expensive VST instruments, while preserving the sound, MIDI behavior, recording alignment, live monitoring latency, and bounded real-time behavior. The motivating measurements are in [audio-investigation-learnings.md](audio-investigation-learnings.md): two Serum instances accounted for 44% of measured callback work, Kontakt 16%, and bypassing two instruments reduced overruns sharply. Those bypasses change the performance; they identify candidate cost, not a valid acceptance result. The observed overload also occurred without saving, so this is a callback capacity investigation rather than a Save-specific fix.

## Current constraints and ownership

- `AudioHost::AdvanceBlock` walks stations serially and performs substantial shared block setup, capture, monitoring, remote handling, final mixing, and boundary acknowledgements.
- `Station::WriteBlock` is not just a VST call. It advances takes, delivers MIDI, renders transient and station rack groups, processes the MIDI chain (including generated MIDI routing), applies automation, and writes routed audio into shared sinks.
- `VstChain::ProcessRackImpl` processes plugins in order. That order carries audio effects dependencies and generated MIDI source-to-destination dependencies. A plugin instance also has mutable process state, so one instance must never be processed concurrently with itself.
- The engine uses immutable audio snapshots for lifetime and topology publication. A snapshot lease does not make mutable processor state thread-safe. VST editor, SDK lifecycle, and destruction ownership must continue to follow the existing rack lifecycle.
- The callback must remain allocation-free, exception-free, lock-free, and nonblocking. The session notes explicitly require no wait on the audio thread. A normal fork/join barrier in the callback violates that requirement. Returning before workers finish would instead produce incomplete audio unless the architecture accepts an explicit pipeline latency and handles capture/playback alignment throughout the graph.

## Recommendation

Treat this as a measured architecture change, not as a thread-pool retrofit. First build an offline partition and cost model from the current workload. Then prototype a bounded, preallocated render graph in an isolated branch experiment only if its completion model can meet all of these conditions:

1. The device callback never waits, spins on worker completion, takes a lock, allocates, or calls plugin SDK lifecycle functions.
2. Every output block is complete and deterministic at the device deadline; overload behavior is defined and observable rather than silently mixing stale or partial buffers.
3. A plugin instance has one processing owner. Serial plugin order and dependent MIDI routing remain intact. Only proven independent chains may overlap.
4. Shared station/channel sinks are not concurrently mutated. Workers write to preallocated, per-task buffers; a single defined reduction performs deterministic mixing.
5. Transport advancement, recording/capture boundaries, monitoring, MIDI ingress and delivery, automation, and `EndMultiPlay` happen exactly once at their current logical block boundary.
6. Any pipeline depth or added latency is explicit, bounded, reported to the existing latency-compensation model, and accepted against a direct-monitoring loopback measurement.
7. Worker scheduling, overload recovery, shutdown, topology replacement, and plugin retirement have bounded protocols that preserve the existing snapshot and rack lifecycle guarantees.

If these cannot be met together, do not ship worker-based parallel rendering. Prefer targeted optimization of the measured VST dispatch and routing cost, supported buffer sizes, and/or an explicit user-selectable quality/latency mode rather than claiming transparent parallelism.

## Candidate designs to evaluate

### A. Callback fork/join

Dispatch independent chains to a fixed pool and join before mixing. This has the simplest same-block semantics, but a join or completion spin on the callback is still waiting and worker scheduling jitter enters the deadline. Reject it for production under the current no-wait rule. It may be used only as an offline upper-bound benchmark, clearly isolated from production code.

### B. Asynchronous block pipeline

Workers process a future block while the device consumes a completed prior block. This can remove callback waiting, but it adds at least one block of render latency and requires a full model for input-to-output alignment, MIDI event timing, loop capture, monitoring, transport discontinuities, stop/start, and remote audio. Evaluate only if that added latency is acceptable and can be incorporated consistently into device latency and monitoring compensation. A missed worker deadline must have a defined bounded response.

### C. Independent instrument lanes with ordered reduction

Prepare independent instrument chains off the callback, render each into its own preallocated lane, then sum lanes in a fixed order. Preserve serial order within each chain and any MIDI dependency edges. This is the most promising partition if the engine adopts a valid nonblocking completion/pipeline model; it does not by itself solve worker scheduling or completion.

### D. Optimize before parallelizing

Use the detailed trace and profiling to find non-plugin overhead inside VST dispatch, MIDI route invalidation, generated-event merge, scratch copies, or per-plugin host work. Optimize only measured costs, then repeat the same full-session control. This may preserve callback ownership and latency with lower architectural risk, but the existing withdrawn MIDI micro-optimizations show that plausible changes need matched trials.

## Work phases

### 1. Baseline and partition inventory

- Rebuild a clean, reproducible baseline from the feature branch without diagnostic wrappers, using the affected session and documented Focusrite 64-frame setup.
- Capture audible output independently and collect callback timing plus a Windows scheduling trace over stable playback.
- Attribute block cost by station, take, rack group, chain, and plugin, separating host overhead from plugin time and setup effects.
- Record the dependency graph: audio serial edges, generated MIDI edges, shared routing/sink writes, automation targets, and state touched once per block.
- Repeat selected runs at 128/256/512 frames to characterize deadline sensitivity without treating a larger buffer as the fix.

**Exit:** repeated baseline demonstrates sustained overload at 64 frames with audible impact, and the expensive work/dependency edges are identified. If not, return to dropout diagnosis rather than building parallel infrastructure.

### 2. Feasibility and latency budget

- Calculate worst-case available worker time including dispatch, wakeup, scheduling, processing, completion publication, deterministic reduction, and device margin.
- Verify plugin threading assumptions from hosting contracts and observed behavior; default to one owner thread per instance and no concurrent SDK calls on one instance.
- Model a missed worker block, worker restart, callback size/rate change, device stop/start, session replacement, and plugin removal while tasks are in flight.
- Quantify pipeline latency in frames and milliseconds at supported rates/block sizes. Measure direct input monitoring and recorded alignment end to end.
- Decide whether any candidate is feasible without a callback wait. Document the explicit latency and overload semantics before implementation.

**Exit:** written decision on whether an asynchronous prototype is viable under the no-wait rule. If it needs a callback barrier or unpredictable latency, stop the parallel path.

### 3. Isolated prototype and invariants

- Prototype only a small number of independent instrument lanes with fixed-capacity buffers, precomputed task descriptors, and explicit ownership. Do not parallelize station traversal wholesale.
- Keep each VST chain sequential. Keep generated MIDI dependencies ordered; route events through bounded, preallocated storage with stable ordering.
- Keep callback-owned transport/capture transitions and all shared sink reduction single-owner. Never let two workers write the same channel buffer.
- Use bounded publications and a defined stale/missed-work response; do not add unbounded queues, callback waits, fallback plugin execution on the callback, or plugin destruction on workers.
- Pin all task inputs/topology for task lifetime using a deliberate ownership model compatible with `PublishedAudioSnapshot`; snapshot lifetime alone does not protect mutable processor state.
- Add counters off-thread for dispatch, completion, late/missed blocks, queue saturation, lane utilization, and fallback/silence decisions. Do not log per block.

**Exit:** deterministic offline comparisons pass for audio, MIDI notes/controllers/pedals, automation, transport discontinuities, capture boundaries, topology changes, and overload handling. Real-time review confirms no forbidden operations in callback-owned code.

### 4. Controlled live evaluation

- Compare baseline and prototype using the exact same session, audible plugins, routing, input/output setup, and repeated playback intervals.
- Run at original 64-frame settings, then larger blocks only for diagnostic comparison. Alternate conditions to limit drift.
- Measure callback work distribution and overruns, independently recorded audible breaks, MIDI correctness, output differences, direct-monitoring latency, and CPU scheduling/worker wakeups.
- Include session replacement, VST rack edits/removal, stop/start, and device restart to exercise publication and retirement safety.
- Remove the prototype and repeat baseline where practical to check that environment drift did not explain the result.

**Exit:** benefit repeats with the full audible workload, no regressions in MIDI/audio/alignment/latency, and missed-work behavior remains bounded and observable.

### 5. Production decision and acceptance

Proceed only if the same-block output is complete with no callback wait, or an explicitly approved and compensated pipeline latency is acceptable across recording and monitoring. Require three repeated five-minute runs at 64 frames with the full affected session and normal sync activity, including independent audio capture. Target zero unintended audible breaks and no excess deadline failures against clean playback; report work-time p50/p99/max, breaks per minute, longest break, latency, missed blocks, and retained trace references. Test with instrumentation disabled as well.

If parallel rendering fails the constraints or does not reproduce its benefit, close the experiment with the evidence and pursue the measured serial hot spot. Do not merge a design that merely improves average callback time while worsening tail latency or adding unaccounted monitoring delay.

## Test plan for an implementation

- Hermetic native tests for task graph validation, dependency ordering, deterministic reduction, buffer ownership, bounded queue saturation, generation changes, and missed/late completion policy.
- Golden block comparisons for audio and exact MIDI event ordering/state across serial and prototype render paths.
- Stress lifecycle tests for stop/start, scene/rack replacement, device format changes, and worker shutdown while published snapshots are retired.
- Manual callback checklist against `doc/realtime-audio.md`, plus measured target-machine dispatch/wakeup overhead and end-to-end loopback latency.
- Keep performance acceptance as repeatable measurement artifacts; unit tests cannot establish real-time scheduling or audible dropout behavior.

## Source references

- [Dropout investigation and measurements](audio-investigation-learnings.md)
- [AudioHost block sequencing](../JammaLib/src/audio/AudioHost.cpp) (`AdvanceBlock`, especially station capture and render loops)
- [Station render and MIDI setup](../JammaLib/src/engine/Station.cpp) (`WriteBlock`, `_DeliverMidiBlock`)
- [VST chain ordering and generated MIDI](../JammaLib/src/vst/VstChain.cpp) (`ProcessRackImpl`)
- [Core ownership language](../doc/glossary.md)
- [Real-time callback and snapshot rules](../doc/realtime-audio.md)
- [Loop timing and NINJAM invariants](../doc/loop-alignment-and-ninjam-sync.md)
