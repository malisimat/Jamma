#pragma once
#include "../audio/RackMix.h"
#include "../vst/ChildRackState.h"
#include "../audio/InputHistory.h"
#include "../audio/PlaybackRate.h"

// Recorded performance layer within a Station; owns take state, MIDI material,
// timing anchors, effects, and its Loops without owning remote follow policy.

#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string_view>
#include <vector>
#include <memory>
#include "Loop.h"
#include "TriggerCaptureTiming.h"
#include "../ninjam/NinjamLoopAlignment.h"
#include "CameraRecordingObservation.h"
#include "../graphics/CameraBounds.h"
#include "../graphics/TakePresentation.h"
#include "../engine/Quantiser.h"
#include "../midi/MidiLoop.h"
#include "../midi/MidiOverdub.h"
#include "Jammable.h"
#include "ActionUndo.h"
#include "../audio/AudioMixer.h"
#include "../audio/AudioBuffer.h"
#include "../gui/GuiRack.h"
#include "../io/JamFile.h"
#include "../io/NativeMidiSidecar.h"
#include "../vst/VstChain.h"
#include "../vst/RackMove.h"
#include "../base/TriggerPunchTarget.h"
#include "../base/PublishedAudioSnapshot.h"

using base::Audible;

namespace engine
{
	class LoopTakeParams :
		public base::JammableParams
	{
	public:
		LoopTakeParams() = default;

		LoopTakeParams(base::JammableParams params,
			std::vector<LoopParams> loops) :
			base::JammableParams(params),
			Loops(loops)
		{
		}

	public:
		std::string Id;
		unsigned int FadeSamps = constants::DefaultFadeSamps;
		float SampleRate = static_cast<float>(constants::DefaultSampleRate);
		unsigned int MidiSeamMergeWindowMs = constants::DefaultMidiSeamMergeWindowMs;
		std::vector<LoopParams> Loops;
	};

