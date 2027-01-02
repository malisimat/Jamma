#pragma once
#include "PlaybackRate.h"

// Audio-callback boundary: applies complete published state, owns Timer/map updates,
// and fans policy-neutral operations to entities that retain their own cursors.

#include <array>
#include <limits>
#include <memory>
#include <span>
#include <vector>
#include <mutex>
#include <atomic>
#include <functional>
#include <chrono>
#include "AudioDevice.h"
#include "OutputRecorder.h"
#include "LiveInputMonitor.h"
#include "ChannelMixer.h"
#include "NinjamMetronome.h"
#include "../io/UserConfig.h"
#include "../engine/Station.h"
#include "../engine/StationRemote.h"
#include "../midi/MidiClockAnchor.h"
#include "../ninjam/NinjamController.h"
#include "../ninjam/NinjamTimingObservationMailbox.h"
#include "../ninjam/NinjamAudioTimingCommand.h"
#include "../ninjam/NinjamLoopAlignment.h"
#include "../utils/Timer.h"
#include "../base/PublishedAudioSnapshot.h"

namespace engine
{
	struct RigSnapshot;
	class SourceLossIntegrationTestAccess;
	struct GroupMuteApplication;
	struct AuditionMix;
}

namespace audio
{
	class NinjamAudioBoundaryTestAccess;
	class LocalMasterPromotionSafetyTestAccess;
	class RigAudioBoundaryTestAccess;
	class AudioHostRealtimeTestAccess;

	struct StationInventory : std::vector<std::shared_ptr<engine::Station>>
	{
		// One immutable commit receipt. Normal rack edits can advance individual
		// Stations again after this boundary, without changing rig membership.
		std::vector<std::uint64_t> MaterialGenerations;
		std::uint64_t TopologyRevision = 0u;
		std::vector<const engine::Station*> RecordedMasterCandidates;
	};

	class AudioHost
	{
		friend class RigAudioBoundaryTestAccess;
		friend class AudioHostRealtimeTestAccess;
		friend class engine::SourceLossIntegrationTestAccess;
		std::atomic<unsigned> _programDelay{0};
	public:
		using TickCallback = std::function<void(Time streamTime, unsigned int numSamps,
			const std::optional<io::UserConfig>& cfg,
			const std::optional<AudioStreamParams>& params)>;
		enum class InitialPlayback { Playing, Paused, Offline };

		AudioHost(io::UserConfig userConfig);
		~AudioHost();

		bool Init(std::shared_ptr<ninjam::NinjamController> ninjamController,
			TickCallback tickCallback, bool generatedRig = false,
			const AsioInventory* inventory = nullptr, bool exactSelection = false);
		// The exact shared clock is retained in the prepared callback, not copied per block.
		// Its instance is fixed for this stream; timing geometry still changes at the boundary.
		bool InitWithBlockAdvancement(std::shared_ptr<ninjam::NinjamController> controller,
			std::shared_ptr<utils::Timer> clock, bool generatedRig = false, const AsioInventory* inventory = nullptr,
			bool exactSelection = false, InitialPlayback playback = InitialPlayback::Playing);
		// Callback-only compatibility seam: caller retains the clock.
		static void AdvanceBlock(utils::Timer* clock, unsigned int numSamps);
		const AsioOpenReport& GetAsioOpenReport() const noexcept { return _asioOpenReport; }
		// Serialized lifecycle owner only: false means the previous stream was
		// retained because replacement could not establish a teardown barrier.
		bool LastInitReplacedStream() const noexcept { return _lastInitReplacedStream; }
		void Close();
		bool TeardownConfirmed();
		void BlockAudioAfterUnconfirmedTeardown();
		void SelectRetainedStream(const AudioStreamParams& stream);
		void PreparedSessionStartFailed();
		bool AwaitingFirstStream() const noexcept { return !_acceptedStream; } // lifecycle writer only
		struct QuiescenceState
		{
			bool WasRunning = false;
			bool AdmissionWasOpen = false;
			std::uint64_t Generation = 0;
			std::uint64_t PreviousGeneration = 0;
		};
		// Serialized control owner only; caller excludes job/session/MIDI writers.
		bool BeginQuiescence(QuiescenceState& state, std::string& error);
		bool EndQuiescence(const QuiescenceState& state, std::string& error,
			const std::function<bool()>& playbackRequested = {});
		bool Reconfigure(const io::UserConfig::AudioSettings& settings, std::string& error,
			std::uint64_t settingsRevision = 0u, QuiescenceState* operation = nullptr);
		enum class LatencyChange { Applied, Deferred, Failed };
		bool IsLatencyOnlyChange(const io::UserConfig::AudioSettings& settings);
		LatencyChange ApplyLatencySettings(const io::UserConfig::AudioSettings& settings,
			std::uint64_t settingsRevision, std::string& error);
		const AsioInventory& GetAsioInventory() const noexcept { return _asioInventory; }

