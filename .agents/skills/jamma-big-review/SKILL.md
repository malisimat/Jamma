---
name: jamma-big-review
description: Run a broad, independent adversarial review of Jamma, reconcile findings into a dependency-ordered plan, and support resumable implementation when requested. Use for a comprehensive codebase review rather than a routine diff review.
---

# Jamma big review

Pull Jamma apart from different angles, then turn evidence into one actionable plan. Challenge assumptions and trace actual behavior; do not manufacture findings to fill a quota. Review and plan by default; execute fixes when the user's request authorizes implementation.

## Scope and durable state

Read `AGENTS.md` and `doc/glossary.md`; follow their ownership, real-time, build, and test guidance. Review first-party Jamma, JammaLib, native tests, and relevant integration/build code. Inspect vendored code only as needed to understand a first-party issue. Honour narrower user scope; otherwise examine the codebase, not just the current diff.

Verify the selected Jamma checkout. Record branch, full HEAD, scope, and pre-existing staged/unstaged/untracked work, with patch fingerprints when included. For branch/merge reviews also pin the target SHA, merge-base, and exact comparison; flag stale local refs rather than silently fetching or switching branches. Keep resumable artifacts in `doc/reviews/<run-id>/` (reuse the run on resume):

- `status.md`: baseline, lens/agent assignments, coverage gaps, report paths, current stage, completed/outstanding work, blockers, next action, and commit IDs.
- `findings/`: independent lens reports with stable finding IDs and their eventual dispositions.
- `plan.md`: reconciled findings and dependency-ordered stages, including actual scope/authorization decisions, verification commands/results, and unresolved review feedback.
- `brief.md`: final behavior/architecture summary, reviewed revision/scope, finding dispositions, commits, verification and independent-review status, remaining risks/gaps, and exact next actions.

Only the orchestrator edits canonical shared records; agents write unique reports/review attempts. Preserve superseded evidence and decision history. Keep secrets, raw sessions, and bulky logs out of committed notes. Persist reports as agents finish and checkpoint each completed assignment, material decision, or verified step. On resume, read the artifacts, compare the current tree and any pinned target with the baseline, and revalidate affected evidence rather than restarting or trusting stale conclusions.

## Agent roles

The orchestrator owns scope, synthesis, dependencies, integration, and status. Use separate small **luna** agents for bounded code research/summarisation, **sol** agents for adversarial review, and separate **sol** agents for implementation. Reviewers must be independent of the implementer they review. Give agents relevant repo guidance, scope, baseline, assigned lens/task, and expected evidence; research summaries cite files and lines.

Use the explicit lenses below as minimum coverage, not a fixed agent quota. Assign independent sol reviewers bounded questions and concrete subsystems/call paths; split broad lenses into additional assignments where needed. Run reviewers in waves within harness concurrency limits, reserving an orchestrator slot. Preserve distinct conclusions and coverage status for every lens, even when closely related lenses share an assignment. Release completed agents before scheduling more. Research scouts help navigation; reviewers inspect primary code rather than treating summaries as proof.

Use available model selectors for luna/sol. If those models or delegation are unavailable, report the limitation and record any substitute; never silently relabel a model or claim agents ran. Preserve role separation and the full lens coverage wherever the harness permits it.

## Explicit review lenses

1. **Scope and intent:** inventory code/assets/project changes, intended behavior, entry points, and relevant unchanged neighbors; identify coverage gaps.
2. **Responsibility boundaries:** shell versus JammaLib; Scene, AudioHost, Timer, Quantiser, NINJAM, and Station -> LoopTake -> Loop ownership.
3. **C++ conventions and safety:** repository idioms, value/const semantics, RAII, bounds, invalidation, aliasing, initialization, and undefined behavior.
4. **Vocabulary and contracts:** glossary fidelity; distinguish authority, observations, desired/applied state, clocks, units, continuity, and per-entity cursors.
5. **History and abandoned experiments:** use commits to explain intent, reversals, and residue; distinguish historical inference from current evidence.
6. **Dead and obsolete code:** trace callers, registrations, assets, tests, and build membership before proposing deletion; distinguish dormant from unused.
7. **Threads and publication:** readers/writers/owners, snapshots/mailboxes, atomic ordering, coherent state, races, lock ordering, deadlocks, and liveness.
8. **Real-time safety and capacity:** trace callback callees/destructors for allocation/reclamation, waits, exceptions, logging, I/O, unbounded work, saturation, and worst-case fan-out.
9. **Timing and musical behavior:** latency, variable blocks/rates, transport/quantisation, unequal loop lengths/offsets/anchors, NINJAM join/follow/reconnect, and NoSync.
10. **State machines and recovery:** recording/playback/overdub/punch/ditch/undo, initialization, cancellation, reset, device loss, retry, and partial failure.
11. **Numerics:** units, sign, rounding, overflow, long sessions, zero/non-finite values, sample-rate conversion, wraparound, and fractional progress.
12. **Lifetimes and resources:** publication/retirement, dangling references, buffers, jobs, callbacks, handles, editor/plugin teardown, and shutdown ordering.
13. **Simplicity, deep modules, and reuse:** file/function cohesion and size, duplication, dependencies/cycles, leaked internals, pass-through APIs, and concrete smaller alternatives.
14. **Tests and testability:** behavioral coverage, realistic seams, boundary/failure interactions, meaningful assertions, determinism, registration, and bounded test-owned state.
15. **Documentation and usability:** truthful docs/comments/UI text, live-performance control semantics, accidental destructive actions, feedback, and accessibility.
16. **Persistence and compatibility:** jam/rig/config round trips, defaults, versions, API/ABI contracts, downgrade loss, partial writes, recovery, VST state, mappings, and preservation of user material.
17. **Diagnostics:** useful off-callback observability, failure/rejection identities, diagnostic volume/privacy, stale debug code, and actionable errors.
18. **Defensive security and input robustness:** untrusted files/network/device/plugin inputs, bounds/resource caps, paths, malformed data, amplification, and secrets.
19. **Performance and memory:** CPU scaling, repeated work, cache behavior, copying, buffer capacity/retention, and allocation churn; justify claims with workloads or explicit cost assumptions.
20. **Audio, MIDI, and plugin integration:** routing/mixing/gain/fades/clipping, event ordering/timestamps, note lifecycle, automation origins, VST2/VST3 buffers/state, and failure containment.
21. **Graphics and input integration:** OpenGL context/resource/thread ownership, render state/frame time, keyboard/touch/MIDI/serial mappings, lost/duplicate actions, and dispatch ownership.
22. **Build and dependency integration:** project/filter consistency, configurations, linkage, SDK/dependency assumptions, resources/generated output, and reproducibility.