	class LoopTake :
		public base::Jammable,
		public base::MultiAudioSink,
		public base::TriggerPunchTarget
	{
	public:
		audio::SendGain FxSend;
		struct AudioState;
		struct RenderState;
		struct ChildEdit;
		enum LoopTakeState
		{
			STATE_INACTIVE,
			STATE_RECORDING,
			STATE_PLAYINGRECORDING,
			STATE_PLAYING,
			STATE_OVERDUBBING,
			STATE_PUNCHEDIN,
			STATE_OVERDUBBINGRECORDING
		};

		enum class TimingCorrectionReason : std::uint8_t
		{
			TempoReplacement,
			JoinAlignment,
			PhaseDiscipline,
			Invalidation
		};

	public:
		LoopTake(LoopTakeParams params,
			audio::AudioMixerParams mixerParams);
		~LoopTake();

		// Copy
		LoopTake(const LoopTake&) = delete;
		LoopTake& operator=(const LoopTake&) = delete;

	public:
		struct PreparedMedia
		{
			// Keep descriptor indices even when a sidecar cannot be loaded.
			std::vector<std::optional<std::vector<float>>> Audio;
			std::vector<std::optional<io::NativeMidiSidecar::Stream>> Midi;
			std::vector<bool> AudioRecovered;
			std::vector<bool> MidiRecovered;
		};

		struct RestoredCounts
		{
			std::size_t AudioLoops = 0u;
			std::size_t MidiStreams = 0u;
			std::size_t VstPlugins = 0u;
			std::size_t PendingMidiRacks = 0u;
		};

		static std::optional<io::NativeMidiSidecar::Stream> ReadSavedMidi(
			const io::JamFile::MidiStream& descriptor, const std::wstring& filename,
			std::stop_token stop = {}, const std::function<void(std::size_t)>& reserveBytes = {});
		using VstRestorer = std::function<bool(const io::JamFile::VstEntry&, const std::string&,
			const std::function<bool(io::JamFile::VstEntry, bool)>&)>;

		static std::optional<std::shared_ptr<LoopTake>> FromFile(LoopTakeParams takeParams,
			io::JamFile::LoopTake takeStruct,
			std::wstring dir,
			PreparedMedia* prepared = nullptr, RestoredCounts* restored = nullptr,
			const VstRestorer& restoreVst = {}, std::vector<unsigned>* emittedLoopIndices = nullptr);
		static audio::AudioMixerParams GetMixerParams(utils::Size2d loopSize,
			audio::BehaviourParams behaviour);

		virtual std::string ClassName() const override { return "LoopTake"; }
		virtual MultiAudioPlugType MultiAudioPlug() const override { return MULTIAUDIOPLUG_BOTH; }
		virtual void SetSize(utils::Size2d size) override;
		void InitResources(resources::ResourceLib& resourceLib, bool forceInit = false) override;
		virtual void Draw3d(base::DrawContext& ctx, unsigned int numInstances, base::DrawPass pass) override;
		virtual unsigned int NumInputChannels(Audible::AudioSourceType) const override;
		virtual unsigned int NumOutputChannels(Audible::AudioSourceType) const override;
		virtual void Zero(unsigned int numSamps,
			Audible::AudioSourceType source) override;
		virtual void OnBlockWriteChannel(unsigned int channel,
			const base::AudioWriteRequest& request,
			int writeOffset) override;
		struct RackOutputDelay
		{
			std::shared_ptr<vst::VstChain> Chain;
			std::shared_ptr<const audio::PlaybackDelay::Channels> Compensation;
			unsigned int PathLatencySamps = 0u;
			std::size_t IngressIndex = 0u;
		};
		std::shared_ptr<const RenderState> PrepareRenderState(std::span<const RackOutputDelay> outputDelays = {},
			const ChildEdit* edit = nullptr) const;
		void ZeroPrepared(unsigned int numSamps, base::Audible::AudioSourceType source, const RenderState* prepared);
		void WriteBlock(const std::shared_ptr<base::MultiAudioSink> dest,
			const std::shared_ptr<base::BounceWriter> bounceWriter,
			int indexOffset,
			unsigned int numSamps, const audio::DacRenderContext* dac = nullptr,
			const RenderState* prepared = nullptr, bool parentPrinted = false, audio::ChildSend::Buffer* parentSend = nullptr, bool independent = true);
		void SetActiveBounce(std::shared_ptr<LoopTake> sourceTake,
			std::shared_ptr<base::BounceWriter> writer) noexcept;
		void ProcessActiveBounce(int sourceOffset, unsigned int numSamps);
		virtual void EndMultiPlay(unsigned int numSamps) override;
		virtual bool IsArmed() const override;
		virtual void EndMultiWrite(unsigned int numSamps,
			bool updateIndex,
			Audible::AudioSourceType source) override;
		bool HasMovePreview() const noexcept { return _movePreview != 0 || _movePreviewX != 0; }
		void SetMovePreview(float offset, float horizontal = 0.f) noexcept
		{ _movePreview = offset; _movePreviewX = horizontal; }
		utils::Position3d ModelPosition() const override
		{
			auto p = base::Moveable::ModelPosition();
			p.X += _movePreviewX;
			p.Y += _movePreview;
			return p;
		}
		virtual void SetSelectDepth(base::SelectDepth depth) override;
		using Jammable::OnAction;
		virtual actions::ActionResult OnAction(actions::GuiAction action) override;
		virtual actions::ActionResult OnAction(actions::JobAction action) override;
		virtual bool Select() override;
		virtual bool DeSelect() override;
		friend class FreezeOperation;
		friend class Station;
		virtual bool Mute() override;
		virtual bool UnMute() override;
		// UI admission only: audition replacement source without changing raw flags.
		bool AllowReplacementPlayback() noexcept;
		// Audio-boundary group application changes persistent state only. It never
		// propagates to new leaves or alters recording-owned source-mute controls.
		void SetGroupMutedAudio(bool muted) noexcept
		{
			if (muted) Tweakable::Mute(); else Tweakable::UnMute();
		}
		void SetGroupSelected(bool selected)
		{
			if (selected) GuiElement::Select(); else GuiElement::DeSelect();
		}
		virtual void SetPickingFromState(EditMode mode, bool flipState) override;
		virtual void SetStateFromPicking(EditMode mode, bool flipState) override;

		std::string Id() const;
		std::string SourceId() const;
		bool Replaces(const LoopTake& source, const std::vector<std::shared_ptr<LoopTake>>& members) const noexcept;
		const std::vector<std::shared_ptr<Loop>>& GetLoops() const { return _loops; }
		// Owner/job-side restore lookup includes material awaiting ordinary publication.
        std::shared_ptr<Loop> FindStagedAudioLoopById(const std::string& id) const;
        // Serialized import may precede the first child presentation commit.
        std::pair<std::shared_ptr<Loop>,unsigned long> TimingMaterialForRestore() const;
        bool HasCompletedTimingMaterial() const;
		// A restored take can play while its recording state remains inactive.
		// Safe on audio without visiting the structural writer's staged loops.
		bool HasSettledPlayback() const noexcept
		{
			const auto state = TakeState();
			return (state == STATE_PLAYING || (state == STATE_INACTIVE && _restoredCompletedMaterial))
				&& !IsCaptureCancelled() && !HasPendingTriggerCapture();
		}
		std::string_view PendingProjectChangeAfterReadersStopped() const noexcept;
		double MidiPhaseAfterReadersStopped(unsigned long length) const noexcept;
		// Owner/job-side restoration admission, before staged audio publication.
		const std::vector<std::shared_ptr<Loop>>& StagedLoops() const { return _backLoops; }
		bool PendingChildMembership() const noexcept { return _flipLoopBuffer || _loops != _backLoops; }
		bool HasRestorableLoopMaterial() const noexcept { return !_backLoops.empty() || !_midiLoops.empty(); }
		std::vector<std::vector<unsigned long>> SnapshotAudioRoutesForExport() const;
		audio::StereoRows PlaybackRoutesForExport() const;
		double MasterLevelForExport() const;
		void SetMasterGain(double value, bool reflect = true);
		std::vector<double> BusLevelsForExport() const;
		bool RestoreMixerLevels(double masterLevel, const std::vector<double>& busLevels);
		bool RestoreStereoLinks(audio::StereoLinks links);
		void StageCaptureLinks(const std::vector<unsigned>& slots);
		void SetRoutingStation(std::weak_ptr<class Station> station) { _routingStation = std::move(station); }
		bool ReserveStereoBuses(std::vector<unsigned>& gaps) const;
		std::vector<unsigned> ConsumeRecordedStereoBuses();
		const audio::StereoLinks& GetStereoLinks() const { return _stereoLinks; }
		bool ToggleStereoLink(unsigned left);
		bool SetChannelControl(unsigned channel, double value);
		void RestoreStereoGain(unsigned left, double l, double r);
		bool RestoreAudioRoutes(const std::vector<std::vector<unsigned long>>& routes);
		LoopTakeState TakeState() const;
		unsigned int FrozenAudioSourceAgeSamps() const noexcept override { return _triggerCaptureConfigured ? _triggerCaptureTiming.SourceAgeSamps : 0u; }
		bool HasTriggerAudioCapture() const noexcept override { return !_backLoops.empty(); }
		bool HasPendingTriggerCapture() const noexcept override
		{
			const auto state = _state.load(std::memory_order_acquire);
			return !_captureCancelled.load(std::memory_order_acquire) && ((state != STATE_INACTIVE && state != STATE_PLAYING) || MidiTriggerCapturePending());
		}
		bool IsCaptureCancelled() const noexcept
			{ return _captureCancelled.load(std::memory_order_acquire); }
		bool IsTriggerCaptureInactive() const noexcept override
			{ return _captureCancelled.load(std::memory_order_acquire); }
		void AcquireTriggerSourceMuteAudio() noexcept override
			{ _captureSourceMuteControl->Acquire(); }
		void ReleaseTriggerSourceMuteAudio() noexcept override
			{ _captureSourceMuteControl->Release(); }
		bool IsUserOrSourceMuted() const noexcept { return Tweakable::IsMuted() || _captureSourceMuteControl->IsMuted(); }
		bool AuditionExcludedAudio = false; // Audio thread only.
		bool IsMuted() const override { return IsUserOrSourceMuted() || IsStationMuted(); }
		bool IsStationMuted() const noexcept { return _stationMuteControl && _stationMuteControl->load(std::memory_order_acquire); }
		bool IsSourceMuted() const noexcept { return _captureSourceMuteControl->IsMuted(); }
		bool IsPunchMuted() const noexcept { return _captureSourceMuteControl->IsTransientMuted(); }
		bool IsReplacementMuted() const noexcept { return _captureSourceMuteControl->IsReplacementMuted(); }
		// Structural owner binds before Station membership publication. No parent pointer/cycle.
		void SetStationMuteControl(const std::shared_ptr<const std::atomic<bool>>& control);
		// Structural owner only; retains a control handle, never the source take.
		void AcquireReplacementSourceMute(const std::shared_ptr<LoopTake>& source) noexcept;
		void RestoreMuteAfterClaims(const io::JamFile::LoopTake& saved);
		unsigned long NumRecordedSamps() const;
		unsigned long VisualLoopLengthSamps() const noexcept;
		unsigned long MidiPlayIndex() const noexcept
			{ return _midiVisualPlayIndex.load(std::memory_order_relaxed); }
		unsigned long MidiLoopLengthSamps() const noexcept
			{ return _midiVisualLoopLength.load(std::memory_order_relaxed); }
		struct MidiMappedRestoreDiagnostic
		{
			unsigned long BeforeSamps = 0ul;
			unsigned long TargetSamps = 0ul;
			std::uint64_t Count = 0u;
			std::uint64_t ChangedCount = 0u;
			unsigned int LargestBackstepSamps = 0u;
		};
		MidiMappedRestoreDiagnostic MappedMidiRestoreDiagnostic() const noexcept
		{
			const auto pair = _mappedMidiRestorePair.load(std::memory_order_relaxed);
			return { static_cast<unsigned long>(pair >> 32u), static_cast<unsigned long>(pair & 0xffffffffu),
				_mappedMidiRestoreCount.load(std::memory_order_relaxed),
				_mappedMidiRestoreChangedCount.load(std::memory_order_relaxed),
				_mappedMidiLargestBackstepSamps.load(std::memory_order_relaxed) };
		}
		// Accumulated signed transport correction for MIDI loop phase anchors.
		std::int32_t MidiAnchorCorrection() const noexcept
			{ return _midiAnchorCorrection.load(std::memory_order_relaxed); }
		double LoopIndexFrac() const noexcept;
		// Callback-only: resolve a promoted master from the published audio loops,
		// falling back to this take's MIDI cursor when it has no audio loop.
		void CompleteLocalMasterQuantisationOnOwner() noexcept;
		void CancelLocalMasterQuantisationOnOwner() noexcept;
		bool PrepareLocalMasterQuantisation(unsigned int grainSamps,
			std::uint64_t rebasedTransportStartSamps,
			unsigned int masterTapLengthSamps = 0u, unsigned int masterTapDivisions = 0u, std::string* failure = nullptr);
		bool TryClaimPreparedMidiQuantisationAtAudioBoundary() noexcept;
		void ReleasePreparedMidiQuantisationClaimAtAudioBoundary() noexcept;
		void ActivatePreparedMidiQuantisationAtAudioBoundary() noexcept;
		std::optional<std::uint32_t> MasterPhaseAtAudioBoundary(
			const Loop* targetLoop, std::uint32_t masterLength) const noexcept;
		float VisualRadius() const noexcept;
		// Presentation accessors: non-audio callers hold Scene::_sceneMutex.
		bool HasCameraContent() const;
		graphics::CameraBounds CameraBoundsInParent(float parentVisualScale = 1.0f) const;
		std::optional<engine::QuantisationLoopTakeVisual> QuantisationVisual() const noexcept;
		static std::vector<engine::QuantisationLoopTakeVisual> QuantisationVisualsFor(
			const std::vector<std::shared_ptr<LoopTake>>& takes);
		std::shared_ptr<Loop> AddLoop(unsigned int chan, std::string stationName);
		void AddLoop(std::shared_ptr<Loop> loop);
		void SetMixerLevel(unsigned int chan, double level);
		void SetParentVisualScale(float scale) noexcept;
		void SetupBuffers(unsigned int bufSize);
		void SetNumBusChannels(unsigned int chans);
		unsigned int NumBusChannels() const;
		// Staging only — actual load/unload happens on the job thread after
		// CommitChanges() queues the appropriate JOB_LOADVST / JOB_UNLOADVST job.
		std::string LoadVstPlugin(std::wstring path,
			std::vector<std::uint8_t> initialState = {});
		// Startup-only synchronous counterpart used by JAM reconstruction.
		bool LoadVstPluginSynchronously(io::JamFile::VstEntry saved, bool retainUnavailable = true);
		void UnloadVstPlugin(size_t index);
		vst::VstRackSlot GetVstRackSlot() const;
		bool LoadManagedVstPlugin(std::wstring path, const std::string& identity = {});
		bool UnloadManagedVstPlugin(const std::string& identity);
		void ForceUnloadAllVstPlugins();
		// Owner-side playback format refresh; sample-only updates retain the seam policy.
		void SetSampleRate(float sampleRate, std::optional<unsigned int> midiSeamMergeWindowMs = std::nullopt);
		bool ReconfigureVstFormat(float sampleRate, unsigned int blockSize);
		float GetSampleRate() const noexcept { return _sampleRate; }
		unsigned int GetLastBufSize() const noexcept { return _lastBufSize; }
		std::shared_ptr<vst::IVstPlugin> GetVstPlugin(size_t index) const;
		std::vector<vst::VstRackSlot> GetVstRackSlots(std::size_t offset = 0u) const;
		bool PendingRackChanges() const { return _vstRack.PendingForProject(); }
		std::uint64_t RackRevision() const noexcept { return _vstRack.Revision(); }
		bool MoveVstSlot(const vst::RackMove& move);
		void SetAllowedMidiChannels(const std::vector<int>& channels);
		bool InstallCapturedRack(const io::JamFile::MidiStreamRack& rack, unsigned int channel,
			std::string streamId, const std::shared_ptr<vst::VstChain>& chain, const std::function<bool()>& publish);
		void ReleaseReturnedRack(const std::shared_ptr<vst::VstChain>& chain);
		const std::string& CapturedMidiStreamId() const noexcept { return _vstRack.CapturedMidiStreamId(); }
		const std::vector<int>& AllowedMidiChannels() const noexcept { return _vstRack.AllowedMidiChannels(); }
		std::uint16_t AllowedMidiChannelMask() const noexcept { return _vstRack.AllowedMidiChannelMask(); }
		const std::array<midi::MidiChannelRoute,16>& MidiChannelRoutes() const noexcept { return _vstRack.ChannelRoutes(); }
		bool SetMidiChannelRoutes(std::array<midi::MidiChannelRoute,16> routes, std::uint64_t revision);
		bool RestoreMidiRouting(const std::vector<int>& channels, std::array<midi::MidiChannelRoute,16> routes);
		std::shared_ptr<vst::VstChain> PreparedVstChain() const { return _vstRack.ActiveChain(); }

		void SetAutomationTopologyChangedCallback(std::function<void()> changed);
		std::shared_ptr<vst::IVstPlugin> FindVstPlugin(const vst::IVstPlugin* observer,
			const std::string& identity, std::size_t& index) const
		{
			const auto chain = _vstRack.ActiveChain();
			return chain ? chain->FindPlugin(observer, identity, index) : nullptr;
		}
		std::vector<io::JamFile::VstEntry> VstEntries(const vst::SavedStateLookup* savedState = nullptr) const;

		// True if plugin is hosted by this take's VST chain. Identity comparison
		// only; non-RT (reads the published chain). Used to resolve the owner of
		// an editor-driven automation event.
		bool OwnsPlugin(const vst::IVstPlugin* plugin) const noexcept
		{
			auto chain = _vstRack.ActiveChain();
			return chain && chain->ContainsPlugin(plugin);
		}

		// Structural polling and material compensation use the accepted render
		// record when supplied, matching the audio block's chains and buffers.
		void PollPlaybackPluginChanges(const RenderState* prepared = nullptr) const noexcept;
		unsigned int RecordedPlaybackLatencySamps(const RenderState* prepared = nullptr) const noexcept;
		bool CanConfigureRecordedPlaybackCompensation(unsigned int referenceLatencySamps,
			unsigned int stationLatencySamps, const RenderState* prepared = nullptr) const noexcept;
		bool ConfigureRecordedPlaybackCompensation(unsigned int referenceLatencySamps,
			unsigned int stationLatencySamps, const RenderState* prepared = nullptr);
		int CurrentVstLatencySamps() const noexcept
		{
			auto chain = _vstRack.BorrowChain();
			return chain ? chain->GetLatencySamples() : 0;
		}

		void Record(std::vector<unsigned int> channels,
			std::string stationName,
			std::vector<unsigned int> midiChannels = {},
			std::vector<std::string> midiDevices = {},
			// Snapshot of currently held live MIDI, keyed by device name.
			// Empty device name means "device-agnostic / any source".
			std::vector<std::pair<std::string, midi::MidiNoteSnapshot>> heldAtStart = {},
			std::uint64_t transportStartSamps = 0u,
			std::optional<std::uint32_t> midiRecordStartSample = std::nullopt);
		std::optional<std::uint32_t> MidiRecordStartSample() const noexcept
		{
			return _midiRecordStartSample;
		}
        bool AdmitTriggerCaptureLength(unsigned long length) const noexcept;
        void CompleteMidiIngressPump(std::uint32_t deviceSample);
        bool MidiTriggerCapturePending() const noexcept { return _midiTriggerCapturePending.load(std::memory_order_acquire); }
		void Play(unsigned long index,
			unsigned long loopLength,
			unsigned int endRecordSamps,
			int midiQuantisationErrorSamps = 0, bool deferFirstMasterActivation = false, unsigned int outputAdvanceSamps = 0,
			std::optional<std::uint32_t> closeSample = {});
		bool FirstMasterActivationPending() const noexcept
			{ return _firstMasterActivationPending.load(std::memory_order_acquire); }
		bool ActivateFirstMasterMidiAtAudioBoundary(std::int64_t triggerPositionSamps, std::uint32_t recordOrigin) noexcept;
		void QueueTimingCorrection(long long deltaSamps,
			std::uint64_t generation,
			TimingCorrectionReason reason) noexcept;
		void InvalidateTimingCorrections() noexcept;
		// Applies one accepted audio-boundary correction. Session policy has
		// already been interpreted by AudioHost; this engine operation only keeps
		// its generation gate and shifts each entity by the common signed delta.
		void ApplyAcceptedTimingCorrection(long long deltaSamps,
			std::uint64_t generation, bool relocateMidi = false) noexcept;
		void ApplyRemoteTiming(const ninjam::RemoteLoopTiming& timing) noexcept;
		void CaptureRecordingBaselineAtAudioBoundary(const RemoteTransportGeometry& geometry,
			std::uint64_t sceneSample) noexcept;
		void BeginPlaybackRateBlock(const audio::PlaybackRateBlock& block, std::uint64_t deviceStart,
			const audio::PlaybackRateHistory* history, bool followingRemote, double legacyRemoteRate = 1.0) noexcept;
		bool CanBeginPlaybackRateBlock(const audio::PlaybackRateBlock& block, std::uint64_t deviceStart,
			bool followingRemote, double legacyRemoteRate, bool allowContinuation = true) noexcept;
		std::optional<double> SourceProgressBetweenDeviceSamples(std::uint64_t first, std::uint64_t last) const noexcept
			{ return _sourceRateHistory.QueryDifference(first, last); }
        enum class SourceEventMapStatus { Mapped, Future, Missing };
        struct SourceEventMapping { SourceEventMapStatus Status; std::uint32_t Sample = 0u; };
        SourceEventMapping MapSourceDeltaToDeviceSample(std::uint32_t origin, double delta) const noexcept;
		double RecordingPlaybackRate() const noexcept { return _recordingPlaybackRate.load(std::memory_order_acquire); }
		void RestoreRecordingPlaybackRate(double rate) noexcept;
		double MidiSourcePositionAtFrame(unsigned int frame) const noexcept;
		double MidiSourcePhaseAtFrame(unsigned int frame, unsigned long length) const noexcept;
		// Callback only. Frame zero precedes the first cursor increment.
		audio::PlaybackRateCursor MidiRateCursor() const noexcept { return _playbackRateBlock.Cursor(); }
		bool HasPlaybackRateBlock() const noexcept { return _hasPlaybackRateBlock; }
		std::uint64_t PlaybackRateRevision() const noexcept { return _playbackRateBlock.Revision; }
		std::uint64_t RequiredRateHistoryStart(std::uint64_t fallback) const noexcept;
		void CancelRateCaptureBefore(std::uint64_t earliest) noexcept;
		void ResetPlaybackRateHistoryForDevice(unsigned int sampleRate);
		bool PlaybackRateAligned() const noexcept { return !_sourceTransitionActive && _sourcePhaseError == 0.0 && _pendingSourcePhaseCorrection == 0.0; }
		std::optional<double> CaptureSourcePositionAtDeviceSample(std::uint32_t sample) const noexcept;
		std::optional<unsigned long> CaptureSourceLengthAtDeviceSample(std::uint32_t sample) const noexcept;
		bool HasCaptureRateMapping() const noexcept { return _captureRateOriginReady.load(std::memory_order_acquire); }
		std::int32_t SavedSharedPlaybackOffset() const noexcept
			{ return _sharedPlaybackTrajectoryActive.load(std::memory_order_acquire) ? _desiredSharedPlaybackOffset.load(std::memory_order_acquire) : 0; }
		bool IsIndependentRecording() const noexcept { return _independentRecording; }
		RemoteTransportGeometry RecordingGeometry() const noexcept
		{
			const auto packed = _recordingBaselinePacked.load(std::memory_order_acquire);
			return { static_cast<unsigned long>(packed >> 32u), static_cast<unsigned int>(packed) };
		}
		unsigned long RecordingMasterLengthSamps() const noexcept
			{ return static_cast<unsigned long>(_recordingBaselinePacked.load(std::memory_order_acquire) >> 32u); }
		unsigned int RecordingBeatsPerInterval() const noexcept
			{ return static_cast<unsigned int>(_recordingBaselinePacked.load(std::memory_order_acquire)); }
		void CaptureSceneAnchors(std::uint64_t sceneCoordinateSamps) noexcept;
		void InvalidateSceneAnchors() noexcept;
		void ResetTimingEpoch() noexcept;
		// Capture/restore use an already-mapped common source coordinate. Entity
		// anchors and modulo lengths remain local to the take and its loops.
		void CaptureMappedSourceAnchors(std::int64_t sourceCoordinateSamps, std::uint64_t sceneSample = 0u) noexcept;
		void RestoreMappedSourceCoordinate(std::int64_t sourceCoordinateSamps, std::uint64_t sceneSample = 0u) noexcept;
		// Audio-thread absolute setter. The target is persistent so an empty take
		// can reconcile when it first becomes playable.
		void SetLocalTransportOffsetSamps(long long targetSamps, double masterRecordingRate = 1.0,
            unsigned long remoteLength = 0ul, unsigned long legacySourceLength = 0ul) noexcept;
		// Non-audio initialization before this take enters an audio snapshot.
		void SetInitialLocalTransportOffsetSamps(long long targetSamps) noexcept;
		std::uint64_t QueuedExternalPhaseCorrectionCount() const noexcept
			{ return _queuedTimingCorrectionCount.load(std::memory_order_relaxed); }
		std::uint64_t ConsumedExternalPhaseCorrectionCount() const noexcept
			{ return _consumedTimingCorrectionCount.load(std::memory_order_relaxed); }
		enum class PresentationMode : std::uint8_t { Inactive, Record, Overdub, Punch, Tail };
		struct Presentation { PresentationMode Mode; std::uint64_t Serial; };
		Presentation GetPresentation() const noexcept;
		void SetCameraRecordingPublisher(std::weak_ptr<CameraRecordingPublisher> publisher) noexcept
		{
			const auto owner = publisher.lock();
			_cameraRecordingGeneration = owner ? owner->Snapshot()->SceneGeneration : 0u;
			_cameraRecordingPublisher = std::move(publisher);
		}
		void PublishCameraLayerStart();
		void PublishCameraCaptureObservation() { _PublishCameraCapture(); }
		void SetPresentation(PresentationMode mode, std::uint64_t serial) noexcept;
		void EndRecording();
		void ConfigureTriggerCapture(const TriggerCaptureTiming& timing) noexcept;
		const TriggerCaptureTiming& CaptureTiming() const noexcept { return _triggerCaptureTiming; }
        bool HasMidiDevicePhaseObservation() const noexcept { return _hasMidiDevicePhaseObservation.load(std::memory_order_acquire); }
		std::uint32_t CaptureBoundarySample() const noexcept { return _captureBoundarySample.load(std::memory_order_acquire); }
		void BeginCaptureAudioBoundary(std::uint64_t deviceSample, std::uint64_t sceneSample,
			std::uint64_t absoluteSample, const utils::Timer* localClock = nullptr) noexcept;
		void SetCaptureInputHistoryAtAudioBoundary(const audio::InputHistoryView& history) noexcept;
		bool AudioCaptureReady(unsigned int count, int offset = 0, const AudioState* preparedAudio = nullptr) const noexcept;

		// Atomic logical cancellation; destructive Ditch requires stopped/retired readers.
		void CancelCapture(bool sourceLoss = false) noexcept;
		void AdoptCancellationAtAudioBoundary() noexcept;
		void FinishAdoptedCancellation() noexcept;
		bool IsSourceLossCancelled() const noexcept
			{ return _sourceLossCancelled.load(std::memory_order_acquire); }
		void Ditch();
		void Overdub(std::vector<unsigned int> channels,
			std::string stationName,
			std::vector<unsigned int> midiChannels = {},
			std::vector<std::string> midiDevices = {},
			std::shared_ptr<LoopTake> sourceTake = nullptr,
			std::uint64_t transportStartSamps = 0u);
		void PunchIn(bool applyAudio = true, bool applyMidi = true, std::optional<std::uint32_t> edgeSample = std::nullopt);
		void PunchOut(bool applyAudio = true, bool applyMidi = true, std::optional<std::uint32_t> edgeSample = std::nullopt);
		// Keep MIDI capture and synthetic events on the job thread; audio transitions must stay allocation-free.
		void TriggerPunchInAudio() noexcept override;
		void TriggerPunchOutAudio() noexcept override;
		void SetTriggerSourceMutedAudio(bool muted) noexcept override;
		bool IsPunchInActive() const noexcept { return _isPunchInActive.load(std::memory_order_relaxed); }

		void SeedMidiPedal(std::size_t index, std::uint8_t value);
		bool RecordMidiEvent(const midi::MidiEvent& ev, std::uint32_t globalSampleNow) noexcept;
		bool RecordMidiEvent(const midi::MidiEvent& ev,
			const std::string& device,
			std::uint32_t globalSampleNow, bool seed = false) noexcept;
		std::vector<midi::MidiEvent> BuildMidiPunchOutLiveReleases(std::uint32_t deviceSample) const;
		float RecordedMidiVelocityScale() const noexcept { return _masterMixer->UnmutedVelocityScale(); }
		void PinMidiDelivery(std::span<const std::shared_ptr<midi::MidiLoop>> sources) const noexcept;
		unsigned int ReadPreparedMidiBlock(std::span<const std::shared_ptr<midi::MidiLoop>> sources,
			std::uint32_t globalSample, std::uint32_t numSamples,
			midi::IMidiOutputSink& sink, unsigned int firstOutputIndex, bool rawVelocity = true, const AudioState* preparedAudio = nullptr) noexcept;
		unsigned int ReadMidiBlock(std::uint32_t globalSample,
			std::uint32_t numSamples,
			midi::IMidiOutputSink& sink,
			unsigned int firstOutputIndex = 0u) noexcept;
		// Read-only view of MIDI loops; used by Station to flush held notes on ditch.
		const std::vector<std::shared_ptr<midi::MidiLoop>>& GetMidiLoops() const noexcept { return _midiLoops; }
		std::vector<std::shared_ptr<midi::MidiLoop>> GetMidiLoopSnapshot() const;
		// Job-side completed-loop edit boundary. Capture, finalisation and quantisation
		// share _midiCaptureMutex; the audio callback reads only the loop snapshot.
		struct ArpStream
		{
			std::shared_ptr<midi::MidiLoop> Loop;
			std::string Device;
			unsigned Channel;
			std::uint64_t Close;
			std::optional<std::uint32_t> Attack;
			bool Closing;
		};
		std::vector<ArpStream> ArpStreams() const;
		bool ArpFrozen(const midi::MidiLoop& stream) const;
		bool PublishArp(const std::shared_ptr<midi::MidiLoop>& loop, const std::optional<midi::ArpPattern>& pattern);
		bool PublishMidiEdit(const std::shared_ptr<midi::MidiLoop>& loop,
			const midi::MidiLoop::EditState& edit,
			std::uint64_t* acceptedRevision = nullptr, midi::MidiLoop::EditState* accepted = nullptr);
		const std::vector<unsigned int>& MidiLoopChannels() const noexcept { return _midiLoopChannels; }
		const std::vector<std::string>& MidiLoopDevices() const noexcept { return _midiLoopDevices; }
		struct MidiStreamExport
		{
			std::string Id;
			unsigned int Channel = 0u;
			std::string Device;
			midi::MidiLoop::ExportState Loop;
			std::optional<io::JamFile::MidiStreamRack> Rack;
			std::optional<midi::ArpPattern> Arp;
		};
		struct MidiStreamRack
		{
			std::shared_ptr<midi::MidiLoop> Stream;
			unsigned int Channel = 0u;
			io::JamFile::MidiStreamRack Configuration;
			std::shared_ptr<vst::VstChain> Chain;
		};
		const std::vector<MidiStreamRack>& MidiStreamRacks() const noexcept { return _midiStreamRacks; }
		std::shared_ptr<midi::MidiLoop> ResolveCapturedMidiStream(unsigned int channel,
			const std::optional<std::string>& device) const;
		std::shared_ptr<Loop> ResolveCapturedAudioLoop() const;
		bool SetMidiStreamRack(MidiStreamRack rack, const std::function<bool()>& publish);
		struct MidiExportState
		{
			std::vector<MidiStreamExport> Streams;
			unsigned long PlayIndex = 0ul;
			std::optional<std::int64_t> SourcePosition;
			unsigned long LoopLengthSamps = 0ul;
			midi::MidiQuantisationSettings Quantisation;
			std::uint32_t BaseIntervalSamps = 0u;
			std::uint32_t BaseDivisions = 0u;
			std::uint64_t QuantisationTransportStartSamps = 0u;
		};
		static constexpr std::size_t MaxMidiStreamsForRestore = io::JamFile::MaxMidiStreamsPerTake;
		// Non-RT transfer at the exporter's already-paused, scene-locked boundary.
		// The per-loop origin is exported with this take's anchor correction folded
		// in, so loading can reset the live correction to zero.
		bool SnapshotMidiForExport(MidiExportState& state, const vst::SavedStateLookup* savedState = nullptr) const;
		// Non-RT construction before this take enters an audio snapshot.  Replaces
		// the complete MIDI stream set and publishes one immutable loop snapshot.
		bool RestoreMidiFromExport(const MidiExportState& state);
		bool FinishMidiRestore();
		static std::uint32_t ResolveMidiRecordSample(std::uint32_t eventGlobalSample,
			std::uint32_t globalSampleNow,
			std::uint32_t recordedSampleCount) noexcept;
		static std::uint32_t ResolveMidiRecordSampleFromTrigger(
			std::uint32_t eventGlobalSample,
			std::uint32_t triggerSample) noexcept;

		// Per-LoopTake non-destructive MIDI start-time quantisation. Propagated to
		// every owned midi::MidiLoop. Underlying recorded events are never modified;
		// disabling restores original timing exactly.
		void SetMidiQuantisation(const midi::MidiQuantisationSettings& settings) noexcept;
		bool TryEditMidiGrid(const midi::MidiQuantisationSettings& settings,
			const midi::MidiLoop* target = nullptr, std::string* refusal = nullptr);
		void SetMidiQuantisationFromUserEdit(const midi::MidiQuantisationSettings& settings) noexcept;
		midi::MidiQuantisationSettings MidiQuantisation() const noexcept;
		midi::MidiQuantisationSettings ResolvedMidiQuantisation() const noexcept;
		midi::MidiQuantisationSettings ResolvedMidiQuantisationFor(const std::shared_ptr<midi::MidiLoop>& loop) const noexcept;
		// UI/job-side copy of current loop settings, including while recording.
		// Shares the writer lock; never call from the audio callback or under it.
		midi::MidiQuantisationSettings SnapshotMidiLoopQuantisation(const std::shared_ptr<midi::MidiLoop>& loop) const;
		void SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState state) noexcept;
		void SetMidiQuantisationInheritedPhaseOffset(std::int32_t offsetSamps) noexcept;
		// Called at the first captured audio block so MIDI's local sample zero has
		// the same transport origin as the recorded sample counter.
		void CaptureMidiTransportStartAtAudioBoundary(std::uint64_t startSamps) noexcept;
		std::uint64_t MidiQuantisationTransportStartSamps() const noexcept;
		bool SetMidiLoopQuantisationOverride(const std::shared_ptr<midi::MidiLoop>& loop, const midi::MidiLoop::QuantisationOverride& value);
		void SetMidiBaseGrid(std::uint32_t interval, std::uint32_t divisions) noexcept;
		void SetTransportMidiBaseGrid(std::uint32_t interval, std::uint32_t divisions, double masterRecordingRate) noexcept;
		bool IsCompletedRecording() const noexcept;
		bool IsCompletedRecordingAtAudioBoundary(const RenderState& render) const noexcept;
		void SetRemoteMidiQuantisationGrid(const RemoteTransportGeometry& geometry,
			std::int64_t originSamps, unsigned long legacySourceLength = 0ul) noexcept;
		void SetRackVisibility(bool visible);
		std::shared_ptr<gui::GuiRack> GetGuiRack() const { return _guiRack; }
		gui::GuiRackParams::RackState GetRackState() const;
		void CollapseRackToMaster();
		void CollapseRouterToChannels();

