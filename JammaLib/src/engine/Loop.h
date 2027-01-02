#pragma once
#include "../vst/ChildRackState.h"
#include "../audio/InputHistory.h"
#include "../audio/ChildSend.h"
#include "../audio/PlaybackRate.h"

// Audio recording/playback entity within a LoopTake; owns its buffers, logical
// length, read/write positions, fades, and loop-local phase.

#include <atomic>
#include <functional>
#include <string>
#include <memory>
#include <mutex>
#include <limits>
#include <span>
#include <stop_token>
#include "ActionReceiver.h"
#include "../base/BounceWriter.h"
#include "Tweakable.h"
#include "ResourceUser.h"
#include "GlUtils.h"
#include "../graphics/LoopModel.h"
#include "../graphics/SpectralModel.h"
#include "../base/Jammable.h"
#include "../base/PublishedAudioSnapshot.h"
#include "../gui/GuiModel.h"
#include "../io/FileReadWriter.h"
#include "../io/JamFile.h"
#include "../audio/BufferBank.h"
#include "../spectral/SpectralSource.h"
#include "../spectral/SpectralEditState.h"
#include "../spectral/SpectralPlaybackSnapshot.h"
#include "../audio/AudioMixer.h"
#include "../audio/Hanning.h"
#include "../graphics/VU.h"
#include "../graphics/GlDrawContext.h"
#include "../resources/WavResource.h"
#include "../vst/VstChain.h"
#include "../vst/RackMove.h"
#include "../audio/PlaybackDelay.h"

namespace engine
{
	class LoopParams :
		public base::JammableParams
	{
	public:
		LoopParams() = default;

		LoopParams(base::JammableParams params,
			std::string wav) :
			base::JammableParams(params),
			Wav(wav)
		{
		}

	public:
		std::string Id;
		std::string TakeId;
		std::string Wav;
		std::string PlayTexture;
		std::string RecordTexture;
		std::string OverdubTexture;
		std::string PunchTexture;
		unsigned int Channel = 0u;
		unsigned int FadeSamps = constants::DefaultFadeSamps;
	};

