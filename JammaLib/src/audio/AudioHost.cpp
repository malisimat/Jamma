#include "../../../console/DiagnosticThread.h"
// Sole block-boundary timing applicator; job-side policy arrives as complete values,
// while Station/LoopTake/Loop retain entity-specific geometry and phase.
#include "stdafx.h"
#include "AudioHost.h"
#include "LocalMetronomeTiming.h"
#include <limits>
#include "../engine/RigSnapshot.h"
#include "../engine/PerformanceGroupService.h"
#include "../ninjam/NinjamLoopAlignment.h"
#include "../utils/Timer.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <thread>

using namespace engine;
using namespace utils;

namespace audio
{
	void AudioHost::LocalTransportOffsetLoopFracMailbox::Publish(
		double normalizedLoopFrac) noexcept
	{
		const auto writingSequence = _sequence.fetch_add(1u, std::memory_order_acq_rel) + 1u;
		_normalizedLoopFrac.store(normalizedLoopFrac, std::memory_order_relaxed);
		_sequence.store(writingSequence + 1u, std::memory_order_release);
		_hasPublication.store(true, std::memory_order_release);
	}

	std::optional<double> AudioHost::LocalTransportOffsetLoopFracMailbox::ConsumeLatest() noexcept
	{
		if (!_hasPublication.load(std::memory_order_acquire))
			return std::nullopt;

		for (unsigned int attempt = 0u; attempt < _MaxReadAttempts; ++attempt)
		{
			const auto before = _sequence.load(std::memory_order_acquire);
			if ((before & 1u) != 0u)
				continue;
			if (before == _consumedSequence)
				return std::nullopt;

			const auto normalizedLoopFrac = _normalizedLoopFrac.load(std::memory_order_relaxed);
			const auto after = _sequence.load(std::memory_order_acquire);
			if (before == after)
			{
				_consumedSequence = before;
				return normalizedLoopFrac;
			}
		}

		return std::nullopt;
	}

    std::optional<AudioHost::LocalMasterReference> AudioHost::LocalMasterReferenceForSaveAfterReadersStopped() const noexcept
    {
        if (_activeNinjamFollowPolicy == ninjam::NinjamLocalFollowPolicy::NoSync || !_localMasterReference.Length)
            return std::nullopt;
        return _localMasterReference;
    }

    void AudioHost::InitialisePlaybackRate(double rate) noexcept
    {
        _playbackRate.Jump(PlaybackRate::IsValid(rate) ? rate : 1.0);
        _playbackRateHistory.Clear();
        if (const auto clock = _timingClock.load()) clock->BeginRecordingSeedEpoch();
        _playbackControlPending = false;
        _playbackAuthoritySuspended = false;
        _localMasterReference = {};
        _retainedNinjamSourceLengthSamps = 0u;
        _lastAppliedTimingReceiptSequence.store(0u, std::memory_order_release);
        _unsupportedRemoteRate = false;
        PublishPlaybackRateReceipt();
    }

    void AudioHost::PublishPlaybackRateReceipt(const utils::Timer* clock, unsigned sampleRate) noexcept
    {
        _rateReceiptSequence.fetch_add(1u, std::memory_order_seq_cst);
        _rateReceiptTarget.store(_playbackControlPending ? _pendingPlaybackTarget : _playbackRate.Target(), std::memory_order_seq_cst);
        _rateReceiptApplied.store(_playbackRate.Current(), std::memory_order_seq_cst);
        _rateReceiptRevision.store(_playbackRate.Revision(), std::memory_order_seq_cst);
        _rateReceiptFollowing.store(!_playbackAuthoritySuspended && _activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync, std::memory_order_seq_cst);
        _rateReceiptUnsupported.store(_unsupportedRemoteRate, std::memory_order_seq_cst);
        _rateReceiptAligning.store(_playbackAligning, std::memory_order_seq_cst);
        _rateReceiptPending.store(_playbackControlPending, std::memory_order_seq_cst);
        _rateReceiptAuthorityVersion.store(_appliedNinjamTiming.Version, std::memory_order_seq_cst);
        _rateReceiptEpoch.store(_appliedNinjamTiming.SessionEpoch, std::memory_order_seq_cst);
        const auto length = clock ? clock->SeedSourceLength() : 0u;
        const auto bpi = clock ? clock->MasterBeatsPerInterval() : 0u;
        const auto reference = clock ? clock->MasterRecordingPlaybackRate() : 1.0;
        const bool following = _activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync;
        const auto tempo = length && bpi && sampleRate && reference > 0.0
            ? 60.0 * sampleRate * bpi / length * (following ? 1.0 : _playbackRate.Current() / reference) : 0.0;
        _rateReceiptMasterLength.store(length, std::memory_order_seq_cst);
        _rateReceiptGrain.store(clock ? clock->QuantiseSamps() : 0u, std::memory_order_seq_cst);
        _rateReceiptFullBpi.store(bpi, std::memory_order_seq_cst);
        _rateReceiptTempo.store(tempo, std::memory_order_seq_cst);
        _rateReceiptMasterRevision.store(_localMasterActivatedVersion.load(std::memory_order_acquire), std::memory_order_seq_cst);
        _rateReceiptSequence.fetch_add(1u, std::memory_order_seq_cst);
    }

    bool AudioHost::LocalTimingSettledAfterReadersStopped() const noexcept
    {
        const auto rate = ObservePlaybackRate();
        if (!rate || !rate->Settled() || rate->Following || rate->Aligning || rate->UnsupportedRemoteRate
            || _localTransportOffsetLoopFracMailbox.Pending()) return false;
        const auto desired = _ninjamDesiredTimingMailbox.ReadLatest();
        return !desired || !desired->Version || (desired->Intent == ninjam::NinjamDesiredTimingIntent::NoSync
            && desired->PlaybackRate == rate->Applied && desired->PlaybackRateRevision == rate->Revision
            && desired->Version == rate->AuthorityVersion && desired->SessionEpoch == rate->SessionEpoch);
    }

    std::optional<AudioHost::PlaybackRateReceipt> AudioHost::ObservePlaybackRate() const noexcept
    {
        for (unsigned int attempt = 0u; attempt < 4u; ++attempt)
        {
            const auto before = _rateReceiptSequence.load(std::memory_order_seq_cst);
            if (before & 1u) continue;
            const PlaybackRateReceipt value{_rateReceiptTarget.load(std::memory_order_seq_cst),
                _rateReceiptApplied.load(std::memory_order_seq_cst), _rateReceiptRevision.load(std::memory_order_seq_cst),
                _rateReceiptFollowing.load(std::memory_order_seq_cst), _rateReceiptUnsupported.load(std::memory_order_seq_cst), _rateReceiptAligning.load(std::memory_order_seq_cst),
                _rateReceiptAuthorityVersion.load(std::memory_order_seq_cst), _rateReceiptEpoch.load(std::memory_order_seq_cst),
                _rateReceiptMasterLength.load(std::memory_order_seq_cst), _rateReceiptGrain.load(std::memory_order_seq_cst),
                _rateReceiptFullBpi.load(std::memory_order_seq_cst), _rateReceiptTempo.load(std::memory_order_seq_cst),
                _rateReceiptMasterRevision.load(std::memory_order_seq_cst), _rateReceiptPending.load(std::memory_order_seq_cst)};
            if (before == _rateReceiptSequence.load(std::memory_order_seq_cst)) return value;
        }
        return std::nullopt;
    }

	void AudioHost::PublishLocalTransportOffsetLoopFrac(double normalizedLoopFrac) noexcept
	{
		_localTransportOffsetLoopFracMailbox.Publish(normalizedLoopFrac);
	}

	std::uint64_t AudioHost::LocalMasterTimingMailbox::Publish(
		const LocalMasterTimingRequest& request) noexcept
	{
		if (!CanPublish()) return 0u;
        const auto writing = _sequence.fetch_add(1u, std::memory_order_seq_cst) + 1u;
		_seedSamps.store(request.SeedSamps, std::memory_order_seq_cst);
		_masterLengthSamps.store(request.MasterLengthSamps, std::memory_order_seq_cst);
		_type.store(request.Type, std::memory_order_seq_cst);
		_targetTake.store(request.TargetTake, std::memory_order_seq_cst);
		_targetLoop.store(request.TargetLoop, std::memory_order_seq_cst);
        _beatsPerInterval.store(request.BeatsPerInterval, std::memory_order_seq_cst);
		_sequence.store(writing + 1u, std::memory_order_seq_cst);
		return writing + 1u;
	}

	std::optional<AudioHost::LocalMasterTimingRequest>
	AudioHost::LocalMasterTimingMailbox::ConsumeLatest() noexcept
	{
		for (unsigned int attempt = 0u; attempt < 4u; ++attempt)
		{
			const auto before = _sequence.load(std::memory_order_seq_cst);
			if (before == 0u || before == _consumedSequence) return std::nullopt;
			if ((before & 1u) != 0u) continue;
			LocalMasterTimingRequest request;
			request.Version = before;
			request.SeedSamps = _seedSamps.load(std::memory_order_seq_cst);
			request.MasterLengthSamps = _masterLengthSamps.load(std::memory_order_seq_cst);
			request.Type = _type.load(std::memory_order_seq_cst);
			request.TargetTake = _targetTake.load(std::memory_order_seq_cst);
			request.TargetLoop = _targetLoop.load(std::memory_order_seq_cst);
            request.BeatsPerInterval = _beatsPerInterval.load(std::memory_order_seq_cst);
			if (before == _sequence.load(std::memory_order_seq_cst))
			{
				return request;
			}
		}
		return std::nullopt;
	}

	std::uint64_t AudioHost::PublishLocalMasterTiming(unsigned int seedSamps,
		std::uint32_t masterLengthSamps, utils::Timer::QuantisationType type,
		const engine::LoopTake* targetTake, const engine::Loop* targetLoop, unsigned int beatsPerInterval) noexcept
	{
		const auto version = _localMasterTimingMailbox.Publish({0u,seedSamps,masterLengthSamps,type,targetTake,targetLoop,beatsPerInterval});
        if(version) _localMasterActivationGate.store(version << 2u,std::memory_order_seq_cst);
        return version;
	}

    bool AudioHost::TryClaimLocalMasterActivation(std::uint64_t version) noexcept
    {
        auto expected=version << 2u;
        return _localMasterActivationGate.compare_exchange_strong(expected,(version << 2u)|1u,std::memory_order_seq_cst);
    }

    bool AudioHost::CancelLocalMasterTiming(std::uint64_t version) noexcept
    {
        auto expected=version << 2u;
        if (!_localMasterActivationGate.compare_exchange_strong(expected,(version << 2u)|3u,std::memory_order_seq_cst))
            return expected == ((version << 2u)|3u);
        _localMasterCancelledVersion.store(version,std::memory_order_seq_cst);
        return true;
    }

	std::optional<AudioHost::LocalMasterTimingReceipt>
	AudioHost::LastPreparedLocalMasterTiming() const noexcept
	{
		for (unsigned int attempt = 0u; attempt < 4u; ++attempt)
		{
			const auto before = _localMasterReceiptSequence.load(std::memory_order_seq_cst);
			if ((before & 1u) != 0u) continue;
			LocalMasterTimingReceipt receipt{
				_localMasterReceiptVersion.load(std::memory_order_seq_cst),
				_localMasterReceiptOldAbsolute.load(std::memory_order_seq_cst),
				_localMasterReceiptNewPhase.load(std::memory_order_seq_cst),
				_localMasterReceiptNewLength.load(std::memory_order_seq_cst) };
			if (before == _localMasterReceiptSequence.load(std::memory_order_seq_cst))
				return receipt.Version == 0u ? std::nullopt : std::optional{ receipt };
		}
		return std::nullopt;
	}

	void AudioHost::AdoptLocalSourceMasterAtAudioBoundary(
		const std::vector<std::shared_ptr<engine::Station>>& stations, unsigned long length) noexcept
	{
		_retainedNinjamSourceLengthSamps = length;
		_syncPhaseMap = {};
		_activeNinjamFollowPolicy = ninjam::NinjamLocalFollowPolicy::NoSync;
		_captureMappedSourceAnchorsAfterOffset = false;
		for (const auto& station : stations)
			if (station && !station->IsRemote()) station->ResetTimingEpoch();
	}