	protected:
		graphics::TakePresentation::Material _PresentationMaterial() const noexcept;
		static unsigned int _CalcLoopHeight(unsigned int takeHeight, unsigned int numLoops);
		static std::int32_t _ClampPhaseOffset(std::int64_t offsetSamps) noexcept;

		virtual void _InitReceivers() override;
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		void _ReleaseResources() override;
		void _CommitChanges(std::vector<actions::JobAction>& jobs) override;
		virtual const std::shared_ptr<base::AudioSink> _InputChannel(unsigned int channel,
			base::AudioSource::AudioSourceType source) override;
		virtual void _ArrangeChildren() override;

	public:
		struct AudioState
		{
			// Snapshot pins keep retired loops alive until the job thread reclaims the state.
			std::vector<std::shared_ptr<Loop>> Loops;
			// Wiring and bounce channels belong to the published leaf order.
			std::vector<Loop::RenderRoute> LoopRoutes;
			std::vector<unsigned int> RecordInputChannels;
            bool OrdinaryAudioCapture = false;
			std::vector<std::shared_ptr<audio::AudioBuffer>> AudioBuffers;
			std::vector<std::shared_ptr<audio::AudioMixer>> OutputMixers;
			std::shared_ptr<audio::RackMix> Mix;
			std::vector<float> VstBlockScratch;
			std::vector<float*> VstBlockPtrs;
			std::vector<float> InstrumentScratch;
			std::vector<float*> InstrumentPtrs;
		};

