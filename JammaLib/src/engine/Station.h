#pragma once
#include "../audio/ChildSend.h"
#include "../audio/RackMix.h"
#include "StationLiveRacks.h"
#include "../audio/InputHistory.h"

// Performance/mixing channel and LoopTake owner; fans neutral operations downward
// while each take and loop retains its own state, anchors, length, and phase.

#include <atomic>
#include <array>
#include <bitset>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include "LoopTake.h"
#include "../engine/Quantiser.h"
#include "../graphics/StationModel.h"
#include "Trigger.h"
#include "AudioSink.h"
#include "../base/PublishedAudioSnapshot.h"
#include "../audio/AudioMixer.h"
#include "../audio/AudioBuffer.h"
#include "../audio/PlaybackDelay.h"
#include "../base/Jammable.h"
#include "../gui/GuiRack.h"
#include "../io/InitFile.h"
#include "../midi/MidiDelivery.h"
#include "../midi/CaptureHistory.h"
#include "../midi/ArpInput.h"
#include "../midi/AutomationPlayback.h"
#include "../midi/PerformanceAutomation.h"
#include "../midi/MidiChannelRoute.h"
#include "../vst/VstChain.h"

namespace audio { class StationOutputRoutes; }

namespace engine
{
	enum class StationVisualState : std::uint8_t
	{
		STATIONSTATE_DEFAULT,
		STATIONSTATE_RECORDING,
		STATIONSTATE_ENDRECORDING,
		STATIONSTATE_PLAYING,
		STATIONSTATE_OVERDUBBING,
		STATIONSTATE_PUNCHIN
	};

	class StationParams :
		public base::JammableParams
	{
	public:
		StationParams() = default;

	public:
		std::string Name;
		std::string Id;
		unsigned int FadeSamps = constants::DefaultFadeSamps;
		float SampleRate = static_cast<float>(constants::DefaultSampleRate);
		unsigned int MidiSeamMergeWindowMs = constants::DefaultMidiSeamMergeWindowMs;
		unsigned int NumBusChannels = 0u;
		float StationLevelFallRate = 0.01f;
	};
	
