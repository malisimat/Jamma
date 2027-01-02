#pragma once

#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../graphics/MidiModel.h"
#include "../../include/Constants.h"
#include "MidiEvent.h"
#include "MidiArp.h"
#include "MidiQuantisation.h"
#include "../base/PublishedAudioSnapshot.h"
#include "../audio/PlaybackRate.h"

namespace vst
{
	class IVstPlugin;
}

namespace midi
{
	using namespace graphics;

	// Transient articulation provenance; never serialized or encoded in MIDI flags.
	// Sample mapping stays with MidiIndexedOutputSink; delivery adjusts only endpoint deltas.
	struct MidiVoiceEvent
	{
		std::uint64_t Token = 0u;
		std::uint32_t Start = 0u, Duration = 0u, LoopLength = 0u;
        double SourceFrameResidual = 0.0;
		bool PreserveControllerOrder = false;
		bool PairedPedalRelease = false; // Release only routes which accepted the preceding down.
		bool OrderedRelease = false; // Keep after its attack if both map to one device frame.
		bool RestoringController = false;
		bool PedalTail = false; // Synthetic on/off for a key already released under sustain.
		bool RouteAttack = false; // Delayed refusal belongs to this binding only.
		bool RestoredAtCursor = false; // Skip only routes that already chased this assignment.
	};

	// Sink for MIDI playback. Implementations should not allocate or block.
	class IMidiSink
	{
	public:
		virtual ~IMidiSink() = default;
		virtual bool BeginRouteChase() noexcept { return false; }
		virtual void FinishRouteChase() noexcept {}
		virtual void OnEvent(const MidiEvent& ev) noexcept = 0;
		virtual bool TryOnEvent(const MidiEvent& ev) noexcept
		{
			OnEvent(ev);
			return true;
		}
		virtual bool TryOnVoiceEvent(const MidiEvent& ev, const MidiVoiceEvent&) noexcept
		{ return TryOnEvent(ev); }
	};

	class IMidiOutputSink
	{
	public:
		virtual ~IMidiOutputSink() = default;
		virtual bool HandlesAudition() const noexcept { return false; }
		virtual bool BeginRouteChase(unsigned int) noexcept { return false; }
		virtual void FinishRouteChase() noexcept {}
		virtual void OnEvent(unsigned int outputIndex, const MidiEvent& ev) noexcept = 0;
		virtual bool TryOnEvent(unsigned int outputIndex, const MidiEvent& ev) noexcept
		{
			OnEvent(outputIndex, ev);
			return true;
		}
		virtual bool TryOnVoiceEvent(unsigned int outputIndex, const MidiEvent& ev, const MidiVoiceEvent&) noexcept
		{ return TryOnEvent(outputIndex, ev); }
	};


	enum class MidiLoopState : std::uint8_t
	{
		Empty,
		Recording,

		Playing
	};

	// Non-callback persistence metadata. Scene serializes writes with wire/bind,
	// dispatch construction and paused export. IDs remain valid after removal;
	// an unavailable target must never be reinterpreted as its compacted index.
	struct AutomationTargetIdentity
	{
		std::string Scope;
		std::string PluginId;
		unsigned int PluginIndex = 0u;
		unsigned int LoopIndex = 0u;
		std::string Class, Name;
		unsigned int NativeId = 0;
	};

	// Metadata describing how a CC controller is wired to a hosted plugin
	// parameter for one automation lane.
	struct AutomationMapping
	{
		// Active, Channel, and CC must be read atomically together on the MIDI
		// thread (CC matching) while written together on the UI thread (wire key).
		// Pack all three into one uint32_t so a reader always sees a consistent
		// triple. Encoding: bit 16 = Active, bits [15:8] = Channel, bits [7:0] = CC.
		std::atomic<std::uint32_t> MatchKey{ 0u };

		// Written and read on the non-audio thread only (_RebuildAutomationDispatch
		// and the wire/delete key handlers). No atomic needed.
		vst::IVstPlugin* TargetPlugin{ nullptr };
		unsigned int     TargetParameterIndex{ 0u };
		AutomationTargetIdentity SavedTarget;

		static constexpr std::uint32_t kInactive = 0u;

		static constexpr std::uint32_t MakeMatchKey(std::uint8_t ch, std::uint8_t cc) noexcept
		{
			return (1u << 16) | (static_cast<std::uint32_t>(ch) << 8) | static_cast<std::uint32_t>(cc);
		}

		// Match key for a lane wired directly from a plugin editor drag (no CC
		// source). Active so it renders and plays back, but uses out-of-range
		// channel/CC sentinels (0xFF) that no real incoming CC can ever match, so
		// live CC recording never writes into an editor-driven lane.
		static constexpr std::uint32_t MakeEditorMatchKey() noexcept
		{
			return MakeMatchKey(0xFFu, 0xFFu);
		}