		// Structural owner only. Lane numbers belong to this prepared view, never to consent.
		struct ChildEdit
		{
			std::vector<std::shared_ptr<Loop>> RemovedAudio;
			std::vector<std::shared_ptr<midi::MidiLoop>> RemovedMidi;
			std::shared_ptr<const std::vector<std::shared_ptr<midi::MidiLoop>>> MidiSnapshot;
			std::shared_ptr<AudioState> Audio = std::make_shared<AudioState>();
			std::vector<std::unique_ptr<audio::MixBehaviour>> Wiring;
			std::vector<std::shared_ptr<vst::IVstPlugin>> InvalidatedAutomationTargets;
			audio::StereoLinks Links;
			std::vector<unsigned> CapturePairs;
			std::vector<std::shared_ptr<midi::MidiLoop>> Streams;
			std::vector<unsigned> Channels;
			std::vector<std::string> Devices;
			std::vector<MidiStreamRack> Racks;
			std::vector<std::shared_ptr<vst::VstChain>> Retired;
		};
		std::optional<ChildEdit> PrepareChildRemoval(const std::vector<std::shared_ptr<Loop>>& audio,
			const std::vector<std::shared_ptr<midi::MidiLoop>>& midi) const;
		// Hold through CommitChildRemoval. Audio uses only the published snapshots.
		std::unique_lock<std::mutex> ReserveChildRemoval() { return std::unique_lock(_midiCaptureMutex, std::try_to_lock); }
		void PrepareChildRemovalAdoption(base::PreparedAudioAdoptions& adoptions, const ChildEdit& edit);
		void AdoptChildRemovalAtAudioBoundary(ChildEdit& edit) noexcept;
		void CommitChildRemoval(ChildEdit& edit);
		void FinishChildRemoval(const ChildEdit& edit);