	class Station :
		public base::Jammable,
		public base::MultiAudioSink
	{
		friend class FreezeOperation;
	public:
		enum StationPanelType
		{
			STATIONPANEL_MASTER,
			STATIONPANEL_MIXER,
			STATIONPANEL_ROUTER
		};

	public:
		Station(StationParams params,
			audio::AudioMixerParams mixerParams);
		~Station();

		// Copy
		Station(const Station&) = delete;
		Station& operator=(const Station&) = delete;
	public:
		static std::optional<std::shared_ptr<Station>> FromFile(StationParams stationParams,
			audio::AudioMixerParams mixerParams,
			io::JamFile::Station stationStruct,
			std::wstring dir);
		static audio::AudioMixerParams GetMixerParams(utils::Size2d stationSize,
			audio::BehaviourParams behaviour);
		std::vector<std::vector<unsigned long>> SnapshotAudioRoutesForExport() const;
		double MasterLevelForExport() const;
		void SetMasterGain(double value, bool reflect = true);
		std::vector<double> BusLevelsForExport() const;
		void ResetMixerLevels();
		bool RestoreMixerLevels(double masterLevel, const std::vector<double>& busLevels);
		const std::vector<unsigned>& GetDisabledAutoLinks() const { return _disabledAutoLinks; }
		bool RestoreStereoLinks(audio::StereoLinks links, std::vector<unsigned> disabled = {});
		void RefreshStereoAvailability();
		bool AcceptsStereoSends(const LoopTake* replaced, const audio::StereoLinks& links, const audio::StereoRows& rows) const;
		const audio::StereoLinks& GetStereoLinks() const { return _stereoLinks; }
		bool ToggleStereoLink(unsigned left);
		bool SetChannelControl(unsigned channel, double value);
		bool RestoreAudioRoutes(const std::vector<std::vector<unsigned long>>& routes);

		virtual std::string ClassName() const override { return "Station"; }
		virtual MultiAudioPlugType MultiAudioPlug() const override { return MULTIAUDIOPLUG_BOTH; }
		virtual void SetSize(utils::Size2d size) override;
		virtual void Draw3d(base::DrawContext& ctx, unsigned int numInstances, base::DrawPass pass) override;
		void SetClickPressed(bool pressed, bool mute = false) noexcept { if (_stationModel) _stationModel->SetClickPressed(pressed, mute); }
		// Presentation query: callers serialize take membership with the scene lock.
		bool AllTakesMuted() const;
		bool HasFrozenRack() const;
		bool AuditionExcludedAudio = false; // Audio thread only.
		void SetArpReservation(const std::shared_ptr<midi::ArpReservation>& reservation) { _arpReservation = reservation; }
		bool FrozenMidiInput(const midi::MidiLoop& stream) const;
		bool ConsumeMidiOverload() const;
		bool IsMuted() const override { return RetainedMuted(); }
		bool RetainedMuted() const noexcept { return _retainedMute->load(std::memory_order_acquire); }
		void SetRetainedMuted(bool muted) noexcept { _retainedMute->store(muted, std::memory_order_release); }
		bool Mute() override;
		bool UnMute() override;
		utils::Position3d TopCapModelPosition() const;
		// Graphics/window owner only. Engine topology and serialization use ModelPosition.
		utils::Position3d PresentationModelPosition() const;
		void SetMovePreview(float offset) noexcept { _movePreview = offset; }
		void BeginPresentationMove(float startX);
		bool AdvancePresentationMove(float elapsedSeconds);
		void FinishPresentationMove() noexcept;
		bool IsPresentationMoving() const noexcept { return _stationModel && _stationModel->IsPresentationMoving(); }
		// Presentation-only; caller holds Scene::_sceneMutex.
		graphics::CameraBounds CameraDeckBoundsInWorld() const;
		float CameraTakeVisualScale() const noexcept;
		virtual	utils::Position2d Position() const override;
		virtual unsigned int NumInputChannels(base::Audible::AudioSourceType source) const override;
		virtual unsigned int NumOutputChannels(base::Audible::AudioSourceType source) const override;
		virtual void Zero(unsigned int numSamps,
			Audible::AudioSourceType source) override;
		void WriteBlock(const std::shared_ptr<base::MultiAudioSink> dest,
			const std::shared_ptr<Trigger> trigger,
			int indexOffset,
			unsigned int numSamps,
			std::uint32_t blockStartSample = 0u,
            const audio::DacRenderContext* dac = nullptr);
		virtual void EndMultiPlay(unsigned int numSamps) override;
		// Fans one policy-neutral accepted correction out to every local take.
		// Audio-thread only; called once at the top of the callback block.
		void ApplyFirstMasterRecordingAtAudioBoundary(utils::Timer& clock, std::uint64_t blockStartSample = 0u,
			bool followingRemote = false) noexcept;
		std::optional<RecordedMasterReference> FirstRecordedMasterReference() const noexcept;
		static bool RecordedMasterCandidatePrecedes(const Station* left, const Station* right) noexcept;
		// Prepared off the audio thread. The published snapshot owns these Stations.
		static std::vector<const Station*> OrderLocalRecordedMasterCandidates(
			const std::vector<std::shared_ptr<Station>>& stations);
        std::optional<bool> CanApplyRemotePlaybackRate(unsigned long remoteLength, unsigned long legacySourceLength) const noexcept;
		void BeginPlaybackRateBlock(const audio::PlaybackRateBlock& block, std::uint64_t deviceStart,
			const audio::PlaybackRateHistory* history, bool followingRemote, double legacyRemoteRate = 1.0) noexcept;
		bool CanBeginPlaybackRateBlock(const audio::PlaybackRateBlock& block, std::uint64_t deviceStart,
			bool followingRemote, double legacyRemoteRate, bool allowContinuation = true) noexcept;
		std::uint64_t RequiredRateHistoryStart(std::uint64_t fallback) const noexcept;
		void CancelRateCapturesBefore(std::uint64_t earliest) noexcept;
		void ResetPlaybackRateHistoryForDevice(unsigned int sampleRate);
		bool PlaybackRateAligned() const noexcept;
		void SetCaptureInputHistoryAtAudioBoundary(const audio::InputHistoryView& history) noexcept;
		void BeginCaptureAudioBoundary(std::uint64_t blockStartSample, std::uint64_t sceneSample, std::uint64_t absoluteSample,
            std::optional<std::uint32_t> earliestPhysicalSample = std::nullopt,
			const RemoteTransportGeometry& recordingGeometry = {}, const utils::Timer* localClock = nullptr) noexcept;
		void CompleteMidiIngressPump(std::uint32_t deviceSample, bool overflow = false);
		// A failed bounded membership read conservatively protects the source ruler.
		bool HasTimingContentAtAudioBoundary() const noexcept;
		void ApplyAcceptedTimingCorrection(long long deltaSamps,
			std::uint64_t generation, bool relocateMidi = false) noexcept;
		void ApplyRemoteTiming(const ninjam::RemoteLoopTiming& timing) noexcept;
		void CaptureSceneAnchors(std::uint64_t sceneCoordinateSamps) noexcept;
		void InvalidateSceneAnchors() noexcept;
		void ResetTimingEpoch() noexcept;
		void CaptureMappedSourceAnchors(std::int64_t sourceCoordinateSamps, std::uint64_t sceneSample = 0u) noexcept;
		void RestoreMappedSourceCoordinate(std::int64_t sourceCoordinateSamps, std::uint64_t sceneSample = 0u) noexcept;
		void SetLocalTransportOffsetSamps(long long targetSamps, double masterRecordingRate = 1.0,
            unsigned long remoteLength = 0ul, unsigned long legacySourceLength = 0ul) noexcept;
		virtual void OnBlockWriteChannel(unsigned int channel,
			const base::AudioWriteRequest& request,
			int writeOffset) override;
		virtual void EndMultiWrite(unsigned int numSamps,
			bool updateIndex,
			Audible::AudioSourceType source) override;
		virtual void SetSelectDepth(base::SelectDepth depth) override;
		virtual actions::ActionResult OnAction(actions::KeyAction action) override;
		virtual actions::ActionResult OnAction(actions::GuiAction action) override;
		virtual actions::ActionResult OnAction(actions::TriggerAction action) override;
		virtual void Reset() override;
		// Job/UI presentation query; never called from the audio callback.
		StationVisualState GetVisualState() const noexcept;
		
		bool PendingProjectChanges() const { return _flipTakeBuffer || _flipAudioBuffer || _rackState.PendingForProject(); }
		const std::vector<std::shared_ptr<LoopTake>>& GetLoopTakes() const
		{
			return (_HasUncommittedChanges() && _flipTakeBuffer) ? _backLoopTakes : _loopTakes;
		}
		std::vector<std::shared_ptr<LoopTake>> GetLoopTakeSnapshot() const;
		// Presentation owner only, under Scene serialization (or detached load).
		using Takes = std::vector<std::shared_ptr<LoopTake>>;
		const Takes& GetLoopTakesInDisplayOrder();
		// Input dispatch may read display order but must never trigger a layout.
		const Takes& PresentedOrCurrentTakes() const
		{
			return _displayGeneration == LoopTakeRevision() ? _displayTakes : GetLoopTakes();
		}
		std::uint64_t TakeDisplayRevision() const noexcept { return _displayRevision; }
		bool ReorderTakes(std::uint64_t membership, std::uint64_t displayRevision, const std::vector<std::string>& ids);
		void RestoreTakeDisplayOrder(const std::vector<std::string>& ids);
		struct TakeExport
		{
			std::uint64_t Generation;
			Takes Storage;
			std::vector<std::string> Display;
		};
		std::optional<TakeExport> CopyTakesForExport();
		// Scene-serialized source admission; muted material remains eligible.
		bool ContainsOverdubSource(const std::shared_ptr<LoopTake>& source) const;
		std::string OverdubSourceRejection(const std::shared_ptr<LoopTake>& source) const;
		// Structural owner only, after a successful captured instrument transfer.
		std::function<void(const LoopTake&, const LoopTake&)> RackTransferred;
		void SetCameraRecordingPublisher(const std::shared_ptr<CameraRecordingPublisher>& publisher);
		std::uint64_t LoopTakeRevision() const noexcept
		{
			return _loopTakeRevision.load(std::memory_order_acquire);
		}
		// Returns true if this station receives audio from a remote ninjam user.
		// Overriding this instead of dynamic_cast keeps the audio callback path safe.
		audio::SendGain FxSend;
		// Scene writer only. Empty when the isolated source can reach the parent.
		std::string ChildSendReason(const LoopTake& take, bool leaf) const;
		virtual bool IsRemote() const noexcept { return false; }
		bool HasPendingMembershipRackWork() const;
		void RetireCancelledRecording(std::shared_ptr<LoopTake> take);
		void BeginMembershipRemoval(); // Job owner, after input producer closure.
		void SetMembershipRemoving(bool removing) noexcept
		{
			if (_membershipRemoving.exchange(removing) != removing) ++midi::PerformanceAutomation::Revision;
		}
		bool MembershipRemoving() const noexcept { return _membershipRemoving.load(std::memory_order_acquire); }

		std::shared_ptr<LoopTake> AddTake();
		void AddTake(std::shared_ptr<LoopTake> take);
		// Window/job owner only while Scene::_sceneMutex serializes topology changes.
		// Audio readers retain the published AudioState until its callback lease ends.
		struct Removal;
		bool PrepareIncoming(Removal& batch, const std::shared_ptr<LoopTake>& source,
			const LoopTake::ChildEdit* remaining);
		bool PrepareRemoval(Removal& batch);
		void AdoptRemovalAtAudioBoundary(Removal& batch) noexcept;
		void CommitRemoval(Removal& batch);
		void FinishRemoval(const Removal& batch);
		// Test convenience for standalone Stations. The caller must prevent all
		// audio processing of the Station for the entire call.
		bool RemoveChildren(const std::shared_ptr<LoopTake>& take, LoopTake::ChildEdit& edit);
		bool DitchTake(const std::shared_ptr<LoopTake>& take) noexcept;
		unsigned int NumTakes() const;
		std::string Name() const;
		const std::string& Id() const noexcept { return _id; }
		void SetName(std::string name);
		void SetClock(std::shared_ptr<utils::Timer> clock);
		void SetQuantisationParams(std::optional<engine::QuantisationParams> params, bool confirm = false);
		void ClearQuantisationParams();
		void SetQuantisationOverlayAlpha(float alpha) noexcept;
		void SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState state) noexcept;
		void SetRemoteMidiQuantisationGrid(const RemoteTransportGeometry& geometry,
			std::int64_t originSamps, bool resetBaseGrid, unsigned long legacySourceLength = 0ul);
		void SetTransportOffsetLoopFrac(double loopFrac) noexcept;
		double TransportOffsetLoopFrac() const noexcept { return _transportOffsetLoopFrac.load(std::memory_order_relaxed); }
		std::int32_t TransportOffsetSamps() const noexcept;
		std::shared_ptr<LoopTake> RecordedMasterTakeOnOwner() const;
		std::int32_t MasterAudioReferenceOffsetSamps() const noexcept { return _masterAudioReferenceOffsetSamps; }
		void SetMasterAudioReferenceOffsetSamps(std::int32_t offset) noexcept { _masterAudioReferenceOffsetSamps = offset; }
		void SetDefaultMidiQuantisationFraction(midi::MidiQuantisationFraction fraction) noexcept { _defaultMidiQuantisationFraction = fraction; }
		void SetGlobalPhaseOffsetSamps(std::int32_t offsetSamps) noexcept;
		void SetStationPhaseOffsetSamps(std::int32_t offsetSamps) noexcept;
		std::int32_t GlobalPhaseOffsetSamps() const noexcept { return _globalPhaseOffsetSamps; }
		std::int32_t StationPhaseOffsetSamps() const noexcept { return _stationPhaseOffsetSamps; }
		void RefreshQuantisationOverlayFromClock();
		// Callback-only lookup through the retained audio take snapshot.
		bool TryClaimPreparedMidiQuantisationAtAudioBoundary() noexcept;
		void ReleasePreparedMidiQuantisationClaimAtAudioBoundary() noexcept;
		void ActivatePreparedMidiQuantisationAtAudioBoundary() noexcept;
		std::optional<std::uint32_t> MasterPhaseAtAudioBoundary(
			const LoopTake* targetTake, const Loop* targetLoop,
			std::uint32_t masterLength) const noexcept;
		void SetupBuffers(unsigned int bufSize);
		// Owner-side playback format refresh; sample-only updates retain the seam policy.
		void SetSampleRate(float sampleRate, std::optional<unsigned int> midiSeamMergeWindowMs = std::nullopt);
		float GetSampleRate() const noexcept { return _sampleRate; }
		int CurrentVstLatencySamps() const noexcept;
		void PollPlaybackPluginChanges() const noexcept;
		unsigned int RecordedPlaybackLatencySamps() const noexcept;
		bool CanConfigureRecordedPlaybackCompensation(unsigned int referenceLatencySamps) const noexcept;
		bool ConfigureRecordedPlaybackCompensation(unsigned int referenceLatencySamps);
		// Job thread: align recorded MIDI routes to the shared DAC output reference.
		bool ConfigureRecordedMidiCompensation(unsigned int referenceLatencySamps) noexcept;
		// Control/UI owner, with job, MIDI and audio writers excluded.
		bool ReconfigureVstFormat(float sampleRate, unsigned int blockSize);
		void SetLogging(const io::LoggingConfig& config) noexcept;
		void SetNumBusChannels(unsigned int chans);
		void SetNumAdcChannels(unsigned int chans);
		void SetNumDacChannels(unsigned int chans);
		unsigned int NumBusChannels() const;
		void OnBounce(unsigned int numSamps,
			const io::UserConfig& config,
			const std::optional<audio::AudioStreamParams>& params = std::nullopt);
		// Callback only. Allows reclamation for the generation used by normal playback.
		void AcknowledgeRenderedAudioBoundary() noexcept;
		// With callback admission closed and readers stopped, acknowledge the latest publication.
		void AcknowledgeAudioBoundary() noexcept;
		bool HasUnacknowledgedAudioState() const noexcept;
		void ReleaseRetiredAudioStates();
		std::size_t RetiredAudioStateCount() const noexcept { return _retiredAudioStates.size(); }
		void SetRackVisibility(bool showStationRack, bool showLoopTakeRacks);
		// UI owner: follow projected take centres, with a minimum gap between racks.
		bool LayoutTakeRacks(const glm::mat4& viewProjection, utils::Size2d viewport);
		std::shared_ptr<gui::GuiRack> GetGuiRack() const { return _guiRack; }
		std::vector<io::JamFile::VstEntry> VstEntries(const vst::SavedStateLookup* savedState = nullptr) const;
		bool AcceptsLiveMidiChannel(std::uint8_t channel) const noexcept;
		void SetAllowedMidiChannels(const std::vector<int>& channels);
		const std::vector<int>& AllowedMidiChannels() const noexcept { return _allowedMidiChannels; }
		// Called only by the live MIDI dispatcher after route and channel eligibility
		// have been resolved.
		midi::LiveArp& LiveArpeggiator() noexcept { return _midiDelivery.Arp; }
		bool TryEnqueueImmediateLiveMidi(const midi::MidiEvent& event, std::string_view device = {}) noexcept;
		// UI lifecycle owner only, with audio callback, job and live dispatcher
		// stopped. Discards stale monitoring input; preserves recorded/playback MIDI.
		void ResetLiveMidiWhileQuiescent() noexcept;
		// Called only by the Scene job thread for generated transitions and releases.
		bool TryEnqueueSyntheticLiveMidi(const midi::MidiEvent& event) noexcept;
		// Called by the job-thread legacy MIDI path. Recording-held observation must
		// not also enqueue audible MIDI.
		void ObservePhysicalMidiForRecording(const midi::MidiEvent& event, const std::string& deviceName);
		// Emit synthetic NoteOff for currently held live notes and clear held state.
		void FlushLiveHeldMidiNotes() noexcept;
		void ReleaseMidiAfterAudioRemoval();
		void FlushLiveHeldMidiNotesForDevice(const std::string& deviceName) noexcept;
		void FlushPendingLostLiveMidiNotes() noexcept;
		// Startup restoration on a fresh station, before it is admitted to an audio
		// reader. Preserve unavailable/raw saved rack data for explicit recovery.
		void RestoreSavedRack(const std::vector<io::JamFile::VstEntry>& entries,
			std::array<midi::MidiChannelRoute, 16> routes, bool inactive);