	void AudioHost::ApplyLocalMasterTimingAtAudioBoundary(
		const std::vector<std::shared_ptr<engine::Station>>& stations,
		utils::Timer* timingClock) noexcept
	{
		if (!timingClock) return;
		if (const auto request = _localMasterTimingMailbox.ConsumeLatest(); request)
		{
			if (request->Version == _localMasterCancelledVersion.load(std::memory_order_seq_cst))
				_localMasterTimingMailbox.Acknowledge(request->Version);
			else if (request->SeedSamps > 0u && request->MasterLengthSamps > 0u)
			{
			std::optional<std::uint32_t> phase;
			for (const auto& station : stations)
			{
				if (!station || station->IsRemote() || station->MembershipRemoving()) continue;
				phase = station->MasterPhaseAtAudioBoundary(request->TargetTake,
					request->TargetLoop, request->MasterLengthSamps);
				if (phase) break;
			}
			if (phase)
			{
				_preparedLocalMasterTiming = *request;
				_preparedLocalMasterPhase = *phase;
				_preparedLocalMasterSceneSample = timingClock->SceneSamplePos();
				_localMasterTimingMailbox.Acknowledge(request->Version);
				const auto writing = _localMasterReceiptSequence.fetch_add(1u, std::memory_order_seq_cst) + 1u;
				_localMasterReceiptVersion.store(request->Version, std::memory_order_seq_cst);
				_localMasterReceiptOldAbsolute.store(timingClock->AbsoluteSamplePos(), std::memory_order_seq_cst);
				_localMasterReceiptNewPhase.store(*phase, std::memory_order_seq_cst);
				_localMasterReceiptNewLength.store(request->MasterLengthSamps, std::memory_order_seq_cst);
				_localMasterReceiptSequence.store(writing + 1u, std::memory_order_seq_cst);
			}
		}
		}
		const auto& prepared = _preparedLocalMasterTiming;
		if (prepared.Version == 0u ||
			_localMasterCancelledVersion.load(std::memory_order_seq_cst) == prepared.Version ||
			_localMasterCommitVersion.load(std::memory_order_seq_cst) != prepared.Version) return;
		// The selected master may have been removed after phase capture.
		bool targetPublished = false;
		for (const auto& station : stations)
			if (station && !station->IsRemote() && !station->MembershipRemoving() &&
				station->MasterPhaseAtAudioBoundary(prepared.TargetTake,
					prepared.TargetLoop, prepared.MasterLengthSamps))
				targetPublished = true;
		if (!targetPublished) return;
		if (_playbackAuthoritySuspended) return;
        if (_rateAdmissionFrames && _playbackRateHistory.Capacity())
        {
            const auto deviceStart = _audioSampleCounter.load(std::memory_order_relaxed);
            const auto candidate = _playbackRate.DescribeBlock(_rateAdmissionFrames);
            if (!_playbackRateHistory.CanAppend(deviceStart, candidate, false)) return;
            const bool remote = _activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync;
            const auto remoteRate = remote && _retainedNinjamSourceLengthSamps && _appliedNinjamTiming.RemoteMasterIntervalLengthSamps
                ? static_cast<double>(_retainedNinjamSourceLengthSamps) / _appliedNinjamTiming.RemoteMasterIntervalLengthSamps : 1.0;
            for (const auto& station : stations)
                if (station && !station->IsRemote()
                    && !station->CanBeginPlaybackRateBlock(candidate, deviceStart, remote, remoteRate, false)) return;
        }
		// Preflight the exact published playback membership before changing any grid.
		bool claimed = true;
		for (const auto& station : stations)
			if (station && !station->IsRemote() && !station->MembershipRemoving() &&
				!station->TryClaimPreparedMidiQuantisationAtAudioBoundary())
				claimed = false;
		if (!claimed)
		{
			for (const auto& station : stations)
				if (station && !station->IsRemote())
					station->ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
			_localMasterPreparationRetryVersion.store(prepared.Version, std::memory_order_seq_cst);
			return;
		}
        if (!TryClaimLocalMasterActivation(prepared.Version))
        {
            for (const auto& station:stations) if(station && !station->IsRemote()) station->ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
            return;
        }
        std::uint32_t phase = _preparedLocalMasterPhase;
        for (const auto& station : stations)
            if (station && !station->IsRemote())
                if (const auto current = station->MasterPhaseAtAudioBoundary(prepared.TargetTake, prepared.TargetLoop, prepared.MasterLengthSamps))
                { phase = *current; break; }
		for (const auto& station : stations)
			if (station && !station->IsRemote() && !station->MembershipRemoving()) station->ActivatePreparedMidiQuantisationAtAudioBoundary();
		timingClock->SetQuantisation(prepared.SeedSamps, prepared.Type);
		timingClock->SetSeedSourceLength(prepared.MasterLengthSamps);
        if (prepared.BeatsPerInterval) timingClock->SetMasterBeatsPerInterval(prepared.BeatsPerInterval);
		timingClock->SetMasterRecordingPlaybackRate(prepared.TargetTake ? prepared.TargetTake->RecordingPlaybackRate() : _playbackRate.Current());
		AdoptLocalSourceMasterAtAudioBoundary(stations, prepared.MasterLengthSamps);
		timingClock->InitialiseAbsoluteSamplePos(phase);
		for (const auto& station : stations)
			if (station && !station->IsRemote())
				station->ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
        const auto activatedVersion=prepared.Version;
        _localMasterActivationGate.store((activatedVersion << 2u)|2u,std::memory_order_seq_cst);
        _preparedLocalMasterTiming.Version=0u;
        // Final receipt: after this store the owner may publish the next gate.
        _localMasterActivatedVersion.store(activatedVersion,std::memory_order_seq_cst);
	}

	AudioHost::AudioHost(io::UserConfig userConfig) :
		_userConfig(userConfig),
		_tickUserConfig(_userConfig),
		_channelMixer(std::make_shared<audio::ChannelMixer>(audio::ChannelMixerParams{}))
	{
		Fx.Link(Master, _programDelay);
		_callbackContext = std::make_unique<CallbackContext>();
		_callbackContext->Host.store(this, std::memory_order_release);
	}

	AudioHost::~AudioHost()
	{
		// AudioDevice must prevent further callback invocations before this host
		// is destroyed. A failed TryStop closes engine admission and drains the
		// current callback, but only the backend can guarantee no later userdata call.
		Close();
		_callbackContext->Host.store(nullptr);
		while (_callbackContext->Readers.load() != 0u)
			std::this_thread::yield();
		const bool stopped = !_audioDevice || _audioDevice->TryStop();
		if (_backendLifetimeUncertain || !stopped)
		{
			// Open may have quarantined a failed candidate without returning a
			// device. Its backend still owns this context even in that case.
			if (!stopped) (void)_audioDevice.release();
			(void)_callbackContext.release();
		}
	}

	bool AudioHost::Init(std::shared_ptr<ninjam::NinjamController> ninjamController,
		TickCallback tickCallback, bool generatedRig, const AsioInventory* inventory, bool exactSelection)
	{
		return _Init(std::move(ninjamController), std::move(tickCallback), {}, generatedRig, inventory, exactSelection);
	}

	bool AudioHost::InitWithBlockAdvancement(std::shared_ptr<ninjam::NinjamController> controller,
		std::shared_ptr<utils::Timer> clock, bool generatedRig, const AsioInventory* inventory, bool exactSelection,
		InitialPlayback playback)
	{
		auto advance = [clock](Time, unsigned int numSamps,
			const std::optional<io::UserConfig>&, const std::optional<AudioStreamParams>&)
		{
			AdvanceBlock(clock.get(), numSamps);
		};
		return _Init(std::move(controller), std::move(advance), std::move(clock), generatedRig, inventory, exactSelection, playback);
	}

	void AudioHost::AdvanceBlock(utils::Timer* clock, unsigned int numSamps)
	{
		if (clock) clock->Tick(numSamps, 0u);
	}

	bool AudioHost::_Init(std::shared_ptr<ninjam::NinjamController> ninjamController,
		TickCallback tickCallback, std::shared_ptr<utils::Timer> clock,
		bool generatedRig, const AsioInventory* inventory, bool exactSelection, InitialPlayback playback)
	{
		std::scoped_lock lock(_audioMutex);
		_activeQuiescenceGeneration = 0;
		if (_backendLifetimeUncertain && !_audioDevice) return false;
		_lastInitReplacedStream = false;
		const bool admissionWasOpen = (_callbackAdmission.load(std::memory_order_acquire) & _CallbackAdmissionClosed) == 0u;
		CloseCallbackAdmission();
		while (!CallbackAdmissionIsQuiescent()) std::this_thread::yield();
		if (_audioDevice)
		{
			// Admission protects engine fields; only a successful backend stop
			// permits replacing the driver and its output-buffer geometry.
			if (!_audioDevice->TryStop()) return false;
			_lastInitReplacedStream = true;
			while ((_callbackAdmission.load(std::memory_order_acquire) & 1u) != 0u)
				std::this_thread::yield();
			_lastAudioStations.reset();
			_lastAudioTimingClock.reset();
			_audioAppliedRigSnapshot.reset();
			_audioDevice.reset();
			_publishedStreamParams.store({}, std::memory_order_release);
		}
		if ((_callbackAdmission.load(std::memory_order_acquire) & _CallbackAdmissionClosed) != 0u &&
			!CallbackAdmissionIsQuiescent()) return false;
		_lastInitReplacedStream = true;

		_ninjamController = ninjamController;
		_tickCallback = std::move(tickCallback);
		// Publish only after the old stream is quiescent and before the new one starts.
		if (clock) SetTimingClock(std::move(clock));

		_audioSampleCounter.store(0u, std::memory_order_release);
		_audioCallbackHeartbeat.store(0u, std::memory_order_release);
		if (playback == InitialPlayback::Offline) return false;
		const bool startImmediately = playback == InitialPlayback::Playing;
		const auto prepareForStart = [this](const AudioStreamParams& params) { PrepareStream(params); };
		if (inventory) _asioInventory = *inventory;
		else _asioInventory = AudioDevice::DiscoverAsio();
		auto dev = audio::AudioDevice::Open(AudioHost::BackendAudioCallback,
			[](RtAudioError::Type type, const std::string& err) { std::cout << "[" << type << " RtAudio Error] " << err << std::endl; },
			_userConfig.Audio, _callbackContext.get(), generatedRig, &_asioInventory, &_asioOpenReport, prepareForStart,
			exactSelection, 0u, "open", startImmediately);
		FinishFirstOpen(dev && !_asioOpenReport.TeardownUncertain);
		_backendLifetimeUncertain = _asioOpenReport.TeardownUncertain;
		if (_backendLifetimeUncertain) _callbackRecoveryBlocked.store(true, std::memory_order_release);
		if (!dev)
		{
			_publishedStreamParams.store({}, std::memory_order_release);
			return false;
		}
		_audioDevice = std::move(*dev);
		_backendResetObserved = false;
		_deviceChangeUntil = {};
		_backendLifetimeUncertain = _asioOpenReport.TeardownUncertain;
		if (_backendLifetimeUncertain) return false;
		const auto actual = _audioDevice->GetAudioStreamParams();
		_userConfig.Audio.Name = actual.Name;
		_userConfig.Audio.SampleRate = actual.SampleRate;
		_userConfig.Audio.BufSize = actual.BufSize;
		_userConfig.Audio.NumBuffers = actual.NumBuffers;
		_userConfig.Audio.NumChannelsIn = actual.NumInputChannels;
		_userConfig.Audio.NumChannelsOut = actual.NumOutputChannels;
		_tickUserConfig = _userConfig;
		if (const auto stations = _audioStations.load())
			for (const auto& station : *stations)
				if (station) station->SetNumDacChannels(_audioDevice->GetAudioStreamParams().NumOutputChannels);
		_publishedStreamParams.store(std::make_shared<const AudioStreamParams>(actual), std::memory_order_release);
		AudioDevice::LogLatencies("startup-applied", actual, _userConfig.Audio);
		_callbackRecoveryBlocked.store(false, std::memory_order_release);
		if (startImmediately && admissionWasOpen) ReopenCallbackAdmission();
		return true;
	}

	void AudioHost::PrepareCaptureCompensation(const AudioStreamParams& params)
	{
		const auto reserve = io::UserConfig::TriggerHistorySamples(params.SampleRate).value();
		// One descriptor per callback, even when the device delivers single frames.
		const auto window = (std::max)(static_cast<std::uint64_t>(params.SampleRate) * 2u,
			static_cast<std::uint64_t>(reserve) + params.InputLatency + constants::MaxLoopFadeSamps) + 128u;
		auto mixer = std::make_shared<ChannelMixer>(ChannelMixerParams{
			_userConfig.AdcBufferDelay(params.InputLatency, params.SampleRate) + params.BufSize,
			(std::max)(ChannelMixer::DefaultBufferSize, params.BufSize),
			params.NumInputChannels, params.NumOutputChannels});
		_playbackRateHistory.Prepare(static_cast<std::size_t>(window + 2u));
		_channelMixer = std::move(mixer);
		_rateHistoryWindow = window;
		_captureHistoryEpochDeviceSample = _audioSampleCounter.load(std::memory_order_relaxed);
		if (const auto clock = _timingClock.load()) clock->BeginRecordingSeedEpoch();
	}

	void AudioHost::PreparedSessionStartFailed()
	{
		// A playing replacement is opened paused, then started immediately
		// while the load writer still excludes all live edits.
		std::scoped_lock lock(_audioMutex);
		if (!CallbackAdmissionIsQuiescent() || (_publishedStreamParams.load() && !IsCallbackRecoveryBlocked())) return;
		_acceptedStream = false;
		Fx.PreparedStartFailed();
		Master.PreparedStartFailed();
	}

	void AudioHost::FinishFirstOpen(bool accepted)
	{
		if (_acceptedStream) return;
		Fx.FinishLoadAfterDrain(accepted);
		Master.FinishLoadAfterDrain(accepted);
		_acceptedStream = accepted;
	}

	void AudioHost::PrepareStream(const AudioStreamParams& params)
	{
		// AudioDevice has checked the negotiated geometry and the effective pair.
		const auto error = Fx.ReconfigurePairAfterDrain(params.SampleRate, params.BufSize, params.NumOutputChannels, !_acceptedStream);
		if (!error.empty()) throw std::runtime_error(error + " Retry with a compatible audio format in Settings.");
		PrepareCaptureCompensation(params);
		_preparedStreamParams = params;
		_preparedStreamParams->ProgramDelay = _programDelay.load();
		_callbackOutputChannels.store(params.NumOutputChannels, std::memory_order_release);
		_callbackContext->OutputChannels.store(params.NumOutputChannels, std::memory_order_release);
		_ninjamMetronome.Configure(params.SampleRate);
		_liveInputMonitor.Prepare(params.NumOutputChannels, constants::MaxBlockSize);
		_playbackRate.Configure(params.SampleRate);
		_playbackControlPending = false;
		_playbackAuthoritySuspended = false;

		if (const auto stations = _audioStations.load())
			for (const auto& station : *stations)
				if (station)
				{
					station->SetupBuffers(params.BufSize);
					station->SetSampleRate(static_cast<float>(params.SampleRate));
					station->ResetPlaybackRateHistoryForDevice(params.SampleRate);
					station->SetNumAdcChannels(params.NumInputChannels);
					if (!station->ReconfigureVstFormat(static_cast<float>(params.SampleRate), params.BufSize))
						throw std::runtime_error("Plugin audio format transition failed");
				}

		if (_ninjamController)
			_ninjamController->SetAudioFormat(params.SampleRate, params.BufSize,
				params.NumInputChannels, params.NumOutputChannels, params.InputLatency, params.OutputLatency);
	}

	void AudioHost::Close()
	{
		_outputRecorder->Stop();
		std::scoped_lock lock(_audioMutex);
		_activeQuiescenceGeneration = 0;
		CloseCallbackAdmission();
		const bool deviceStopped = !_audioDevice || _audioDevice->TryStop();
		if (_audioDevice) _backendLifetimeUncertain = !deviceStopped;
		// Closing admission prevents another engine callback from entering. Wait
		// for an already admitted callback before Scene releases plugin state,
		// even when the backend could not confirm that its stream stopped.
		while (!CallbackAdmissionIsQuiescent())
			std::this_thread::yield();

		if (deviceStopped && _ninjamController)
			_ninjamController->Stop();

		{
			std::scoped_lock retainedLock(_retainedRigSnapshotsMutex);
			if (deviceStopped && CallbackAdmissionIsQuiescent())
			{
				_pendingRigSnapshot.store(nullptr);
				_audioAppliedRigSnapshot.reset();
			_lastAudioStations.reset();
				_lastAudioTimingClock.reset();
				_retainedRigSnapshots.clear();
				_pendingRigSnapshot.collect();
				_rigTriggerTransitionCandidate.collect();
				_audioStations.collect();
				_timingClock.collect();
			}
		}

	}