		void SetStations(std::shared_ptr<const std::vector<std::shared_ptr<engine::Station>>> stations, std::uint64_t revision = 0u);
		void PublishPendingRigSnapshot(std::shared_ptr<const engine::RigSnapshot> snapshot);
		void RequestRigTriggerTransition(std::uint64_t candidateRevision,
			std::shared_ptr<const engine::RigSnapshot> acceptedSnapshot,
			std::shared_ptr<const engine::RigSnapshot> candidateSnapshot);
		void ClearRigTriggerTransition();
		std::uint64_t TransitionReadyRigRevision() const noexcept
		{
			return _transitionReadyRigRevision.load(std::memory_order_acquire);
		}
		std::uint64_t RejectedRigRevision() const noexcept
		{
			return _rejectedRigRevision.load(std::memory_order_acquire);
		}
		// Call off the audio thread after a newer revision has been acknowledged.
		void ReleaseRigSnapshotsBefore(std::uint64_t revision);
		// Called by the job owner to reclaim snapshots after callback leases end.
		void CollectRetiredSnapshots();
		void PublishAudition(std::shared_ptr<const engine::AuditionMix> mix);
		void PublishGroupMuteApplication(std::shared_ptr<const engine::GroupMuteApplication> application);
		std::uint64_t GroupMuteReceipt() const noexcept { return _groupMuteReceipt.load(std::memory_order_acquire); }
		std::uint64_t AppliedRigRevision() const noexcept
		{
			return _appliedRigRevision.load(std::memory_order_acquire);
		}
		std::uint64_t AudioCallbackHeartbeat() const noexcept
		{
			return _audioCallbackHeartbeat.load(std::memory_order_relaxed);
		}
		// Job owner closes admission before borrowing audio-owned lifecycle state.
		// A closed gate alone is insufficient: the admitted callback must also leave.
		// It proves engine-reader quiescence, not driver teardown: stream geometry
		// and AudioHost lifetime still require the existing driver lifecycle barrier.
		void CloseCallbackAdmission() noexcept;
		// The audio boundary validates and adopts prepared state. The structural
		// writer retains it until commit takes over ownership after acceptance.
		bool EditBetweenBlocks(std::shared_ptr<const StationInventory> inventory,
			const std::function<bool()>& validate, const std::function<void()>& adopt,
			const std::function<void()>& commit);
		bool CallbackAdmissionIsQuiescent() const noexcept;
		// Lifecycle failure can leave admission closed even if the device still runs.
		bool IsCallbackRecoveryBlocked() const noexcept
		{ return _callbackRecoveryBlocked.load(std::memory_order_acquire); }
		bool ReopenCallbackAdmission() noexcept;
		bool ApplyPendingRigWhileQuiescent() noexcept;

		std::shared_ptr<const std::vector<std::shared_ptr<engine::Station>>>
			GetStationsSnapshot() const { return _audioStations.load(); }
		base::PublishedAudioSnapshot<const StationInventory>::Lease
			BorrowStationsSnapshot() const noexcept { return _audioStations.borrow(); }
		struct MaterialLease
		{
			std::shared_ptr<const StationInventory> Inventory;
			std::vector<std::shared_ptr<const engine::Station::Material>> Materials;
		};
		// Structural readers hold the Scene writer lock only during acquisition.
		// The returned pins can outlive acknowledgement and retirement collection.
		std::optional<MaterialLease> PinMaterialLocked() const;
		// Audio owner or quiescent caller. The retained leases pin the chosen view.
		const std::vector<std::shared_ptr<engine::Station>>& AudioStationsForCallback() const noexcept
		{
			const auto* stations = _SelectStationsForCallback();
			return stations ? *stations : _emptyStations;
		}
		// MIDI ingress closes capture using completed callbacks, including their grid origins.
		std::uint64_t GetAudioSampleCounter() const { return _audioSampleCounter.load(std::memory_order_acquire); }
		const midi::MidiClockAnchor& GetMidiClockAnchor() const { return _midiClockAnchor; }
		midi::MidiClockAnchor& GetMidiClockAnchor_Ref() { return _midiClockAnchor; }
		const io::UserConfig& GetUserConfig() const { return _userConfig; }