		struct LiveRackSelection
		{
			base::SelectDepth Depth;
			std::string GroupId;
			std::shared_ptr<vst::VstChain> Chain;
			std::uint64_t RoutingGeneration;
			bool Transient;
		};
		std::optional<LiveRackSelection> ResolveLiveRack(std::uint8_t effectiveChannel) const;
		StationLiveRacks& LiveRacks() noexcept { return _liveRacks; }
		const StationLiveRacks& LiveRacks() const noexcept { return _liveRacks; }
		const std::map<std::string, std::string>& SharedTemplateRoutes() const noexcept { return _sharedTemplateRoutes; }
		void RestoreRackTemplates(std::optional<std::vector<io::JamFile::VstEntry>> rackTemplate,
			std::vector<io::JamFile::VstRackGroup> liveTakeRacks, std::vector<io::JamFile::VstRackGroup> liveLoopRacks,
			io::JamFile::VstRackMode mode = io::JamFile::VstRackMode::SharedStation,
			std::optional<io::JamFile::VstRackGroup> activeRack = {}, bool adoptLegacyRack = true,
			std::map<std::string, std::string> sharedTemplateRoutes = {});
		bool RestoreStationRackGroup(std::vector<io::JamFile::VstEntry> entries, bool retainUnavailable = true);
		bool CanRestoreRackGroup(const std::vector<io::JamFile::VstEntry>& entries,
			bool requireInstrument = false, const std::string& ingress = {}) const;