	bool AudioHost::TeardownConfirmed()
	{
		std::scoped_lock lock(_audioMutex);
		return !_backendLifetimeUncertain && (!_audioDevice || !_audioDevice->IsOpen());
	}

	void AudioHost::BlockAudioAfterUnconfirmedTeardown()
	{
		std::scoped_lock lock(_audioMutex);
		_backendLifetimeUncertain = true;
		_callbackRecoveryBlocked.store(true, std::memory_order_release);
		CloseCallbackAdmission();
	}

	void AudioHost::SelectRetainedStream(const AudioStreamParams& stream)
	{
		std::scoped_lock lock(_audioMutex);
		assert(!_audioDevice);
		auto& settings = _userConfig.Audio;
		settings.Name = stream.Name;
		settings.SampleRate = stream.SampleRate;
		settings.BufSize = stream.BufSize;
		settings.NumBuffers = stream.NumBuffers;
		settings.NumChannelsIn = stream.NumInputChannels;
		settings.NumChannelsOut = stream.NumOutputChannels;
	}

	void AudioHost::TransferOutputTo(AudioHost& successor) noexcept
	{
		assert(CallbackAdmissionIsQuiescent());
		assert(!successor.GetDevice() && successor.Recording().Current() == OutputRecorder::State::Idle);
		_outputRecorder.swap(successor._outputRecorder);
		// The successor owns its saved master level, including the ramp's start.
		successor._appliedOutputGain = successor.OutputGain();
	}

	bool AudioHost::BeginQuiescence(QuiescenceState& state, std::string& error)
	{
		_outputRecorder->Stop();
		std::scoped_lock lock(_audioMutex);
		state = {};
		error.clear();
		if (_backendResetObserved) { error = "Audio device reset is awaiting reconciliation"; return false; }
		if (_backendLifetimeUncertain && !_audioDevice) { error = "Backend teardown is unconfirmed; restart the application to recover"; return false; }
		state.AdmissionWasOpen = (_callbackAdmission.load(std::memory_order_acquire) & _CallbackAdmissionClosed) == 0u;
		state.WasRunning = _audioDevice && _audioDevice->IsRunning();
		CloseCallbackAdmission();
		while (!CallbackAdmissionIsQuiescent()) std::this_thread::yield();
		if (state.WasRunning && !_audioDevice->Pause())
		{
			_activeQuiescenceGeneration = 0;
			_callbackRecoveryBlocked.store(true, std::memory_order_release);
			error = "Audio backend pause failed; callback admission remains closed";
			return false;
		}
		state.PreviousGeneration = _activeQuiescenceGeneration;
		state.Generation = _activeQuiescenceGeneration = ++_nextQuiescenceGeneration;
		return true;
	}

	bool AudioHost::EndQuiescence(const QuiescenceState& state, std::string& error,
		const std::function<bool()>& playbackRequested)
	{
		std::scoped_lock lock(_audioMutex);
		error.clear();
		const auto resetRequested = [&]() {
			if (!_backendResetObserved && (!_audioDevice || !_audioDevice->ResetRequested())) return false;
			_activeQuiescenceGeneration = 0;
			_callbackRecoveryBlocked.store(true, std::memory_order_release);
			error = "Audio device unavailable after driver reset";
			return true;
		};
		if (resetRequested()) return false;
		if (_backendLifetimeUncertain) { error = "Backend lifetime is uncertain; audio remains suspended"; return false; }
		if (!CallbackAdmissionIsQuiescent()) { error = "Audio callback boundary is not quiescent"; return false; }
		if (state.Generation == 0 || state.Generation != _activeQuiescenceGeneration)
		{ error = "Audio restoration was superseded"; return false; }
		_activeQuiescenceGeneration = state.PreviousGeneration;
		const auto wantsPlayback = [&]() { return !playbackRequested || playbackRequested(); };
		if (state.WasRunning && wantsPlayback() && IsCallbackRecoveryBlocked())
		{ error = "Audio unavailable; apply audio settings to recover"; return false; }
		bool restarted = false;
		if (state.WasRunning && wantsPlayback() && (!_audioDevice || !_audioDevice->IsRunning()))
		{
			if (!_audioDevice || !_audioDevice->IsOpen())
				error = "Audio stream is unavailable";
			else if (ApplyObservedLatencies(_userConfig.Audio, GetStreamParams().SettingsRevision, "resume-verified", error)
				&& wantsPlayback())
			{
				restarted = _audioDevice->Start();
				if (!restarted)
				{
					error = "Audio driver failed to start";
					AudioDevice::LogLatencies("resume-failed", *_preparedStreamParams, _userConfig.Audio, error);
				}
			}
			if (resetRequested()) return false;
			if (!error.empty())
			{
				_publishedStreamParams.store({}, std::memory_order_release);
				_callbackRecoveryBlocked.store(true, std::memory_order_release);
				return false;
			}
		}
		// Native lifecycle calls can pump the window. Recheck intent before
		// admitting audio, and stop a replacement or restarted stream if needed.
		const bool play = wantsPlayback();
		if ((!state.WasRunning || !play) && _audioDevice && _audioDevice->IsRunning() && !_audioDevice->Pause())
		{
			_callbackRecoveryBlocked.store(true, std::memory_order_release);
			error = "Audio could not restore its stopped state; callback admission remains closed";
			return false;
		}
		if (resetRequested()) return false;
		if (play && state.AdmissionWasOpen && !ReopenCallbackAdmission())
		{
			error = "Callback admission remains blocked after lifecycle failure";
			if (restarted) AudioDevice::LogLatencies("resume-failed", *_preparedStreamParams, _userConfig.Audio, error);
			return false;
		}
		if (restarted && play) AudioDevice::LogLatencies("resume-applied", *_preparedStreamParams, _userConfig.Audio);
		return true;
	}

	bool AudioHost::HasOpenStream()
	{
		std::scoped_lock lock(_audioMutex);
		return _audioDevice && _audioDevice->IsOpen();
	}

	bool AudioHost::ObserveBackendReset(bool deviceChange, std::chrono::steady_clock::time_point now)
	{
		std::scoped_lock lock(_audioMutex);
		if (_backendResetObserved || !_audioDevice) return false;
		const auto heartbeat = AudioCallbackHeartbeat();
		if (deviceChange && _audioDevice->IsRunning())
		{
			const auto params = _audioDevice->GetAudioStreamParams();
			const auto threeBlocksMs = params.SampleRate ?
				(static_cast<std::uint64_t>(params.BufSize) * 3000u + params.SampleRate - 1u) / params.SampleRate : 0u;
			_deviceStallThreshold = std::chrono::milliseconds((std::max)(std::uint64_t{500}, threeBlocksMs));
			// OS change is only a hint. Observe callback progress for a bounded
			// interval; do not enumerate or probe a driver while its stream is open.
			if (_deviceChangeUntil == std::chrono::steady_clock::time_point{} || now >= _deviceChangeUntil)
			{
				_lastDeviceHeartbeatAt = now;
				_lastDeviceHeartbeat = heartbeat;
			}
			_deviceChangeUntil = now + _deviceStallThreshold + std::chrono::seconds(2);
		}
		if (heartbeat != _lastDeviceHeartbeat)
		{
			_lastDeviceHeartbeat = heartbeat;
			_lastDeviceHeartbeatAt = now;
		}
		const bool admissionOpen = (_callbackAdmission.load(std::memory_order_acquire) & _CallbackAdmissionClosed) == 0u;
		if (!admissionOpen) _lastDeviceHeartbeatAt = now; // Engine gating is not device loss.
		const bool stalledAfterChange = _deviceChangeUntil != std::chrono::steady_clock::time_point{} &&
			_audioDevice->IsRunning() && admissionOpen &&
			now - _lastDeviceHeartbeatAt >= _deviceStallThreshold;
		if (now >= _deviceChangeUntil) _deviceChangeUntil = {};
		if (!_audioDevice->ResetRequested() && !stalledAfterChange) return false;
		_activeQuiescenceGeneration = 0;
		_backendResetObserved = true;
		_deviceChangeUntil = {};
		CloseCallbackAdmission();
		_callbackRecoveryBlocked.store(true, std::memory_order_release);
		return true;
	}

	bool AudioHost::SuspendResetStream(std::string& error)
	{
		std::scoped_lock lock(_audioMutex);
		CloseCallbackAdmission();
		if (!CallbackAdmissionIsQuiescent()) { error = "Waiting for audio callback to leave the reset boundary"; return false; }
		_activeQuiescenceGeneration = 0;
		// Admission protects engine state even if the driver cannot confirm stop.
		// Retain topology/capture snapshots for the existing source-loss handshake.
		const bool stopped = !_audioDevice || _audioDevice->TryStop();
		_publishedStreamParams.store({}, std::memory_order_release);
		_backendLifetimeUncertain = !stopped;
		_callbackRecoveryBlocked.store(true, std::memory_order_release);
		if (stopped) { _audioDevice.reset(); _backendResetObserved = false; }
		else error = "Audio backend stop failed; restart the application to recover safely";
		return stopped;
	}

	bool AudioHost::HasMatchingStream(const io::UserConfig::AudioSettings& request)
	{
		std::scoped_lock lock(_audioMutex);
		return _audioDevice && _audioDevice->IsOpen() && !_audioDevice->ResetRequested() &&
			!_callbackRecoveryBlocked.load(std::memory_order_acquire) && _userConfig.Audio == request;
	}

	bool AudioHost::IsLatencyOnlyChange(const io::UserConfig::AudioSettings& settings)
	{
		std::scoped_lock lock(_audioMutex);
		if (!_audioDevice || !_audioDevice->IsOpen() || _audioDevice->ResetRequested() ||
			_callbackRecoveryBlocked.load(std::memory_order_acquire)) return false;
		const auto& active = _userConfig.Audio;
		return active.Name == settings.Name && active.SampleRate == settings.SampleRate &&
			active.BufSize == settings.BufSize && active.NumBuffers == settings.NumBuffers &&
			active.NumChannelsIn == settings.NumChannelsIn && active.NumChannelsOut == settings.NumChannelsOut &&
			(active.ManualInputLatency != settings.ManualInputLatency ||
				active.ManualOutputLatency != settings.ManualOutputLatency);
	}

	bool AudioHost::CaptureBusyAtBoundary()
	{
		if (_audioAppliedRigSnapshot)
			for (const auto& trigger : _audioAppliedRigSnapshot->Triggers)
				if (trigger.Instance && !trigger.Instance->CanApplyCaptureRouting()) return true;
		if (const auto stations = _audioStations.load())
			for (const auto& station : *stations)
				if (station)
					for (const auto& take : station->GetLoopTakes())
						if (take && take->HasPendingTriggerCapture()) return true;
		return false;
	}

	bool AudioHost::ApplyObservedLatencies(const io::UserConfig::AudioSettings& settings,
		std::uint64_t settingsRevision, const char* reason, std::string& error)
	{
		if (_audioDevice->ResetRequested())
		{
			error = "Audio device unavailable after driver reset";
			return false;
		}
		AudioStreamParams params{};
		try
		{
			params = _audioDevice->ObserveLatencies(settingsRevision);
			if (_audioDevice->ResetRequested()) error = "Audio device unavailable after driver reset";
			else if (AudioDevice::ResolveLatencies(params, settings, error))
			{
				const bool inputChanged = !_preparedStreamParams || params.InputLatency != _preparedStreamParams->InputLatency;
				const bool outputChanged = !_preparedStreamParams || params.OutputLatency != _preparedStreamParams->OutputLatency;
				if ((inputChanged || outputChanged) && CaptureBusyAtBoundary())
					error = "Device latency changed while a capture was pending";
				else
				{
					auto published = std::make_shared<const AudioStreamParams>(params);
					if (inputChanged) PrepareCaptureCompensation(params);
					if (inputChanged || outputChanged)
						if (_ninjamController) _ninjamController->SetHardwareLatencies(params.InputLatency, params.OutputLatency);
					_preparedStreamParams = std::move(params);
					_audioDevice->SetResolvedLatencies(*published);
					_userConfig.Audio.ManualInputLatency = _tickUserConfig->Audio.ManualInputLatency = settings.ManualInputLatency;
					_userConfig.Audio.ManualOutputLatency = _tickUserConfig->Audio.ManualOutputLatency = settings.ManualOutputLatency;
					_publishedStreamParams.store(std::move(published), std::memory_order_release);
					AudioDevice::LogLatencies(reason, *_preparedStreamParams, settings);
					return true;
				}
			}
		}
		catch (const std::exception& ex) { error = ex.what(); }
		AudioDevice::LogLatencies(reason, params, settings, error);
		return false;
	}

	AudioHost::LatencyChange AudioHost::ApplyLatencySettings(const io::UserConfig::AudioSettings& settings,
		std::uint64_t settingsRevision, std::string& error)
	{
		std::scoped_lock lock(_audioMutex);
		error.clear();
		if (!_audioDevice || !_audioDevice->IsOpen() || _audioDevice->ResetRequested() ||
			_callbackRecoveryBlocked.load(std::memory_order_acquire))
		{
			error = "Audio stream is unavailable";
			return LatencyChange::Failed;
		}
		if (_outputRecorder->Current() != OutputRecorder::State::Idle)
		{
			error = "Waiting for output recording to finish";
			return LatencyChange::Deferred;
		}
		const bool admissionWasOpen = (_callbackAdmission.load(std::memory_order_acquire) & _CallbackAdmissionClosed) == 0u;
		CloseCallbackAdmission();
		while (!CallbackAdmissionIsQuiescent()) std::this_thread::yield();
		if (CaptureBusyAtBoundary())
		{
			error = "Waiting for recording or pending capture";
			if (admissionWasOpen && !_audioDevice->ResetRequested()) ReopenCallbackAdmission();
			return LatencyChange::Deferred;
		}
		const auto previous = GetStreamParams();
		const bool accepted = ApplyObservedLatencies(settings, settingsRevision, "latency-edit", error);
		if (accepted)
		{
			if (admissionWasOpen && !_audioDevice->ResetRequested()) ReopenCallbackAdmission();
			return LatencyChange::Applied;
		}
		if (_audioDevice->ResetRequested()) return LatencyChange::Failed;
		std::string restoreError;
		if (ApplyObservedLatencies(_userConfig.Audio, previous.SettingsRevision, "latency-rollback", restoreError))
		{
			if (admissionWasOpen && !_audioDevice->ResetRequested()) ReopenCallbackAdmission();
			error += "; previous audio restored";
		}
		else if (!_audioDevice->ResetRequested())
		{
			if (_audioDevice->IsRunning() && !_audioDevice->Pause()) error += "; ASIO stop failed";
			_publishedStreamParams.store({}, std::memory_order_release);
			_callbackRecoveryBlocked.store(true, std::memory_order_release);
			error += "; audio stopped: " + restoreError;
		}
		return LatencyChange::Failed;
	}