		bool IsActive() const noexcept
		{
			return ((MatchKey.load(std::memory_order_relaxed) >> 16) & 1u) != 0u;
		}
		std::uint8_t GetChannel() const noexcept
		{
			return static_cast<std::uint8_t>(MatchKey.load(std::memory_order_relaxed) >> 8);
		}
		std::uint8_t GetCC() const noexcept
		{
			return static_cast<std::uint8_t>(MatchKey.load(std::memory_order_relaxed));
		}
	};

	// One self-contained automation lane: its CC->parameter mapping plus its own
	// sparse control-point buffer recorded along the loop timeline.
	struct AutomationLane
	{
		// Keep the storage aligned with the renderer's uniform cap so recording and
		// display stay bounded by the same predictable limit.
		static constexpr std::size_t MaxPoints = 512u;

		// A retired route must not read a reused slot's new point set.
		std::atomic<std::uint64_t> Binding{0};
		AutomationMapping Mapping;
		// Serialized point/mapping writers only. Never dereference stale UI observers.
		void ResolveTarget(const std::shared_ptr<vst::IVstPlugin>& plugin);
		void Changed() noexcept;
		std::weak_ptr<vst::IVstPlugin> ResolvedTarget;
		unsigned int ResolvedParameter = 0u;
		bool Rebound = false;
		std::uint64_t Gesture = 0;
		double LastFrame = 0;
		struct PointSet
		{
			std::array<std::pair<float, float>, MaxPoints> Points{}; // (frac, value)
			std::size_t PointCount = 0u;

			void Insert(float frac, float value, float sampleRate, std::uint32_t loopLengthSamps) noexcept;

		private:
			static float MsToLoopFrac(float ms, float sampleRate, std::uint32_t loopLengthSamps) noexcept;
			static bool FracIsAheadWithin(float candidateFrac, float startFrac, float windowFrac) noexcept;
		};
		// MIDI/UI writers publish immutable point sets. Audio borrows without
		// shared ownership; render/export use the off-callback owning load.
		base::PublishedAudioSnapshot<const PointSet> PublishedPoints;

		struct OverwriteWindow
		{
			float EndFrac;
			bool Wraps;
			bool FullLoop;
		};

		// Serialized non-audio writer. A failed edit or clear keeps the last publication.
		void Edit(float frac, float value, float sampleRate, std::uint32_t loopLengthSamps,
			std::optional<OverwriteWindow> window = std::nullopt) noexcept;
		bool ClearPoints() noexcept;
		// Performance recording preserves distinct adjacent frames, unlike
		// the editor's merge window. Only replace the performed interval.
		std::shared_ptr<const PointSet> StageFrame(double frame, unsigned length, float value, std::optional<double> previous) const;
		bool RecordFrame(double frame, unsigned length, float value, std::optional<double> previous);

		// Advances the cursor within a single borrowed point set. Empty lanes
		// yield zero. A failed bounded borrow leaves the cursor and parameter alone.
		std::optional<float> ValueAtCursor(double frac, std::uint16_t& cursorIdx) const noexcept;
	};

	// In-memory MIDI loop. Records sample-offset-stamped events relative to the
	// start of the loop, then plays them back through an IMidiSink with stable
	// sample-relative timing across arbitrary block boundaries.
	//
	// Real-time invariants:
	//   - All storage is preallocated. RecordEvent / ReadBlock perform no heap allocation.
	//   - When event capacity is reached during recording, further events are dropped
	//     (Drop-newest; the recorded loop is what it is).
	//   - Loop wrap releases unmerged held notes; merged attacks continue until
	//     a played release or an explicit full flush.
	class MidiLoop
	{
	public:
		static constexpr std::size_t DefaultCapacity = 4096;
		static constexpr std::size_t TotalNoteSlots = 16u * 128u; // channel * note
		using VoiceToken = std::uint64_t;
		using VoiceTokens = std::array<VoiceToken, DefaultCapacity>;
		static constexpr std::size_t MaxAutomationLanes = 8u;
		struct AutomationLaneExport
		{
			std::uint32_t MatchKey = AutomationMapping::kInactive;
			unsigned int TargetParameterIndex = 0u;
			// Export uses this runtime identity to resolve the saved owner scope
			// and plugin index. Restore resolves from SavedTarget after racks load.
			const vst::IVstPlugin* TargetPlugin = nullptr;
			AutomationTargetIdentity SavedTarget;
			std::array<std::pair<float, float>, AutomationLane::MaxPoints> Points{};
			std::size_t PointCount = 0u;
		};

		// Fixed-size transfer object for the lossless native MIDI sidecar.  It is
		// intentionally bounded by the runtime capacities so malformed input cannot
		// request additional event or automation storage during restoration.
		struct QuantisationOverride
		{
			std::optional<bool> Enabled;
			std::optional<MidiQuantisationFraction> Fraction;
			std::optional<std::int32_t> PhaseOffsetSamps;
		};