		// VST chain management (non-RT, queued through the job thread).
		// LoadVstPlugin queues an async load; once the load completes the plugin
		// is inserted at the end of the station's effect chain.
		// initialState — optional VST2 state blob (from IVstPlugin::GetState) to
		// restore immediately after the plugin finishes loading.  Pass {} for
		// normal interactive loads where no state needs to be restored.
		void LoadVstPlugin(std::wstring path,
			std::vector<std::uint8_t> initialState = {});
		// Startup-only synchronous counterpart used before Scene::InitAudio().
		bool LoadVstPluginSynchronously(io::JamFile::VstEntry saved, bool retainUnavailable = true);
		void RestoreFrozen(const std::vector<io::JamFile::VstEntry>& entries, std::shared_ptr<vst::VstChain> chain)
			{ _rackState.RestoreFrozen(entries, std::move(chain)); }
		void UnloadVstPlugin(size_t index);
		vst::VstRackSlot GetVstRackSlot() const;
		static constexpr std::size_t MaxRackPlugins = vst::RackState::MaxRackPlugins;
		static constexpr std::size_t MaxRackDestinations = vst::RackState::MaxRackDestinations; // Active, pending and retiring recovery owners.
		std::vector<vst::VstRackSlot> GetVstRackSlots(std::size_t offset = 0u, std::size_t count = MaxRackPlugins) const;
		std::size_t RackSlotCount() const;
		bool MoveVstSlot(const vst::RackMove& move);
		std::string RackDiagnostic() const;
		const std::string& MidiRoutingDiagnostic() const noexcept { return _midiRoutingDiagnostic; }
		bool RecoverRack(std::uint64_t revision);
		bool RemoveInactiveRackSlot(std::size_t ordinal, std::uint64_t revision);
		bool ClearInactiveRackRoutes(std::uint64_t revision);
		bool SetMidiChannelRoutes(std::array<midi::MidiChannelRoute, 16> routes, std::uint64_t revision);
		void RefreshRackLatency(); // Existing non-RT latency pump, serialized by Scene.
		bool LoadManagedVstSlot(std::wstring path, const std::string& retryIdentity = {}, bool discardOnFailure = false);
		bool TakeFailedInteractiveVstLoad(const std::string& identity);
		bool SetMidiChannelRoute(unsigned int channel, midi::MidiChannelRoute route, std::uint64_t revision);
		const std::array<midi::MidiChannelRoute, 16>& MidiChannelRoutes() const noexcept { return _rackState.ChannelRoutes(); }
		std::uint64_t RackRevision() const noexcept { return _rackState.Revision(); }
		bool RackInactive() const noexcept { return _rackState.Inactive(); }
		bool RackLatencySuspended() const noexcept { return _rackState.LatencySuspended(); }
		bool LoadManagedVstPlugin(std::wstring path);
		bool UnloadManagedVstPlugin(const std::string& identity);
        void ResetVstRackAfterReadersStopped();
        // Compatibility producers must stage before PreInit/queue; completion never creates admission.
        bool StageVstJob(actions::JobAction& action);
        void ForceUnloadAllVstPlugins();