	bool AudioHost::Reconfigure(const io::UserConfig::AudioSettings& settings, std::string& error,
		std::uint64_t settingsRevision, QuiescenceState* operation)
	{
		if (!AudioDevice::ValidateLatencyIntent(settings, error))
		{
			AudioDevice::LogLatencyRejection("reconfigure-rejected", settings, settingsRevision, error);
			return false;
		}
		_outputRecorder->Stop();
		std::scoped_lock lock(_audioMutex);
		error.clear();
		if (_backendLifetimeUncertain && !_audioDevice) { error = "Backend teardown is unconfirmed; replacement remains unsafe"; return false; }
		const auto previousConfig = _userConfig.Audio;
		const auto previousParams = GetStreamParams();
		const bool admissionWasOpen = (_callbackAdmission.load(std::memory_order_acquire) & _CallbackAdmissionClosed) == 0u;
		CloseCallbackAdmission();
		while (!CallbackAdmissionIsQuiescent()) std::this_thread::yield();
		const auto stations = _audioStations.load();
		if (CaptureBusyAtBoundary())
		{
			error = "Audio change waits for recording or pending capture";
			if (admissionWasOpen) ReopenCallbackAdmission();
			return false;
		}
		const auto sessionSampleRate = previousParams.SampleRate != 0u ? previousParams.SampleRate : previousConfig.SampleRate;
		if (sessionSampleRate != settings.SampleRate && stations)
			for (const auto& station : *stations)
				if (station && !station->GetLoopTakes().empty())
				{
					error = "Sample rate cannot change while the session contains takes";
					if (admissionWasOpen) ReopenCallbackAdmission();
					return false;
				}
		// Only the operation replacing its own stream may restore the new
		// prepared stream. Invalidate any saved copy of the old receipt.
		const bool transfer = operation && operation->Generation != 0 &&
			operation->Generation == _activeQuiescenceGeneration;
		_activeQuiescenceGeneration = 0;
		if (transfer)
		{
			operation->PreviousGeneration = 0;
			operation->Generation = _activeQuiescenceGeneration = ++_nextQuiescenceGeneration;
		}
		if (_audioDevice && !_audioDevice->TryStop())
		{
			_backendLifetimeUncertain = true;
			_callbackRecoveryBlocked.store(true, std::memory_order_release);
			error = "Audio backend stop/close failed; replacement is unsafe";
			return false;
		}
		_audioDevice.reset();
		_backendLifetimeUncertain = false;
		_backendResetObserved = false;
		_deviceChangeUntil = {};
		_publishedStreamParams.store({}, std::memory_order_release);
		const auto discovered = AudioDevice::DiscoverAsio();
		if (discovered.EnumerationError.empty()) _asioInventory = discovered;
		const auto openExact = [this](const io::UserConfig::AudioSettings& request,
			std::uint64_t revision, const char* reason) {
			return AudioDevice::Open(AudioHost::BackendAudioCallback, {}, request,
				_callbackContext.get(), false, &_asioInventory, &_asioOpenReport,
				[this](const AudioStreamParams& params) { PrepareStream(params); }, true, revision, reason);
		};
		auto candidate = discovered.EnumerationError.empty() ? openExact(settings, settingsRevision, "reconfigure") :
			std::optional<std::unique_ptr<AudioDevice>>{};
		if (!discovered.EnumerationError.empty())
		{
			_asioOpenReport = {};
			AsioAttempt failed;
			failed.Error = discovered.EnumerationError;
			_asioOpenReport.Attempts.push_back(std::move(failed));
		}
		FinishFirstOpen(candidate && !_asioOpenReport.TeardownUncertain);
		if (candidate) _audioDevice = std::move(*candidate);
		if (!_audioDevice || _asioOpenReport.TeardownUncertain)
		{
			const auto candidateError = !_asioOpenReport.Attempts.empty() ? _asioOpenReport.Attempts.back().Error : "Audio open failed";
			_userConfig.Audio = previousConfig;
			if (_asioOpenReport.TeardownUncertain)
			{
				_backendLifetimeUncertain = true;
			_callbackRecoveryBlocked.store(true, std::memory_order_release);
				error = candidateError;
				return false;
			}
			auto restoreSettings = previousConfig;
			if (previousParams.SampleRate != 0u)
			{
				restoreSettings.Name = previousParams.Name;
				restoreSettings.SampleRate = previousParams.SampleRate;
				restoreSettings.BufSize = previousParams.BufSize;
				restoreSettings.NumBuffers = previousParams.NumBuffers;
				restoreSettings.NumChannelsIn = previousParams.NumInputChannels;
				restoreSettings.NumChannelsOut = previousParams.NumOutputChannels;
			}
			auto restored = previousParams.SampleRate == 0u ? std::optional<std::unique_ptr<AudioDevice>>{} : openExact(restoreSettings, previousParams.SettingsRevision, "reconfigure-rollback");
			if (restored) _audioDevice = std::move(*restored);
			_userConfig.Audio = previousConfig;
			if (!_audioDevice || _asioOpenReport.TeardownUncertain)
			{
				_backendLifetimeUncertain = _asioOpenReport.TeardownUncertain;
				_callbackRecoveryBlocked.store(true, std::memory_order_release);
				error = candidateError;
				if (previousParams.SampleRate)
					error += "; restoration failed: " + (!_asioOpenReport.Attempts.empty()
						? _asioOpenReport.Attempts.back().Error : std::string("device unavailable"));
				return false;
			}
			const auto restoredParams = _audioDevice->GetAudioStreamParams();
			_publishedStreamParams.store(std::make_shared<const AudioStreamParams>(restoredParams), std::memory_order_release);
			AudioDevice::LogLatencies("rollback-applied", restoredParams, _userConfig.Audio);
			_callbackRecoveryBlocked.store(false, std::memory_order_release);
			if (admissionWasOpen) ReopenCallbackAdmission();
			error = candidateError + "; previous audio restored";
			return false;
		}
		const auto actual = _audioDevice->GetAudioStreamParams();
		_userConfig.Audio = settings;
		_userConfig.Audio.Name = actual.Name;
		_userConfig.Audio.SampleRate = actual.SampleRate;
		_userConfig.Audio.BufSize = actual.BufSize;
		_userConfig.Audio.NumBuffers = actual.NumBuffers;
		_userConfig.Audio.NumChannelsIn = actual.NumInputChannels;
		_userConfig.Audio.NumChannelsOut = actual.NumOutputChannels;
		_tickUserConfig = _userConfig;
		if (stations)
			for (const auto& station : *stations)
				if (station) station->SetNumDacChannels(actual.NumOutputChannels);
		if (sessionSampleRate != actual.SampleRate)
		{
			if (const auto clock = _timingClock.load()) { clock->Clear(); clock->ResetMusicalTransport(); }
			_syncPhaseMap = {};
			_retainedNinjamSourceLengthSamps = 0ul;
			_activeNinjamFollowPolicy = ninjam::NinjamLocalFollowPolicy::NoSync;
			_localTransportOffsetMasterLength = 0ul;
			_localTransportOffsetTargetSamps = 0;
		}
		midi::PublishMidiClockAnchor(_midiClockAnchor, _audioSampleCounter.load(std::memory_order_relaxed),
			std::chrono::duration_cast<std::chrono::microseconds>(Timer::GetTime().time_since_epoch()).count());
		_publishedStreamParams.store(std::make_shared<const AudioStreamParams>(actual), std::memory_order_release);
		AudioDevice::LogLatencies("reconfigure-applied", actual, _userConfig.Audio);
		_callbackRecoveryBlocked.store(false, std::memory_order_release);
		if (admissionWasOpen) ReopenCallbackAdmission();
		return true;
	}

	std::optional<AudioHost::MaterialLease> AudioHost::PinMaterialLocked() const
	{
		MaterialLease lease{_audioStations.load()};
		if (!lease.Inventory) return {};
		for (const auto& station : *lease.Inventory)
		{
			auto graph = station ? station->PublishedMaterial() : nullptr;
			if (!graph || graph->Generation < lease.Inventory->MaterialGenerations[lease.Materials.size()]) return {};
			lease.Materials.push_back(std::move(graph));
		}
		return lease;
	}

	void AudioHost::SetStations(std::shared_ptr<const std::vector<std::shared_ptr<Station>>> stations, std::uint64_t revision)
	{
		std::scoped_lock lock(_retainedRigSnapshotsMutex);
		if (!stations) { _audioStations.store({}); return; }
		auto inventory = std::make_shared<StationInventory>();
		if (stations) inventory->assign(stations->begin(), stations->end());
		inventory->TopologyRevision = revision;
		for (const auto& station : *inventory)
		{
			const auto graph = station ? station->PublishedMaterial() : nullptr;
			inventory->MaterialGenerations.push_back(graph ? graph->Generation : 0u);
		}
		inventory->RecordedMasterCandidates = Station::OrderLocalRecordedMasterCandidates(*inventory);
		_audioStations.store(std::move(inventory));
	}

	void AudioHost::PublishPendingRigSnapshot(std::shared_ptr<const engine::RigSnapshot> snapshot)
	{
		std::scoped_lock lock(_retainedRigSnapshotsMutex);
		if (snapshot)
			_retainedRigSnapshots.push_back(snapshot);
		_pendingRigSnapshot.store(std::move(snapshot));
	}

	void AudioHost::RequestRigTriggerTransition(std::uint64_t candidateRevision,
		std::shared_ptr<const engine::RigSnapshot> acceptedSnapshot,
		std::shared_ptr<const engine::RigSnapshot> candidateSnapshot)
	{
		_transitionReadyRigRevision.store(0u, std::memory_order_release);
		_rejectedRigRevision.store(0u, std::memory_order_release);
		_rigTriggerTransitionAcceptedRevision.store(
			acceptedSnapshot ? acceptedSnapshot->Revision : 0u, std::memory_order_release);
		std::scoped_lock lock(_retainedRigSnapshotsMutex);
		_rigTriggerTransitionCandidate.store(std::move(candidateSnapshot));
		_rigTriggerTransitionRequestRevision.store(candidateRevision, std::memory_order_release);
	}

	void AudioHost::ClearRigTriggerTransition()
	{
		_rigTriggerTransitionRequestRevision.store(0u, std::memory_order_release);
		_rigTriggerTransitionAcceptedRevision.store(0u, std::memory_order_release);
		std::scoped_lock lock(_retainedRigSnapshotsMutex);
		_rigTriggerTransitionCandidate.store({});
	}

	void AudioHost::ReleaseRigSnapshotsBefore(std::uint64_t revision)
	{
		{
			std::scoped_lock lock(_retainedRigSnapshotsMutex);
			_retainedRigSnapshots.erase(std::remove_if(_retainedRigSnapshots.begin(),
				_retainedRigSnapshots.end(),
				[revision](const std::shared_ptr<const engine::RigSnapshot>& snapshot)
				{
					return snapshot && snapshot->Graph.Revision < revision;
				}), _retainedRigSnapshots.end());
		}
		CollectRetiredSnapshots();
	}

	void AudioHost::CollectRetiredSnapshots()
	{
		std::scoped_lock lock(_retainedRigSnapshotsMutex);
		_pendingRigSnapshot.collect();
		_rigTriggerTransitionCandidate.collect();
		_audioStations.collect();
		_timingClock.collect();
		if (_groupLatestVersion != 0u && _groupMuteReceipt.load(std::memory_order_acquire) == _groupLatestVersion)
		{
			_groupMuteApplication.store(nullptr);
			_groupLatestVersion = 0u;
		}
		_audition.collect();
		_groupMuteApplication.collect();
	}

	void AudioHost::PublishAudition(std::shared_ptr<const engine::AuditionMix> mix)
	{
		std::scoped_lock lock(_retainedRigSnapshotsMutex);
		_audition.store(std::move(mix));
	}

	void AudioHost::PublishGroupMuteApplication(std::shared_ptr<const engine::GroupMuteApplication> application)
	{
		std::scoped_lock lock(_retainedRigSnapshotsMutex);
		_groupLatestVersion = application ? application->Version : 0u;
		_groupMuteApplication.store(std::move(application));
	}

	void AudioHost::ApplyPendingRigSnapshotAtAudioBoundary() noexcept
	{
		auto snapshot = _pendingRigSnapshot.borrow();
		if (!snapshot)
			return;
		if (snapshot->Graph.Revision <= _audioRigRevision)
			return;

		for (const auto& routeChange : snapshot->TriggerRouteUpdates)
		{
			if (routeChange.CandidateIndex < snapshot->Triggers.size())
			{
				auto& trigger = snapshot->Triggers[routeChange.CandidateIndex];
				trigger.Instance->ApplyCaptureRouting(trigger.Receiver, trigger.InputChannels, trigger.StereoLinks,
					trigger.MidiInputDevices,
					trigger.OverdubMixer, trigger.OverdubWriter);
			}
		}

		if (!snapshot->RemovedStations.empty())
			for (const auto& trigger : snapshot->Triggers)
				trigger.Instance->AdoptReceiverRemovalsAtAudioBoundary(snapshot->Revision);
		_audioRigRevision = snapshot->Graph.Revision;
		_audioAppliedRigSnapshot = std::move(snapshot);
		_appliedRigRevision.store(_audioRigRevision, std::memory_order_release);
	}