		struct ExportState
		{
			QuantisationOverride LoopQuantisation;
			std::array<MidiEvent, DefaultCapacity> Events{};
			std::size_t EventCount = 0u;
			std::uint32_t LoopLengthSamps = 0u;
			std::uint32_t AutomationGlobalSampleOrigin = 0u;
			std::array<AutomationLaneExport, MaxAutomationLanes> AutomationLanes{};
		};

	public:
		struct EditState
		{
			std::uint32_t SeamMergeWindowSamps = 0u;
			std::array<MidiEvent, DefaultCapacity> Events{};
			VoiceTokens Tokens{}; // Transient NoteOn identity; never exported as MIDI bytes.
			std::size_t EventCount = 0u;
			std::uint32_t LoopLengthSamps = 0u;
			std::uint64_t Revision = 0u;
			std::uint64_t SourceRevision = 0u;
			MidiQuantisationSettings Quantisation{};
			std::uint64_t QuantisationTransportStartSamps = 0u;
		};

		struct ProjectedNote
		{
			MidiNote Note;
			std::size_t On, Off;
			bool Ambiguous = false;
		};

	private:
		// Persisted identity for a finite note crossing content zero. Quantisation
		// remains enabled because this is separate from MidiEvent::ExactTiming.
		static constexpr std::uint8_t TriggerSeamEndpoint = MidiEvent::TriggerSeamEndpoint;
		struct ChaseState
		{
			std::bitset<TotalNoteSlots> Held;
			std::bitset<TotalNoteSlots> Continuing;
			std::bitset<TotalNoteSlots> MergedContinuing;
			std::array<std::optional<std::uint8_t>, 16> Sustain{};
			bool HasPedal = false;
			std::array<std::bitset<128>, 16> Sustained;
			std::array<std::uint8_t, TotalNoteSlots> Velocity{};
			std::array<std::uint8_t, TotalNoteSlots> Flags{};
			std::array<std::uint16_t, TotalNoteSlots> ContinuationRoot{};
			std::array<std::uint16_t, TotalNoteSlots> Owner{};
		};

		enum class PublicationKind { Recovery, EditorEdit, RestoreGrid };
		struct VoiceOwner
		{
			std::uint32_t Start = 0u, Duration = 0u;
			std::uint16_t SourceOn = 0u;
			std::uint8_t RawKind = 0u, PlaybackKind = 0u, ReleaseVelocity = 0u;
			bool Ambiguous = false;
		};
		struct SourceVoice
		{
			std::uint16_t SourceOn, Owner;
			std::uint8_t Channel, Pitch;
			bool Ambiguous;
		};
		struct PlaybackSnapshot
		{
			// Dry source and editor indices remain on the outer image. Only the
			// effective reader follows this child, under the same slot lease.
			std::unique_ptr<PlaybackSnapshot> Generated;
			std::optional<ArpPattern> Pattern;
			MidiQuantisationSettings TakeGrid{};
			bool IsArpView = false;
			bool Musical = false;
			std::uint32_t SafeSpan = 0;
			std::array<MidiEvent, DefaultCapacity> Raw{};
			VoiceTokens Tokens{};
			std::array<std::uint16_t, DefaultCapacity> RawOwners{};
			std::array<std::uint16_t, 2u * DefaultCapacity> PlaybackOwners{};
			std::vector<VoiceOwner> Owners; // At most DefaultCapacity + 1, indexed while leased.
			std::vector<SourceVoice> Voices; // At most one per raw NoteOn, owner-prepared.
			std::uint64_t RecoveryEpoch = 0u;
			std::array<MidiEvent, 2u * DefaultCapacity> Quantised{};
			std::array<std::uint8_t, 2u * DefaultCapacity> RawUnmatchedStarts{};
			std::array<std::uint8_t, 2u * DefaultCapacity> QuantisedUnmatchedStarts{};
			std::array<std::uint16_t, 2u * DefaultCapacity> QuantisedContinuationRoots{};
			std::vector<ProjectedNote> Notes; // Owner-prepared drawing and edit identities.
			ChaseState RawChaseHead{};
			ChaseState QuantisedChaseHead{};
			std::size_t EventCount = 0u;
			std::size_t PlaybackEventCount = 0u;
			std::uint32_t SeamMergeWindowSamps = 0u;
			std::uint32_t LoopLengthSamps = 0u;
			std::uint64_t Revision = 0u;
			std::uint64_t SourceRevision = 0u;
			bool HasControllers = false;
			bool QuantisationActive = false;
			// Quantised also holds seam-merged playback when quantisation is off.
			bool PlaybackViewActive = false;
			MidiQuantisationSettings Quantisation{};
			MidiQuantisationSettings PlaybackQuantisation{};
			std::uint64_t QuantisationTransportStartSamps = 0u;
		};