		AudioStreamParams GetStreamParams() const 
		{ 
			const auto params = _publishedStreamParams.load(std::memory_order_acquire);
			auto result = params ? *params : AudioStreamParams{};
			result.ProgramDelay = _programDelay.load();
			return result;
		}
		
		AudioDevice* GetDevice() const { return _audioDevice.get(); }
		ProgramFx Fx;
		ProgramFx Master{true};
		std::array<float, constants::MaxBlockSize> ProgramClick{};
		void SetOutputGain(float gain) noexcept;
		// Loading owner only, before opening audio: seed the ramp at the saved level.
		void RestoreOutputGain(float gain) noexcept;
		float OutputGain() const noexcept { return _outputGain.load(std::memory_order_relaxed); }
		std::array<float, 2> ConsumeOutputPeaks() noexcept;
		OutputRecorder& Recording() noexcept { return *_outputRecorder; }
		// Both control owners have stopped or have yet to start their callbacks.
		void TransferOutputTo(AudioHost& successor) noexcept;
		bool HasMatchingStream(const io::UserConfig::AudioSettings& request);
		bool HasOpenStream(); // Serialized control callers; includes paused streams.
		// Window lifecycle owner: notification observation only, no hardware polling.
		bool ObserveBackendReset(bool deviceChange = false,
			std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
		bool SuspendResetStream(std::string& error);
		
		std::shared_ptr<ChannelMixer> GetChannelMixer() { return _channelMixer; }
		void SetNinjamMetronomeEnabled(bool enabled) noexcept { _ninjamMetronomeEnabled.store(enabled, std::memory_order_release); }
		void SetMetronomeLevel(float level) noexcept;
		float MetronomeLevel() const noexcept { return _metronomeLevel.load(std::memory_order_acquire); }
		bool NinjamMetronomeEnabled() const noexcept { return _ninjamMetronomeEnabled.load(std::memory_order_acquire); }
		std::optional<ninjam::NinjamTiming> LatestNinjamTiming() const noexcept
		{
			return _ninjamTimingMailbox.ReadLatest();
		}
		void PublishDesiredTiming(const ninjam::NinjamDesiredTransportState& desired);
		std::optional<ninjam::NinjamDesiredTimingReceipt> LastAppliedDesiredTiming() const noexcept;
		void PublishLocalTransportOffsetLoopFrac(double normalizedLoopFrac) noexcept;
        struct PlaybackRateReceipt
        {
            double Target = 1.0, Applied = 1.0;
            std::uint64_t Revision = 0u;
            bool Following = false;
            bool UnsupportedRemoteRate = false;
            bool Aligning = false;
            std::uint64_t AuthorityVersion = 0u, SessionEpoch = 0u;
            std::uint32_t MasterLength = 0u, Grain = 0u, FullBpi = 0u;
            double Tempo = 0.0;
            std::uint64_t MasterRevision = 0u;
            bool ControlPending = false;
            bool Settled() const noexcept { return !ControlPending && Target == Applied; }
        };
        bool LocalTimingSettledAfterReadersStopped() const noexcept;
        std::optional<PlaybackRateReceipt> ObservePlaybackRate() const noexcept;
        const PlaybackRateHistory& RateHistory() const noexcept { return _playbackRateHistory; }
        void InitialisePlaybackRate(double rate) noexcept; // Callback quiescent.

		struct LocalMasterTimingReceipt
		{
			std::uint64_t Version = 0u;
			std::uint64_t OldAbsoluteSamplePos = 0u;
			std::uint32_t NewPhaseSamps = 0u;
			std::uint32_t NewMasterLengthSamps = 0u;
		};
		bool CancelLocalMasterTiming(std::uint64_t version) noexcept;
		void CommitLocalMasterTiming(std::uint64_t version) noexcept
			{ if (_localMasterActivationGate.load(std::memory_order_seq_cst)==(version << 2u)) _localMasterCommitVersion.store(version, std::memory_order_seq_cst); }
		bool CanPublishLocalMasterTiming() const noexcept { return _localMasterTimingMailbox.CanPublish(); }
        std::uint64_t PublishLocalMasterTiming(unsigned int seedSamps,
			std::uint32_t masterLengthSamps, utils::Timer::QuantisationType type,
			const engine::LoopTake* targetTake, const engine::Loop* targetLoop, unsigned int beatsPerInterval = 0u) noexcept;
		std::optional<LocalMasterTimingReceipt> LastPreparedLocalMasterTiming() const noexcept;
		std::uint64_t LocalMasterPreparationRetryVersion() const noexcept
			{ return _localMasterPreparationRetryVersion.load(std::memory_order_seq_cst); }
		std::uint64_t LastActivatedLocalMasterTimingVersion() const noexcept
			{ return _localMasterActivatedVersion.load(std::memory_order_seq_cst); }
		// Internally advanced streams keep this same Timer instance until reinitialization.
		// Shares the master transport clock so the audio callback can apply unified
		// timing commands to it at the same boundary as the local takes.
		void SetTimingClock(std::shared_ptr<utils::Timer> clock)
		{
			std::scoped_lock lock(_retainedRigSnapshotsMutex);
			_timingClock.store(std::move(clock));
		}
		float GetAdcPeak(unsigned int channel) const noexcept
		{
			return channel < _AdcPeakChannels ? _adcPeaks[channel].load(std::memory_order_relaxed) : 0.0f;
		}

	private:
		friend class NinjamAudioBoundaryTestAccess;
		void AdoptLocalSourceMasterAtAudioBoundary(
			const std::vector<std::shared_ptr<engine::Station>>& stations, unsigned long length) noexcept;
		bool _Init(std::shared_ptr<ninjam::NinjamController> controller, TickCallback tickCallback,
			std::shared_ptr<utils::Timer> clock, bool generatedRig, const AsioInventory* inventory, bool exactSelection,
			InitialPlayback playback = InitialPlayback::Playing);
		friend class LocalMasterPromotionSafetyTestAccess;
		bool TryEnterCallback() noexcept;
		void AdoptPreparedEditAtAudioBoundary() noexcept;
		void PrepareStream(const AudioStreamParams& params);
		void FinishFirstOpen(bool accepted);
		void PrepareCaptureCompensation(const AudioStreamParams& params);
		bool CaptureBusyAtBoundary();
		bool ApplyObservedLatencies(const io::UserConfig::AudioSettings& settings,
			std::uint64_t settingsRevision, const char* reason, std::string& error);
		void LeaveCallback() noexcept;
		class CallbackLease
		{
		public:
			explicit CallbackLease(AudioHost& host) noexcept : _host(host) {}
			~CallbackLease() { _host.LeaveCallback(); }
			CallbackLease(const CallbackLease&) = delete;
			CallbackLease& operator=(const CallbackLease&) = delete;
		private:
			AudioHost& _host;
		};
		// AudioHost exclusively owns this local-only single-writer/single-reader
		// handoff. Publications coalesce to the latest absolute target, including zero.
		class LocalTransportOffsetLoopFracMailbox
		{
		public:
			void Publish(double normalizedLoopFrac) noexcept;
			std::optional<double> ConsumeLatest() noexcept;
			bool Pending() const noexcept { return _consumedSequence != _sequence.load(std::memory_order_acquire); }

		private:
			static constexpr unsigned int _MaxReadAttempts = 4u;
			std::atomic<std::uint64_t> _sequence{ 0u };
			std::atomic_bool _hasPublication{ false };
			std::atomic<double> _normalizedLoopFrac{ 0.0 };
			std::uint64_t _consumedSequence = 0u;
		};

		struct LocalMasterTimingRequest
		{
			std::uint64_t Version = 0u;
			unsigned int SeedSamps = 0u;
			std::uint32_t MasterLengthSamps = 0u;
			utils::Timer::QuantisationType Type = utils::Timer::QUANTISE_OFF;
			const engine::LoopTake* TargetTake = nullptr;
			const engine::Loop* TargetLoop = nullptr;
            unsigned int BeatsPerInterval = 0u;
		};
		class LocalMasterTimingMailbox
		{
		public:
			bool CanPublish() const noexcept { return _sequence.load(std::memory_order_seq_cst)<=(std::numeric_limits<std::uint64_t>::max() >> 2u)-2u; }
            std::uint64_t Publish(const LocalMasterTimingRequest& request) noexcept;
			std::optional<LocalMasterTimingRequest> ConsumeLatest() noexcept;
			void Acknowledge(std::uint64_t version) noexcept { _consumedSequence = version; }
		private:
			std::atomic<std::uint64_t> _sequence{ 0u };
			std::atomic<unsigned int> _seedSamps{ 0u };
			std::atomic<std::uint32_t> _masterLengthSamps{ 0u };
			std::atomic<utils::Timer::QuantisationType> _type{ utils::Timer::QUANTISE_OFF };
			std::atomic<const engine::LoopTake*> _targetTake{ nullptr };
			std::atomic<const engine::Loop*> _targetLoop{ nullptr };
            std::atomic<unsigned int> _beatsPerInterval{0u};
			std::uint64_t _consumedSequence = 0u; // callback owner
		};
        bool TryClaimLocalMasterActivation(std::uint64_t version) noexcept;
		void ApplyLocalMasterTimingAtAudioBoundary(
			const std::vector<std::shared_ptr<engine::Station>>& stations,
			utils::Timer* timingClock) noexcept;
		bool ApplyDesiredTimingAtAudioBoundary(std::uint64_t blockStartSample,
			unsigned int sampleRate) noexcept;
		bool ApplyDesiredTimingAtAudioBoundary(std::uint64_t blockStartSample,
			unsigned int sampleRate,
			const std::vector<std::shared_ptr<engine::Station>>* stations,
			utils::Timer* timingClock) noexcept;
		const std::vector<std::shared_ptr<engine::Station>>* _SelectStationsForCallback(
			std::span<const engine::Station* const>* recordedMasterCandidates = nullptr) const noexcept;
		void _AdoptRecordedMasterReferenceAtAudioBoundary(
			std::span<const engine::Station* const> candidates) noexcept;
		void ApplyPendingRigSnapshotAtAudioBoundary() noexcept;
		void ApplyAuditionAtAudioBoundary() noexcept;
		void ApplyPendingGroupMuteAtAudioBoundary() noexcept;
		void ApplyBorrowedGroupMuteAtAudioBoundary(const engine::GroupMuteApplication* application) noexcept;
		void PublishRigTriggerTransitionAtAudioBoundary() noexcept;
		void ApplyLocalTransportOffsetAtAudioBoundary(
			const std::vector<std::shared_ptr<engine::Station>>& stations,
			utils::Timer* timingClock) noexcept;
		void PublishAudioCallbackProgress(std::uint64_t blockStartSample,
			unsigned int numSamps) noexcept;
		std::optional<std::int64_t> RestoreMappedSourceAtScene(
			const std::vector<std::shared_ptr<engine::Station>>* stations,
			std::uint64_t sceneCoordinateSamps) noexcept;
		void CaptureMappedSourceAnchorsAfterOffset(
			const std::vector<std::shared_ptr<engine::Station>>& stations) noexcept;
		static int AudioCallback(void* outBuffer,
			void* inBuffer,
			unsigned int numSamps,
			double streamTime,
			RtAudioStreamStatus status,
			void* userData);
		static int BackendAudioCallback(void* outBuffer, void* inBuffer,
			unsigned int numSamps, double streamTime, RtAudioStreamStatus status, void* userData);

		bool _OnAudio(float* inBuffer,
			float* outBuffer,
			unsigned int numSamps,
			double streamTime);

	private:
		io::UserConfig _userConfig;
		std::optional<io::UserConfig> _tickUserConfig;
		// Prepared before startStream; each failed stream is closed before the next write.
		// The callback only reads this stable storage while its stream is running.
		std::optional<AudioStreamParams> _preparedStreamParams;
		// Off-callback readers copy immutable metadata instead of racing device replacement.
		std::atomic<std::shared_ptr<const AudioStreamParams>> _publishedStreamParams;
		std::mutex _audioMutex;
		std::unique_ptr<AudioDevice> _audioDevice;
		AsioOpenReport _asioOpenReport;
		AsioInventory _asioInventory; // lifecycle owner writes; UI reads under control exclusion
		// Offline JAMs and unsuccessful driver attempts have no prior live
		// processor edits to roll back until a device is actually accepted.
		bool _acceptedStream = false;
		bool _backendLifetimeUncertain = false;
		bool _backendResetObserved = false; // Serialized lifecycle owner.
		std::uint64_t _nextQuiescenceGeneration = 0, _activeQuiescenceGeneration = 0; // Guarded by _audioMutex.
		friend class AsioStreamTestAccess;
		std::chrono::steady_clock::time_point _deviceChangeUntil{}, _lastDeviceHeartbeatAt{};
		std::chrono::milliseconds _deviceStallThreshold{500};
		std::uint64_t _lastDeviceHeartbeat = 0u;
		// Lifecycle writes; job admission recovery reads. Failure stays closed until explicit recovery.
		std::atomic<bool> _callbackRecoveryBlocked{false}; // lifecycle owner; blocks resume/replacement until stop is confirmed
		// A driver that cannot confirm stop retains its callback userdata. The context
		// fences host access separately from engine admission during final teardown.
		struct CallbackContext
		{
			// Host: lifecycle writer/backend reader; Readers: backend writers/final
			// teardown reader. Sequential consistency fences late backend ingress
			// against nulling Host and draining the readers that observed it.
			// OutputChannels: prepared with the backend stopped; callback reads only
			// for silence after Host teardown. Quarantined with an uncertain driver.
			std::atomic<AudioHost*> Host{ nullptr };
			std::atomic<unsigned int> Readers{ 0u };
			std::atomic<unsigned int> OutputChannels{ 0u };
		};
		std::unique_ptr<CallbackContext> _callbackContext;
		bool _lastInitReplacedStream = false;
		std::shared_ptr<ChannelMixer> _channelMixer;
		void MixMetronome(float* output, unsigned int channels, unsigned int frames,
			unsigned int sampleRate, const ninjam::NinjamTiming& remote, const utils::Timer* clock, const PlaybackRateBlock& rateBlock) noexcept;
		bool _metronomeWasRemote = false;
		NinjamMetronome _ninjamMetronome;
		ninjam::NinjamMetronomeTimingState _ninjamMetronomeTimingState;
		ninjam::NinjamTimingObservationMailbox _ninjamTimingMailbox;
		std::mutex _ninjamDesiredTimingPublishMutex;
		ninjam::NinjamDesiredTransportStateMailbox _ninjamDesiredTimingMailbox;
		std::atomic<std::uint64_t> _lastAppliedTimingReceiptSequence{ 0u };
		std::atomic<std::uint64_t> _lastAppliedDesiredVersion{ 0u };
		std::atomic<std::uint64_t> _lastAppliedSessionEpoch{ 0u };
		std::atomic<std::uint64_t> _lastAppliedDesiredGeneration{ 0u };
		std::atomic<ninjam::NinjamDesiredTimingIntent> _lastAppliedDesiredIntent{
			ninjam::NinjamDesiredTimingIntent::NoSync };
		std::atomic<ninjam::NinjamLocalFollowPolicy> _lastAppliedDesiredPolicy{
			ninjam::NinjamLocalFollowPolicy::NoSync };
		std::atomic<std::uint64_t> _lastAppliedTimingSceneCoordinate{ 0u };
		std::atomic<long long> _lastAppliedLocalSourceCorrectionSamps{ 0 };
		// Audio writer/job readers; bracketed by the existing receipt sequence.
		// Lifetime follows AudioHost and its stopped-before-destruction callback.
		std::atomic<unsigned long> _lastAppliedSourceLengthSamps{ 0ul };
		std::atomic<unsigned long> _lastAppliedRemoteLengthSamps{ 0ul };
		std::atomic<std::int64_t> _lastAppliedSourceCoordinateSamps{ 0 };
        std::atomic<unsigned int> _lastAppliedGridBpi{0u};
        std::atomic<float> _lastAppliedGridTempo{0.0f};
        std::atomic<std::int64_t> _lastAppliedGridOrigin{0};
        std::atomic<bool> _lastAppliedPreserveMaster{false};
    public:
        struct LocalMasterReference
        {
            unsigned long Length = 0ul;
            unsigned int Grain = 0u, Bpi = 0u;
            utils::Timer::QuantisationType Quantisation = utils::Timer::QUANTISE_OFF;
            double RecordingRate = 1.0;
        };
        // Exporter holds the existing callback drain and session writer exclusion.
        std::optional<LocalMasterReference> LocalMasterReferenceForSaveAfterReadersStopped() const noexcept;
    private:
        LocalMasterReference _localMasterReference;
        PlaybackRate _playbackRate;
        PlaybackRateHistory _playbackRateHistory{1u};
        std::uint64_t _rateHistoryWindow = 0u;
        std::atomic<std::uint64_t> _rateReceiptSequence{0u}, _rateReceiptRevision{0u};
        std::atomic<double> _rateReceiptTarget{1.0}, _rateReceiptApplied{1.0};
        std::atomic<bool> _rateReceiptFollowing{false};
        std::atomic<bool> _rateReceiptUnsupported{false}, _rateReceiptAligning{false};
        std::atomic<std::uint64_t> _rateReceiptAuthorityVersion{0u}, _rateReceiptEpoch{0u};
        std::atomic<bool> _rateReceiptPending{false};
        bool _playbackControlPending = false;
        bool _playbackAuthoritySuspended = false;
        double _pendingPlaybackTarget = 1.0;
        unsigned int _rateAdmissionFrames = 0u;
        bool _unsupportedRemoteRate = false, _playbackAligning = false; // Audio-owned.
        std::atomic<std::uint32_t> _rateReceiptMasterLength{0u}, _rateReceiptGrain{0u}, _rateReceiptFullBpi{0u};
        std::atomic<double> _rateReceiptTempo{0.0};
        std::atomic<std::uint64_t> _rateReceiptMasterRevision{0u};
        void PublishPlaybackRateReceipt(const utils::Timer* clock = nullptr, unsigned sampleRate = 0u) noexcept;
		LocalTransportOffsetLoopFracMailbox _localTransportOffsetLoopFracMailbox;
		LocalMasterTimingMailbox _localMasterTimingMailbox;
		LocalMasterTimingRequest _preparedLocalMasterTiming{}; // Callback owner.
		std::uint64_t _preparedLocalMasterSceneSample = 0u;
		std::uint32_t _preparedLocalMasterPhase = 0u;
		// Low bits: preparing=0, activation claimed=1, activated=2, cancelled=3.
        static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
        std::atomic<std::uint64_t> _localMasterActivationGate{0u};
        std::atomic<std::uint64_t> _localMasterCommitVersion{ 0u };
		std::atomic<std::uint64_t> _localMasterCancelledVersion{ 0u };
		std::atomic<std::uint64_t> _localMasterActivatedVersion{ 0u };
		std::atomic<std::uint64_t> _localMasterPreparationRetryVersion{ 0u };
		std::atomic<std::uint64_t> _localMasterReceiptSequence{ 0u };
		std::atomic<std::uint64_t> _localMasterReceiptVersion{ 0u };
		std::atomic<std::uint64_t> _localMasterReceiptOldAbsolute{ 0u };
		std::atomic<std::uint32_t> _localMasterReceiptNewPhase{ 0u };
		std::atomic<std::uint32_t> _localMasterReceiptNewLength{ 0u };
		base::PublishedAudioSnapshot<utils::Timer> _timingClock;
		// Last successful callback lease is the bounded-publication fallback.
		base::PublishedAudioSnapshot<utils::Timer>::Lease _lastAudioTimingClock;
		std::uint64_t _ninjamTimingObservationSequence = 0u;
		double _localTransportOffsetLoopFrac = 0.0;
		unsigned long _localTransportOffsetMasterLength = 0ul;
		long long _localTransportOffsetTargetSamps = 0;
        std::uint64_t _localTransportOffsetTimingVersion = 0u;
        double _localTransportOffsetReferenceRate = 1.0;
		std::atomic_bool _ninjamMetronomeEnabled{ false };
		std::atomic<float> _metronomeLevel{ 1.0f };

		std::atomic<std::uint64_t> _audioSampleCounter{ 0 };
		// Replaced only with callback admission closed, then read by callback.
		std::uint64_t _captureHistoryEpochDeviceSample = 0u;
		midi::MidiClockAnchor _midiClockAnchor;
		static constexpr unsigned int _AdcPeakChannels = 32u;
		std::array<std::atomic<float>, _AdcPeakChannels> _adcPeaks{};

		base::PublishedAudioSnapshot<const StationInventory> _audioStations;
		// Serialized job writes; audio borrows transiently and publishes receipt.
		// Reclaim application references off callback. Stop reader before teardown.
		base::PublishedAudioSnapshot<const engine::AuditionMix> _audition;
		base::PublishedAudioSnapshot<const engine::AuditionMix>::Lease _appliedAudition;
		base::PublishedAudioSnapshot<const engine::GroupMuteApplication> _groupMuteApplication;
		std::uint64_t _groupLatestVersion = 0u; // writer only, under retention mutex
		std::uint64_t _groupAppliedVersion = 0u; // audio only
		std::atomic<std::uint64_t> _groupMuteReceipt{ 0u };
		// Constructed with AudioHost, so an empty station set never triggers local-static
		// initialization or STL debug iterator allocation on the audio callback.
		const std::vector<std::shared_ptr<engine::Station>> _emptyStations;
		// Declared after its publisher so teardown releases this lease first.
		base::PublishedAudioSnapshot<const StationInventory>::Lease
			_lastAudioStations;
	// Retain snapshots off audio so callback references cannot become the last owner.
		base::PublishedAudioSnapshot<const engine::RigSnapshot> _pendingRigSnapshot;
		// Replacing this handle must not destroy the last snapshot or Trigger on audio.
		base::PublishedAudioSnapshot<const engine::RigSnapshot>::Lease _audioAppliedRigSnapshot;
		std::atomic<std::uint64_t> _rigTriggerTransitionRequestRevision{ 0u };
		std::atomic<std::uint64_t> _rigTriggerTransitionAcceptedRevision{ 0u };
		base::PublishedAudioSnapshot<const engine::RigSnapshot> _rigTriggerTransitionCandidate;
		std::atomic<std::uint64_t> _transitionReadyRigRevision{ 0u };
		std::atomic<std::uint64_t> _rejectedRigRevision{ 0u };
		std::mutex _retainedRigSnapshotsMutex;
		std::vector<std::shared_ptr<const engine::RigSnapshot>> _retainedRigSnapshots;
		std::atomic<std::uint64_t> _appliedRigRevision{ 0u };
		std::atomic<std::uint64_t> _audioCallbackHeartbeat{ 0u };
		// Callback-only short peak hold for admission of muted VST warm-up.
		double _recentWork = 0.0;
		bool _interrupted = false;
		// One callback may own the engine. Close shares the admission word, so a
		// late callback cannot race a quiescent owner's lifecycle pump.
		static constexpr std::uint32_t _CallbackAdmissionClosed = 2u;
		static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
		std::atomic<std::uint32_t> _callbackAdmission{ 0u };
		struct PreparedBlockEdit
		{
			enum class Result : std::uint8_t { Pending, Rejected, Adopted };
			const StationInventory* Inventory;
			const engine::GroupMuteApplication* GroupMute;
			const std::function<bool()>& Validate;
			const std::function<void()>& Adopt;
			std::atomic<Result> Receipt{Result::Pending};
		};
		void ApplyPreparedEditAtAudioBoundary(PreparedBlockEdit& edit) noexcept;
		static_assert(std::atomic<PreparedBlockEdit*>::is_always_lock_free);
		static_assert(std::atomic<PreparedBlockEdit::Result>::is_always_lock_free);
		std::atomic<PreparedBlockEdit*> _pendingBlockEdit{ nullptr };
		// Rejected callbacks cannot borrow prepared parameters while the job owner
		// has the gate. This scalar supplies only the output silencing geometry.
		std::atomic<unsigned int> _callbackOutputChannels{ 0u };
		std::unique_ptr<OutputRecorder> _outputRecorder = std::make_unique<OutputRecorder>();
		LiveInputMonitor _liveInputMonitor;
		void ApplyOutputGain(float* output, unsigned int channels, unsigned int frames) noexcept;
		std::atomic<float> _outputGain{1.f};
		float _appliedOutputGain = 1.f; // Callback only while running.
		std::array<std::atomic<float>, 2> _outputPeaks{};
		std::uint64_t _audioRigRevision = 0u;
		std::shared_ptr<ninjam::NinjamController> _ninjamController;
		// Audio-thread owned phase-map geometry. The map is rebased after every
		// accepted common correction so the next block cannot undo it.
		ninjam::NinjamLocalFollowPolicy _activeNinjamFollowPolicy = ninjam::NinjamLocalFollowPolicy::NoSync;
		ninjam::NinjamDesiredTransportState _appliedNinjamTiming{};
		ninjam::SyncPhaseMap _syncPhaseMap;
		// Recording geometry survives loss/suspension of remote authority. Audio-owned.
		unsigned long _retainedNinjamSourceLengthSamps = 0ul;
		bool _captureMappedSourceAnchorsAfterOffset = false;
		bool _mappedSourceHandledAtCommandBoundary = false;
		TickCallback _tickCallback;
	};
}