	void AudioHost::PublishRigTriggerTransitionAtAudioBoundary() noexcept
	{
		const auto candidateRevision = _rigTriggerTransitionRequestRevision.load(std::memory_order_acquire);
		if (candidateRevision == 0u ||
			_rigTriggerTransitionAcceptedRevision.load(std::memory_order_acquire) != _audioRigRevision)
			return;
		auto snapshot = _pendingRigSnapshot.borrow();
		if (!snapshot || snapshot->Revision != _audioRigRevision)
			return;

		auto candidate = _rigTriggerTransitionCandidate.borrow();
		if (!candidate || candidate->Revision != candidateRevision)
			return;
		if (candidate->ReorderedFromRevision == _audioRigRevision &&
			std::ranges::any_of(snapshot->Triggers, [](const auto& row)
			{
				return row.Instance && (row.Instance->HasPendingControlBoundary() ||
					!row.Instance->CanApplyCaptureRouting());
			}))
		{
			_rejectedRigRevision.store(candidateRevision, std::memory_order_release);
			return;
		}
		for (const auto& retired : candidate->TriggerReplacementChecks)
		{
			const auto& trigger = retired.AcceptedInstance;
			const bool canTransition = !trigger || (retired.ReplacementInstance
				? trigger->CanApplyCaptureRouting() : trigger->CanEditRouting());
			if (!canTransition)
			{
				_rejectedRigRevision.store(candidateRevision, std::memory_order_release);
				return;
			}
		}
		for (const auto& routeChange : candidate->TriggerRouteUpdates)
		{
			const auto& trigger = routeChange.Instance;
			if (trigger && !trigger->CanApplyCaptureRouting(routeChange.ReceiverChanged))
			{
				_rejectedRigRevision.store(candidateRevision, std::memory_order_release);
				return;
			}
		}
		_transitionReadyRigRevision.store(candidateRevision, std::memory_order_release);
	}