	public:
		explicit MidiLoop(float sampleRate = static_cast<float>(constants::DefaultSampleRate),
			unsigned int midiSeamMergeWindowMs = constants::DefaultMidiSeamMergeWindowMs);
		// Job owner assigns once before stream publication; audio never accesses it.
		const std::string& Id() const noexcept { return _groupId; }
		void SetGroupId(std::string id) { _groupId = std::move(id); }

		bool AuditionExcludedAudio = false; // Audio thread only.
		float AuditionGainAudio = 1.0f; // Shared by all channels of this stream across render publications.
		// State transitions
		void StartRecord() noexcept;
		// Completion owner only, after the final preview reset. Publish the raw
		// replacement and its inherited transform together on first playback.
		void InheritArp(const std::optional<ArpPattern>& value) noexcept
			{ if (State() == MidiLoopState::Recording) _arp = value; }
		// Append an event during recording. `ev.sampleOffset` is the offset (in samples)
		// since StartRecord(). Returns false if capacity was exceeded (event dropped).
		bool RecordEvent(const MidiEvent& ev) noexcept;
		bool MapRecordedCaptureSamples(const audio::PlaybackRateHistory& history,
			std::uint64_t physicalOrigin, const audio::SourcePosition& sourceOrigin, double recordingRate) noexcept;
		// Append an event during non-RT build/finalization flows (for example,
		// MIDI overdub render). Uses the same fixed-capacity drop-newest behavior
		// as RecordEvent.
		bool AppendEventForBuild(const MidiEvent& ev) noexcept;
		// Replace all recorded events with a caller-built set and transition to
		// Playing. If count exceeds capacity, excess tail events are dropped.
		void ReplaceRecordedEvents(const MidiEvent* events,
			std::size_t count,
			std::uint32_t loopLengthSamps);
		// Finalize a caller-built event set that was assembled through
		// AppendEventForBuild.
		void FinalizeOverdubBase(std::uint32_t loopLengthSamps);
		// MIDI owner only, before EndRecord: select physical [0,L), then rotate
		// complete note endpoints into content coordinates. No publication occurs.
		bool NormalizeTriggerCapture(std::uint32_t loopLengthSamps, std::int64_t rotation);
		struct CaptureSeed
		{
			std::bitset<128u> Notes;
			bool PedalUp = false;
		};
		// Capture owner only. Complete the raw boundaries before publishing playback.
		void PrepareRecordedCapture(std::uint32_t length, std::uint8_t channel,
			const CaptureSeed& seed, std::optional<std::int64_t> rotation, bool preserveSeededRetriggers);
		// Finalize the recording with an explicit loop length in samples and transition
		// to Playing. Events whose offset >= loopLengthSamps are kept in storage but will
		// not be emitted (they are outside the playable window).
		// startGlobalSample is the global audio sample at which loop position 0 maps:
		// used by automation dispatch to compute loop-relative fracs correctly.
		void EndRecord(std::uint32_t loopLengthSamps, std::uint32_t startGlobalSample = 0u);
		void Reset() noexcept;
		// Non-RT save/load transfer. Call SnapshotForExport only at an established
		// quiescent scene boundary: event storage has a single MIDI-writer owner.
		// Automation points use immutable published lane views. anchorCorrection is
		// folded into the exported origin so restored takes begin at correction zero.
		bool SnapshotForExport(ExportState& state,
			std::int32_t anchorCorrection = 0) const;
		// Restores raw event order exactly; unlike ReplaceRecordedEvents this does
		// not sort simultaneous events. Runtime plugin pointers are deliberately
		// cleared and must be rebound by the Station after VST resolution.
		bool RestoreFromExport(const ExportState& state);
		// Bind a resolved runtime plugin after restoring a pointer-free lane DTO.
		bool BindAutomationLaneTarget(std::size_t laneIdx,
			vst::IVstPlugin* plugin, const std::string& identity = {});

		// Play any events that fall within [globalSample, globalSample + numSamples).
		// Time mapping: loopOffset = globalSample % LoopLengthSamps().
		// Emitted events' `sampleOffset` is rewritten to the absolute global sample at
		// which the sink should treat them as occurring. If the block crosses a loop
		// boundary, unmerged held notes are flushed at the wrap sample; merged notes continue.
		// Callback owner requests a full voice reset and destination-state chase.
		void RequestRelocationChase() noexcept
			{ _relocationChaseRequested = true; ++_relocationGeneration; }
		std::uint64_t RelocationGenerationAtAudioBoundary() const noexcept
			{ return _relocationGeneration; }
		void ReadBlock(std::uint32_t globalSample,
			std::uint32_t numSamples,
			IMidiSink& sink) noexcept;