		// Non-RT accessor to retrieve a loaded plugin instance (or nullptr).
		std::shared_ptr<vst::IVstPlugin> GetVstPlugin(size_t index) const;
		bool OwnsPlugin(const vst::IVstPlugin* plugin) const noexcept
		{
			const auto chain = _rackState.ActiveChain();
			if (chain && chain->ContainsPlugin(plugin)) return true;
			const auto state = _AudioStateSnapshot();
			if (!state) return false;
			if (state->ActiveTemplateChain && state->ActiveTemplateChain->ContainsPlugin(plugin)) return true;
			for (const auto& group : state->TransientGroups)
				if (group.Chain->ContainsPlugin(plugin)) return true;
			for (const auto& suspended : state->LatencySuspendedLiveGroups)
				if (suspended->ContainsPlugin(plugin)) return true;
			return false;
		}

		// Rebuild the flat parameter-automation dispatch list from the current
		// loop set and lane wirings, then publish it atomically for the audio
		// thread. Call on the non-audio (UI/action) thread whenever automation
		// wiring changes or a recording is released.
		void RebuildAutomationDispatch();

		// Non-audio MIDI pump selection of a recorded loop and its owning take.
		midi::AutomationPlayback::EditorTarget ResolveEditorAutomationTarget(const vst::IVstPlugin* plugin, unsigned parameter) const;

		// Called on the job thread to actually perform the load / unload.
		virtual actions::ActionResult OnAction(actions::JobAction action) override;

	protected:
		static constexpr utils::Size2d _Gap = { 5, 5 };
		static constexpr unsigned int _DefaultNumBusChannels = 8;

		static constexpr float _StationModelHeight = 470.0f;
		float _movePreview = 0.0f; // UI only, independent of membership settlement.
		static constexpr float _StationModelYOffset = _StationModelHeight * 0.5f;

		static unsigned int _CalcTakeHeight(unsigned int stationHeight, unsigned int numTakes);
		
		static unsigned int _ResolveSampleRate(std::optional<io::UserConfig> cfg,
			std::optional<audio::AudioStreamParams> params);

		virtual void _InitReceivers() override;
		virtual void _InitResources(resources::ResourceLib& resourceLib, bool forceInit) override;
		virtual void _ReleaseResources() override;
		void _CommitChanges(std::vector<actions::JobAction>& jobs) override;
		void _AfterChildrenCommit() override;
		virtual const std::shared_ptr<base::AudioSink> _InputChannel(unsigned int channel,
			Audible::AudioSourceType source) override;
		virtual void _ArrangeChildren() override;

		struct RackRenderLane
		{
			std::shared_ptr<vst::VstChain> Chain;
			std::string GroupId;
			unsigned int PathLatencySamps = 0u;
			std::vector<float> Samples;
			std::vector<float*> Channels;
			std::vector<std::shared_ptr<audio::PlaybackDelay>> Compensation;
		};