Each reviewer returns concrete findings with revision and file:line evidence, trigger/scenario, consequence, counter-evidence, severity, confidence, proposed remedy, and practical verification. Distinguish confirmed defects, hypotheses needing research, and optional improvements. Record inspected scope and coverage gaps; a clean lens is valid. Review independently before reconciling so agents do not merely echo each other.

## One dependency-ordered plan

Check consequential claims against primary code, use small research agents to resolve unknowns, deduplicate root causes, and settle contradictory remedies explicitly. Preserve rejected/deferred findings with reasons. Trace cross-feature seams independently: competing writers, ordering, reset/reconnect, shared capacities, persistence, and fixture assumptions. Prefer deletion, existing-owner reuse, or a concrete simpler alternative before new abstractions; speculative aesthetics are not mandatory refactors.

Order stages by dependencies, prioritising correctness, data loss, and real-time hazards while accounting for prerequisites. Each actionable item needs finding IDs, intended outcome, affected ownership/files, dependencies, implementation/review assignments, verification and acceptance criteria, rollback/commit boundaries, and status. Identify safe parallel work and serialize overlapping edits. Mark hardware/manual checks and missing tooling as outstanding rather than implying verification.

Specify each step's agent flow: small luna research as needed -> sol implementation -> separate sol review and verification -> corrections and re-review until accepted -> focused commit. Include stage integration checks and a final reconciliation of all lens reports against completed, deferred, and outstanding work. Present the plan and material uncertainties; continue execution when already authorized.

## Execution and resumption

Make routine decisions independently within the agreed scope. Give implementers bounded tasks and clear file ownership; use fresh research/review agents where independence or context benefits. Serialize overlapping writes and builds in a shared checkout. Reviewers inspect the exact patch and primary source independently of implementation summaries. Before committing each step, satisfy acceptance criteria, resolve actionable review feedback, and run applicable repository checks. Commit only verified task changes, without sweeping in pre-existing user edits. Record the commit and evidence immediately. Use disposable, test-owned sessions/files for runtime checks and preserve existing user sessions. Tie each check to the command, result, inspected source/patch, and actual binary/test identity. Distinguish build, executed native tests, runtime observation, and hardware checks; a green scanner or build does not establish race freedom or callback safety.

Repeat implementation/review as needed. If missing tooling, a failing prerequisite, or an out-of-scope decision blocks progress, checkpoint the exact blocker and next action, continue independent work, and surface only what needs user input. Never mark blocked or unverified work complete. Leave enough durable state for another orchestrator to resume after interruption. Finish with combined integration checks and a cross-feature review at the final revision. State whether the reviewed scope is ready, needs changes, or is incomplete due to named gaps; only call risks accepted when an actual user decision supports it. Review readiness does not authorize merging or publishing.

## Complementary repo guidance

- Follow `doc/realtime-audio.md` for cross-thread changes and callback regression checks.
- Read `doc/loop-alignment-and-ninjam-sync.md` for local phase, NINJAM timing, tempo joins, or remote-follow work.
- Follow `doc/build.md` and local `.vscode/tasks.json` for actual build/test commands.
- Use [jamma-tree](../jamma-tree/SKILL.md) when a separate Jamma feature worktree is requested or appropriate; preserve the user's uncommitted baseline.