		// Accessors
		MidiLoopState State() const noexcept { return _state.load(std::memory_order_acquire); }
		std::size_t EventCount() const noexcept;
		std::uint32_t LoopLengthSamps() const noexcept;
		// UI/job readers use this completion publication instead of reading the
		// callback-owned plain state and length during finalisation or reset.
		std::uint32_t CompletedLengthForEditor() const noexcept
		{
			return _completedLengthForEditor.load(std::memory_order_acquire);
		}
		// Global sample that maps to loop-relative position 0.  Frozen at EndRecord.
		// Use to convert a global sample counter into a loop-relative frac:
		//   frac = (globalSample - AutomationGlobalSampleOrigin() - correction) % loopLen / loopLen
		// where correction is the transport re-anchor delta held externally on LoopTake.
		std::uint32_t AutomationGlobalSampleOrigin() const noexcept { return _automationGlobalSampleOrigin; }
		std::uint64_t DroppedEventCount() const noexcept { return _dropped; }
		std::uint64_t Revision() const noexcept;
		struct PlaybackPublication { std::uint64_t Revision, RecoveryEpoch; };
		// Single audio reader. Keep queued-event invalidation and emission on one image.
		std::uint32_t DeliveryLength() const noexcept;
		enum class GridRead { Active, Committing, ReleaseOnly };
		void BeginDeliveryBlock(GridRead grid = GridRead::Active) noexcept;
		void EndDeliveryBlock() noexcept;
		std::optional<PlaybackPublication> DeliveryState() const noexcept;
		std::optional<PlaybackPublication> PublishedStateAtAudioBoundary() const noexcept;
		// A bounded token lookup into the current leased image. No snapshot pointer escapes.
		bool ReconcileQueuedVoice(MidiVoiceEvent& voice, MidiEvent& event, std::int32_t& endpointDelta) const noexcept;
		// Notes that have been emitted as NoteOn but whose NoteOff has not yet been played.
		// Used by the ditch path to flush stuck notes before the loop is discarded.
		std::bitset<TotalNoteSlots> HeldNotes() const noexcept;
		// Ditch handoff: job side requests callback flush before sampling the held
		// mirror. Any in-flight callback that emits later sees the request at exit.
		void RequestHeldFlush() noexcept { _heldFlushRequested.store(true, std::memory_order_seq_cst); }
		// Callback owner only: cancellation flushes held notes without replaying content.
		void FlushPlaybackHeldNotes(std::uint32_t atGlobalSample, IMidiSink& sink) noexcept;
		bool TryGetEvent(std::size_t index, MidiEvent& ev) const noexcept;
		bool SnapshotForEdit(EditState& state) const noexcept;
		// Owner thread only, serialized by LoopTake::_midiCaptureMutex. A failed
		// publication leaves the completed source and playback unchanged.
		bool PublishEdit(const EditState& state, EditState* accepted = nullptr, std::uint64_t* acceptedRevision = nullptr) noexcept;
		// Job-side diagnostics: read the event currently published for playback.
		bool SetArp(const std::optional<ArpPattern>& pattern);
		std::optional<ArpPattern> Arp() const noexcept;
		std::uint64_t ArpRevision() const noexcept { return _arpRevision.load(); }
		bool ArpTooDense() const noexcept;
		bool PreparationFailed() const noexcept { return _allocationFailed || LastPreparationTooDense(); }
		bool AllocationFailed() const noexcept { return _allocationFailed; }
		bool LastPreparationTooDense() const noexcept { return _arpTooDense.load(); }
		bool ArpRateOverflow() const noexcept { return _arpRateOverflow.load(); }
		bool ArpWaitingForGrid() const noexcept;
		bool HasMusicalAttack() const noexcept;
		bool TryGetPlaybackEvent(std::size_t index, MidiEvent& ev) const noexcept;
		// Off callback, after capture readers stop. Includes the seam chase
		// and explicit releases for an editable, bounded source.
		std::vector<MidiEvent> ProjectPlaybackEvents() const;
		void AttachModel(std::shared_ptr<MidiModel> model) noexcept;
		std::shared_ptr<MidiModel> Model() const noexcept;
		bool UpdateModelFromEvents(std::uint32_t displayLengthSamps = 0u, bool force = false);
		bool QueueModelUpdateFromEvents(std::uint32_t displayLengthSamps = 0u, bool force = false);
		static constexpr std::size_t Capacity() noexcept { return DefaultCapacity; }

		// --- Parameter automation lanes ---
		// At a membership boundary a previously published FX route can still
		// pin this stream. It must stop reading until the new owner republishes.
		void InvalidateAutomationBindings() noexcept
		{
			for (auto& lane : _lanes) ++lane.Binding;
		}
		AutomationLane& GetLane(std::size_t idx) noexcept { return _lanes[idx]; }
		const AutomationLane& GetLane(std::size_t idx) const noexcept { return _lanes[idx]; }