		struct RackOutputTail
		{
			audio::PlaybackDelay::Channels Compensation;
			std::atomic<unsigned int> Remaining{0u}; // Written only by the audio renderer after publication.
		};

		// Observer pointers below are pinned by this same accepted audio snapshot.
		struct PrintInputs
		{
			vst::VstChain* Rack = nullptr;
			enum class Scope { Bus, AudioLoop, MidiStream };
			Scope Output = Scope::Bus;
			std::vector<const LoopTake*> Takes;
			std::vector<const Loop*> Loops;
			std::vector<const audio::AudioMixer*> Mixers;
			std::vector<const vst::IVstPlugin*> Plugins;
			std::vector<const midi::MidiLoop*> Streams;
			std::uint64_t Routes = 0u;
			std::uint64_t Revision() const noexcept;
			std::uint64_t ManualRevision() const noexcept;
		};

	public:
		// An off-thread reader can pin the exact hierarchy in a host publication,
		// even after the Station has switched to a newer render graph. Shared processors
		// remain subject to their normal thread ownership.
		struct Material
		{
			mutable audio::ChildSend Sends;
			std::vector<bool> IndependentTakes;
			std::uint64_t Generation = 0u;
			std::vector<std::shared_ptr<LoopTake>> OwnedLoopTakes;
			std::vector<std::shared_ptr<const LoopTake::RenderState>> TakeRenders;
		};
		std::shared_ptr<const Material> PublishedMaterial() const { return _AudioStateSnapshot(); }

	protected:
		struct AudioState : Material
		{
			std::vector<std::weak_ptr<LoopTake>> LoopTakes;
			std::vector<std::shared_ptr<audio::AudioMixer>> AudioMixers;
			std::shared_ptr<audio::RackMix> Mix;
			std::shared_ptr<audio::StationOutputRoutes> OutputRoutes;
			std::vector<std::shared_ptr<audio::AudioBuffer>> AudioBuffers;
			std::vector<float> VstBlockScratch;
			unsigned int VstRenderChannels = 0u; // Prepared padded width includes retiring processors.
			std::vector<float*> VstBlockPtrs;
			std::vector<float> InstrumentScratch;
			std::vector<float*> InstrumentPtrs;
			bool LivePath = false;
			std::shared_ptr<vst::VstChain> StationRack; // Full accepted slot order, before splitting render lanes.
			std::vector<RackRenderLane> StationGroups;
			std::vector<RackRenderLane> TransientGroups;
			std::vector<LoopTake::RackOutputDelay> CapturedRackDelays;
			std::vector<std::shared_ptr<RackOutputTail>> RackOutputTails;
			std::shared_ptr<vst::VstChain> ActiveTemplateChain;
			std::vector<std::shared_ptr<vst::VstChain>> LatencySuspendedLiveGroups;
			midi::MidiDelivery::PreparedState Midi;
			std::vector<PrintInputs> Prints;
		};

		struct LoopTakeSnapshot
		{
			std::uint64_t Generation = 0;
			std::vector<std::weak_ptr<LoopTake>> Members;
		};
	public:
		// Single-use preparation under the Scene writer lock. The transaction
		// pins the replacement until the owner takes over after audio adoption.
		struct Removal
		{
			std::vector<std::shared_ptr<LoopTake>> Whole;
			// Transfers use the same prepared graph transaction as removal,
			// retaining the moved owners and their processing state.
			bool Moving = false;
			bool SeparatesAutomation = false;
			Takes Incoming;
			struct Split
			{
				std::shared_ptr<LoopTake> Source, Target;
				LoopTake::ChildEdit Part;
			};
			std::vector<Split> Splits;
			std::vector<std::shared_ptr<midi::MidiDelivery::MidiDestination>> Departing;
			std::map<std::shared_ptr<LoopTake>, LoopTake::ChildEdit*> Partial;
			std::uint64_t Generation() const { return Next->Generation; }
		private:
			friend class Station;
			std::vector<std::shared_ptr<LoopTake>> Survivors;
			std::vector<std::unique_lock<std::mutex>> CaptureLocks;
			std::vector<std::shared_ptr<vst::VstChain>> RemovedRacks;
			std::unique_lock<std::mutex> HeldLock;
			std::shared_ptr<AudioState> Next;
			vst::VstChain* StationRackToWake = nullptr; // Pinned by the previous publication until commit.
			std::shared_ptr<const LoopTakeSnapshot> Snapshot;
			midi::AutomationPlayback::Prepared Automation;
			base::PreparedAudioAdoptions Adoptions;
		};

	protected:
		void _BindTake(const std::shared_ptr<LoopTake>& take);
		void _ResetMixerControls();
		void _ResetMixerGains();
		static void _EstablishReopenedPrintBaselines(const AudioState& state);
		void _CommitAudioState(const std::shared_ptr<AudioState>& state);
		// Only the UI reconciles this cache. Capture publishes membership and
		// never reads the cache, its owners, revision or presentation geometry.
		std::vector<std::string> _displayIds;
		Takes _displayTakes;
		std::uint64_t _displayGeneration = 0, _displayRevision = 0;
		bool _RefreshTakeDisplay(bool resize = false);
		void _LayoutTakes();

		void _CollapseMidiGrids();
		void _CollapseOtherTakeRouters();
		void _CollapseOtherTakeRoutersToChannels();
		void _ApplyMidiQuantisationPhaseOffset() noexcept;
		void _PublishLoopTakeSnapshot(bool initial = false);
		std::shared_ptr<const LoopTakeSnapshot> _LoopTakeSnapshotState() const;
		struct StationRackPublication
		{
			std::shared_ptr<vst::VstChain> Chain;
			const std::array<midi::MidiChannelRoute, 16>& Routes;
			std::uint16_t AllowedChannels;
		};
		bool _PublishAudioState(const StationRackPublication* rack = nullptr, const vst::VstChain* requiredChain = nullptr,
			const LoopTake* removedTake = nullptr, Removal* batch = nullptr);
		std::shared_ptr<const AudioState> _AudioStateSnapshot() const;
		base::PublishedAudioSnapshot<const AudioState>::Lease _BorrowAudioState() const noexcept;