	void AudioHost::PublishDesiredTiming(const ninjam::NinjamDesiredTransportState& desired)
	{
		std::scoped_lock lock(_ninjamDesiredTimingPublishMutex);
		const auto published = _ninjamDesiredTimingMailbox.ReadLatest();
		if (published.has_value()
			&& (published->SessionEpoch > desired.SessionEpoch
				|| (published->SessionEpoch == desired.SessionEpoch
					&& published->Version >= desired.Version)))
		{
			return;
		}
		_ninjamDesiredTimingMailbox.Publish(desired);
	}

std::optional<ninjam::NinjamDesiredTimingReceipt> AudioHost::LastAppliedDesiredTiming() const noexcept
{
	for (auto attempt = 0u; attempt < 2u; ++attempt)
	{
		const auto before = _lastAppliedTimingReceiptSequence.load(std::memory_order_acquire);
		if (before == 0u || (before & 1u) != 0u)
			return std::nullopt;

		const ninjam::NinjamDesiredTimingReceipt receipt{
			_lastAppliedDesiredVersion.load(std::memory_order_relaxed),
			_lastAppliedSessionEpoch.load(std::memory_order_relaxed),
			_lastAppliedDesiredGeneration.load(std::memory_order_relaxed),
			_lastAppliedDesiredIntent.load(std::memory_order_relaxed),
			_lastAppliedDesiredPolicy.load(std::memory_order_relaxed),
			_lastAppliedTimingSceneCoordinate.load(std::memory_order_relaxed),
			_lastAppliedLocalSourceCorrectionSamps.load(std::memory_order_relaxed),
			_lastAppliedSourceLengthSamps.load(std::memory_order_relaxed),
			_lastAppliedRemoteLengthSamps.load(std::memory_order_relaxed),
			_lastAppliedSourceCoordinateSamps.load(std::memory_order_relaxed),
            _lastAppliedGridBpi.load(std::memory_order_relaxed), _lastAppliedGridTempo.load(std::memory_order_relaxed),
            _lastAppliedGridOrigin.load(std::memory_order_relaxed), _lastAppliedPreserveMaster.load(std::memory_order_relaxed)
		};
		if (before == _lastAppliedTimingReceiptSequence.load(std::memory_order_acquire))
			return receipt;
	}

	return std::nullopt;
}

bool AudioHost::ApplyDesiredTimingAtAudioBoundary(std::uint64_t blockStartSample,
	unsigned int sampleRate) noexcept
{
	// A failed bounded read must leave the desired state eligible for the next block.
	const auto stationsSnapshot = _audioStations.borrow();
	const auto timingClock = _timingClock.borrow();
	if (!stationsSnapshot.ReadSucceeded() || !timingClock.ReadSucceeded())
		return false;
	return ApplyDesiredTimingAtAudioBoundary(blockStartSample, sampleRate,
		stationsSnapshot.get(), timingClock.get());
}

bool AudioHost::ApplyDesiredTimingAtAudioBoundary(std::uint64_t blockStartSample,
	unsigned int sampleRate,
	const std::vector<std::shared_ptr<engine::Station>>* stations,
	utils::Timer* timingClock) noexcept
{
	const auto desiredValue = _ninjamDesiredTimingMailbox.ReadLatest();
	_mappedSourceHandledAtCommandBoundary = false;
	if (!desiredValue.has_value() || desiredValue->Version == 0u)
		return false;
	auto desired = desiredValue.value();
	const auto epochChanged = desired.SessionEpoch != _appliedNinjamTiming.SessionEpoch;
	if (!epochChanged && desired.Version <= _appliedNinjamTiming.Version && !_playbackControlPending)
		return false;
	if (_appliedNinjamTiming.SessionEpoch != 0u
		&& desired.SessionEpoch < _appliedNinjamTiming.SessionEpoch)
		return false;
	if (!epochChanged && desired.LocalFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync
		&& desired.Generation <= _appliedNinjamTiming.Generation)
		return false;

    if (desired.PlaybackRateRevision > _playbackRate.Revision()
        || desired.LocalFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync) _unsupportedRemoteRate = false;
    if (desired.LocalFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync && stations)
    {
        const auto sourceLength = desired.SourceMasterIntervalLengthSamps ? desired.SourceMasterIntervalLengthSamps
            : (_retainedNinjamSourceLengthSamps ? _retainedNinjamSourceLengthSamps : timingClock ? timingClock->SeedSourceLength() : 0ul);
        for (const auto& station : *stations)
        {
            if (!station || station->IsRemote()) continue;
            const auto supported = station->CanApplyRemotePlaybackRate(desired.RemoteMasterIntervalLengthSamps, sourceLength);
            if (!supported) return false; // Retry the complete publication after a failed lease.
            if (!*supported)
            {
                _unsupportedRemoteRate = true;
                desired.LocalFollowPolicy = ninjam::NinjamLocalFollowPolicy::NoSync;
                desired.Intent = ninjam::NinjamDesiredTimingIntent::NoSync;
                desired.HasRemoteTiming = false;
                break;
            }
        }
    }
    // Reserve trajectory metadata before accepting a control. The mailbox keeps
    // only the latest intent; a pinned capture never forces us to overwrite it.
    if (_rateAdmissionFrames && _playbackRateHistory.Capacity())
    {
        auto candidate = _playbackRate.DescribeBlock(_rateAdmissionFrames);
        candidate.TargetRate = desired.PlaybackRate;
        candidate.Revision = desired.PlaybackRateRevision;
        if (timingClock)
        {
            candidate.MasterPositionWhole = timingClock->AbsoluteSamplePos();
            candidate.MasterPositionFraction = timingClock->MusicalFractionAtAudioBoundary();
            candidate.MasterRecordingRate = timingClock->MasterRecordingPlaybackRate();
            candidate.MasterLength = timingClock->SeedSourceLength();
        }
        const bool remote = desired.HasRemoteTiming && desired.LocalFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync;
        candidate.RemoteIntervalLengthSamps = remote ? desired.RemoteMasterIntervalLengthSamps : 0u;
        candidate.RemoteBpi = remote ? desired.BeatsPerInterval : 0u;
        // A remote publication can change phase as well as slope. Its complete
        // post-application descriptor needs a new slot even at unchanged BPM.
        bool admitted = _playbackRateHistory.CanAppend(blockStartSample, candidate, !remote);
        const auto sourceLength = desired.SourceMasterIntervalLengthSamps ? desired.SourceMasterIntervalLengthSamps : _retainedNinjamSourceLengthSamps;
        const auto remoteRate = remote && sourceLength && desired.RemoteMasterIntervalLengthSamps
            ? static_cast<double>(sourceLength) / desired.RemoteMasterIntervalLengthSamps : 1.0;
        if (stations)
            for (const auto& station : *stations)
                if (station && !station->IsRemote()) admitted = station->CanBeginPlaybackRateBlock(candidate, blockStartSample, remote, remoteRate, !remote) && admitted;
        _playbackControlPending = !admitted;
        _pendingPlaybackTarget = desired.PlaybackRate;
        if (!admitted)
        {
            // The serialized intent has already revoked remote authority. Keep
            // its last admitted projection until history can describe the whole
            // detach, without accepting new remote discipline or losing capture.
            if (!remote) _playbackAuthoritySuspended = true;
            return false;
        }
        _playbackAuthoritySuspended = false;
    }
	const auto noSync = desired.LocalFollowPolicy == ninjam::NinjamLocalFollowPolicy::NoSync
		|| !desired.HasRemoteTiming;
    if (desired.PlaybackRateRevision > _playbackRate.Revision())
        _playbackRate.SetTarget(desired.PlaybackRate, desired.PlaybackRateRevision);
    if (!noSync) _playbackRate.Jump(_playbackRate.Target(), _playbackRate.Revision());
	const auto followChanged = desired.FollowRevision != _appliedNinjamTiming.FollowRevision;
	const auto resetAuthority = epochChanged || followChanged || noSync;
    const bool wasFollowing = _activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync;
    if (noSync && wasFollowing && timingClock) timingClock->BeginRecordingSeedEpoch();
    if (!noSync && !wasFollowing && timingClock)
        _localMasterReference = { timingClock->SeedSourceLength(), timingClock->QuantiseSamps(), timingClock->MasterBeatsPerInterval(),
            timingClock->Quantisation(), timingClock->MasterRecordingPlaybackRate() };
    if (noSync && wasFollowing && timingClock && _localMasterReference.Length)
    {
        const auto previousLength = timingClock->SeedSourceLength();
        const auto phase = previousLength ? static_cast<std::uint64_t>(timingClock->SampOffset()) * _localMasterReference.Length / previousLength : 0u;
        const auto count = timingClock->LoopCount();
        timingClock->SetQuantisation(_localMasterReference.Grain, _localMasterReference.Quantisation);
        timingClock->SetSeedSourceLength(_localMasterReference.Length);
        timingClock->SetMasterBeatsPerInterval(_localMasterReference.Bpi);
        timingClock->SetMasterRecordingPlaybackRate(_localMasterReference.RecordingRate);
        timingClock->InitialiseAbsoluteSamplePos(count * _localMasterReference.Length + phase);
    }
	if (!noSync && desired.SourceMasterIntervalLengthSamps > 0ul)
		_retainedNinjamSourceLengthSamps = desired.SourceMasterIntervalLengthSamps;
	if (resetAuthority)
	{
		if (stations)
			for (const auto& station : *stations)
				if (station && !station->IsRemote()) station->ResetTimingEpoch();
		_activeNinjamFollowPolicy = ninjam::NinjamLocalFollowPolicy::NoSync;
		_syncPhaseMap = {};
		_captureMappedSourceAnchorsAfterOffset = false;
		if (timingClock)
		{
			utils::Timer::Command reset;
			reset.Type = utils::Timer::CommandType::Invalidate;
			timingClock->ApplyCommand(reset);
			timingClock->ResetMusicalTransport();
		}
	}

	long long remoteMasterCorrectionSamps = 0;
	long long localSourceCorrectionSamps = 0;
	std::uint64_t sceneCoordinate = timingClock ? timingClock->SceneSamplePos() : 0u;
	if (!noSync && timingClock && desired.RemoteMasterIntervalLengthSamps > 0ul
		&& desired.HasRemotePhaseDeviceSample)
	{
		const auto geometryChanged = !_syncPhaseMap.IsActive()
			|| !_appliedNinjamTiming.HasRemoteTiming
			|| desired.RemoteMasterIntervalLengthSamps != _appliedNinjamTiming.RemoteMasterIntervalLengthSamps
			|| desired.RemoteGridStepSamps != _appliedNinjamTiming.RemoteGridStepSamps
			|| desired.BeatsPerInterval != _appliedNinjamTiming.BeatsPerInterval
			|| desired.TempoBpm != _appliedNinjamTiming.TempoBpm
			|| desired.Quantisation != _appliedNinjamTiming.Quantisation;
		const auto hadSyncPhaseMap = _syncPhaseMap.IsActive();
		const auto previousMasterLength = timingClock->SeedSourceLength();
		const auto previousRemotePhase = timingClock->SampOffset();
		const auto mappedSourceBefore = hadSyncPhaseMap
			? RestoreMappedSourceAtScene(stations, sceneCoordinate)
			: std::optional<std::int64_t>{};
		_mappedSourceHandledAtCommandBoundary = true;

		const auto replacement = ninjam::ResolveBoundaryTimingReplacement(
			timingClock->SeedSourceLength(), timingClock->SampOffset(),
			static_cast<unsigned int>(desired.RemoteMasterIntervalLengthSamps), desired.RemoteMasterPhaseSamps,
			std::optional<std::uint64_t>{ desired.RemotePhaseDeviceSample }, blockStartSample);
		utils::Timer::Command timerCommand;
		timerCommand.Generation = desired.Generation;
		timerCommand.SeedLengthSamps = desired.RemoteMasterIntervalLengthSamps;
		timerCommand.QuantiseSamps = desired.RemoteGridStepSamps;
		timerCommand.Quantisation = desired.Quantisation;
		if (geometryChanged)
		{
			timerCommand.Type = utils::Timer::CommandType::ReplaceTiming;
			timerCommand.PhaseDeltaSamps = static_cast<long long>(replacement.RemoteMasterPhaseSamps);
			// Before any local take exists, there is no recording ruler to preserve.
			// Use the retained audio membership, including takes still recording.
			const bool hasLocalContent = !stations || std::any_of(stations->begin(), stations->end(),
				[](const auto& station)
				{
					return station && !station->IsRemote() && station->HasTimingContentAtAudioBoundary();
				});
			if (!hasLocalContent)
				_syncPhaseMap.SourceLengthSamps = desired.RemoteMasterIntervalLengthSamps;
			else if (_syncPhaseMap.SourceLengthSamps == 0ul)
			{
				_syncPhaseMap.SourceLengthSamps = _retainedNinjamSourceLengthSamps > 0ul
					? _retainedNinjamSourceLengthSamps : previousMasterLength > 0ul
						? previousMasterLength : desired.RemoteMasterIntervalLengthSamps;
			}
			_retainedNinjamSourceLengthSamps = _syncPhaseMap.SourceLengthSamps;
			const auto sourceLength = _syncPhaseMap.SourceLengthSamps;
			if (sourceLength > 0ul)
			{
				const auto sourceBefore = mappedSourceBefore.has_value()
					? static_cast<unsigned long>(ninjam::PositiveModulo(
						mappedSourceBefore.value(), sourceLength))
					: static_cast<unsigned long>(previousRemotePhase) % sourceLength;
				localSourceCorrectionSamps = ninjam::SourceCorrectionAtRemotePhase(sourceBefore,
					sourceLength, replacement.RemoteMasterPhaseSamps, desired.RemoteMasterIntervalLengthSamps);
			}
		}
		else
		{
			timerCommand.Type = utils::Timer::CommandType::PhaseCorrection;
			remoteMasterCorrectionSamps = ninjam::SignedCircularDifference(
				timingClock->SampOffset(), replacement.RemoteMasterPhaseSamps,
				static_cast<unsigned int>(desired.RemoteMasterIntervalLengthSamps));
			timerCommand.PhaseDeltaSamps = remoteMasterCorrectionSamps;
			localSourceCorrectionSamps = remoteMasterCorrectionSamps;
		}

		_activeNinjamFollowPolicy = desired.LocalFollowPolicy;
		if (geometryChanged)
			timingClock->ReanchorMusicalTransport(sceneCoordinate, replacement.RemoteMasterPhaseSamps,
				desired.RemoteMasterIntervalLengthSamps, desired.BeatsPerInterval, desired.TempoBpm, sampleRate);
		else
			timingClock->ReanchorMusicalTransportCurrentGeometry(sceneCoordinate,
				replacement.RemoteMasterPhaseSamps, sampleRate);
		timingClock->ApplyCommand(timerCommand);
        timingClock->SetMasterBeatsPerInterval(desired.BeatsPerInterval);
		if (!geometryChanged && mappedSourceBefore.has_value())
		{
			const auto sourceBefore = static_cast<unsigned long>(ninjam::PositiveModulo(
				mappedSourceBefore.value(), _syncPhaseMap.SourceLengthSamps));
			localSourceCorrectionSamps = ninjam::SourceCorrectionAtRemotePhase(sourceBefore,
				_syncPhaseMap.SourceLengthSamps, timingClock->SampOffset(), _syncPhaseMap.RemoteLengthSamps);
		}

		if (stations)
			for (const auto& station : *stations)
				if (station && !station->IsRemote()) station->ApplyRemoteTiming({ sceneCoordinate,
					desired.RemoteMasterIntervalLengthSamps, timingClock->SampOffset(), previousMasterLength,
					previousRemotePhase, desired.Generation, localSourceCorrectionSamps, geometryChanged || !hadSyncPhaseMap });

		if (geometryChanged)
			_syncPhaseMap.RemoteLengthSamps = desired.RemoteMasterIntervalLengthSamps;
		const auto sourcePhase = ninjam::SourcePhaseAtRemotePhase(timingClock->SampOffset(),
			_syncPhaseMap.SourceLengthSamps, _syncPhaseMap.RemoteLengthSamps);
		const auto sourceCoordinate = mappedSourceBefore.has_value()
			? mappedSourceBefore.value() + localSourceCorrectionSamps
			: static_cast<std::int64_t>(sourcePhase);
		_syncPhaseMap.Rebase(sceneCoordinate, sourceCoordinate);
		_captureMappedSourceAnchorsAfterOffset = !hadSyncPhaseMap;
	}

	_appliedNinjamTiming = desired;
	const auto writingReceipt = _lastAppliedTimingReceiptSequence.fetch_add(
		1u, std::memory_order_acq_rel) + 1u;
	_lastAppliedDesiredVersion.store(desired.Version, std::memory_order_relaxed);
	_lastAppliedSessionEpoch.store(desired.SessionEpoch, std::memory_order_relaxed);
	_lastAppliedDesiredGeneration.store(desired.Generation, std::memory_order_relaxed);
	_lastAppliedDesiredIntent.store(desired.Intent, std::memory_order_relaxed);
	_lastAppliedDesiredPolicy.store(desired.LocalFollowPolicy, std::memory_order_relaxed);
	_lastAppliedTimingSceneCoordinate.store(sceneCoordinate, std::memory_order_relaxed);
	_lastAppliedLocalSourceCorrectionSamps.store(localSourceCorrectionSamps, std::memory_order_relaxed);
	_lastAppliedSourceLengthSamps.store(_syncPhaseMap.SourceLengthSamps, std::memory_order_relaxed);
	_lastAppliedRemoteLengthSamps.store(_syncPhaseMap.RemoteLengthSamps, std::memory_order_relaxed);
	_lastAppliedSourceCoordinateSamps.store(_syncPhaseMap.SourceCoordinateAtOrigin, std::memory_order_relaxed);
    _lastAppliedGridBpi.store(desired.BeatsPerInterval, std::memory_order_relaxed);
    _lastAppliedGridTempo.store(desired.TempoBpm, std::memory_order_relaxed);
    _lastAppliedGridOrigin.store(desired.GridOriginSamps, std::memory_order_relaxed);
    _lastAppliedPreserveMaster.store(desired.PreserveRecordedMaster, std::memory_order_relaxed);
	_lastAppliedTimingReceiptSequence.store(writingReceipt + 1u, std::memory_order_release);
	return true;
}

std::optional<std::int64_t> AudioHost::RestoreMappedSourceAtScene(
	const std::vector<std::shared_ptr<engine::Station>>* stations,
	std::uint64_t sceneCoordinateSamps) noexcept
{
	if (!_syncPhaseMap.IsActive())
		return std::nullopt;
	const auto sourceCoordinate = _syncPhaseMap.SourceCoordinateAt(sceneCoordinateSamps);
	if (stations)
		for (const auto& station : *stations)
			if (station && !station->IsRemote())
				station->RestoreMappedSourceCoordinate(sourceCoordinate, sceneCoordinateSamps);
	return sourceCoordinate;
}

void AudioHost::CaptureMappedSourceAnchorsAfterOffset(
	const std::vector<std::shared_ptr<engine::Station>>& stations) noexcept
{
	if (!_captureMappedSourceAnchorsAfterOffset)
		return;
	for (const auto& station : stations)
		if (station && !station->IsRemote())
			station->CaptureMappedSourceAnchors(_syncPhaseMap.SourceCoordinateAtOrigin, _syncPhaseMap.SceneOriginSamps);
	_captureMappedSourceAnchorsAfterOffset = false;
}

void AudioHost::PublishAudioCallbackProgress(std::uint64_t blockStartSample,
	unsigned int numSamps) noexcept
{
	const auto nextSample = blockStartSample + numSamps;
	_audioSampleCounter.store(nextSample, std::memory_order_release);
	midi::PublishMidiClockAnchor(_midiClockAnchor, nextSample,
		std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
}

	void AudioHost::ApplyLocalTransportOffsetAtAudioBoundary(
		const std::vector<std::shared_ptr<engine::Station>>& stations,
		utils::Timer* timingClock) noexcept
	{
		if (const auto localTransportOffsetLoopFrac = _localTransportOffsetLoopFracMailbox.ConsumeLatest())
			_localTransportOffsetLoopFrac = localTransportOffsetLoopFrac.value();

		const auto masterLength = timingClock ? timingClock->SeedSourceLength() : 0ul;
		if (masterLength != _localTransportOffsetMasterLength)
			_localTransportOffsetMasterLength = masterLength;
		const auto localTransportOffsetTargetSamps = masterLength == 0ul ? 0 :
			static_cast<long long>(std::llround(
				-_localTransportOffsetLoopFrac * static_cast<double>(masterLength)));
		const auto referenceRate = timingClock ? timingClock->MasterRecordingPlaybackRate() : 1.0;
        if (localTransportOffsetTargetSamps == _localTransportOffsetTargetSamps
            && _localTransportOffsetTimingVersion == _appliedNinjamTiming.Version
            && _localTransportOffsetReferenceRate == referenceRate) return;
        _localTransportOffsetTimingVersion = _appliedNinjamTiming.Version;
        _localTransportOffsetReferenceRate = referenceRate;

		_localTransportOffsetTargetSamps = localTransportOffsetTargetSamps;
		for (const auto& station : stations)
			if (station && !station->IsRemote())
				station->SetLocalTransportOffsetSamps(localTransportOffsetTargetSamps, referenceRate,
                        _activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync ? _appliedNinjamTiming.RemoteMasterIntervalLengthSamps : 0ul,
                        _retainedNinjamSourceLengthSamps);
	}

	bool AudioHost::EditBetweenBlocks(std::shared_ptr<const StationInventory> inventory,
		const std::function<bool()>& validate, const std::function<void()>& adopt,
		const std::function<void()>& commit)
	{
		std::unique_lock lock(_audioMutex, std::try_to_lock);
		std::unique_lock publications(_retainedRigSnapshotsMutex, std::try_to_lock);
		if (!lock || !publications || !inventory || IsCallbackRecoveryBlocked() ||
			_outputRecorder->Current() != OutputRecorder::State::Idle) return false;

		base::PreparedAudioAdoptions adoptions;
		adoptions.Prepare(_audioStations, inventory);
		const auto groupMute = _groupMuteApplication.load();
		PreparedBlockEdit edit{inventory.get(), groupMute.get(), validate, adopt};
		struct RestoreAdmission
		{
			AudioHost& Host;
			bool Reopen = false;
			~RestoreAdmission() { if (Reopen) Host.ReopenCallbackAdmission(); }
		} restoreAdmission{*this};
		const auto admission = _callbackAdmission.load(std::memory_order_acquire);
		if ((_audioDevice && _audioDevice->IsRunning()) || admission == 1u)
		{
			if ((admission & _CallbackAdmissionClosed) != 0u) return false;
			const auto blockSeconds = _preparedStreamParams && _preparedStreamParams->SampleRate
				? static_cast<double>(_preparedStreamParams->BufSize) / _preparedStreamParams->SampleRate : 0.0;
			const auto deadline = std::chrono::steady_clock::now() +
				std::chrono::duration<double>(0.01 + 2.0 * blockSeconds);
			_pendingBlockEdit.store(&edit, std::memory_order_release);
			while (edit.Receipt.load(std::memory_order_acquire) == PreparedBlockEdit::Result::Pending)
			{
				auto* pending = &edit;
				if (std::chrono::steady_clock::now() >= deadline &&
					_pendingBlockEdit.compare_exchange_strong(pending, nullptr, std::memory_order_acq_rel))
					return false;
				// Once the callback claims the ticket it owns this bounded
				// action. Keep the prepared state pinned through its receipt.
				std::this_thread::sleep_for(std::chrono::microseconds(50));
			}
		}
		else
		{
			// A stopped device has no boundary to claim the edit. Reserve
			// the callback-owned state against manual/quiescent pumps.
			std::uint32_t admission = 0u;
			restoreAdmission.Reopen = _callbackAdmission.compare_exchange_strong(admission, _CallbackAdmissionClosed,
				std::memory_order_acq_rel);
			if (!restoreAdmission.Reopen && admission != _CallbackAdmissionClosed) return false;
			ApplyPreparedEditAtAudioBoundary(edit);
		}
		if (edit.Receipt.load(std::memory_order_acquire) != PreparedBlockEdit::Result::Adopted) return false;
		commit();
		_groupLatestVersion = 0u;
		_groupMuteApplication.store(nullptr);
		_audioStations.store(std::move(inventory));
		return true;
	}

	void AudioHost::AdoptPreparedEditAtAudioBoundary() noexcept
	{
		if (!_pendingBlockEdit.load(std::memory_order_relaxed)) return;
		if (auto* edit = _pendingBlockEdit.exchange(nullptr, std::memory_order_acq_rel))
			ApplyPreparedEditAtAudioBoundary(*edit);
	}

	void AudioHost::ApplyPreparedEditAtAudioBoundary(PreparedBlockEdit& edit) noexcept
	{
		if (!edit.Validate())
		{
			edit.Receipt.store(PreparedBlockEdit::Result::Rejected, std::memory_order_release);
			return;
		}
		// Honor the pending mix before detaching its owners. The first block
		// after the edit must preserve survivors' mix while the UI rebuilds.
		ApplyBorrowedGroupMuteAtAudioBoundary(edit.GroupMute);
		edit.Adopt();
		_audioStations.AdoptPreparedAtAudioBoundary(edit.Inventory);
		auto stations = _audioStations.borrow();
		if (stations.ReadSucceeded()) _lastAudioStations = std::move(stations);
		edit.Receipt.store(PreparedBlockEdit::Result::Adopted, std::memory_order_release);
	}

	void AudioHost::CloseCallbackAdmission() noexcept
	{
		_callbackAdmission.fetch_or(_CallbackAdmissionClosed, std::memory_order_acq_rel);
	}

	bool AudioHost::CallbackAdmissionIsQuiescent() const noexcept
	{
		return _callbackAdmission.load(std::memory_order_acquire) == _CallbackAdmissionClosed;
	}

	bool AudioHost::ReopenCallbackAdmission() noexcept
	{
		if (_callbackRecoveryBlocked.load(std::memory_order_acquire)) return false;
		auto expected = _CallbackAdmissionClosed;
		return _callbackAdmission.compare_exchange_strong(expected, 0u,
			std::memory_order_release, std::memory_order_relaxed);
	}

	bool AudioHost::ApplyPendingRigWhileQuiescent() noexcept
	{
		if (!CallbackAdmissionIsQuiescent()) return false;
		PublishRigTriggerTransitionAtAudioBoundary();
		ApplyPendingRigSnapshotAtAudioBoundary();
		auto stations = _audioStations.borrow();
		if (stations.ReadSucceeded()) _lastAudioStations = std::move(stations);
		ApplyPendingGroupMuteAtAudioBoundary();
		ApplyAuditionAtAudioBoundary();
		return true;
	}

	const std::vector<std::shared_ptr<Station>>* AudioHost::_SelectStationsForCallback(
		std::span<const Station* const>* recordedMasterCandidates) const noexcept
	{
		const auto* inventory = _lastAudioStations.get();
		if (_audioAppliedRigSnapshot && _audioAppliedRigSnapshot->TopologyRevision != 0u &&
			(!inventory || inventory->TopologyRevision < _audioAppliedRigSnapshot->TopologyRevision))
		{
			if (recordedMasterCandidates) *recordedMasterCandidates = _audioAppliedRigSnapshot->RecordedMasterCandidates;
			return _audioAppliedRigSnapshot->Stations.get();
		}
		if (recordedMasterCandidates && inventory) *recordedMasterCandidates = inventory->RecordedMasterCandidates;
		return inventory;
	}

	void AudioHost::_AdoptRecordedMasterReferenceAtAudioBoundary(std::span<const Station* const> candidates) noexcept
	{
		if (_activeNinjamFollowPolicy == ninjam::NinjamLocalFollowPolicy::NoSync || _localMasterReference.Length) return;
		for (const auto* station : candidates)
		{
			if (station->MembershipRemoving()) continue;
			if (const auto recorded = station->FirstRecordedMasterReference())
			{
				_localMasterReference = {recorded->LengthSamps,
					static_cast<unsigned int>((recorded->LengthSamps + recorded->Bpi / 2u) / recorded->Bpi),
					recorded->Bpi, utils::Timer::QUANTISE_POWER, recorded->RecordingPlaybackRate};
				return;
			}
		}
	}

	void AudioHost::ApplyAuditionAtAudioBoundary() noexcept
	{
		auto next = _audition.borrow();
		if (!next.ReadSucceeded() || next.get() == _appliedAudition.get()) return;
		if (_appliedAudition) _appliedAudition->ApplyAudio(false);
		_appliedAudition = std::move(next);
		if (_appliedAudition) _appliedAudition->ApplyAudio(true);
	}

	void AudioHost::ApplyPendingGroupMuteAtAudioBoundary() noexcept
	{
		auto application = _groupMuteApplication.borrow();
		ApplyBorrowedGroupMuteAtAudioBoundary(application.get());
	}

	void AudioHost::ApplyBorrowedGroupMuteAtAudioBoundary(const engine::GroupMuteApplication* application) noexcept
	{
		// Caller holds the immutable publication lease for this whole adoption.
		if (!application || application->Version <= _groupAppliedVersion) return;
		// Obsolete work is consumed without touching detached members.
		if (application->TopologyRevision == 0u || (_audioAppliedRigSnapshot &&
			application->TopologyRevision == _audioAppliedRigSnapshot->TopologyRevision))
		{
			application->ApplyAudio();
			_groupMuteReceipt.store(application->Version, std::memory_order_release);
		}
		_groupAppliedVersion = application->Version;
	}

	bool AudioHost::TryEnterCallback() noexcept
	{
		std::uint32_t expected = 0u;
		return _callbackAdmission.compare_exchange_strong(expected, 1u,
			std::memory_order_acquire, std::memory_order_relaxed);
	}

	void AudioHost::LeaveCallback() noexcept
	{
		_callbackAdmission.fetch_sub(1u, std::memory_order_release);
	}

	int AudioHost::BackendAudioCallback(void* outBuffer, void* inBuffer,
		unsigned int numSamps, double streamTime, RtAudioStreamStatus status, void* userData)
	{
		auto* context = static_cast<CallbackContext*>(userData);
		context->Readers.fetch_add(1u);
		auto* host = context->Host.load();
		const auto result = host ? AudioCallback(outBuffer, inBuffer, numSamps, streamTime, status, host) : 0;
		if (!host && outBuffer)
			std::fill_n(static_cast<float*>(outBuffer), static_cast<std::size_t>(numSamps) *
				context->OutputChannels.load(std::memory_order_acquire), 0.0f);
		context->Readers.fetch_sub(1u);
		return result;
	}

	int AudioHost::AudioCallback(void* outBuffer,
		void* inBuffer,
		unsigned int numSamps,
		double streamTime,
		RtAudioStreamStatus status,
		void* userData)
	{
		console::DiagnosticThread::RealtimeScope diagnosticScope;
		console::DiagnosticThread::AudioStatus(status);
		AudioHost* engine = (AudioHost*)userData;
		if (!engine->TryEnterCallback())
		{
			if (outBuffer)
				std::fill_n(static_cast<float*>(outBuffer),
					static_cast<std::size_t>(numSamps) *
					engine->_callbackOutputChannels.load(std::memory_order_acquire), 0.0f);
			return 0;
		}
		CallbackLease callbackLease(*engine);
		const auto start = Timer::GetTime();
		engine->_interrupted = status != 0 || engine->_interrupted;
		const bool monitor = engine->_OnAudio(static_cast<float*>(inBuffer), static_cast<float*>(outBuffer), numSamps, streamTime);
		const auto outputChannels = engine->_callbackOutputChannels.load(std::memory_order_relaxed);
		engine->_outputRecorder->Capture(static_cast<const float*>(outBuffer), numSamps,
			static_cast<const float*>(inBuffer), outputChannels,
			monitor ? engine->_liveInputMonitor.ProgramInputs() : std::span<const ProgramInputActivity>{});
		if (monitor) engine->_liveInputMonitor.EndBlock(static_cast<float*>(outBuffer), outputChannels, 2u);
		// DAC only, after Master, click, the recording tap and direct monitoring.
		engine->ApplyOutputGain(static_cast<float*>(outBuffer), outputChannels, numSamps);
		// Meter the final interleaved DAC pair, including any in-block gain ramp.
		if (outBuffer && outputChannels)
		{
			const auto* samples = static_cast<const float*>(outBuffer);
			for (unsigned int c = 0; c < std::min(2u, outputChannels); ++c)
			{
				float peak = 0.f;
				for (unsigned int i = 0; i < numSamps; ++i)
					peak = std::max(peak, std::abs(samples[static_cast<std::size_t>(i) * outputChannels + c]));
				// One callback writer. The UI only exchanges a pending peak for zero.
				auto& pending = engine->_outputPeaks[c];
				if (peak > pending.load(std::memory_order_relaxed))
					pending.store(peak, std::memory_order_relaxed);
			}
		}
		if (numSamps && engine->_preparedStreamParams)
		{
			const auto work = std::chrono::duration<double>(Timer::GetTime() - start).count()
				* engine->_preparedStreamParams->SampleRate / numSamps;
			engine->_interrupted = work >= 1.0;
			engine->_recentWork = (std::max)(work, engine->_recentWork * 0.98);
		}
		return 0;
	}

	std::array<float, 2> AudioHost::ConsumeOutputPeaks() noexcept
	{
		return {_outputPeaks[0].exchange(0.f, std::memory_order_relaxed),
			_outputPeaks[1].exchange(0.f, std::memory_order_relaxed)};
	}

	void AudioHost::SetOutputGain(float gain) noexcept
	{
		if (std::isfinite(gain))
			_outputGain.store(std::clamp(gain, 0.f, 1.f), std::memory_order_relaxed);
	}

	void AudioHost::RestoreOutputGain(float gain) noexcept
	{
		assert(!GetDevice());
		SetOutputGain(gain);
		_appliedOutputGain = OutputGain();
	}

	void AudioHost::ApplyOutputGain(float* output, unsigned int channels, unsigned int frames) noexcept
	{
		if (!output || !channels || !frames) return;
		const float target = OutputGain();
		if (_appliedOutputGain != target)
		{
			// Share one short ramp across all channels, including auxiliary DACs.
			const auto ramp = std::min(frames, 128u);
			const float step = (target - _appliedOutputGain) / ramp;
			for (unsigned int i = 1; i < ramp; ++i)
			{
				const float gain = _appliedOutputGain + step * i;
				for (unsigned int c = 0; c < channels; ++c) *output++ *= gain;
			}
			frames -= ramp - 1;
			_appliedOutputGain = target;
		}
		if (target == 1.f) return;
		const auto count = static_cast<std::size_t>(frames) * channels;
		if (target == 0.f) std::fill_n(output, count, 0.f);
		else for (std::size_t i = 0; i < count; ++i) output[i] *= target;
	}

	bool AudioHost::_OnAudio(float* inBuf,
		float* outBuf,
		unsigned int numSamps,
		double streamTime)
	{
		auto stationsSnapshot = _audioStations.borrow();
		auto timingClockSnapshot = _timingClock.borrow();
		if (stationsSnapshot.ReadSucceeded() && timingClockSnapshot.ReadSucceeded())
		{
			_lastAudioStations = std::move(stationsSnapshot);
			_lastAudioTimingClock = std::move(timingClockSnapshot);
		}

		_mappedSourceHandledAtCommandBoundary = false;
		_audioCallbackHeartbeat.fetch_add(1u, std::memory_order_relaxed);
		const auto blockStartSample = _audioSampleCounter.load(std::memory_order_relaxed);
		if (!_lastAudioStations.ReadSucceeded() || !_lastAudioTimingClock.ReadSucceeded())
		{
			if (outBuf)
				std::fill_n(outBuf, static_cast<std::size_t>(numSamps) *
					_callbackOutputChannels.load(std::memory_order_acquire), 0.0f);
			if (_lastAudioTimingClock)
				_lastAudioTimingClock->AdvanceMusicalTransport();
			if (_tickCallback)
				_tickCallback(Timer::GetTime(), numSamps,
					_tickUserConfig, _preparedStreamParams);
			PublishAudioCallbackProgress(blockStartSample, numSamps);
			return false;
		}

		ApplyPendingRigSnapshotAtAudioBoundary();
		AdoptPreparedEditAtAudioBoundary();
		// Adopt effect timing before capture/playback consumers read this block's delay.
		const auto& programFormat = *_preparedStreamParams;
		const bool programSend = outBuf && Fx.BeginPair(programFormat.NumOutputChannels, numSamps,
			programFormat.SampleRate, programFormat.BufSize, static_cast<std::uint32_t>(blockStartSample));
		_preparedStreamParams->ProgramDelay = _programDelay.load();
		const auto& audioStreamParams = *_preparedStreamParams;
		std::span<const Station* const> recordedMasterCandidates;
		const auto* stationsSnapshotValue = _SelectStationsForCallback(&recordedMasterCandidates);
		ApplyPendingGroupMuteAtAudioBoundary();
		ApplyAuditionAtAudioBoundary();
		const auto& stations = stationsSnapshotValue ? *stationsSnapshotValue : _emptyStations;
		auto* timingClock = _lastAudioTimingClock.get();
        auto retainFrom = blockStartSample > _rateHistoryWindow ? blockStartSample - _rateHistoryWindow : 0u;
        for (const auto& station : stations)
            if (station && !station->IsRemote()) retainFrom = station->RequiredRateHistoryStart(retainFrom);
        _playbackRateHistory.RetainFrom(retainFrom);
        _rateAdmissionFrames = numSamps;
        bool firstMasterReady = !_playbackAuthoritySuspended;
        if (_playbackRateHistory.Capacity())
        {
            auto candidate = _playbackRate.DescribeBlock(numSamps);
            const bool remote = _activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync;
            candidate.RemoteIntervalLengthSamps = remote ? _appliedNinjamTiming.RemoteMasterIntervalLengthSamps : 0u;
            const auto remoteRate = remote && _retainedNinjamSourceLengthSamps && candidate.RemoteIntervalLengthSamps
                ? static_cast<double>(_retainedNinjamSourceLengthSamps) / candidate.RemoteIntervalLengthSamps : 1.0;
            firstMasterReady = firstMasterReady && _playbackRateHistory.CanAppend(blockStartSample, candidate, false);
            for (const auto& station : stations)
                if (station && !station->IsRemote()) firstMasterReady = station->CanBeginPlaybackRateBlock(
                    candidate, blockStartSample, remote, remoteRate, false) && firstMasterReady;
        }
		if (timingClock && firstMasterReady)
		{
			const auto previousLength = timingClock->SeedSourceLength();
			for (const auto& station : stations)
				if (station && !station->IsRemote()) station->ApplyFirstMasterRecordingAtAudioBoundary(*timingClock, blockStartSample,
					_activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync);
			const auto localLength = timingClock->SeedSourceLength();
			if (localLength > 0ul && localLength != previousLength)
				AdoptLocalSourceMasterAtAudioBoundary(stations, localLength);
		}
		_AdoptRecordedMasterReferenceAtAudioBoundary(recordedMasterCandidates);
		ApplyLocalMasterTimingAtAudioBoundary(stations, timingClock);
		ApplyDesiredTimingAtAudioBoundary(blockStartSample, audioStreamParams.SampleRate,
			stationsSnapshotValue, timingClock);

		if (timingClock)
			timingClock->AdvanceMusicalTransport();
		ApplyLocalTransportOffsetAtAudioBoundary(stations, timingClock);
		// Offset is loop-local, so capture entity anchors only after every local take
		// has applied it. This is a single post-command fan-out, rather than a
		// speculative capture before the offset is known.
		CaptureMappedSourceAnchorsAfterOffset(stations);

        auto rateBlock = _playbackRate.DescribeBlock(numSamps);
        if (timingClock)
        {
            rateBlock.MasterPositionWhole = timingClock->AbsoluteSamplePos();
            rateBlock.MasterPositionFraction = timingClock->MusicalFractionAtAudioBoundary();
            rateBlock.MasterRecordingRate = timingClock->MasterRecordingPlaybackRate();
            rateBlock.MasterLength = timingClock->SeedSourceLength();
        }
        if (_activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync)
        {
            rateBlock.RemoteIntervalLengthSamps = _appliedNinjamTiming.RemoteMasterIntervalLengthSamps;
            rateBlock.RemoteBpi = _appliedNinjamTiming.BeatsPerInterval;
        }
        if (!_playbackRateHistory.Append(blockStartSample, rateBlock))
        {
            const auto cutoff = blockStartSample > _rateHistoryWindow ? blockStartSample - _rateHistoryWindow : 0u;
            for (const auto& station : stations)
                if (station && !station->IsRemote()) station->CancelRateCapturesBefore(cutoff);
            _playbackRateHistory.RetainFrom(cutoff);
            if (!_playbackRateHistory.Append(blockStartSample, rateBlock))
            {
                // A discontinuous device epoch cannot retain capture consumers.
                for (const auto& station : stations)
                    if (station && !station->IsRemote()) station->CancelRateCapturesBefore(blockStartSample);
                _playbackRateHistory.Clear();
                if (timingClock) timingClock->BeginRecordingSeedEpoch();
                _playbackRateHistory.Append(blockStartSample, rateBlock);
            }
        }
        const bool followingRemote = _activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync;
        const auto legacyRemoteRate = followingRemote && _retainedNinjamSourceLengthSamps && _appliedNinjamTiming.RemoteMasterIntervalLengthSamps
            ? static_cast<double>(_retainedNinjamSourceLengthSamps) / _appliedNinjamTiming.RemoteMasterIntervalLengthSamps : 1.0;
        for (const auto& station : stations)
            if (station && !station->IsRemote()) station->BeginPlaybackRateBlock(rateBlock, blockStartSample,
                &_playbackRateHistory, followingRemote, legacyRemoteRate);
        if (timingClock)
            timingClock->SetBlockMusicalAdvance(followingRemote ? static_cast<double>(numSamps)
                : rateBlock.Advance(numSamps, timingClock->MasterRecordingPlaybackRate()), followingRemote ? 1.0 : rateBlock.RateAt(0u));
        _playbackRate.Commit(rateBlock);
        _playbackAligning = false;
        for (const auto& station : stations)
            if (station && !station->IsRemote() && !station->PlaybackRateAligned()) _playbackAligning = true;
        PublishPlaybackRateReceipt(timingClock, audioStreamParams.SampleRate);

		const auto captureInputLatency = audioStreamParams.InputLatency;
		const auto earliestPhysicalInput = static_cast<std::uint32_t>(_captureHistoryEpochDeviceSample)
			- captureInputLatency;
		const auto recordingGeometry = timingClock && _activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync
			? engine::RemoteTransportGeometry{ _appliedNinjamTiming.RemoteMasterIntervalLengthSamps,
				_appliedNinjamTiming.BeatsPerInterval, timingClock->SampOffset(),
				_appliedNinjamTiming.TempoBpm, _appliedNinjamTiming.Generation }
			: engine::RemoteTransportGeometry{};
		for (const auto& station : stations)
			if (station && !station->IsRemote()) station->BeginCaptureAudioBoundary(blockStartSample,
				timingClock ? timingClock->SceneSamplePos() : 0u,
				timingClock ? timingClock->AbsoluteSamplePos() : 0u, earliestPhysicalInput, recordingGeometry,
				followingRemote ? nullptr : timingClock);

        audio::DacRenderContext dacContext{};
		dacContext.Interrupted = _interrupted;
		dacContext.RestoreHeadroom = !_interrupted && _recentWork < 0.80;
		dacContext.Timing = {audioStreamParams.StreamRevision, _appliedNinjamTiming.SessionEpoch,
			_appliedNinjamTiming.FollowRevision, rateBlock.RemoteIntervalLengthSamps, rateBlock.Revision,
			followingRemote ? static_cast<double>(_appliedNinjamTiming.TempoBpm) : 0.0};
		if (nullptr != inBuf)
		{
			for (auto channel = 0u; channel < audioStreamParams.NumInputChannels; ++channel)
			{
				float peak = 0.0f;
				for (auto sample = channel; sample < numSamps * audioStreamParams.NumInputChannels;
					sample += audioStreamParams.NumInputChannels)
					peak = std::max(peak, std::abs(inBuf[sample]));
				if (channel < _AdcPeakChannels)
					_adcPeaks[channel].store(peak, std::memory_order_relaxed);
			}

			_channelMixer->FromAdc(inBuf, audioStreamParams.NumInputChannels, numSamps);
            dacContext.History = _channelMixer->ObserveInputHistory(blockStartSample, numSamps, captureInputLatency, true);
            for (const auto& station : stations)
                if (station && !station->IsRemote()) station->SetCaptureInputHistoryAtAudioBoundary(dacContext.History);


			_channelMixer->InitPlay(0u, numSamps);
			_channelMixer->Source()->SetSourceType(Audible::AUDIOSOURCE_MONITOR);

			for (auto& station : stations)
			{
				if (station->IsRemote())
					continue;

				_channelMixer->WriteToSink(station, numSamps);
			}

			_channelMixer->InitPlay(_userConfig.AdcBufferDelay(captureInputLatency, audioStreamParams.SampleRate), numSamps);
			_channelMixer->Source()->SetSourceType(Audible::AUDIOSOURCE_ADC);

			for (auto& station : stations)
			{
				if (station->IsRemote())
					continue;

				_channelMixer->WriteToSink(station, numSamps);

				station->OnBounce(numSamps, _userConfig, _preparedStreamParams);

				station->EndMultiWrite(numSamps, true, Audible::AUDIOSOURCE_BOUNCE);
			}
		}

        if (!inBuf) dacContext.History = _channelMixer->ObserveInputHistory(blockStartSample, numSamps, captureInputLatency, false);
		_channelMixer->Source()->EndMultiPlay(numSamps);

		_channelMixer->Sink()->Zero(numSamps, Audible::AUDIOSOURCE_LOOPS);

		auto ingestRemoteStation = [&](const std::shared_ptr<Station>& stationBase) {
			if (!stationBase || !stationBase->IsRemote())
				return;

			auto station = std::static_pointer_cast<StationRemote>(stationBase);
			if (!station || !station->IsConnectedRemote())
				return;
			if (!_ninjamController)
				return;

			// The decoded samples belong to the connection scratch buffers, so the
			// scoped connection use must remain alive through synchronous ingestion.
			auto connectionUse = _ninjamController->AcquireConnectionUse();
			const float* left = nullptr;
			const float* right = nullptr;
			unsigned int frameCount = 0u;
			if (connectionUse && connectionUse->ConsumeStereoPair(station->AssignedOutputChannel(), left, right, frameCount))
			{
				auto ingestFrames = frameCount < numSamps ? frameCount : numSamps;
				station->IngestStereoBlock(left, right, ingestFrames);
			}
		};

		const auto localTransport = timingClock
			? std::optional<utils::Timer::TransportObservation>{ timingClock->ObserveTransport() }
			: std::nullopt;
		ninjam::NinjamTiming liveTiming;
		const auto publishNinjamTiming = [&](const ninjam::NinjamRemoteTiming& remoteTiming)
			{
				liveTiming = ninjam::ProjectTimingToAudioSample(ninjam::ToDeviceTiming(remoteTiming,
					remoteTiming.IsConnected, audioStreamParams.SampleRate, 0u, 0ul,
					++_ninjamTimingObservationSequence), blockStartSample);
				if (localTransport.has_value())
				{
					liveTiming.HasLocalTransport = true;
					liveTiming.LocalTransport.MasterLengthSamps = localTransport->MasterLengthSamps;
					liveTiming.LocalTransport.MasterPhaseSamps = localTransport->MasterPhaseSamps;
					liveTiming.LocalTransport.LoopCount = localTransport->LoopCount;
					liveTiming.LocalTransport.AbsoluteSamplePos = localTransport->AbsoluteSamplePos;
					liveTiming.LocalTransport.SceneSamplePos = localTransport->SceneSamplePos;
					liveTiming.LocalMasterAbsoluteSampleAtObservation = localTransport->AbsoluteSamplePos;
				}
				_ninjamTimingMailbox.Publish(liveTiming);
			};

		if (_activeNinjamFollowPolicy != ninjam::NinjamLocalFollowPolicy::NoSync
			&& timingClock && !_mappedSourceHandledAtCommandBoundary)
			RestoreMappedSourceAtScene(&stations, timingClock->SceneSamplePos());

		const auto monitorRoutes = _audioAppliedRigSnapshot
			? std::span<const LiveInputRoute>{_audioAppliedRigSnapshot->LiveInputRoutes} : std::span<const LiveInputRoute>{};
		const bool monitor = _liveInputMonitor.BeginBlock(outBuf ? inBuf : nullptr,
			audioStreamParams.NumInputChannels, numSamps, _audioRigRevision, monitorRoutes);
		if (monitor) dacContext.Monitor = &_liveInputMonitor;
		midi::ControlBlock movements(Fx.Automation.Receipts, static_cast<std::uint32_t>(blockStartSample), numSamps);
		if (programSend) dacContext.Fx = &Fx;
		if (outBuf)
			std::fill(outBuf, outBuf + numSamps * audioStreamParams.NumOutputChannels, 0.0f);
		for (const auto& station : stations)
		{
			if (outBuf) station->Zero(numSamps, Audible::AUDIOSOURCE_LOOPS);
			ingestRemoteStation(station);
			station->WriteBlock(_channelMixer->Sink(), nullptr, 0, numSamps,
				static_cast<std::uint32_t>(blockStartSample), outBuf ? &dacContext : nullptr);
		}

		if (outBuf) _channelMixer->ToDac(outBuf, audioStreamParams.NumOutputChannels, numSamps);
		if (_ninjamController)
		{
			const auto remoteTiming = _ninjamController->ProcessExportBlock(outBuf,
				audioStreamParams.NumOutputChannels, inBuf, audioStreamParams.NumInputChannels, numSamps,
				audioStreamParams.SampleRate, blockStartSample);
			publishNinjamTiming(remoteTiming);
		}
		if (outBuf)
		{
			vst::HostTimeState time;
			time.samplePos = timingClock ? timingClock->SceneSamplePos() : blockStartSample;
			time.sampleRate = audioStreamParams.SampleRate;
			time.isPlaying = true;
			if (timingClock)
			{
				const auto position = timingClock->CurrentMusicalPosition(audioStreamParams.SampleRate);
				if (position.IsValid)
				{
					time.hasPpqPos = true;
					time.ppqPos = position.Ppq;
					time.tempo = position.Tempo;
					time.bpi = position.BeatsPerInterval;
					time.musicalPositionChanged = position.PositionChanged;
				}
			}
			// Export has already run. Only the program pair joins the shared return and Master.
			if (monitor)
			{
				const bool send = programSend && Fx.BeginSource(Fx.MonitorSend);
				for (unsigned channel = 0; channel < 2; ++channel)
				{
					const auto* samples = _liveInputMonitor.OutputChannel(channel);
					if (!samples) continue;
					if (send) Fx.Tap({&channel, 1}, samples, 1.f, numSamps, 0);
					for (unsigned frame = 0; frame < numSamps; ++frame)
						outBuf[frame * audioStreamParams.NumOutputChannels + channel] += samples[frame];
				}
			}
			Fx.Finish(outBuf, time);
			Master.FinishMaster(outBuf, time, Fx.Automation);
		}
		// Global controls and recording receipts use this block's source
		// coordinates. Advance the same pinned Station list only afterwards.
		for (const auto& station : stations) station->EndMultiPlay(numSamps);
		// Keep click history primed at zero delay too, including a fade to zero.
		if (outBuf && numSamps <= ProgramClick.size())
		{
			std::fill_n(ProgramClick.data(), numSamps, 0.f);
			MixMetronome(ProgramClick.data(), 1, numSamps, audioStreamParams.SampleRate, liveTiming, timingClock, rateBlock);
			Fx.DelayClick(ProgramClick.data(), numSamps);
			Master.DelayClick(ProgramClick.data(), numSamps);
			for (unsigned i = 0; i < numSamps; ++i)
				for (unsigned c = 0; c < audioStreamParams.NumOutputChannels; ++c)
					outBuf[i * audioStreamParams.NumOutputChannels + c] += ProgramClick[i];
		}
		else if (outBuf)
			MixMetronome(outBuf, audioStreamParams.NumOutputChannels, numSamps,
				audioStreamParams.SampleRate, liveTiming, timingClock, rateBlock);

		_channelMixer->Sink()->EndMultiWrite(numSamps, true, Audible::AUDIOSOURCE_LOOPS);

		if (_audioAppliedRigSnapshot)
		{
			_audioAppliedRigSnapshot->ForEachTriggerInProcessingOrder([&](const auto& trigger) {
				if (trigger.Instance)
					trigger.Instance->OnTick(Timer::GetTime(), numSamps,
						_tickUserConfig, _preparedStreamParams, _audioRigRevision, static_cast<std::uint32_t>(blockStartSample));
			});
		}

		if (_tickCallback)
		{
			_tickCallback(Timer::GetTime(), numSamps, _tickUserConfig, _preparedStreamParams);
		}
		for (const auto& station : stations)
			if (station) station->AcknowledgeRenderedAudioBoundary();
		// Decide after Trigger::OnTick so this transition uses the completed boundary's state.
		PublishRigTriggerTransitionAtAudioBoundary();

		PublishAudioCallbackProgress(blockStartSample, numSamps);
		return monitor;
	}
}

void audio::AudioHost::SetMetronomeLevel(float level) noexcept
{
	if (std::isfinite(level))
		_metronomeLevel.store(std::clamp(level, 0.0f, 1.0f), std::memory_order_release);
}

void audio::AudioHost::MixMetronome(float* output, unsigned int channels, unsigned int frames,
	unsigned int sampleRate, const ninjam::NinjamTiming& remote, const utils::Timer* clock, const PlaybackRateBlock& rateBlock) noexcept
{
	if (_metronomeWasRemote != remote.IsConnected)
	{
		_metronomeWasRemote = remote.IsConnected;
		_ninjamMetronomeTimingState = {};
		_ninjamMetronome.Reset();
	}
	ninjam::NinjamMetronomeTimingInput input;
	input.NumFrames = frames;
	input.DeviceSampleRate = sampleRate;
	if (remote.IsConnected)
	{
		// Stay local and Reclock never substitute the local proposal for the server click.
		if (remote.IsValid)
		{
			input.IntervalPositionSamps = remote.IntervalPositionSamps;
			input.IntervalLengthSamps = remote.IntervalLengthSamps;
			input.Bpi = remote.Bpi;
		}
	}
	else if (clock)
	{
		input.IntervalPositionSamps = clock->SampOffset();
		input.IntervalLengthSamps = clock->SeedSourceLength();
		const auto grain = clock->QuantiseSamps();
		// Local BPI is inferred from the established master/grain, independently
		// of whether quantisation is enabled. Round once; beat boundaries stay rational.
		if (input.IntervalLengthSamps)
			input.Bpi = grain ? std::max(1u, static_cast<unsigned int>(
				(static_cast<std::uint64_t>(input.IntervalLengthSamps) + grain / 2u) / grain)) : 1u;
	}
	if (!_ninjamMetronomeEnabled.load(std::memory_order_acquire))
		input.IntervalLengthSamps = 0u;
	const auto timing = !remote.IsConnected && clock && input.IntervalLengthSamps
        ? LocalMetronomeTiming::Compute(rateBlock, clock->SampOffset() + clock->MusicalFractionAtAudioBoundary(),
            clock->SeedSourceLength(), clock->MasterBeatsPerInterval(), clock->MasterRecordingPlaybackRate(), _ninjamMetronomeTimingState)
        : ninjam::NinjamMetronomeTiming::Compute(input, _ninjamMetronomeTimingState);
	if (!timing.Valid || timing.GenerationReset)
		_ninjamMetronome.Reset();
	_ninjamMetronome.Mix(output, channels, frames, timing, MetronomeLevel());
}