		// Write a control point for lane laneIdx at fractional loop position frac
		// (0..1). Merge a nearby point or insert in order, evicting a point if
		// full. This non-audio writer publishes one immutable copy.
		void SetAutomationValueAtFrac(std::size_t laneIdx, double frac, float value) noexcept;

		// Replace automation in the sample-domain half-open window
		// [startSample, startSample + durationSamples) with a held value, then
		// write that same value again at the window end so playback holds steady
		// until the next control point. Non-RT helper for editor-driven automation.
		void OverwriteAutomationWindow(std::size_t laneIdx,
			std::uint32_t startSample,
			std::uint32_t durationSamples,
			float value) noexcept;

		// Clear a lane's mapping and control points (non-audio thread; delete key).
		void ClearAutomationLane(std::size_t laneIdx) noexcept;

		// Resolve which lane should host editor-driven automation for the given
		// (plugin, parameter) pair. Resolution rule: first an active lane already
		// mapped to that pair (reuse), otherwise the first inactive lane (claim),
		// otherwise std::nullopt (full). Pure query: never mutates a lane. Called on
		// the non-audio (MIDI pump) thread.
		std::optional<std::size_t> ResolveAutomationLaneFor(const vst::IVstPlugin* plugin,
			unsigned int paramIdx) const noexcept;

		// Wire a lane for editor-driven automation (no CC source). Sets the target
		// plugin/parameter and an editor match key. Returns true when the mapping
		// topology actually changed (so the caller can rebuild the audio dispatch),
		// false when the lane was already mapped to the same (plugin, parameter).
		// Non-audio thread only.
		bool WireEditorAutomationLane(std::size_t laneIdx,
			vst::IVstPlugin* plugin,
			unsigned int paramIdx, const std::string& identity = {});

		// Off-callback owner pump: reclaim retired point sets after audio borrows end,
		// including when no further automation edit is published.
		void CollectAutomationPointSnapshots();

		// Non-destructive start-time quantisation. Non-RT publication builds immutable
		// event buffers and publishes a raw pointer for audio-thread readers. Retained
		// buffers are not overwritten or freed until this MidiLoop is destroyed, so
		// ReadBlock never touches shared ownership or dangling storage.
		void CompletePreparedQuantisationOnOwner() noexcept;
		void CancelPreparedQuantisationOnOwner() noexcept;
		bool PrepareQuantisation(const MidiQuantisationSettings& settings,
			std::uint64_t transportStartSamps,
			std::optional<bool> forcedEnabled = std::nullopt);
		void ActivatePreparedQuantisationAtAudioBoundary() noexcept;
		bool PreparedQuantisationReadyAtAudioBoundary() const noexcept;
		bool TryClaimPreparedQuantisationAtAudioBoundary() noexcept;
		void ReleasePreparedQuantisationClaimAtAudioBoundary() noexcept;
		enum class GridUpdate { Interactive, Restore };
		bool SetQuantisation(const MidiQuantisationSettings& settings,
			std::uint64_t transportStartSamps = 0u,
			std::optional<bool> forcedEnabled = std::nullopt, GridUpdate update = GridUpdate::Interactive);
		const QuantisationOverride& GetLoopQuantisationOverride() const noexcept { return _loopQuantisationOverride; }
		// Owner thread only, under the owning take capture mutex. Publishes immediately.
		bool SetLoopQuantisationOverride(const QuantisationOverride& value);
		static MidiQuantisationSettings ResolveQuantisation(const MidiQuantisationSettings& inherited,
			const QuantisationOverride& overrides) noexcept;
		const MidiQuantisationSettings& Quantisation() const noexcept { return _quantisation; }
		void UseTakePhaseTrajectory() noexcept { _takePhaseTrajectory = true; }
		bool IsQuantisationActive() const noexcept;

		// Owner-side format refresh: project automation timing and the optional ms-based
		// seam policy at the current rate, then republish existing playback once.
		// Sample-only updates retain the seam policy; audio reads the prepared snapshot.
		void SetSampleRate(float sampleRate, std::optional<unsigned int> midiSeamMergeWindowMs = std::nullopt) noexcept;
		// Same owner-side view as playback, retaining source indices for editor gestures.
		static std::vector<ProjectedNote> BuildEditorNotes(const EditState& source);

		static constexpr std::size_t NoteSlot(std::uint8_t channel, std::uint8_t note) noexcept
		{
			return (static_cast<std::size_t>(channel & 0x0F) << 7) | (note & 0x7F);
		}