		// Captured off callback together with the Station delivery topology. Audio
		// never independently borrows a newer chain or MIDI source membership.
		struct MidiStreamRenderLane
		{
			std::shared_ptr<midi::MidiLoop> Stream;
			std::shared_ptr<vst::VstChain> Chain;
			unsigned int Channel = 0u;
			std::string IngressPluginId;
			std::shared_ptr<const audio::PlaybackDelay::Channels> OutputDelay;
			std::vector<float> Samples;
			std::vector<float*> Channels;
			std::vector<float> InstrumentSamples;
			std::vector<float*> InstrumentChannels;
		};

		struct RenderState
		{
			unsigned OverdubChannel = 16;
			mutable audio::ChildSend Sends;
			void PrepareChildSends(unsigned pad) const;
			bool IndependentLoops = true;
			std::shared_ptr<const AudioState> Audio;
			std::shared_ptr<vst::VstChain> Chain;
			std::vector<std::shared_ptr<vst::VstChain>> LoopChains;
			std::shared_ptr<const audio::PlaybackDelay::Channels> OutputDelay;
			std::vector<std::shared_ptr<const audio::PlaybackDelay::Channels>> LoopOutputDelays;
			std::vector<unsigned int> LoopOutputPathLatencySamps;
			unsigned int OutputPathLatencySamps = 0u;
			std::vector<std::shared_ptr<midi::MidiLoop>> MidiSources;
			std::vector<MidiStreamRenderLane> MidiStreamLanes;
		};
		void ProcessPrintedBus(const RenderState& prepared, vst::VstChain& rack,
			std::span<float* const> buffers, unsigned int frames, bool stable, bool complete) const noexcept;
	protected:

		static std::optional<unsigned int> _RecordedMaterialDelay(unsigned int referenceLatencySamps,
			unsigned int stationLatencySamps, unsigned int takeLatencySamps, unsigned int leafLatencySamps,
			const RenderState* prepared, std::size_t leafIndex) noexcept;
		using MidiLoopSnapshot = std::vector<std::shared_ptr<midi::MidiLoop>>;
		bool _ApplyMidiQuantisation(const MidiLoopSnapshot& loops,
			midi::MidiLoop::GridUpdate update = midi::MidiLoop::GridUpdate::Interactive);
		// Structural owner only. The audio callback uses the prepared render lanes.
		std::vector<MidiStreamRack> _midiStreamRacks;

		gui::GuiRackParams _GetRackParams(utils::Size2d size);
		bool _RecordMidiEventUnlocked(const midi::MidiEvent& ev,
			const std::string& device,
			std::uint32_t globalSampleNow, bool seed = false) noexcept;
		std::optional<bool> _ForcedMidiQuantisationEnabled() const noexcept;
		void _RequestMidiQuantisationUpdate() noexcept;
		void _UpdateLoops();
		void _UpdateMidiModels(bool force = false);
		double _MidiLoopIndexFrac() const noexcept;
		void _RemoveMidiModelChildren();
		void _WireVuSliders();
		midi::MidiQuantisationSettings _ResolvedMidiQuantisation(
			midi::MidiQuantisationSettings settings) const noexcept;
		void _PublishMidiLoopSnapshot();
		std::shared_ptr<const MidiLoopSnapshot> _MidiLoopSnapshotState() const;
		base::PublishedAudioSnapshot<const MidiLoopSnapshot>::Lease _BorrowMidiLoopSnapshot() const noexcept;
		void _PublishAudioState();
		void _PrepareScratch(AudioState& state, unsigned width) const;
		std::shared_ptr<const AudioState> _AudioStateSnapshot() const;
		base::PublishedAudioSnapshot<const AudioState>::Lease _BorrowAudioState() const noexcept;
		const std::shared_ptr<base::AudioSink> _InputChannelFromState(const AudioState& state,
			unsigned int channel,
			base::AudioSource::AudioSourceType source) const;

	private:
		float _movePreview = 0.0f, _movePreviewX = 0.0f; // UI only, shared by drawing, picking and rack projection.
		void _AdoptSplitPlaybackAtAudioBoundary(const LoopTake& source) noexcept;
		void _RefreshMidiSelectionRing();
		void _ApplyAudioPhaseOffset() noexcept;
		static unsigned long _NormalizeLoopIndex(long long index, unsigned long loopLength) noexcept;
		static unsigned long _InitialMidiPlayIndex(unsigned long loopLength,
			int midiQuantisationErrorSamps) noexcept;

	protected:
		bool _ShiftDirectPlaybackCursors(long long deltaSamps) noexcept;
		void _RequestMidiRelocationChase() noexcept;
		void _ClearRelocatedRecordedPlaybackDelay(long long deltaSamps) noexcept;
		void _TryApplyLocalTransportOffset() noexcept;
		static long long _OffsetDelta(long long targetSamps, long long appliedSamps) noexcept;
		void _LogMidiQuantisationFractionChange(midi::MidiQuantisationFraction previous,
			midi::MidiQuantisationFraction updated,
			const char* source) const;
		void _ResetCaptureForRecording(std::optional<std::uint32_t> startSample,
			std::uint64_t transportStartSamps, bool hasMidi);
		void _CreateMidiCaptureLoops(const std::vector<unsigned int>& midiChannels,
			std::vector<std::string>& midiDevices);
		void _InitMidiOverdubSession(std::shared_ptr<LoopTake> sourceTake);
		std::span<const midi::MidiEvent> _MergeMidiOverdub(std::size_t loopIndex,
			std::uint32_t targetLoopLength, bool includeOpenPunchWindow) noexcept;
		void _RefreshMidiOverdubPreview(std::uint32_t displayLength) noexcept;
		void _FinalizeMidiOverdubLoop(std::size_t loopIndex, std::uint32_t targetLoopLength);