		gui::GuiRackParams _GetRackParams(utils::Size2d size);
		std::optional<std::shared_ptr<LoopTake>> _TryGetTake(std::string id);
		void _SetTakePresentation(LoopTake& take, LoopTake::PresentationMode mode) noexcept;
		void _WireVuSliders();

		// --- WriteBlock helpers (audio thread) ---

		// Copy each audio buffer into the corresponding VST scratch pointer.
		void _PrepareVstScratch(const AudioState& state, unsigned int sampsToRead, bool add) noexcept;
		static void _MixRackOutputTails(const AudioState& state, unsigned int sampsToRead) noexcept;
		static bool _MixRackGroups(const AudioState& state, std::span<const RackRenderLane> groups,
			unsigned int sampsToRead, bool routeMidi) noexcept;

		// Update host time, begin each prepared processor and dispatch MIDI once
		// before any child audio render. The wrapping device timestamp is shared.
		void _DeliverMidiBlock(const AudioState& state, unsigned int sampsToRead,
			std::uint32_t blockStartSample, const audio::DacRenderContext* dac = nullptr) noexcept;


		// Cancel and remove without resetting resources borrowed by callback snapshots.
		// Job/UI owners enqueue held NoteOffs; retirement releases resources off callback.
		enum class TakeRemoval { Ordinary, ExplicitDitch, PerformanceDitch, SourceLoss };
		void _RetireTake(const std::shared_ptr<LoopTake>& take, TakeRemoval reason) noexcept;
		void _DitchLoopTake(std::shared_ptr<LoopTake>& take, TakeRemoval reason = TakeRemoval::Ordinary) noexcept;

		bool _flipTakeBuffer;
		bool _flipAudioBuffer;
		// Immutable metadata publication: UI/job/MIDI diagnostics may read concurrently.
		// No callback reader; Scene serializes accepted writes with rig promotion/export.
		std::atomic<std::shared_ptr<const std::string>> _name;
		const std::string _id;
		unsigned int _fadeSamps;
		unsigned int _lastBufSize;
		std::shared_ptr<utils::Timer> _clock;
		std::shared_ptr<graphics::StationModel> _stationModel;
		// Structural job owner orders meaningful accepted capture-mode changes.
		std::uint64_t _nextPresentationSerial = 1u;
		// Structural owners only; Scene retains the publisher, retirement holds no Scene.
		std::weak_ptr<CameraRecordingPublisher> _cameraRecordingPublisher;
		std::vector<unsigned> _disabledAutoLinks;
		bool _dacInitialized = false;
		bool _BusLayoutValid(const audio::StereoLinks& buses, const LoopTake* replaced,
			const audio::StereoLinks& links, const audio::StereoRows& rows) const;
		audio::StereoLinks _stereoLinks;
		std::shared_ptr<audio::RackMix> _mix;
		std::vector<double> _ChannelLevels() const;
		std::string _LinkError(unsigned left) const;
		bool _CanRoute(const audio::StereoLinks& links, const audio::StereoRows& rows) const;
		void _RefreshMix();
		std::shared_ptr<gui::GuiRack> _guiRack;
		std::shared_ptr<audio::AudioMixer> _masterMixer;
		std::vector<std::shared_ptr<LoopTake>> _loopTakes;
		std::vector<std::shared_ptr<LoopTake>> _backLoopTakes;
		std::atomic<std::shared_ptr<const LoopTakeSnapshot>> _loopTakeSnapshot;
		std::atomic<std::uint64_t> _loopTakeRevision{ 0u };
		std::vector<std::shared_ptr<audio::AudioMixer>> _audioMixers;
		std::vector<std::shared_ptr<audio::AudioMixer>> _backAudioMixers;
		std::vector<std::shared_ptr<audio::AudioBuffer>> _audioBuffers;
		std::vector<std::shared_ptr<audio::AudioBuffer>> _backAudioBuffers;
		struct FirstMasterRecording
		{
			utils::Timer::RecordingSeed Timing;
			std::shared_ptr<LoopTake> Take;
			std::shared_ptr<utils::Timer> Clock;
		};
		base::PublishedAudioSnapshot<const FirstMasterRecording> _firstMasterRecording;
		std::atomic<std::uint64_t> _firstMasterRecordingConsumed{ 0u };
		// Callback receipt; consumed version releases this coherent owner-side log.
		std::atomic<std::uint64_t> _firstMasterRecordingScene{ 0u };
		std::atomic<unsigned long> _firstMasterRecordingPhase{ 0ul };
		std::atomic<std::uint8_t> _firstMasterRecordingStatus{ 0u };
		base::PublishedAudioSnapshot<const AudioState> _audioState;
		std::shared_ptr<audio::StationOutputRoutes> _outputRoutes;
		const AudioState* _renderAudioState = nullptr; // Scoped synchronous DAC routing only.
		std::atomic<std::uint8_t> _promotionTopologyGate{ 0u }; // 1 callback, 2 owner.
		base::PublishedAudioSnapshot<const AudioState>::Lease _promotionAudioLease; // Callback only.
		struct RetiredAudioState
		{
			std::uint64_t ReleaseAfterGeneration = 0u;
			std::shared_ptr<const AudioState> State;
		};
		std::vector<RetiredAudioState> _retiredAudioStates;
		std::uint64_t _nextAudioStateGeneration = 1u;
		// Structural owner publishes before the graph; ingress uses this only when
		// its bounded snapshot borrow fails, deferring input past older callbacks.
		std::atomic<std::uint64_t> _liveMidiAdmissionGeneration{0u};
		std::uint64_t _audioRenderedStateGeneration = 0u; // Callback-owned receipt from WriteBlock.
		std::atomic<std::uint64_t> _audioCompletedStateGeneration{ 0u };
		std::atomic<double> _transportOffsetLoopFrac{ 0.0 };
		midi::AutomationPlayback _automationPlayback;
		bool _automationDispatchDirty = false; // Serialized child topology callback; UI commit consumes.