	private:
		bool BuildModelFromEvents(std::uint32_t displayLengthSamps, bool force, bool queueUpdate);
		std::string _groupId;
		void EmitEventsInRange(std::uint32_t lo,
			std::uint32_t hi,
			std::uint32_t globalBase,
			const PlaybackSnapshot& snapshot,
			IMidiSink& sink, bool restoredCursor, bool restoredRoute, std::bitset<16> restoredPedals) noexcept;
		enum class HeldFlushPolicy { All, Seam };
		void RetryPendingReleases(std::uint32_t atGlobalSample, IMidiSink& sink) noexcept;
		void FlushHeldNotes(std::uint32_t atGlobalSample, IMidiSink& sink,
			HeldFlushPolicy policy = HeldFlushPolicy::All) noexcept;
		static constexpr std::uint8_t NaturalContinuation = 1u;
		static constexpr std::uint8_t MergedContinuation = 2u;
		static constexpr std::uint8_t MergedHead = 3u; // Initial head; suppressed only while its merged tail sounds.
		static bool ShouldSuppressContinuedAttack(bool continuing, bool merged,
			std::uint8_t startKind, std::uint16_t soundingRoot, std::uint16_t attackRoot) noexcept;
		static void AdvanceChaseState(ChaseState& state, const MidiEvent& event,
			std::uint8_t startKind, std::uint16_t root, std::uint16_t owner) noexcept;
		static std::size_t ControllerSlot(const MidiEvent& event) noexcept;
		static bool ChaseControllers(std::uint32_t sample, const PlaybackSnapshot& snapshot, IMidiSink& sink) noexcept;
		static void BuildChaseHead(PlaybackSnapshot& snapshot, bool quantised) noexcept;
		bool ChaseAtCursor(std::uint32_t sample, const PlaybackSnapshot& snapshot, IMidiSink& sink,
			std::bitset<16>* routePedals = nullptr, bool pedalOnly = false) noexcept;
		class OwnerPublicationGuard
		{
		public:
			explicit OwnerPublicationGuard(MidiLoop& loop) noexcept : _loop(loop)
				{ _loop.AcquireOwnerPublicationGate(); }
			~OwnerPublicationGuard() { _loop.ReleaseOwnerPublicationGate(); }
			OwnerPublicationGuard(const OwnerPublicationGuard&) = delete;
			OwnerPublicationGuard& operator=(const OwnerPublicationGuard&) = delete;
		private:
			MidiLoop& _loop;
		};
		void AcquireOwnerPublicationGate() noexcept;
		void ReleaseOwnerPublicationGate() noexcept;
		bool PublishCompletedEvents(const MidiEvent* raw, std::size_t count,
			std::uint32_t length, std::uint64_t revision,
			const MidiQuantisationSettings& quantisation,
			std::uint64_t transportStart, bool sourceChanged = true,
			bool inheritActiveGrid = false, bool ownerGateHeld = false,
			PublicationKind kind = PublicationKind::Recovery, const VoiceTokens* tokens = nullptr,
			const MidiQuantisationSettings* takeGrid = nullptr) noexcept;
		// Owner-side completion only. An active callback reader releases its pool
		// slot independently; never call this from an audio callback.
		void PublishCompletionWithRetry(const MidiEvent* raw, std::size_t count,
			std::uint32_t length, std::uint64_t revision) noexcept;
		// Owner-side only: merge overlapping notes from adjacent source repeats.
		static void ClassifyUnmatchedStarts(PlaybackSnapshot& snapshot) noexcept;
		static bool MergePlaybackSeamNotes(PlaybackSnapshot& snapshot);
		void ReconcileHeldVoices(std::uint32_t sample, const PlaybackSnapshot& snapshot, IMidiSink& sink) noexcept;
		const PlaybackSnapshot* _deliveryImage = nullptr;
		unsigned _deliveryDepth = 0;
		std::atomic<bool> _allocationFailed{false};
		std::atomic<bool> _arpTooDense{false}, _arpRateOverflow{false};
		std::atomic<std::uint64_t> _arpRevision{0};
		std::optional<ArpPattern> _arp;
		const PlaybackSnapshot* AcquireDeliveryImage() const noexcept;
		static bool FitsDeliveryBudget(const PlaybackSnapshot& view, std::uint32_t window);
		bool BuildArpView(PlaybackSnapshot& dry, const PlaybackSnapshot* previous);
		const PlaybackSnapshot* AcquireEffectiveSnapshot() const noexcept;
		const PlaybackSnapshot* AcquirePlaybackSnapshot() const noexcept;
		void ReleasePlaybackSnapshot() const noexcept;

		static constexpr std::uint32_t MidiModelUpdateIntervalSamps = constants::DefaultSampleRate / 30u;