	protected:
		bool _flipLoopBuffer;
		std::atomic<bool> _loopsNeedUpdating;
		std::atomic<std::uint64_t> _captureGeneration{ 1u };
		std::atomic<std::uint64_t> _completionPublishedGeneration{ 0u };
		std::atomic<std::uint64_t> _pendingCompletionGeneration{ 0u };
		std::atomic<std::uint64_t> _presentation{ 0u };
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
		void _PublishRecordingCompletion(std::uint64_t generation) noexcept;
		void _InvalidateRecordingCompletion() noexcept;
		void _SetPresentationMode(PresentationMode mode) noexcept;
		void _PublishCameraCapture(bool newLayer = false);
		// Structural owners under Scene::_sceneMutex only; never touched by audio.
		std::weak_ptr<CameraRecordingPublisher> _cameraRecordingPublisher;
		std::uint64_t _cameraRecordingGeneration = 0u;
		std::uint64_t _cameraLayerStartOrder = 0u;
		std::uint64_t _cameraObservedAudioPunchRevision = 0u;
		// Audio is the sole writer of this bounded odd/even revision. Job/UI
		// observes it off callback; no ownership, clocks or camera calls cross back.
		// Lifetime is this take, pinned by the existing callback snapshot/session.
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
		std::atomic<std::uint64_t> _cameraAudioPunchRevision{ 0u };
        std::atomic<std::int64_t> _midiCaptureTransportOrigin{0};
        std::atomic<bool> _hasMidiDevicePhaseObservation{false};
        std::atomic<std::uint64_t> _midiDevicePhaseObservation{0u}; // callback publishes coherent device sample + phase
        std::optional<unsigned long> _MidiPhaseAtDeviceSample(std::uint32_t sample, unsigned long length) const noexcept;
        std::uint32_t _MidiPhysicalCaptureOffset(std::uint32_t sample) const noexcept;
		bool _ordinaryAudioCapture = false; // structural owner, published in AudioState
        TriggerCaptureTiming _triggerCaptureTiming;
		bool _triggerCaptureConfigured = false; // immutable after structural publication
		std::atomic<std::uint32_t> _captureBoundarySample{ 0u };
		std::atomic<bool> _audioCaptureAdmitted{ true };
		enum class CapturePlaybackPreparation { None, AudioOnly, AudioAndMidi };
		std::atomic<CapturePlaybackPreparation> _capturePlaybackPending{ CapturePlaybackPreparation::None };
        std::atomic<bool> _capturePlaybackPrepared{ false };
		std::atomic<unsigned int> _captureOutputAdvance{ 0u };
		bool _captureBoundaryStarted = false; // callback owner
		bool _captureTransportOriginDeferred = false; // callback owner, until the signed edge enters rate history
		std::uint32_t _captureFallbackOrigin = 0u; // callback owner
		std::atomic<LoopTakeState> _state;
		// INACTIVE also describes a newly constructed/restored take. Cancellation
		// alone suppresses retained callback snapshots and queued lifecycle work.
		std::atomic<bool> _captureCancelled{ false };
		// Sticky for a retired take: old Station snapshots must never re-emit its MIDI.
		std::atomic<bool> _sourceLossCancelled{ false };
		std::weak_ptr<LoopTake> _activeBounceSource;
		std::shared_ptr<base::BounceWriter> _activeBounceWriter;
		std::string _id;
		unsigned int _lastBufSize;
		unsigned int _fadeSamps;
		std::atomic<unsigned long> _recordedSampCount;
		std::atomic<unsigned int> _endRecordSampCount;
		std::atomic<unsigned int> _endRecordSamps;
		// Cross-thread cursor: incremented on the audio thread and read by UI/control code.
		std::atomic<bool> _localMasterQuantisationPrepared{ false };
		std::atomic<bool> _firstMasterActivationPending{ false };
		std::atomic<std::uint64_t> _preparedLocalMasterBaseGridPacked{ 0u };
		std::atomic<std::uint64_t> _preparedLocalMasterQuantisationPacked{ 0u };
		std::atomic<std::uint64_t> _preparedLocalMasterTransportStart{ 0u };
		std::atomic<unsigned long> _preparedMasterTapLengthSamps{ 0ul };
		std::atomic<unsigned long> _midiVisualPlayIndex;
		std::atomic<unsigned long> _midiVisualLoopLength;
		// Diagnostic scalars only: audio writer, job readers; lifetime is pinned by
		// the published take snapshot. The before/target pair is one 64-bit read.
		std::atomic<std::uint64_t> _mappedMidiRestorePair{ 0u };
		std::atomic<std::uint64_t> _mappedMidiRestoreCount{ 0u };
		std::atomic<std::uint64_t> _mappedMidiRestoreChangedCount{ 0u };
		std::atomic<unsigned int> _mappedMidiLargestBackstepSamps{ 0u };
		std::atomic<std::int32_t> _midiAnchorCorrection{ 0 };
		std::atomic<unsigned long> _midiSceneAnchor{ 0ul };
		std::atomic_bool _hasMidiSceneAnchor{ false };
		void _MoveMidiVisualCursor(unsigned long target, long long translationSamps) noexcept;
		// Job/UI writes occur before snapshot publication; audio reads/reconciles.
		std::atomic<long long> _desiredLocalTransportOffsetSamps{ 0 };
		long long _appliedLocalTransportOffsetSamps = 0;
		// Job thread publishes one shared signed transport delta; the audio thread
		// consumes it once after normal block advancement. Generation zero invalidates it.
		std::atomic<long long> _pendingTimingCorrectionSamps{ 0 };
		std::atomic<std::uint64_t> _timingCorrectionGeneration{ 0u };
		std::atomic<std::uint64_t> _queuedTimingCorrectionCount{ 0u };
		std::atomic<std::uint64_t> _consumedTimingCorrectionCount{ 0u };
		// Audio-thread-only generation gate for the unified audio-boundary command.
		std::uint64_t _audioTimingGeneration{ 0u };
		// Recording geometry is published atomically; the active map belongs to audio.
		std::atomic<std::uint64_t> _recordingBaselinePacked{ 0u };
		std::atomic<double> _recordingPlaybackRate{ 1.0 };
		std::atomic_bool _recordingPlaybackRatePending{ false };
		// Structural freeze preparation sizes the print from the last settled audio clock.
		std::atomic<double> _settledSourceStep{ 1.0 };
		audio::PlaybackRateBlock _playbackRateBlock;
		// Callback-only readers share the exact recurrence result for their query edge.
		mutable std::optional<unsigned int> _midiProgressFrame;
		mutable std::optional<audio::PlaybackRateCursor> _midiProgressCursor;
		mutable double _midiProgress = 0.0;
		double _MidiSourceProgressAtFrame(unsigned int frame) const noexcept;
		double _midiSourceFraction = 0.0;
		std::int64_t _midiSourceWhole = 0;
		bool _midiSourceOriginInitialised = false;
		bool _hasPlaybackRateBlock = false;
		const audio::PlaybackRateHistory* _masterRateHistory = nullptr;
		std::uint64_t _playbackDeviceStart = 0u;
		audio::SourcePosition _captureRateOrigin;
		std::uint64_t _captureContentPhysicalOrigin = 0u; // Callback-owned capture admission edge.
		std::optional<double> _captureOutputLatencyProgress; // Frozen on the same source ruler.
		audio::SourcePosition _captureMidiRateOrigin;
		std::uint64_t _captureMidiPhysicalOrigin = 0u;
		bool _midiCaptureRateMapped = false; // MIDI owner, protected by existing capture mutex.
		bool _MapPendingMidiCaptureRate() noexcept;
		bool _InitialiseCaptureRateOrigin(const audio::PlaybackRateHistory& history, std::uint64_t effectiveStart) noexcept;
		std::optional<std::uint32_t> _MappedMidiCaptureOffset(std::uint32_t sample) const noexcept;
		std::atomic_bool _captureRateOriginReady{ false };
		std::atomic<std::uint64_t> _captureRateDeviceAnchor{ 0u };
		std::atomic<const audio::PlaybackRateHistory*> _captureRateHistory{ nullptr };
		audio::PlaybackRateHistory _sourceRateHistory{ 1u, audio::PlaybackRateHistory::Ruler::SourceOnly };
		std::uint64_t _sourceRateHistoryWindow = 0u;
		bool _sourceRateHistoryStarted = false;
		std::shared_ptr<LoopTake> _captureRateParent; // Set before publication; callback borrows without ownership changes.
		bool _SeedSourceRateHistory(const audio::PlaybackRateHistory& history, std::uint64_t first,
			std::uint64_t end, bool sourceRuler) noexcept;
		void _ApplySourceRate(audio::PlaybackRateBlock& block, bool followingRemote, double remoteFallback,
			const ninjam::SyncPhaseMap* fallbackMap = nullptr) const noexcept;
		std::atomic<std::uint64_t> _midiRateHistoryConsumedThrough{ 0u };
		bool _captureUsesRateMapping = false; // Callback-owned; once enabled it remains on through completion.
		double _sourceVelocity = 1.0;
		double _sourcePhaseError = 0.0;
		double _pendingSourcePhaseCorrection = 0.0;
		bool _sourceTransitionActive = false;
		bool _sourceTrajectoryInitialised = false;
		bool _sourceFollowingRemote = false;
		double _previousRemoteSourceRate = 1.0;
		std::atomic_bool _recordingBaselinePending{ false };
		bool _independentRecording = false; // Owner sets before publishing a new take.
		ninjam::SyncPhaseMap _recordingPhaseMap;
		std::atomic<bool> _isPunchInActive;
		std::atomic<bool> _isMidiPunchInActive;
		std::weak_ptr<class Station> _routingStation;
		// Structural owner only. The callback receives the selected channel in RenderState.
		std::weak_ptr<LoopTake> _rackOverdubSource;
		std::weak_ptr<midi::MidiLoop> _rackOverdubStream, _rackOriginalStream;
		std::weak_ptr<LoopTake> _rackOverdubTarget;
		unsigned _rackOverdubChannel = 16;
		std::vector<unsigned> _capturePairs;
		audio::StereoLinks _stereoLinks;
		std::shared_ptr<audio::RackMix> _mix;
		std::vector<double> _ChannelLevels() const;
		std::string _LinkError(unsigned left) const;
		bool _CanRoute(const audio::StereoLinks& links, const audio::StereoRows& rows) const;
		void _RefreshMix(bool routesChanged);
		std::shared_ptr<gui::GuiRack> _guiRack;
		graphics::TakePresentation _takeVisuals;
		std::shared_ptr<audio::AudioMixer> _masterMixer;
		std::shared_ptr<const std::atomic<bool>> _stationMuteControl;
		std::shared_ptr<audio::CaptureSourceMuteControl> _captureSourceMuteControl =
			std::make_shared<audio::CaptureSourceMuteControl>();
		std::shared_ptr<audio::CaptureSourceMuteControl> _replacementSourceMuteControl;
		std::weak_ptr<LoopTake> _replacementSource;
		void _ReleaseReplacementSourceMute() noexcept;
		void _CancelCaptureState() noexcept;
		void _RequestCancelledHeldFlush() noexcept;
		std::vector<std::shared_ptr<Loop>> _loops;
		std::vector<std::shared_ptr<Loop>> _backLoops;
        bool _restoredCompletedMaterial=false; // Serialized file construction; never admits a fresh inactive take.
		std::vector<unsigned int> _recordInputChannels;
		std::vector<std::shared_ptr<midi::MidiLoop>> _midiLoops;
		std::vector<unsigned int> _midiLoopChannels;
		std::vector<std::string> _midiLoopDevices;
		// Capture owner only, under _midiCaptureMutex; reset with recording state.
		std::vector<midi::MidiLoop::CaptureSeed> _midiRecordSeeds;
		// Job-thread-owned sample origin for an unseeded first MIDI take.
		std::optional<std::uint32_t> _midiRecordStartSample;
        // Capture mutex/job owner owns provisional events and close intent. Callback
        // observes only the pending scalar; cancellation uses existing take lifetime.
        std::atomic<bool> _midiTriggerCapturePending{ false };
        std::uint64_t _arpClose = 0;
		std::vector<std::vector<std::uint32_t>> _arpAttacks;
		bool _midiCaptureCloseRequested = false;
        unsigned long _midiCaptureFinalLength = 0ul;
        unsigned long _midiCaptureFinalIndex = 0ul;
        LoopTakeState _midiCaptureFinalState = STATE_RECORDING;
        std::int64_t _MidiCaptureRotation() const noexcept;
        void _FinalizeMidiCapture(unsigned long length, unsigned long index, LoopTakeState& state);