		vst::RackState _rackState;
		friend class StationLiveRacks;
		StationLiveRacks _liveRacks{*this};
		std::map<std::string, std::string> _sharedTemplateRoutes;
		std::uint16_t _OccupiedRackChannels(const LoopTake* removedTake) const;
		unsigned int _FirstRackChannelCursor() const noexcept;
		bool _InstallStationRackGroup(const io::JamFile::VstRackGroup& group, const std::shared_ptr<vst::VstChain>& chain,
			const vst::VstChain* required = nullptr);
		bool _HasCaptureTake(const std::shared_ptr<LoopTake>& take) const;
		bool _KeepCaptureForTake(const std::shared_ptr<LoopTake>& take, const std::weak_ptr<midi::MidiLoop>& sharedStream);
		bool _CanRearmReturnedRack(const vst::VstChain& chain, std::uint64_t generation) const;
		void _FinishRackOverdub(const std::shared_ptr<LoopTake>& target, bool ditch);
		void _AdmitCapturedRack(const actions::TriggerAction& action, const std::shared_ptr<LoopTake>& take,
			std::optional<std::uint32_t> triggerSample);
		void _PruneSharedTemplateRoutes();
		bool _HasSharedTemplateRecordings(const std::string& groupId) const;
		vst::RackGroupLoad::Format _RackGroupFormat() const;
		vst::RackState::Format _RackFormat() const;
		bool _RackLatencyFeasible(const vst::VstChain& chain) const noexcept;
		static bool _LiveRackLatencyFeasible(const vst::VstChain& chain, unsigned int legacyLatency) noexcept;
		midi::MidiDelivery _midiDelivery;
		std::string _midiRoutingDiagnostic; // Structural owner; rendered topology remains coherent on admission failure.
		bool _midiBlockDiscontinuity = false; // Callback-only bounded-borrow recovery.
		std::weak_ptr<midi::ArpReservation> _arpReservation;
		midi::CaptureHistory _captureHistory;
		// Coherent correspondence: callback writes, structural owner reads via
		// the existing Timer observation plus this device boundary publication.
		std::atomic<std::uint32_t> _captureDeviceBoundary{ 0u };
        std::atomic<std::uint64_t> _captureAbsoluteBoundary{ 0u };
        std::atomic<std::uint32_t> _captureBoundaryRevision{ 0u };
		std::atomic<const audio::PlaybackRateHistory*> _captureMusicalHistory{ nullptr };
        std::atomic<std::uint32_t> _captureEarliestPhysicalSample{ 0u };
        std::atomic<bool> _captureHistoryEpochKnown{ false };
        std::atomic<bool> _midiFormatEpochPending{ true };
        std::atomic<bool> _midiFormatEpochKnown{ false };
        std::atomic<std::uint32_t> _midiFormatEpochSample{ 0u };
		std::vector<int> _allowedMidiChannels;
		// Canonical station intent. Takes/mixers retain only this condition, never Station.
		static_assert(std::atomic<bool>::is_always_lock_free);
		std::shared_ptr<std::atomic<bool>> _retainedMute = std::make_shared<std::atomic<bool>>(false);
		std::atomic<bool> _membershipRemoving{ false }; // Scene owner writes, UI/job readers; station lifetime pins teardown.
		std::atomic<std::uint16_t> _allowedMidiChannelMask{ 0u };

		// Sample rate and block size captured at SetupBuffers time; needed to
		// initialise a newly loaded plugin (IVstPlugin: VST2 or VST3).
		unsigned int _midiSeamMergeWindowMs;
		float _sampleRate;
		unsigned int _blockSize = 512u;
		io::JamFile::GlobalMidiQuantState _globalMidiQuantState = io::JamFile::GlobalMidiQuantState::Off;
		// Structural owner only, serialized with AddTake by Scene/Trigger ownership.
		// Callback reads each take's existing atomic grid publication, never these
		// retained defaults. Station teardown follows callback shutdown.
		RemoteTransportGeometry _remoteMidiGrid;
		std::int64_t _remoteMidiGridOriginSamps = 0;
		unsigned long _remoteMidiSourceLength = 0ul;
		// Job-owned identity from the accepted first-master receipt.
		std::weak_ptr<LoopTake> _recordedMasterTake;
		std::weak_ptr<utils::Timer> _recordedMasterClock;
		std::uint64_t _recordedMasterSeedVersion = 0u;
		void _CancelMasterRecordingSeedOnOwner(const LoopTake* take = nullptr) noexcept;
		std::int32_t _masterAudioReferenceOffsetSamps = 0;
		midi::MidiQuantisationFraction _defaultMidiQuantisationFraction = midi::MidiQuantisationFraction::Quarter;
		std::int32_t _globalPhaseOffsetSamps = 0;
		std::int32_t _stationPhaseOffsetSamps = 0;
		audio::PlaybackRateBlock _liveRateBlock{}; // Callback only, local master trajectory.
		std::atomic<std::int32_t> _liveArpPhaseOffsetSamps{ 0 };

	private:
		class TriggerOperation;
	};
}