	class Loop :
		public base::Jammable,
		public base::AudioSink
	{
	public:
		audio::SendGain FxSend;
		enum LoopPlayState
		{
			STATE_INACTIVE,
			STATE_RECORDING,
			STATE_PLAYINGRECORDING,
			STATE_PLAYING,
			STATE_OVERDUBBING,
			STATE_PUNCHEDIN,
			STATE_OVERDUBBINGRECORDING
		};

	public:
		Loop(LoopParams params,
			audio::AudioMixerParams mixerParams);
		~Loop();

		// Copy
		Loop(const Loop&) = delete;
		Loop& operator=(const Loop&) = delete;

		Loop(Loop&&) = delete;
		Loop& operator=(Loop&&) = delete;

	public:
		static std::optional<std::shared_ptr<Loop>> FromFile(LoopParams loopParams,
			io::JamFile::Loop loopStruct,
			std::wstring dir,
			const std::vector<float>* preparedSamples = nullptr);
		static std::optional<std::vector<float>> ReadSavedSamples(
			const io::JamFile::Loop& descriptor, const std::wstring& filename,
			std::optional<unsigned int> expectedSampleRate = {}, std::stop_token stop = {},
			const std::function<void(std::size_t)>& reserveBytes = {});
		static audio::AudioMixerParams GetMixerParams(utils::Size2d loopSize,
			audio::BehaviourParams behaviour);

		virtual std::string ClassName() const override { return "Loop"; }
		virtual MultiAudioPlugType MultiAudioPlug() const override { return MULTIAUDIOPLUG_BOTH; }
		virtual void SetSize(utils::Size2d size) override;
		virtual void Draw3d(base::DrawContext& ctx, unsigned int numInstances, base::DrawPass pass) override;
		// Read source data from BufferBank into outBuf, handling crossfade.
		// Returns the number of samples written to outBuf (0 if not playing).
		// Pure data-out method — no destination parameter.
		unsigned int ReadBlock(float* outBuf,
			int sampOffset,
			unsigned int numSamps, const audio::DacRenderContext* dac = nullptr,
            std::uint32_t trigger = 0u, std::int64_t delay = 0, unsigned int channel = 0u);

		// Reads source data via ReadBlock, then routes to destination
		// via mixer->WriteBlock → behaviour->ApplyBlock → dest->OnBlockWriteChannel.
		struct SourceReadTrajectory
		{
			std::span<const double> Positions; // Capture-relative source coordinates, shared by channels.
			double BodyOrigin = 0.0;
		};
		struct RenderRoute
		{
			unsigned Channel;
			std::unique_ptr<const audio::MixBehaviour> Wiring;
		};

		void WriteBlock(const std::shared_ptr<base::MultiAudioSink> dest,
			const std::shared_ptr<base::BounceWriter> bounceWriter,
			int sampOffset,
			unsigned int numSamps, const audio::DacRenderContext* dac = nullptr,
            std::uint32_t trigger = 0u, std::int64_t delay = 0, unsigned int channel = 0u,
			vst::VstChain* preparedChain = nullptr, bool usePreparedChain = false,
			const SourceReadTrajectory* sourceTrajectory = nullptr, audio::PlaybackDelay* rackOutputDelay = nullptr,
			bool parentPrinted = false, const double* gainTarget = nullptr,
			const RenderRoute* route = nullptr, audio::ChildSend::Buffer* parentSend = nullptr);
		virtual void EndMultiPlay(unsigned int numSamps) override;
		// Audio boundary only. All readers replay the same immutable block; only
		// EndMultiPlay commits the fractional source phase.
		void SetPlaybackRateBlockAtAudioBoundary(const audio::PlaybackRateBlock& block,
			double recordingRate = 1.0) noexcept;
		static constexpr double MinimumSourceRate = 3.0 / 16.0;
		static constexpr double MaximumSourceRate = 5.0;
		void SetCaptureSourceAtAudioBoundary(const Loop* source, double sourceBodyOrigin) noexcept
		{ _captureSource = source; _captureSourceBodyOrigin = sourceBodyOrigin; }
		void SetCaptureInputHistoryAtAudioBoundary(const audio::InputHistoryView& history, unsigned int channel) noexcept;
		void FlushPendingCaptureAtAudioBoundary() noexcept;
		void SetCaptureRateHistoryAtAudioBoundary(const audio::PlaybackRateHistory* history,
			std::uint64_t physicalInputStart, const audio::SourcePosition& sourceOrigin, double baseline) noexcept;

		virtual void OnBlockWrite(const base::AudioWriteRequest& request, int writeOffset) override;
		virtual void EndWrite(unsigned int numSamps,
			bool updateIndex) override;
		friend class FreezeOperation;
		virtual bool Mute() override;
		virtual bool UnMute() override;
		// UI admission only: audition replacement source without changing raw flags.
		bool AllowReplacementPlayback() noexcept;
		bool AuditionExcludedAudio = false; // Audio thread only.
		bool IsMuted() const override;
		bool IsUserOrSourceMuted() const noexcept;
		void SetStationMuteControl(const std::shared_ptr<const std::atomic<bool>>& control) noexcept { _stationMuteControl = control; }
		void SetGroupMutedAudio(bool muted) noexcept;
		void SetCaptureSourceMuteControl(
			const std::shared_ptr<const audio::CaptureSourceMuteControl>& control) noexcept;
		virtual void Reset() override;
		virtual void Update();
		void UpdateCapacity();
		void RefreshVisualModel();
		std::shared_ptr<LoopModel> Model() const noexcept { return _model; }
		// Presentation-only, called with the scene/layout read ownership on the window thread.
		graphics::CameraBounds CameraBoundsInParent(float parentVisualScale = 1.0f) const;
		float UnfittedVisualHalfHeight(float parentVisualScale) const;
		void SetSpectralMorph(float morph) noexcept { _spectralMorph = std::clamp(morph, 0.0f, 1.0f); }
		// UI/render owner only; never called from audio. Lazy editor-only geometry.
		void SetSpectralModel(std::shared_ptr<graphics::SpectralModel> model);
		std::shared_ptr<graphics::SpectralModel> SpectralModel() const noexcept { return _spectralModel; }
		bool CanRefreshVisualModel() const noexcept;

		unsigned int LoopChannel() const;
		void SetLoopChannel(unsigned int channel);
		std::string Id() const;
		LoopPlayState PlayState() const { return _playState.load(std::memory_order_relaxed); }
		unsigned long LoopLength() const noexcept { return _loopLength.load(std::memory_order_relaxed); }
		// Prepared local-master activation only; storage/tail and playback state stay intact.
		bool CanSetLogicalLengthAtAudioBoundary(unsigned long length) const noexcept;
		void SetLogicalLengthAtAudioBoundary(unsigned long length) noexcept;
		// Advisory editor eligibility only. The bounded copy runs on the callback
		// itself; state checks alone cannot protect an off-audio PCM read.
		virtual bool SupportsSpectralEditing() const noexcept { return true; }
		bool CanEditAudioSource() const noexcept;
        bool CanUseAsTimingReference() const noexcept;
		// UI-owner operations. No BufferBank PCM is read by the requesting thread.
		std::shared_ptr<spectral::SpectralSourceCapture> RequestSpectralSource(std::string& reason,
            const std::shared_ptr<spectral::SpectralResourceBudget>& budget = nullptr,
            const spectral::SpectralSourceLayout* retainedLayout = nullptr);
		void CancelSpectralSourceCapture();
		bool IsCurrentSpectralSource(const spectral::SpectralSource& source) const noexcept;
		std::uint64_t AudioSourceGeneration() const noexcept
		{
			return _audioSourceGeneration.load(std::memory_order_acquire);
		}
		bool PublishSpectralEdit(
			std::shared_ptr<const spectral::SpectralEditState> state, std::string& reason);
		std::shared_ptr<const spectral::SpectralEditState> SpectralEdit() const;
		// Off-audio publication. Reject stale source/component revisions; callback
		// leases keep active/transition content alive without owning destruction.
		bool PublishSpectralPlayback(
			std::shared_ptr<const spectral::SpectralPlaybackSnapshot> snapshot, std::string& reason);
		// UI-owned Undo/cancellation barrier; existing audible content may remain
		// until a newer result is ready, but older queued results cannot be adopted.
		void InvalidateSpectralResultsBefore(std::uint64_t spectralRevision,
            std::uint64_t expectedGeneration);
		std::shared_ptr<const spectral::SpectralPlaybackSnapshot> SpectralPlayback() const;
		std::uint64_t AppliedSpectralRevision() const noexcept
		{
			return _appliedSpectralRevision.load(std::memory_order_acquire);
		}
		// Immutable edited output export; no mutable bank reads and gain applied once.
		static std::vector<float> ExportSpectralSamples(
			const spectral::SpectralPlaybackSnapshot& snapshot, bool retainPhysicalTail = false);
		// Recorded storage length is an upper bound for any logical loop length.
		// It intentionally remains distinct after first-master tail normalisation.
		unsigned long PhysicalLoopLength() const noexcept
		{
			const auto length = _bufferBank.Length();
			return length > constants::MaxLoopFadeSamps ? length - constants::MaxLoopFadeSamps : 0ul;
		}
		static double CalcDrawRadius(unsigned long loopLength);
		// Legacy raw-bank export requires a stopped callback; edited output uses
		// ExportSpectralSamples with an immutable captured revision.
		std::vector<float> ExportSamples(bool retainPhysicalTail = false) const;
		std::vector<float> ExportOriginalSamplesQuiescent(bool retainPhysicalTail = false) const;
		std::vector<float> ExportCrossfadedSamplesQuiescent() const;
		io::JamFile::Loop ToJamFile(const std::string& wavFilename, const vst::SavedStateLookup* savedState = nullptr) const;
		void SetMixerLevel(double level);
		// UI wiring keeps a weak reference; this Loop owns the post-gain source.
		std::shared_ptr<audio::AudioMixer> Mixer() const noexcept { return _mixer; }
		void SetMasterVisualScale(float scale) noexcept;
		void SetPickerLayoutHeight(float availableHeight) noexcept;
		void SetVisualUpdatesEnabled(bool enabled);
		bool Load(const io::WavReadWriter& readWriter);
		void Record();
		void Play(unsigned long index,
			unsigned long loopLength,
			bool continueRecording);
		// Directly re-position the play cursor to index without altering the state
		// machine.  Call only from a coherent reposition path (e.g. anchor re-derive
		// at remote interval wrap); the loop must already be in a playing state.
		void SetPlayIndex(unsigned long index) noexcept
		{
			const auto len = _loopLength.load(std::memory_order_relaxed);
			if (len == 0ul) return;
			_playIndex.store(index < len ? index : index % len, std::memory_order_relaxed);
			_playbackFraction = 0.0;
		}
		void SetSceneAnchor(unsigned long anchor) noexcept
		{
			_sceneAnchor.store(anchor, std::memory_order_relaxed);
			_hasSceneAnchor.store(true, std::memory_order_release);
		}
		bool HasSceneAnchor() const noexcept { return _hasSceneAnchor.load(std::memory_order_acquire); }
		unsigned long SceneAnchor() const noexcept { return _sceneAnchor.load(std::memory_order_relaxed); }
		void InvalidateSceneAnchor() noexcept { _hasSceneAnchor.store(false, std::memory_order_release); }
		void ShiftPlayIndex(long long deltaSamps) noexcept;
		// Positive SHFT delays this audio source; transport/anchor cursors stay unchanged.
		void SetPlaybackOffsetSamps(std::int32_t samples) noexcept { _playbackOffsetSamps.store(samples, std::memory_order_relaxed); }
		std::int32_t PlaybackOffsetSamps() const noexcept { return _playbackOffsetSamps.load(std::memory_order_relaxed); }
		// Owner-published take/station/global sum; persisted at those owners only.
		void AdoptInheritedPlaybackOffsetAtAudioBoundary() noexcept;
		void SetInheritedPlaybackOffsetSamps(std::int32_t samples) noexcept { _inheritedPlaybackOffsetSamps.store(samples, std::memory_order_relaxed); }
		std::int64_t TotalPlaybackOffsetSamps() const noexcept
		{ return static_cast<std::int64_t>(PlaybackOffsetSamps()) + _inheritedPlaybackOffsetSamps.load(std::memory_order_relaxed); }
		// Before first audio publication, initial targets are already exact for presentation.
		double AppliedPlaybackOffsetSamps() const noexcept
		{ return _playbackOffsetPublished.load(std::memory_order_acquire)
			? _appliedPlaybackOffsetSamps.load(std::memory_order_relaxed) : TotalPlaybackOffsetSamps(); }
		unsigned long PlaybackBodyIndex() const noexcept;
		static unsigned long OffsetBodyIndex(unsigned long phase, unsigned long length, std::int64_t offset) noexcept;
		unsigned long PlayIndex() const noexcept
		{
			return _playIndex.load(std::memory_order_relaxed);
		}
		unsigned long BodyPlayIndex() const noexcept
		{
			const auto length = _loopLength.load(std::memory_order_relaxed);
			if (length == 0ul)
				return 0ul;
			const auto index = _playIndex.load(std::memory_order_relaxed);
			return (index + length - constants::MaxLoopFadeSamps) % length;
		}
		double FractionalBodyPlayIndex() const noexcept { return BodyPlayIndex() + _playbackFraction; }
		void SetBodyPlayIndex(unsigned long index, double fraction = 0.0) noexcept
		{
			const auto length = _loopLength.load(std::memory_order_relaxed);
			if (length == 0ul)
				return;
			_playIndex.store(constants::MaxLoopFadeSamps + (index % length), std::memory_order_relaxed);
			_playbackFraction = fraction;
		}
		void EndRecording();
		// Capture cursor uses signed physical storage coordinates. Configure before
		// publication; cursor/coverage are callback-owned, completion is job-owned.
		void ConfigureTriggerCapture(std::int64_t begin, bool requireAdc, bool requireBounce, bool requirePunchAdc = true) noexcept;
		void SetTriggerCaptureCursor(std::int64_t cursor) noexcept;
		bool SetTriggerCaptureLength(unsigned long length) noexcept;
		bool TriggerCaptureComplete() const noexcept;
        bool CanUseTemporaryPlayback(unsigned long bodyPhase, unsigned int count) const noexcept;
		bool TriggerCaptureCoverageValid() const noexcept { return _triggerCaptureCoverageValid.load(std::memory_order_acquire); }
		bool TriggerCaptureReady(unsigned long bodyPhase, unsigned int count) const noexcept;
		void NormalizeTriggerCapture();

		void Ditch();
		void Overdub();
		void PunchIn();
		void PunchOut();
		bool IsPunchInActive() const noexcept { return _isPunchInActive.load(std::memory_order_relaxed); }
		double LoopIndexFrac() const noexcept;

		// VST chain management — staging only; actual load/unload happens on the
		// job thread after CommitChanges() queues the appropriate job.
		std::string LoadVstPlugin(std::wstring path,
			std::vector<std::uint8_t> initialState = {});
		// Startup-only: synchronously construct and publish one plugin before this
		// loop can enter an audio snapshot.
		bool LoadVstPluginSynchronously(io::JamFile::VstEntry saved, bool retainUnavailable = true);
		void RestoreFrozen(const std::vector<io::JamFile::VstEntry>& entries, std::shared_ptr<vst::VstChain> chain)
			{ _vstRack.RestoreFrozen(entries, std::move(chain)); }
		void UnloadVstPlugin(size_t index);
		vst::VstRackSlot GetVstRackSlot() const;
		bool LoadManagedVstPlugin(std::wstring path, const std::string& identity = {});
		bool UnloadManagedVstPlugin(const std::string& identity);
		void ForceUnloadAllVstPlugins();
		void SetSampleRate(float sampleRate);
		void SetBlockSize(unsigned int blockSize) { _blockSize = blockSize; }
		float GetSampleRate() const noexcept { return _sampleRate.load(std::memory_order_relaxed); }
		unsigned int GetBlockSize() const noexcept { return _blockSize; }

		// Non-RT accessor to retrieve a loaded plugin instance (or nullptr).
		std::shared_ptr<vst::IVstPlugin> GetVstPlugin(size_t index) const;
		std::vector<vst::VstRackSlot> GetVstRackSlots(std::size_t offset = 0u) const;
		bool PendingRackChanges() const { return _vstRack.PendingForProject(); }
		std::uint64_t RackRevision() const noexcept { return _vstRack.Revision(); }
		bool MoveVstSlot(const vst::RackMove& move);
		void SetAllowedMidiChannels(const std::vector<int>& channels);
		bool InstallCapturedRack(const io::JamFile::MidiStreamRack& rack, unsigned int channel,
			std::string streamId, const std::shared_ptr<vst::VstChain>& chain, const std::function<bool()>& publish);
		const std::string& CapturedMidiStreamId() const noexcept { return _vstRack.CapturedMidiStreamId(); }
		const std::vector<int>& AllowedMidiChannels() const noexcept { return _vstRack.AllowedMidiChannels(); }
		std::uint16_t AllowedMidiChannelMask() const noexcept { return _vstRack.AllowedMidiChannelMask(); }
		const std::array<midi::MidiChannelRoute,16>& MidiChannelRoutes() const noexcept { return _vstRack.ChannelRoutes(); }
		bool SetMidiChannelRoutes(std::array<midi::MidiChannelRoute,16> routes, std::uint64_t revision);
		bool RestoreMidiRouting(const std::vector<int>& channels, std::array<midi::MidiChannelRoute,16> routes);
		std::shared_ptr<vst::VstChain> PreparedVstChain() const { return _vstRack.ActiveChain(); }

		void SetAutomationTopologyChangedCallback(std::function<void()> changed)
			{ _automationTopologyChanged = std::move(changed); }
		std::shared_ptr<vst::IVstPlugin> FindVstPlugin(const vst::IVstPlugin* observer,
			const std::string& identity, std::size_t& index) const
		{
			const auto chain = _vstRack.ActiveChain();
			return chain ? chain->FindPlugin(observer, identity, index) : nullptr;
		}
		bool OwnsPlugin(const vst::IVstPlugin* plugin) const noexcept
		{
			const auto chain = _vstRack.ActiveChain();
			return chain && chain->ContainsPlugin(plugin);
		}
		bool ReconfigureVstFormat(float sampleRate, unsigned int blockSize);

		// Job-owner compensation setup; polling/configuration may allocate or
		// dispatch to a controller. Clear is callback-only and constant time.
		void PollPlaybackPluginChanges() const noexcept;
		bool CanConfigureRecordedPlaybackDelay(unsigned int delaySamps) const;
		bool ConfigureRecordedPlaybackDelay(unsigned int delaySamps);
		void ClearRecordedPlaybackDelay() noexcept;
		// Real-time-safe latency sum of the published loaded, non-bypassed chain.
		int CurrentVstLatencySamps() const noexcept
		{
			auto chain = _vstRack.BorrowChain();
			return chain ? chain->GetLatencySamples() : 0;
		}

		virtual actions::ActionResult OnAction(actions::JobAction action) override;

	protected:
		static LoopModel::LoopModelState _GetLoopModelState(base::DrawPass pass, LoopPlayState state, bool isMuted);
		virtual unsigned long _ModelDisplayLength(bool isRecording, unsigned long actualLoopLength) const;
		virtual double _DrawRadiusScale() const noexcept { return 1.0; }
		virtual void _ApplyLoopVisualModel(const audio::BufferBank& buffer,
			unsigned long actualLength,
			unsigned long displayLength,
			unsigned long offset,
			float radius);
		void _CommitChanges(std::vector<actions::JobAction>& jobs) override;

		void _UpdateLoopModel();
		void _ForceUpdateLoopModel();

	protected:
		// Generation is scalar-only on callback/control threads. PCM copy progress is
		// callback-owned; publication/retirement is UI-owned, pumped by CommitChanges().
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
		static_assert(std::atomic<float>::is_always_lock_free);
		std::atomic<std::uint64_t> _audioSourceGeneration{ 1u };
		const std::shared_ptr<const spectral::SpectralSourceIdentity> _audioSourceIdentity =
			std::make_shared<const spectral::SpectralSourceIdentity>();
		// Serializes publication/collection on non-audio UI/configuration threads.
		std::mutex _audioSourcePublicationMutex;
		base::PublishedAudioSnapshot<spectral::SpectralSourceCapture> _audioSourceCapture;

		// Edit owner/export/UI only; atomic shared ownership is never used by audio.
		std::atomic<std::shared_ptr<const spectral::SpectralEditState>> _spectralEdit;
		base::PublishedAudioSnapshot<const spectral::SpectralPlaybackSnapshot> _spectralPlayback;
		// Audio reader only. Declared after publisher so leases release before it.
		base::PublishedAudioSnapshot<const spectral::SpectralPlaybackSnapshot>::Lease _activeSpectral;
		base::PublishedAudioSnapshot<const spectral::SpectralPlaybackSnapshot>::Lease _previousSpectral;
		unsigned int _spectralTransitionSamps = 0u;
		unsigned int _spectralTransitionProgress = 0u;
		std::atomic<std::uint64_t> _appliedSpectralRevision{ 0u };
		std::atomic<std::uint64_t> _minimumSpectralRevision{ 0u };
        std::atomic<std::uint64_t> _minimumSpectralGeneration{ 0u };

		bool _triggerCapture = false;
		bool _triggerCaptureRequiresAdc = true;
		bool _triggerCaptureRequiresBounce = false;
		bool _triggerPunchRequiresAdc = true;
		std::int64_t _triggerCaptureBegin = 0;
		std::int64_t _triggerCaptureCursor = 0; // callback only
		std::int64_t _triggerAdcBlockThrough = 0; // callback only
		std::atomic<bool> _triggerCaptureCoverageValid{ true };
		std::atomic<std::int64_t> _triggerCaptureEnd{ (std::numeric_limits<std::int64_t>::max)() };
		std::atomic<std::int64_t> _triggerAdcThrough{ 0 };
		std::atomic<std::int64_t> _triggerBounceThrough{ 0 };
		std::atomic<bool> _triggerCaptureNormalized{ false };
		bool _visualUpdatesEnabled;
		std::atomic<bool> _isPunchInActive;
		// Current playback position, in samples. Advanced by ReadBlock().
		// Source coordinates exclude plugin latency. Recorded material compensation
		// precedes rack injection; bounce/source capture keep their coordinates.
		std::atomic<std::int32_t> _playbackOffsetSamps{ 0 };
		std::atomic<std::int32_t> _inheritedPlaybackOffsetSamps{ 0 };
		std::atomic<double> _appliedPlaybackOffsetSamps{ 0.0 };
		std::atomic<bool> _playbackOffsetPublished{ false };
		// Callback-owned trajectory; reads evaluate it without advancing it.
		bool _playbackOffsetInitialised = false;
		double _playbackOffsetStart = 0.0, _playbackOffsetEnd = 0.0, _playbackOffsetRate = 0.0;
		unsigned long _playbackOffsetLength = 0ul;
		double _NextPlaybackOffset(double value, double baseIncrement, double sharedCorrection) const noexcept;
		double _playbackOffsetDamping = 480.500173611;
		void _AdvancePlaybackOffset(unsigned int numSamps) noexcept;
		void _InitialisePlaybackOffset() noexcept;
		void _PreparePlaybackOffsetTarget() noexcept;
		std::int32_t _localOffsetTarget = 0, _inheritedOffsetTarget = 0;
		const Loop* _captureSource = nullptr; // Source take is pinned by active bounce scope.
		double _captureSourceBodyOrigin = 0.0;
		float _ReadSourceBodySample(double sourcePosition, unsigned int frame) const noexcept;
		const audio::PlaybackRateHistory* _captureRateHistory = nullptr; // Borrowed for this callback only.
		std::uint64_t _capturePhysicalInputStart = 0;
		audio::SourcePosition _captureSourceOrigin;
		double _captureRecordingRate = 1.0;
		struct CaptureInterpolation
		{
			bool Valid = false;
			std::uint64_t Frame = 0;
			double Position = 0.0;
			float Sample = 0.0f;
		};
		CaptureInterpolation _monitorCaptureInterpolation{};
		audio::InputHistoryView _captureInputHistory;
		unsigned int _captureInputChannel = 0;
		static constexpr unsigned int CaptureInterpolationSamples = 2u;
		// Frozen child SHFT recurrence, replayed by readers and pending capture.
		struct PlaybackOffsetCursor
		{
			PlaybackOffsetCursor() = default;
			explicit PlaybackOffsetCursor(const Loop& loop) noexcept;
			double Value = 0.0, Target = 0.0, Damping = 1.0, RecordingRate = 1.0, ConstantIncrement = 1.0;
			bool ConstantRate = true;
			audio::PlaybackRateCursor Rate{ 1.0, 1.0, 1.0 };
			double Next() noexcept;
			static double NextValue(double value, double target, double damping,
				double baseIncrement, double sharedCorrection) noexcept;
		};
		struct CaptureRegion
		{
			std::uint64_t Cursor = 0, End = 0;
			float FadeNew = 1.0f, FadeCurrent = 0.0f;
			const Loop* SourceIdentity = nullptr; // Compared only; current bounce scope pins dereference.
			std::uint64_t SourceGeneration = 0;
			double SourceBodyOrigin = 0.0;
			PlaybackOffsetCursor SourceOffset;
		};
		struct CaptureQueue
		{
			std::array<CaptureRegion,128> Regions{};
			unsigned int First = 0, Count = 0;
		};
		std::array<CaptureQueue,2> _captureQueues{};
		std::array<float, constants::MaxBlockSize + CaptureInterpolationSamples> _captureResidualSamples{};
		std::optional<std::uint64_t> _captureResidualStart;
		std::uint64_t _captureResidualEnd = 0;
		void _QueueMappedCapture(const base::AudioWriteRequest& request, int writeOffset, bool residual) noexcept;
		void _FlushMappedCapture(bool residual) noexcept;
		void _WriteRateMappedCapture(const base::AudioWriteRequest& request, int writeOffset) noexcept;
		audio::PlaybackRateBlock _playbackRateBlock;
		double _recordingPlaybackRate = 1.0;
		double _playbackFraction = 0.0;
		std::atomic<unsigned long> _playIndex;
		std::atomic<unsigned long> _sceneAnchor{ 0ul };
		std::atomic_bool _hasSceneAnchor{ false };
		float _lastPeak;
		double _pitch;
		std::atomic<unsigned long> _loopLength;
		std::atomic<LoopPlayState> _playState;
		LoopParams _loopParams;
		std::shared_ptr<audio::AudioMixer> _mixer;
		std::shared_ptr<const std::atomic<bool>> _stationMuteControl;
		std::shared_ptr<audio::Hanning> _hanning;
		std::shared_ptr<LoopModel> _model;
		std::shared_ptr<graphics::SpectralModel> _spectralModel;
		float _spectralMorph = 0.0f;
		std::shared_ptr<graphics::VU> _vu;
		float _masterVisualScale = 1.0f;
		audio::BufferBank _bufferBank;
		audio::BufferBank _monitorBufferBank;
		vst::ChildRackState _vstRack;
		std::shared_ptr<audio::PlaybackDelay> _playbackDelay = std::make_shared<audio::PlaybackDelay>();
		// Scene-serialized topology notification only. Audio uses the prepared snapshot.
		std::function<void()> _automationTopologyChanged;
		std::atomic<float> _sampleRate{ static_cast<float>(constants::DefaultSampleRate) };
		unsigned int _blockSize{ constants::DefaultBufferSizeSamps };
		bool _MidiRoutingChanged(bool accepted = true);


	private:
		bool _RestoreBodySamples(std::span<const float> samples);
		std::size_t _CollectAudioSourceCaptures(); // Off callback only.
		void _InvalidateAudioSource() noexcept;
		void _CopySpectralSourceAtAudioBoundary() noexcept;
		void _AdvanceSpectralPlayback(unsigned int numSamps) noexcept;
		float _ReadSpectralSample(unsigned long storageIndex, unsigned int blockOffset, std::uint64_t generation) const noexcept;
		spectral::SpectralSourceLayout _SpectralSourceLayout() const noexcept;
	};
}