		midi::MidiOverdubSession _midiOverdubSession;
		mutable std::mutex _midiCaptureMutex;
		base::PublishedAudioSnapshot<const MidiLoopSnapshot> _midiLoopSnapshot;
		std::atomic<std::uint8_t> _promotionTopologyGate{ 0u }; // 1 callback, 2 owner.
		base::PublishedAudioSnapshot<const AudioState>::Lease _promotionAudioLoopLease; // Callback only.
		base::PublishedAudioSnapshot<const MidiLoopSnapshot>::Lease _promotionMidiLoopLease; // Callback only.
		std::atomic<unsigned> _gridHandoff{0};
		std::atomic<std::uint64_t> _midiQuantisationPacked;
		std::atomic<std::uint8_t> _globalMidiQuantStatePacked{
			static_cast<std::uint8_t>(io::JamFile::GlobalMidiQuantState::Off)
		};
		std::atomic<std::int32_t> _midiInheritedPhaseOffsetSamps{ 0 };
		std::atomic<std::int32_t> _desiredSharedPlaybackOffset{ 0 };
		std::int32_t _appliedSharedPlaybackOffset = 0;
		std::atomic_bool _sharedPlaybackTrajectoryActive{ false };
		std::atomic<std::uint64_t> _midiTransportStartSamps{ 0u };
		// Audio callback publishes the captured start; the record-end job reads it.
		std::atomic_bool _midiTransportStartFromAudio{ false };
		// Seqlock-style publication avoids torn remote-grid reads without placing a
		// lock or allocation on any real-time path.
		// Job writer; callback/UI readers consume interval and divisions as one value.
		std::atomic<std::uint64_t> _midiBaseGridPacked{ 0u };
		std::atomic<double> _midiBaseGridRecordingRate{ 0.0 };
		std::atomic<std::uint64_t> _remoteMidiGridSequence{ 0u };
		std::atomic<std::uint32_t> _remoteMidiIntervalSamps{ 0u };
		std::atomic<std::uint32_t> _remoteMidiSourceIntervalSamps{ 0u };
		std::atomic<std::uint32_t> _remoteMidiBpi{ 0u };
		std::atomic<std::int64_t> _remoteMidiOriginSamps{ 0 };
		std::atomic_bool _midiQuantisationUpdatePending;
		std::vector<std::shared_ptr<audio::AudioMixer>> _audioMixers;
		std::vector<std::shared_ptr<audio::AudioMixer>> _backAudioMixers;
		std::vector<std::shared_ptr<audio::AudioBuffer>> _audioBuffers;
		std::vector<std::shared_ptr<audio::AudioBuffer>> _backAudioBuffers;
		base::PublishedAudioSnapshot<const AudioState> _audioState;
		const AudioState* _renderAudioState = nullptr; // Scoped synchronous leaf-to-Take routing only.
		vst::ChildRackState::Format _VstRackFormat() const;
		vst::ChildRackState _vstRack;
		// Scene-serialized topology notification only. Audio uses the prepared snapshot.
		std::function<void()> _automationTopologyChanged;
		unsigned int _midiSeamMergeWindowMs;
		float _sampleRate;
		bool _MidiRoutingChanged(bool accepted = true);
		std::vector<std::shared_ptr<audio::AudioMixer>> _generatorMixers;
	};
}