		std::array<MidiEvent, DefaultCapacity> _events{};
		std::array<MidiEvent, DefaultCapacity> _completionScratch{};
		// Job/MIDI owner builds one of three fixed buffers. Callback and job readers
		// increment before loading the pointer and decrement after their last read.
		// The owner reuses retired buffers only after the reader count reaches zero.
		// All handoff operations are seq_cst, including the reader's first increment.
		// Preallocate on construction; larger chase/component metadata must not
		// consume the caller stack during nested completion/export operations.
		std::unique_ptr<std::array<PlaybackSnapshot, 3u>> _playbackBuffers =
			std::make_unique<std::array<PlaybackSnapshot, 3u>>();
		std::array<bool, 3u> _playbackBufferUsed{};
		std::atomic<const PlaybackSnapshot*> _playbackSnapshot{ nullptr };
		std::atomic<const PlaybackSnapshot*> _preparedPlaybackSnapshot{ nullptr };
		std::atomic<std::uint64_t> _playbackActivationVersion{ 0u };
		std::atomic<std::uint8_t> _promotionPublicationGate{ 0u }; // 1 callback, 2 owner.
		bool _prepareNextPublication = false; // Job owner only.
		bool _preparedOwnerPending = false; // Job owner only.
		std::atomic<bool> _preparedGridActivated{ false };
		MidiQuantisationSettings _preparedOwnerQuantisation;
		MidiQuantisationSettings _preparedOwnerInheritedQuantisation;
		std::optional<bool> _preparedOwnerForcedQuantisationEnabled;
		std::uint64_t _preparedOwnerTransportStartSamps = 0u;
		mutable std::atomic<std::uint32_t> _playbackReaders{ 0u };
		bool _callbackArp = false, _chaseArpTransition = false;
		std::bitset<TotalNoteSlots> _chasedTails;
		std::uint64_t _callbackRevision = 0u;
		std::uint64_t _callbackRecoveryEpoch = 0u;
		std::uint64_t _nextRecoveryEpoch = 0u, _nextVoiceToken = 0u; // Serialized publication owner.
		std::array<VoiceToken, TotalNoteSlots> _heldToken{}; // Accepted attacks only, callback owned.
		std::array<std::uint16_t, TotalNoteSlots> _heldOwner{}, _reconcileOwner{};
		std::array<std::uint8_t, TotalNoteSlots> _reconcileVelocity{};
		std::size_t _eventCount;
		float _sampleRate;
		unsigned int _midiSeamMergeWindowMs;
		std::uint32_t _loopLengthSamps;
		// TODO(latency): the loop-relative phase anchor used for MIDI/automation
		// playback does not yet account for this take's VST chain latency -- see
		// doc/ninjam-live-loop-latency-sync-planC.md §2/§7.
		std::uint32_t _automationGlobalSampleOrigin;
		std::uint64_t _dropped;
		std::uint64_t _revision;
		std::uint64_t _modelRevision;
		std::uint32_t _modelLengthSamps;
		std::atomic<MidiLoopState> _state;
		std::atomic<std::uint32_t> _completedLengthForEditor{ 0u };
		std::bitset<TotalNoteSlots> _held;
		std::bitset<16> _sustainHeld; // Callback-owned accepted pedal downs.
		bool _pedalChaseNeeded = true;
		std::array<std::uint8_t, 16> _pendingPedalValue{};
		std::bitset<16> _pendingSustainReleases; // Callback-owned bounded release retry.
		// Callback-only state, cleared by played releases and full flushes.
		std::bitset<TotalNoteSlots> _continuing;
		std::bitset<TotalNoteSlots> _mergedContinuing; // Callback only; subset of _continuing.
		std::bitset<TotalNoteSlots> _pendingReleases; // Callback retries rejected releases.
		std::array<std::uint8_t, TotalNoteSlots> _pendingReleaseVelocity{};
		std::array<std::uint16_t, TotalNoteSlots> _continuationRoot{}; // Snapshot-local component identity.
		bool _relocationChaseRequested = false; // Callback owner only.
		std::uint64_t _relocationGeneration = 0u; // Callback owner only.
		bool _relocationChaseRetry = false; // Callback retries rejected chased attacks.
		// Callback owns _held. Job-side ditch reads this per-slot atomic mirror;
		// it never mutates callback state or requires a lock.
		std::array<std::atomic<std::uint8_t>, TotalNoteSlots> _heldPublished{};
		std::atomic<bool> _heldFlushRequested{ false };
		std::atomic<std::shared_ptr<MidiModel>> _model;
		std::uint64_t _sourceRevision = 0u;
		MidiQuantisationSettings _quantisation;
		bool _takePhaseTrajectory = false;
		MidiQuantisationSettings _inheritedQuantisation;
		struct RejectedGrid
		{
			MidiQuantisationSettings Inherited;
			std::uint64_t Start;
			std::optional<bool> Forced;
		};
		std::optional<RejectedGrid> _rejectedGrid;
		QuantisationOverride _loopQuantisationOverride;
		std::optional<bool> _forcedQuantisationEnabled;
		std::uint64_t _quantisationTransportStartSamps = 0u;
		std::array<AutomationLane, MaxAutomationLanes> _lanes{};
	};
}
