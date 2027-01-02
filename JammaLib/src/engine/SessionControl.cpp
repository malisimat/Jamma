#include "SessionControl.h"
#include "../io/ReaperProjectExporter.h"
#include "../io/IoInputSubsystem.h"
#include "../utils/PathUtils.h"
#include <iostream>
#include <sstream>

using namespace audio;
using namespace io;
using namespace midi;
using namespace utils;

using namespace engine;

void SessionControl::RequestBoundary(io::IoInputSubsystem& input, std::uint64_t revision)
{
	_revision = revision;
	if (!input.RequestCloseRigTriggerInputFromUi(_revision)) return;
	_inputClosed = true;
	_admissionPending.store(true, std::memory_order_release);
	++_identity;
	// The job owner acknowledges on its next turn; no wait under a caller lock.
}

bool SessionControl::TryAcquireBoundary(io::IoInputSubsystem& input)
{
	if (!input.RigTriggerInputReadyForAudioBoundary(_revision)) return false;
	_writer = std::unique_lock<std::mutex>(_lifecycleMutex, std::try_to_lock);
	return _writer.owns_lock();
}

bool SessionControl::PauseAudio(audio::AudioHost& audio, std::string& error)
{
	if (!audio.BeginQuiescence(_pause, error)) return false;
	_paused = true;
	return true;
}

SessionControl::AudioRestoration SessionControl::RestoreAudio(audio::AudioHost& audio, std::string& error)
{
	const bool held = std::exchange(_paused, false);
	bool success = !held;
	try { if (held) success = audio.EndQuiescence(_pause, error, [this] { return PlaybackRequested(); }); }
	catch (...) { error = "Audio restart threw an exception"; }
	const bool admissionRestored = held && success && _pause.AdmissionWasOpen && PlaybackRequested();
	return {success, admissionRestored};
}

void SessionControl::Finish(io::IoInputSubsystem& input, std::optional<std::uint64_t> acceptedRevision)
{
	if (_inputClosed && acceptedRevision) input.OpenRigTriggerInput(*acceptedRevision);
	_inputClosed = false;
	ReleaseWriter();
	_kind = None;
	_loadReady = false;
	_pendingLoadRig.reset();
	_pendingLoadPath.clear();
	_admissionPending.store(false, std::memory_order_release);
}

void SessionControl::FinishReplacement()
{
	// Replacement keeps the old input gate closed and abandons its paused stream.
	_paused = _loadReady = false;
	_pendingLoadRig.reset();
	_pendingLoadPath.clear();
	ReleaseWriter();
	_kind = None;
}

void SessionControl::Bind(audio::AudioHost& audio, io::IoInputSubsystem& input, RigCoordinator& rig,
	io::UserConfig& config, std::uint64_t sceneIdentity)
{
	_audio = &audio; _input = &input; _rig = &rig; _config = &config; _sceneIdentity = sceneIdentity;
}

void SessionControl::_RefreshMidiIfNeeded(StationAccess access, const Effects& effects, bool quitting)
{
	if (!_midiActive.load(std::memory_order_acquire) ||
		quitting)
		return;
	const auto now = std::chrono::steady_clock::now();
	const bool requested = _midiRefreshRequested.exchange(false, std::memory_order_acq_rel);
	if (!_midiRefreshPolicy.ShouldPoll(now, requested)) return;
	const auto inventory = _input->InventoryMidiInputs();
	const auto previous = _midiState.load(std::memory_order_acquire);
	if (!inventory.Error.empty())
	{
		auto failed = std::make_shared<MidiState>(*previous); failed->Connection.Inventory.Error = inventory.Error;
		_midiState.store(failed, std::memory_order_release); return;
	}
	if (previous->Connection.Accepted && !midi::MidiRefreshPolicy::ShouldRefresh(previous->Connection, inventory, requested))
	{
		if (!previous->Connection.Inventory.Error.empty())
		{
			auto recovered = std::make_shared<MidiState>(*previous); recovered->Connection.Inventory.Error.clear();
			_midiState.store(recovered, std::memory_order_release);
		}
		return;
	}
	std::scoped_lock midiLock(_midiLifecycleMutex);
	if (!_midiActive.load(std::memory_order_acquire) ||
		quitting)
		return;
	auto result = _input->RefreshMidi(_audio->GetMidiClockAnchor_Ref(),
		_audio->GetStreamParams().SampleRate, inventory, requested);
	const auto connectedIds = result.ConnectedRegistryIds;
	const auto serialIds = _input->ConnectedSerialDeviceIds();
	ConfirmMidiConnectionChange(previous->Connection, result, connectedIds, access);
	_midiState.store(std::make_shared<const MidiState>(MidiState{ std::move(result), connectedIds, serialIds }),
		std::memory_order_release);
	const auto inputs = _audio->GetStreamParams().NumInputChannels;
	std::scoped_lock sceneLock(access.Mutex);
	effects.ApplyRuntimeAvailabilityLocked({inputs, connectedIds, serialIds});
}

void SessionControl::ConfirmMidiConnectionChange(const midi::MidiConnectionResult& previous, const midi::MidiConnectionResult& refreshed, const std::vector<std::string>& connectedIds, StationAccess access)
{
	if (!refreshed.Inventory.Error.empty()) return;
	const auto lostIds = midi::MidiDevice::LostConnectedInputIds(previous, refreshed);
	std::scoped_lock lock(access.Mutex);
	const auto accepted = _rig->Accepted();
	if (!accepted) return;
	for (const auto& runtime : accepted->Triggers)
	{
		if (!runtime.Instance || runtime.RigTriggerIndex >= accepted->Rig.Triggers.size()) continue;
		const auto& configured = accepted->Rig.Triggers[runtime.RigTriggerIndex];
		const auto isLost = [&lostIds](const std::string& id) {
			return std::find(lostIds.begin(), lostIds.end(), id) != lostIds.end();
		};
		const bool captureLost = std::any_of(configured.CaptureInputs.Midi.begin(),
			configured.CaptureInputs.Midi.end(), isLost);
		runtime.Instance->ConfirmMidiAvailabilityOnJob(connectedIds, lostIds, false, captureLost);
	}
	for (const auto& station : access.Stations)
		if (station)
			for (const auto& name : lostIds) station->FlushLiveHeldMidiNotesForDevice(name);
}

void SessionControl::RecoverSourcesLocked(StationAccess access, bool membershipBusy, bool quitting)
{
	if (quitting) return;
	for (const auto& station : access.Stations)
		if (station) station->FlushPendingLostLiveMidiNotes();
	const auto settleAdmission = [&] {
		return !PlaybackRequested() || (!_explicitAudioRecovery.load(std::memory_order_acquire) &&
			_audio->ReopenCallbackAdmission());
	};
	const auto accepted = _rig->Accepted();
	if (!accepted)
	{
		// Reset can remove the rig while this job owns admission closure.
		if (_sourceLossRecoveryGateClosed && _audio->CallbackAdmissionIsQuiescent() &&
			settleAdmission()) _sourceLossRecoveryGateClosed = false;
		return;
	}
	const auto controlBoundaryPending = [&accepted]() {
		return std::any_of(accepted->Triggers.begin(), accepted->Triggers.end(),
			[](const auto& runtime) { return runtime.Instance && runtime.Instance->HasPendingControlBoundary(); });
	};
	const auto pending = [&accepted, &controlBoundaryPending, membershipBusy]() {
		return membershipBusy || controlBoundaryPending() ||
			std::any_of(accepted->Triggers.begin(), accepted->Triggers.end(),
				[](const auto& runtime) { return runtime.Instance && runtime.Instance->HasPendingSourceLoss(); });
	};
	const auto publicationNeedsAcknowledgement = [&access]() {
		return std::any_of(access.Stations.begin(), access.Stations.end(),
			[](const auto& station) { return station && station->HasUnacknowledgedAudioState(); });
	};
	const auto heartbeat = _audio->AudioCallbackHeartbeat();
	const auto now = std::chrono::steady_clock::now();
	if (_sourceRecoveryHeartbeatAt == std::chrono::steady_clock::time_point{} || heartbeat != _sourceRecoveryHeartbeat)
	{
		_sourceRecoveryHeartbeat = heartbeat;
		_sourceRecoveryHeartbeatAt = now;
	}
	if (!_sourceLossRecoveryGateClosed)
	{
		if (!pending() && !publicationNeedsAcknowledgement()) return;
		const bool recentCallback = heartbeat != 0u &&
			now - _sourceRecoveryHeartbeatAt < std::chrono::milliseconds(500);
		const auto* device = _audio->GetDevice();
		if (recentCallback && ((device && device->IsRunning()) || !controlBoundaryPending())) return;
		// Heartbeat is only a stalled-reader hint. Admission closure plus the
		// active-reader acknowledgement below is the authority to borrow fields.
		_audio->CloseCallbackAdmission();
		_sourceLossRecoveryGateClosed = true;
	}
	if (!_audio->CallbackAdmissionIsQuiescent()) return;
	_audio->ApplyPendingRigWhileQuiescent();
	const auto revision = _audio->AppliedRigRevision();
	const auto streamParams = _audio->GetStreamParams();
	const auto forcedLiveCaptureChannel = _input->ForcedLiveCaptureChannel();
	accepted->ForEachTriggerInProcessingOrder([&](const auto& runtime) {
		if (runtime.Instance)
		{
			runtime.Instance->OnTick(Timer::GetTime(), 0u, (*_config), streamParams, revision);
			runtime.Instance->ProcessStructuralActionsOnJob((*_config), streamParams, forcedLiveCaptureChannel);
			runtime.Instance->OnTick(Timer::GetTime(), 0u, (*_config), streamParams, revision);
		}
	});
	_audio->ApplyPendingRigWhileQuiescent();
	// The gate is the reader acknowledgement when a stopped driver cannot
	// observe newly published removals. External target pins do not hold it shut.
	for (const auto& station : access.Stations)
		if (station)
		{
			station->AcknowledgeAudioBoundary();
			station->ReleaseRetiredAudioStates();
		}
	if (!pending() && settleAdmission()) _sourceLossRecoveryGateClosed = false;
}

void SessionControl::PumpMidi(StationAccess access)
{
	std::scoped_lock midiLock(_midiLifecycleMutex);
	if (!_midiActive.load(std::memory_order_acquire)) return;
	auto stations = access.Snapshot();
	_input->PumpMidi(stations, _audio->GetAudioSampleCounter(),
		_audio->GetStreamParams(), access.Mutex);
}

void SessionControl::PumpSerial(StationAccess access)
{
	std::scoped_lock midiLock(_midiLifecycleMutex);
	if (!_midiActive.load(std::memory_order_acquire)) return;
	_input->PumpSerial(_audio->GetStreamParams(), access.Mutex);
}

bool SessionControl::InitAudio(const std::shared_ptr<ninjam::NinjamController>& ninjam, const std::shared_ptr<utils::Timer>& clock,
	bool generatedRig, const audio::AsioInventory* inventory, bool exactSelection, StationAccess access, const Effects& effects,
	audio::AudioHost::InitialPlayback playback)
{
	_audio->Recording().Stop();
	_playbackRequested.store(playback != audio::AudioHost::InitialPlayback::Paused, std::memory_order_release);
	if (inventory) _deviceInventory = *inventory;
	_devicePageDirty = true;
	const auto previousMidi = _midiState.load(std::memory_order_acquire);
	{
		std::scoped_lock lock(access.Mutex);
		_audio->CloseCallbackAdmission();
		_sourceLossRecoveryGateClosed = true;
	}
	// The lifecycle writer excludes the job during driver and plugin calls.
	bool started = _audio->InitWithBlockAdvancement(ninjam,
		clock, generatedRig, inventory, exactSelection, playback);
	if (IsReplacing()) return false;
	if (!started && playback != audio::AudioHost::InitialPlayback::Offline)
	{
		const auto& report = _audio->GetAsioOpenReport();
		_Notice("Audio device",report.Attempts.empty() ? "Audio device could not be started; retry in settings" : report.Attempts.back().Error);
	}
	if (_audio->GetAsioInventory().EnumerationError.empty()) _deviceInventory = _audio->GetAsioInventory();
	if (started)
	{
		_SettleProgramRacks(access);
		// A retained endpoint clamps timestamps to its previous high water
		// mark. A full stream replacement must also retire that mapper.
		if (_midiActive.load(std::memory_order_acquire)) CloseMidi();
		midi::PublishMidiClockAnchor(_audio->GetMidiClockAnchor_Ref(), 0, 0);
		started = _InitInputs(generatedRig);
	}
	{
		std::scoped_lock lock(access.Mutex);
		if (!started && !_audio->LastInitReplacedStream())
		{
			// Stop failure is unknown availability, not a confirmed replacement.
			// Preserve the existing capture identities and MIDI connections.
			if (_audio->CallbackAdmissionIsQuiescent() &&
				_audio->ReopenCallbackAdmission()) _sourceLossRecoveryGateClosed = false;
			return false;
		}
		// Replacing the stream invalidates the common sample clock even when its
		// display name/channels remain unchanged. New callbacks stay gated until
		// prior captures have settled through the usual structural result protocol.
		const auto actual = _audio->GetStreamParams();
		if (started)
		{
			_submittedAudio.Value = _audio->GetUserConfig().Audio;
			_presentation.AudioAccepted = _submittedAudio;
		}
		// A replacement has a new sample origin. Preserve live levels and
		// saved reset points, but discard edges stamped on the old clock.
		_input->Knobs().RestartClockAfterDrain();
		++_audioStreamEpoch;
		if (const auto accepted = _rig->Accepted())
			for (const auto& runtime : accepted->Triggers)
				if (runtime.Instance) runtime.Instance->ConfirmAudioAvailabilityOnJob(
					_audioStreamEpoch, started ? actual.Name : std::string(), started ? actual.NumInputChannels : 0u);
	}

	if (IsReplacing()) return false;
	if (!started)
	{
		_midiInputInventory.reset();
		CloseMidi();
		_midiState.store(std::make_shared<const MidiState>(), std::memory_order_release);
	}
	const auto midiState = _midiState.load(std::memory_order_acquire);
	const auto actualInputs = started ? _audio->GetStreamParams().NumInputChannels : 0u;
	ConfirmMidiConnectionChange(previousMidi->Connection, midiState->Connection, midiState->ConnectedIds, access);
	std::optional<io::UserConfig::AudioSettings> confirmedGeneratedAudio;
	if (started && generatedRig)
	{
		const auto actual = _audio->GetStreamParams();
		auto settings = (*_config).Audio;
		settings.Name = actual.Name;
		settings.SampleRate = actual.SampleRate;
		settings.BufSize = actual.BufSize;
		settings.NumBuffers = actual.NumBuffers;
		settings.NumChannelsIn = actual.NumInputChannels;
		settings.NumChannelsOut = actual.NumOutputChannels;
		confirmedGeneratedAudio = std::move(settings);
	}
	{ std::scoped_lock lock(access.Mutex); effects.ApplyRuntimeAvailabilityLocked({actualInputs, midiState->ConnectedIds, midiState->ConnectedSerialIds, false, true, true, std::nullopt, std::move(confirmedGeneratedAudio)}); }

	return true;
}

void SessionControl::CloseAudio()
{
	_audio->Recording().Stop();
	CloseMidi();
	_audio->Close();
	if (_savePublication.valid())
	{
		// The window has closed admission and retired the device. Wait for the
		// detached transaction before the app writes its exit defaults.
		auto publication = _TakeSavePublication();
		_RecordSaveOutcome(publication);
		_paused = false;
		Begin(None);
	}
}

void SessionControl::ToggleAudioPause(StationAccess access, const Effects& effects)
{
	if (IsReplacing() || RigSaveInProgress() || RigSaveDialogOpen() || _manualPlaybackTransition) return;
	const bool fileOperation = Current() == Save || Current() == Load;
	if (fileOperation && !PlaybackRequested()) return;
	if (HoldsWriter() && fileOperation)
	{
		// The file operation owns the stop. A newer Pause can cancel its
		// restart, while Resume must wait for the operation to finish.
		_playbackRequested.store(false, std::memory_order_release);
		return;
	}
	if ((Current() != None && Current() != LoadPreflight && !fileOperation) || HoldsWriter()) return;
	_writer = std::unique_lock(_lifecycleMutex, std::try_to_lock);
	if (!HoldsWriter()) return;
	struct PlaybackTransition
	{
		SessionControl& Control;
		~PlaybackTransition()
		{
			Control._manualPlaybackTransition = false;
			Control.ReleaseWriter();
		}
	} transition{*this};
	_manualPlaybackTransition = true;
	if (!_rig->EditsEnabled() || effects.CheckEligibility().StructuralBusy) return;
	const auto* device = _audio ? _audio->GetDevice() : nullptr;
	if (!device || !device->IsOpen() || _audio->IsCallbackRecoveryBlocked()) return;
	const bool running = device->IsRunning();
	if (!running && fileOperation) return;
	_playbackRequested.store(!running, std::memory_order_release);
	std::string error;
	audio::AudioHost::QuiescenceState state;
	// Drain engine callbacks before touching their MIDI state and stop the
	// driver on the window owner without holding the Scene lock.
	if (_audio->BeginQuiescence(state, error))
	{
		if (running ? _audio->EndQuiescence(state, error, [this] { return PlaybackRequested(); })
			: _ResumePausedAudio(state, access, error)) return;
	}
	if (!_audio->GetStreamParams().SampleRate) _ConfirmAudioUnavailable(access, effects);
	_SetDeviceStatus(error);
	_Notice("Audio", error);
}

bool SessionControl::EditProgramFx(const std::function<bool()>& edit, const Effects& effects)
{
	if (!edit || !_audio || Current() != None || HoldsWriter() || IsReplacing() ||
		RigSaveInProgress() || RigSaveDialogOpen() || _manualPlaybackTransition) return false;
	_writer = std::unique_lock(_lifecycleMutex, std::try_to_lock);
	if (!HoldsWriter()) return false;
	struct EditBoundary
	{
		SessionControl& Control;
		~EditBoundary() { Control.ReleaseWriter(); }
	} boundary{*this};
	const auto eligible = [&] {
		const auto state = effects.CheckEligibility();
		return _rig->EditsEnabled() && !state.CaptureBusy && !state.StructuralBusy && !state.SaveRackBusy &&
			_audio->Recording().Current() == OutputRecorder::State::Idle;
	};
	if (!eligible()) return false;
	audio::AudioHost::QuiescenceState state;
	std::string error;
	if (!_audio->BeginQuiescence(state, error))
	{
		_Notice("VST", error);
		return false;
	}
	bool installed = false;
	try
	{
		// Recheck after draining: capture may have started before the final block.
		if (eligible()) installed = edit();
	}
	catch (const std::exception& failure) { _Notice("VST", failure.what()); }
	catch (...) { _Notice("VST", "Unexpected error installing program effects"); }
	if (!_audio->EndQuiescence(state, error, [this] { return PlaybackRequested(); }))
	{
		RequireExplicitAudioRecovery();
		_Notice("Audio", error);
	}
	return installed;
}

bool SessionControl::_ResumePausedAudio(audio::AudioHost::QuiescenceState& state, StationAccess access, std::string& error)
{
	try
	{
		std::scoped_lock midiLifecycle(_midiLifecycleMutex);
		// Discard events accumulated while callbacks were stopped before
		// allowing the first resumed block to dispatch monitoring MIDI.
		_input->SuspendMidiDispatch();
		{
			std::scoped_lock lock(access.Mutex);
			for (const auto& station : access.Stations) if (station) station->ResetLiveMidiWhileQuiescent();
			state.AdmissionWasOpen = !_sourceLossRecoveryGateClosed;
		}
		_input->ResumeMidiDispatch();
	}
	catch (const std::exception& dispatchError)
	{
		error = "MIDI dispatch could not resume: " + std::string(dispatchError.what());
		_playbackRequested.store(false, std::memory_order_release);
		std::string restoreError;
		if (!_audio->EndQuiescence(state, restoreError, [this] { return PlaybackRequested(); }))
			error += ". " + restoreError;
		return false;
	}
	state.WasRunning = true;
	return _audio->EndQuiescence(state, error, [this] { return PlaybackRequested(); });
}

void SessionControl::StartPreparedSessionAudio(StationAccess access, const Effects& effects)
{
	if (IsReplacing()) return;
	_playbackRequested.store(true, std::memory_order_release);
	if (!_audio->GetStreamParams().SampleRate) return;
	std::string error;
	audio::AudioHost::QuiescenceState state;
	if (_audio->BeginQuiescence(state, error) && _ResumePausedAudio(state, access, error)) return;
	_audio->PreparedSessionStartFailed();
	if (PlaybackRequested()) RequireExplicitAudioRecovery();
	if (!_audio->GetStreamParams().SampleRate) _ConfirmAudioUnavailable(access, effects);
	_SetDeviceStatus(error);
	_Notice("Audio", error);
}

bool SessionControl::_RecordingStartAllowed(const audio::AudioStreamParams& actual) const
{
	const auto* device = _audio->GetDevice();
	const auto requiredOutputs = _presentation.RecordingMode == audio::OutputRecordingMode::StereoPerformance ? 2u : 1u;
	return Current() == None && !HoldsWriter() && !IsReplacing() && !_audioResetPending &&
		!_audio->IsCallbackRecoveryBlocked() && actual.NumOutputChannels >= requiredOutputs && device &&
		device->IsRunning() && !device->ResetRequested();
}

void SessionControl::SetOutputRecordingMode(audio::OutputRecordingMode mode)
{
	if (_audio->Recording().Current() == OutputRecorder::State::Idle)
		_presentation.RecordingMode = mode;
}

void SessionControl::TransferOutputRecordingTo(SessionControl& successor) noexcept
{
	_audio->TransferOutputTo(*successor._audio);
	successor._presentation.RecordingMode = _presentation.RecordingMode;
	successor._presentation.RecordingAdcChannels = _presentation.RecordingAdcChannels;
	successor._presentation.RecordingDacChannels = _presentation.RecordingDacChannels;
}

void SessionControl::SetOutputRecording(bool start)
{
	auto& recorder = _audio->Recording();
	if (!start)
	{
		recorder.Stop();
		return;
	}
	if (recorder.Current() != OutputRecorder::State::Idle) return;
	const auto actual = _audio->GetStreamParams();
	const auto mode = _presentation.RecordingMode;
	const bool stereo = mode == audio::OutputRecordingMode::StereoPerformance;
	if (!_RecordingStartAllowed(actual))
	{
		_Notice("Record Output", stereo && actual.NumOutputChannels < 2u
			? "Stereo performance requires DAC 1/2"
			: "Recording is unavailable while audio is stopped or changing");
		return;
	}
	const auto roundTrip = static_cast<std::uint64_t>(actual.InputLatency) + actual.OutputLatency;
	_presentation.RecordingAdcChannels = actual.NumInputChannels;
	_presentation.RecordingDacChannels = actual.NumOutputChannels;
	recorder.Start({actual.SampleRate, stereo ? 2u : actual.NumOutputChannels}, actual.BufSize, [] {
		const std::filesystem::path music = GetPath(PATH_MUSIC);
		return std::make_unique<io::FloatWaveWriter>(music.empty() ? music : music / L"Jamma" / L"Recordings");
	}, {actual.NumInputChannels, roundTrip, mode, actual.NumOutputChannels});
}

void SessionControl::_PumpOutputRecording(const audio::AudioStreamParams& actual)
{
	auto& recorder = _audio->Recording();
	const auto* device = _audio->GetDevice();
	const auto operation = Current();
	if (_audioResetPending || IsReplacing() || _audio->IsCallbackRecoveryBlocked() ||
		!device || !device->IsRunning() ||
		(operation != None && operation != Midi && operation != AudioRefresh && operation != LoadPreflight && operation != Load &&
			!(operation == Audio && _audio->IsLatencyOnlyChange(_submittedAudio.Value))))
		recorder.Stop();
	const auto previous = recorder.Current();
	recorder.Pump();

	using State = OutputRecorder::State;
	const auto state = recorder.Current();
	_presentation.RecordingCanStop = state == State::Starting || state == State::Recording;
	_presentation.RecordingModeEditable = state == State::Idle;
	_presentation.RecordingEnabled = _presentation.RecordingCanStop ||
		(_presentation.RecordingModeEditable && _RecordingStartAllowed(actual));
	if (_presentation.RecordingModeEditable)
	{
		_presentation.RecordingAdcChannels = actual.NumInputChannels;
		_presentation.RecordingDacChannels = actual.NumOutputChannels;
	}
	switch (state)
	{
	case State::Starting: _presentation.RecordingStatus = "Starting recording"; break;
	case State::Recording: _presentation.RecordingStatus = "Recording output"; break;
	case State::Finishing: _presentation.RecordingStatus = "Finishing recording"; break;
	case State::Idle:
	{
		const auto& result = recorder.Result();
		_presentation.RecordingStatus = result.Error;
		if (!result.Path.empty())
		{
			if (result.Error.empty()) _presentation.RecordingStatus = "Saved recording";
			_presentation.RecordingStatus += " - " + EncodeUtf8(result.Path.wstring());
		}
		if (previous != State::Idle && !_presentation.RecordingStatus.empty())
		{
			std::cout << "[Output recording] " << _presentation.RecordingStatus << std::endl;
			_Notice("Record Output", _presentation.RecordingStatus);
		}
		break;
	}
	}
}

bool SessionControl::_ValidateAudioDraft(std::string& error, const Effects& effects) const
{
	if (!audio::AudioDevice::ValidateLatencyIntent(_submittedAudio.Value, error)) return false;
	const auto found = std::find_if(_deviceInventory.Devices.begin(), _deviceInventory.Devices.end(),
		[this](const auto& device) { return device.Name == _submittedAudio.Value.Name; });
	// Missing/unprobed entries can be stale after a device powers on. The exact
	// selection is validated again against fresh discovery after closing the stream.
	const bool probed = found != _deviceInventory.Devices.end() && found->Probed;
	if ((!_submittedAudio.Value.NumChannelsIn && !_submittedAudio.Value.NumChannelsOut) ||
		(probed && (_submittedAudio.Value.NumChannelsIn > found->InputChannels || _submittedAudio.Value.NumChannelsOut > found->OutputChannels))) { error = "Invalid input/output channel counts"; return false; }
	if (!_submittedAudio.Value.BufSize || !_submittedAudio.Value.SampleRate ||
		(probed && std::find(found->SampleRates.begin(), found->SampleRates.end(), _submittedAudio.Value.SampleRate) == found->SampleRates.end())) { error = "Unsupported sample rate or invalid buffer request"; return false; }
	const auto actual = _audio->GetStreamParams();
	if (effects.CheckEligibility().HasTakes && _submittedAudio.Value.SampleRate != (actual.SampleRate ? actual.SampleRate : (*_config).Audio.SampleRate)) { error = "Sample rate cannot change while any takes exist"; return false; }
	return true;
}

void SessionControl::RequestReset(const Effects& effects,SessionResetMode mode)
{
	if (Current() != None || HoldsWriter() || !_rig->EditsEnabled() || effects.CheckEligibility().StructuralBusy)
	{ ReportFileOutcome("Another operation is busy; retry Reset All"); return; }
    _resetMode=mode;
	Begin(ResetSession);
	ReportFileStatus("Waiting to reset session");
}

std::string SessionControl::_ProjectBlocker(const Effects& effects) const
{
	const auto eligibility = effects.CheckEligibility();
	if (eligibility.StructuralBusy || eligibility.SaveRackBusy || !_rig->EditsEnabled())
		return "Wait for session and rack changes to finish";
	if (eligibility.CaptureBusy || _audio->Recording().Current() != OutputRecorder::State::Idle)
		return "Finish recording and pending actions before exporting";
	if (eligibility.MutePreview) return "Finish the mute preview before exporting";
	if (!eligibility.HasTakes || !effects.HasCompletedLocal()) return "Record a local Loop before exporting";
	const auto rate = _audio->ObservePlaybackRate();
	if (!rate || rate->Following || !rate->Settled() || rate->Aligning)
		return "Select Stay local and wait for playback rate and phase to settle";
	return {};
}

void SessionControl::RequestReaperExport(const Effects& effects)
{
	if (Current() != None || IsReplacing() || HoldsWriter()) { ReportFileOutcome("Another operation is busy"); return; }
	Begin(SavePreparing);
	try
	{
		if (const auto error = _ProjectBlocker(effects); !error.empty())
		{ Begin(None); ReportFileOutcome(error); return; }
		auto initial = utils::GetParentDirectory(_currentJamPath);
		if (!utils::IsUsableDialogDirectory(initial)) initial = _sessionSaveFolder;
		if (!utils::IsUsableDialogDirectory(initial)) initial = std::filesystem::current_path().wstring();
		auto folder = _pickSessionDirectory ? _pickSessionDirectory(initial)
			: utils::PickDirectory(L"Export to REAPER", initial);
		if (folder.empty()) { Begin(None); return; }
		if (const auto error = _ProjectBlocker(effects); !error.empty())
		{ Begin(None); ReportFileOutcome(error); return; }
		_pendingSaveFolder = std::move(folder);
		Begin(ExportReaper);
		ReportFileStatus("Waiting to capture REAPER project");
	}
	catch (...) { Begin(None); ReportFileOutcome("Could not select a REAPER export directory"); }
}

bool SessionControl::_PrepareCapture(StationAccess access, const Effects& effects, std::string& error)
{
	// Adopt pending mute commands after callbacks drain, including offline.
	if (!_audio->ApplyPendingRigWhileQuiescent()) { error = "Audio state is not ready for session capture"; return false; }
	_input->SuspendMidiDispatch();
	for (const auto& station : access.Stations) if (station) station->ResetLiveMidiWhileQuiescent();
	if (effects.CheckEligibility().CaptureBusy) { error = "File operation unavailable during capture or pending actions"; return false; }
	return true;
}

void SessionControl::_ExportReaper(const AudioStreamParams& actual, StationAccess access, const Effects& effects)
{
	const auto folder = std::move(_pendingSaveFolder);
	ProjectSnapshot snapshot;
	std::string error, restoration;
	try
	{
		error = _ProjectBlocker(effects);
		if (error.empty())
		{
			if (!PauseAudio(*_audio, error) || !_PrepareCapture(access, effects, error))
			{
				if (error.empty()) error = "Could not stop session readers";
			}
			else
			{
				error = _ProjectBlocker(effects);
				if (error.empty()) snapshot = effects.CaptureProject(actual.SampleRate);
			}
		}
	}
	catch (const std::exception& e) { error = e.what(); }
	catch (...) { error = "Unexpected error during REAPER capture"; }

	// Finish releases the lifecycle writer and opens input. Keep the UI gate
	// closed across the in-app decision and publication, even if restoration failed.
	const bool restored = FinishOperation(&restoration, access);
	Begin(PublishingReaper);
	if (!restored) ReportFileOutcome("REAPER capture restoration failed. " + restoration);
	try
	{
		if (error.empty())
		{
			snapshot.Name = std::filesystem::path(_currentJamPath).stem().wstring();
			auto publication = ReaperProjectExporter::Prepare(std::move(snapshot), folder);
			if (!publication.Omissions.empty() && effects.AskReaperExport)
			{
				std::string message = "Export with these omissions?\n";
				for (const auto& detail : publication.Omissions) message += "\n" + detail;
				_reaperChoice = effects.AskReaperExport(std::move(message));
			}
			_publishReaper = std::move(publication.Finish);
			if (!_reaperChoice) _FinishReaper(publication.Omissions.empty());
			return;
		}
	}
	catch (const std::exception& e) { error = e.what(); }
	catch (...) { error = "Unexpected REAPER export failure"; }
	Begin(None);
	ReportFileOutcome("REAPER export failed. " + error);
}

void SessionControl::_FinishReaper(bool accepted)
{
	_reaperChoice.reset();
	auto publish = std::exchange(_publishReaper, {});
	const auto result = publish(accepted);
	Begin(None);
	for (const auto& warning : result.Warnings) std::clog << "[REAPER] " << warning << '\n';
	if (result.Cancelled) ReportFileStatus("REAPER export cancelled");
	else if (result.Path.empty()) ReportFileOutcome("REAPER export failed. " + result.Error);
	else ReportFileOutcome("Exported " + utils::EncodeUtf8(result.Path.wstring()));
}

void SessionControl::RequestSave(bool chooseFolder, bool asDefault, const Effects& effects)
{
	if (Current() != SessionControl::None || !_rig->EditsEnabled()) { ReportFileOutcome("Another operation is busy"); return; }
	const auto eligibility = effects.CheckEligibility();
	if (eligibility.StructuralBusy) { ReportFileOutcome("Another operation is busy; retry Save"); return; }
	if (eligibility.CaptureBusy) { ReportFileOutcome("Save unavailable during capture or pending actions; retry Save"); return; }
	if (eligibility.SaveRackBusy) { ReportFileOutcome("Wait for VST rack changes to finish, then retry Save"); return; }
	if (asDefault && (_defaultJamPath.empty() || !_defaultJamSaver)) { ReportFileOutcome("Startup jam path unavailable"); return; }
	// The folder picker can pump the window before the destination is available.
	Begin(SessionControl::SavePreparing);
	auto folder = asDefault && _currentJamPath.empty() ? utils::GetParentDirectory(_defaultJamPath) : _sessionSaveFolder;
	if (chooseFolder || folder.empty())
	{
		try { folder = _pickSessionDirectory ? _pickSessionDirectory(utils::GetParentDirectory(_currentJamPath))
			: utils::PickDirectory(L"Choose session save folder", utils::GetParentDirectory(_currentJamPath)); }
		catch (const std::exception& error)
		{ Begin(None); ReportFileOutcome(std::string("Save folder selection failed: ") + error.what()); return; }
		catch (...)
		{ Begin(None); ReportFileOutcome("Save folder selection failed"); return; }
	}
	if (folder.empty()) { Begin(SessionControl::None); return; }
	_pendingSaveAsDefault = asDefault;
	_pendingSaveFolder = std::move(folder);
	Begin(SessionControl::Save);
	ReportFileStatus("Waiting to capture session");
}

SessionControl::DefaultJamWriteResult SessionControl::_WriteStartupDefault(const DefaultJamSaver& saveDefault,
	const std::wstring& path)
{
	if (!saveDefault) return false;
	try { return saveDefault(path); }
	catch (const std::exception& failure)
	{ std::cout << "[SESSION] Startup default update failed: " << failure.what() << std::endl; }
	catch (...) { std::cout << "[SESSION] Startup default update failed" << std::endl; }
	return false;
}

void SessionControl::CompleteSessionSave(bool success, const std::wstring& path, const std::string& error,
	std::wstring folder, bool asDefault, std::optional<DefaultJamWriteResult> defaultWrite)
{
	if (!success) { ReportFileOutcome(error); return; }
	_sessionSaveFolder = std::move(folder);
	// The manifest is already committed; updating the startup default is a
	// separate operation and cannot revoke this session's successful destination.
	_currentJamPath = path;
	if (asDefault)
	{
		auto written = defaultWrite ? std::move(*defaultWrite) : _WriteStartupDefault(_defaultJamSaver, path);
		if (written.Success)
		{
			if (written.Defaults && _defaultJamApplied) _defaultJamApplied(*written.Defaults);
			ReportFileOutcome("Saved startup jam " + utils::EncodeUtf8(path));
		}
		else ReportFileOutcome("Jam saved at " + utils::EncodeUtf8(path) + "; startup default unchanged");
	}
	else ReportFileOutcome("Saved " + utils::EncodeUtf8(path));
}

bool SessionControl::BeginLoadDecision()
{
	if (Current() != None || HoldsWriter() || IsReplacing() || !_rig->EditsEnabled())
	{
		ReportFileOutcome("Another operation is busy");
		return false;
	}
	if (_effects.CheckEligibility && _effects.CheckEligibility().CaptureBusy)
	{
		ReportFileOutcome("Load unavailable during capture or pending actions");
		return false;
	}
	Begin(LoadPicking);
	return true;
}

void SessionControl::FinishLoadDecision(LoadDecision choice)
{
	if (Current() != LoadPicking) return;
	Begin(None);
	if (IsReplacing()) return;
	if (choice == LoadDecision::SaveFirst)
	{
		RequestSave(false, false, _effects);
		_loadAfterSave = Current() == Save;
	}
	else if (choice == LoadDecision::LoadAnyway) PickSessionForLoad(_effects);
}

void SessionControl::PickSessionForLoad(const Effects& effects)
{
	if (Current() != SessionControl::None || !_rig->EditsEnabled()) { ReportFileOutcome("Another operation is busy"); return; }
	if (effects.CheckEligibility().CaptureBusy) { ReportFileOutcome("Load unavailable during capture or pending actions"); return; }
	Begin(LoadPicking);
	std::wstring selected;
	try { selected = utils::PickJamFile(); }
	catch (...) { Begin(SessionControl::None); throw; }
	Begin(None);
	if (!IsReplacing()) RequestSessionLoad(std::move(selected), effects);
}

void SessionControl::RequestSessionLoad(std::wstring path, const Effects& effects)
{
	if (path.empty()) return;
	if (Current() != SessionControl::None || !_rig->EditsEnabled()) { ReportFileOutcome("Another operation is busy"); return; }
	if (effects.CheckEligibility().CaptureBusy) { ReportFileOutcome("Load unavailable during capture or pending actions"); return; }
	_pendingLoadPath = std::move(path);
	NextIdentity();
	Begin(LoadPreflight);
	ReportFileStatus("Checking session files");
}

std::wstring SessionControl::TakeSessionLoadPreflightPath()
{
	return Current() == LoadPreflight ? std::exchange(_pendingLoadPath, {}) : std::wstring();
}

bool SessionControl::AdmitPreparedSessionLoad(std::wstring path, std::shared_ptr<const RigSnapshot> rig,
	const Effects& effects)
{
	if (Current() != LoadPreflight || IsReplacing()) return false;
	const auto eligibility = effects.CheckEligibility();
	const auto* device = _audio->GetDevice();
	if (!rig || rig != _rig->Accepted() || !_rig->EditsEnabled() || eligibility.CaptureBusy || eligibility.StructuralBusy ||
		(device && device->ResetRequested()))
	{
		ReportFileOutcome("Session changed during load preparation; current session retained");
		Begin(None);
		return false;
	}
	_pendingLoadPath = std::move(path);
	_pendingLoadRig = std::move(rig);
	Begin(Load);
	ReportFileStatus("Waiting to switch sessions");
	return true;
}

std::wstring SessionControl::TakeReadySessionLoad()
{
	return LoadReady() ? std::exchange(_pendingLoadPath, {}) : std::wstring();
}

audio::AudioHost::InitialPlayback SessionControl::PlaybackForSessionLoad() const
{
	using Playback = audio::AudioHost::InitialPlayback;
	const auto* device = _audio->GetDevice();
	if (!device || !device->IsOpen() || !_audio->GetStreamParams().SampleRate ||
		device->ResetRequested() || _audio->IsCallbackRecoveryBlocked()) return Playback::Offline;
	return PlaybackRequested() ? Playback::Playing : Playback::Paused;
}

bool SessionControl::FinishOperation(std::string* restorationError, StationAccess access, bool reportInFileStatus)
{
	std::string error;
	const auto audioRestore = RestoreAudio(*_audio, error);
	bool restored = audioRestore.Success;
	if (!restored)
	{
		if (restorationError) *restorationError = error;
		_SetDeviceStatus("Stopped: " + error);
		if (reportInFileStatus) ReportFileOutcome("Audio restoration failed: " + error);
		else _Notice("Audio", "Audio restoration failed: " + error);
		if (_rig && _effects.ApplyRuntimeAvailabilityLocked && !_audio->GetStreamParams().SampleRate)
			_ConfirmAudioUnavailable(access, _effects);
	}
	if (audioRestore.AdmissionRestored)
	{
		std::scoped_lock lock(access.Mutex);
		_sourceLossRecoveryGateClosed = false;
	}
	try { _input->ResumeMidiDispatch(); }
	catch (const std::exception& dispatchError)
	{
		restored = false;
		if (restorationError) *restorationError += "; MIDI resume failed: " + std::string(dispatchError.what());
		_SetDeviceStatus("MIDI dispatch stopped: " + std::string(dispatchError.what()));
		_Notice("MIDI", "MIDI dispatch stopped: " + std::string(dispatchError.what()));
	}
	catch (...)
	{
		restored = false;
		if (restorationError) *restorationError += " MIDI dispatch could not resume";
	}
	std::optional<std::uint64_t> acceptedRevision;
	if (InputClosed())
		if (const auto accepted = _rig->Accepted()) acceptedRevision = accepted->Revision;
	Finish(*_input, acceptedRevision);
	return restored;
}

void SessionControl::FinishSessionLoad(bool replaced, const std::string& error, StationAccess access)
{
	if (replaced)
	{
		_sessionReplacing.store(true, std::memory_order_release);
		FinishReplacement();
	}
	else
	{
		ReportFileOutcome(error.empty() ? "Load failed; current session retained" : error);
		if (Current() == LoadPreflight)
		{
			_pendingLoadPath.clear();
			Begin(None);
		}
		else FinishOperation(nullptr, access, false);
	}
}

void SessionControl::PumpOnWindow(StationAccess access, const Effects& effects, bool quitting)
{
	if (Current() == PublishingReaper)
	{
		if (_reaperChoice && (quitting || _reaperChoice->has_value()))
			_FinishReaper(!quitting && **_reaperChoice == 1u);
		return;
	}
	// VST state calls may pump native messages while Save holds the boundary.
	if (quitting || IsReplacing() || Current() == SavePreparing ||
		Current() == LoadPicking || _manualPlaybackTransition ||
		(HoldsWriter() && !_savePublication.valid())) return;
	const bool deviceChange = _audioChangeHintRequested.exchange(false, std::memory_order_acq_rel) && !_manualAudioRefresh;
	if (_audio->ObserveBackendReset(deviceChange))
	{
		_audio->Recording().Stop();
		_audioResetPending = true;
		_SetDeviceStatus("Audio driver requested reset; suspending unavailable device");
		std::cout << "[ASIO] driver requested reset; suspending stream on window lifecycle owner" << std::endl;
		if (Current() == LoadPreflight)
			FinishSessionLoad(false, "Audio device reset during load preparation; current session retained", access);
	}
	const auto eligibility = effects.CheckEligibility();
	const auto actual = _audio->GetStreamParams();
	_UpdateWindowPresentation(actual, eligibility.StructuralBusy);
	if (SavePublishing()) { _PollSave(access); return; }
	if (Current() == LoadPreflight) { _PumpOutputRecording(actual); return; }
	const bool scheduled = _ScheduleWindowOperation(actual, effects, eligibility.StructuralBusy);
	_PumpOutputRecording(actual);
	if (!scheduled) return;
	if (Current() == Midi) { _CompleteMidiRequest(); return; }
	if (_AdmitBoundary(access)) _ApplyAdmittedOperation(actual, access, effects);
}

void SessionControl::_UpdateWindowPresentation(const audio::AudioStreamParams& actual, bool inventoryBusy)
{
	auto* device = _audio->GetDevice();
	const bool usable = device && device->IsOpen() && actual.SampleRate && !_audio->IsCallbackRecoveryBlocked();
	const bool fileOperation = Current() == Save || Current() == Load;
	_presentation.AudioPaused = usable && (fileOperation ? !PlaybackRequested() : !device->IsRunning());
	_presentation.AudioPauseEnabled = usable && !inventoryBusy
		&& (Current() == None || Current() == LoadPreflight || (fileOperation && PlaybackRequested()))
		&& !_rigSaveInProgress && !_rigSaveDialogOpen && _rig->EditsEnabled();
	const bool filesEnabled = !inventoryBusy && Current() == SessionControl::None && _rig->EditsEnabled();
	_SetSessionEnabled(filesEnabled, filesEnabled && !_defaultJamPath.empty() && static_cast<bool>(_defaultJamSaver));
	if (actual.BufSize && !_acceptedBufferSizes.contains(actual.Name)) { _acceptedBufferSizes[actual.Name] = {actual.BufSize}; _devicePageDirty = true; }
	if (_devicePageDirty || _displayedMidiState != _midiState.load(std::memory_order_acquire)) _RefreshPresentation();
	if (!usable) { _SetActiveAudioStatus("Audio unavailable"); return; }
	std::ostringstream text;
	text << actual.Name << " | " << actual.SampleRate << " Hz | " << actual.NumInputChannels << " in / " << actual.NumOutputChannels << " out | buffer " << actual.BufSize;
	_SetActiveAudioStatus(text.str());
}

bool SessionControl::_ScheduleWindowOperation(const audio::AudioStreamParams& actual, const Effects& effects, bool inventoryBusy)
{
	if (Current() == SessionControl::None)
	{
		// A lost source must settle captures through their existing recovery path;
		// recording eligibility cannot postpone closing its dead stream forever.
		if (_audioResetPending || (_audioUnavailablePresentationPending && _rig->EditsEnabled())) { Begin(AudioReset); return true; }
		if (inventoryBusy || !_rig->EditsEnabled()) return false;
		if (_midiDraftPending)
		{
			Begin(SessionControl::Midi); _midiDraftPending = false;
			_admittedMidiRevision = _submittedMidi.Revision;
			NextIdentity();
			_pendingMidiDeviceRequest.store(std::make_shared<const MidiDeviceRequest>(MidiDeviceRequest{_sceneIdentity, Identity(), _submittedMidi.Revision, _submittedMidi.Value}), std::memory_order_release);
		}
		else if (_audioSchedule.Eligible())
		{
			if (_audio->HasMatchingStream(_submittedAudio.Value))
			{
				_admittedAudio = _submittedAudio;
				_audioSchedule.Attempted(_audioSchedule.Revision);
				_AcceptAudioDraft(_submittedAudio.Value, false, false);
				_SetDeviceStatus("Audio device ready");
				return false;
			}
			if (effects.CheckEligibility().CaptureBusy) { _SetDeviceStatus("Waiting for recording/pending capture"); return false; }
			const bool latencyOnly = _audio->IsLatencyOnlyChange(_submittedAudio.Value);
			std::string error;
			if (!latencyOnly && !_ValidateAudioDraft(error, effects))
			{
				audio::AudioDevice::LogLatencyRejection("draft-rejected", _submittedAudio.Value, _submittedAudio.Revision, error);
				_SetDeviceStatus(error);
				_Notice("Audio device", error);
				_audioSchedule.Attempted(_audioSchedule.Revision);
				return false;
			}
			if (latencyOnly &&
				_audio->Recording().Current() != OutputRecorder::State::Idle)
			{
				_SetDeviceStatus("Waiting for output recording to finish");
				return false;
			}
			Begin(SessionControl::Audio);
		}
		else if (_audioRefreshRequested.load(std::memory_order_acquire))
		{
			if (effects.CheckEligibility().CaptureBusy || RigSaveInProgress() || RigSaveDialogOpen()) return false;
			if (!_ScheduleAudioRefresh(_audio->HasOpenStream())) return false;
		}
		else return false;
	}
	return true;
}

bool SessionControl::_ScheduleAudioRefresh(bool streamOpen)
{
	// Notifications never interrupt an open stream. Explicit Rescan uses the
	// admitted Reconfigure path, which closes it before ASIO discovery.
	_audioRefreshRequested.exchange(false, std::memory_order_acq_rel);
	if (!streamOpen && !_manualAudioRefresh && _explicitAudioRecovery.load(std::memory_order_acquire)) return false;
	if (streamOpen && !_manualAudioRefresh)
	{
		_SetDeviceStatus("Device change detected; Rescan audio devices to refresh the list");
		return false;
	}
	// With no open stream, both requests recover the configured preferred card.
	Begin(std::exchange(_manualAudioRefresh, false) && streamOpen ? AudioRescan : AudioRefresh);
	_SetDeviceStatus("Waiting to rescan audio devices");
	return true;
}

void SessionControl::_CompleteMidiRequest()
{
	if (const auto completion = _completedMidiDeviceRequest.exchange({}, std::memory_order_acq_rel))
	{
		if (completion->SceneId != _sceneIdentity || completion->OperationId != Identity() || completion->DraftRevision != _admittedMidiRevision) return;
		if (completion->Accepted)
		{
			// Keep the shell's user configuration aligned with the accepted rig so
			// an explicit File-tab save includes the latest MIDI selection.
			_config->Midi.Devices = completion->Desired;
			_presentation.MidiAccepted = Candidate<std::vector<io::UserConfig::MidiSettings>>{completion->Desired, completion->DraftRevision};
		}
		_SetDeviceStatus(completion->Status); Begin(SessionControl::None); _devicePageDirty = true;
		_Notice("MIDI devices",completion->Status);
	}
	return;

}

bool SessionControl::_AdmitBoundary(StationAccess access)
{
	if (LoadReady()) return false;
	if (!InputClosed())
	{
		const auto accepted = _rig->Accepted();
		if (!accepted || (Current() != AudioReset && !_rig->EditsEnabled())) return false;
		RequestBoundary(*_input, accepted->Revision);
		return false; // Job acknowledges on its next turn; never wait under an application lock.
	}
	return TryAcquireBoundary(*_input);
}

void SessionControl::_ApplyAdmittedOperation(const audio::AudioStreamParams& actual, StationAccess access, const Effects& effects)
{
	try
	{
		std::string error;
		if (Current() == AudioReset)
		{
			// The job owner may have authorized a reopen before observing reset.
			// Reclose under the acquired lifecycle writer before checking readers.
			_audio->CloseCallbackAdmission();
			// Observation already closed engine admission. Yield this frame while
			// an admitted callback leaves; never spin with the lifecycle writer held.
			if (!_audio->CallbackAdmissionIsQuiescent()) { ReleaseWriter(); return; }
			if (!_audioResetPending)
			{
				const auto midi = MidiSnapshot();
				{
					std::scoped_lock lock(access.Mutex);
					effects.ApplyRuntimeAvailabilityLocked({0u, midi->ConnectedIds, midi->ConnectedSerialIds, true, false, true});
					_audioUnavailablePresentationPending = false;
				}
				FinishOperation(nullptr, access);
				return;
			}
			const bool stopped = _audio->SuspendResetStream(error);
			_audioResetPending = false;
			_audioRefreshRequested.store(false, std::memory_order_release);
			const auto midi = MidiSnapshot();
			{
				std::scoped_lock lock(access.Mutex);
				_sourceLossRecoveryGateClosed = true;
				++_audioStreamEpoch;
				if (const auto accepted = _rig->Accepted())
					for (const auto& runtime : accepted->Triggers) if (runtime.Instance)
						runtime.Instance->ConfirmAudioAvailabilityOnJob(_audioStreamEpoch, {}, 0u);
				_audioUnavailablePresentationPending = !_rig->EditsEnabled();
				if (!_audioUnavailablePresentationPending)
					effects.ApplyRuntimeAvailabilityLocked({0u, midi->ConnectedIds, midi->ConnectedSerialIds, true, false, true});
			}
			for (auto& device : _deviceInventory.Devices)
				if (device.Name == actual.Name) { device.Probed = false; device.ProbeError = "Driver requested reset; reconnect and rescan"; }
			// This is loss, not a temporary pause: FinishOperation must not restart it.
			_paused = false;
			FinishOperation(nullptr, access);
			_SetDeviceStatus(stopped ? "Audio device unavailable; reconnect and Rescan audio devices" : error);
			_devicePageDirty = true;
			return;
		}
		if (Current() == ExportReaper) { _ExportReaper(actual, access, effects); return; }
		if (Current() == SessionControl::Save) { _CaptureSession(actual, access, effects); return; }
		if (Current() == AudioRefresh && _audio->HasOpenStream())
		{
			_SetDeviceStatus("Device change detected; Rescan audio devices to refresh the list");
			FinishOperation(nullptr, access); return;
		}
		if (Current() == SessionControl::Audio && _audio->IsLatencyOnlyChange(_submittedAudio.Value))
		{
			_ApplyLatencyCandidate(access, effects);
			FinishOperation(nullptr, access);
			return;
		}
		if (Current() == Load)
		{
			const auto eligibility = effects.CheckEligibility();
			if (!_pendingLoadRig || _pendingLoadRig != _rig->Accepted() || !_rig->EditsEnabled() ||
				eligibility.CaptureBusy || eligibility.StructuralBusy)
			{
				FinishSessionLoad(false, "Session changed before load cutover; current session retained", access);
				return;
			}
		}
		if (!PauseAudio(*_audio, error))
		{
			_SetDeviceStatus("Stopped/error: " + error); ReportFileOutcome(error);
			if (Current() == SessionControl::Audio) _audioSchedule.Attempted(_audioSchedule.Revision);
			FinishOperation(nullptr, access); return;
		}
		_input->SuspendMidiDispatch();
		for (const auto& station : access.Stations) if (station) station->ResetLiveMidiWhileQuiescent();
		// With producers excluded and callbacks drained, capture-start wins deterministically.
		if (Current() == ResetSession)
		{
			_ResetWhileQuiescent(_resetMode, effects);
			FinishOperation(nullptr, access); return;
		}
		if (Current() != SessionControl::Midi && effects.CheckEligibility().CaptureBusy)
		{
			if (Current() == AudioRescan) RefreshAudioFromWindow();
			else if (Current() == AudioRefresh) RequestAudioRefresh();
			if (Current() == SessionControl::Audio) _SetDeviceStatus("Waiting for recording");
			else ReportFileOutcome("File operation rejected during capture/pending actions");
			FinishOperation(nullptr, access); return;
		}
		if (Current() == SessionControl::Load) { MarkLoadReady(); ReportFileStatus("Loading session"); return; }

		if (Current() == SessionControl::Audio || Current() == AudioRefresh || Current() == AudioRescan) _ApplyAudioCandidate(actual, access, effects, error);
		if (Current() != SessionControl::None) FinishOperation(nullptr, access);
	}
	catch (const std::exception& error)
	{
		ReportFileOutcome(std::string("Operation failed: ") + error.what());
		if (Current() == SessionControl::Audio) _audioSchedule.Attempted(_audioSchedule.Revision);
		FinishOperation(nullptr, access);
	}

}

void SessionControl::_ConfirmAudioUnavailable(StationAccess access, const Effects& effects)
{
	std::scoped_lock lock(access.Mutex);
	_sourceLossRecoveryGateClosed = true;
	++_audioStreamEpoch;
	if (const auto rig = _rig->Accepted())
		for (const auto& runtime : rig->Triggers)
			if (runtime.Instance) runtime.Instance->ConfirmAudioAvailabilityOnJob(_audioStreamEpoch, {}, 0u);
	const auto midi = MidiSnapshot();
	effects.ApplyRuntimeAvailabilityLocked({0u, midi->ConnectedIds, midi->ConnectedSerialIds, true, false, true});
}

void SessionControl::_ApplyLatencyCandidate(StationAccess access, const Effects& effects)
{
	std::string error;
	if (effects.CheckEligibility().CaptureBusy)
	{
		_SetDeviceStatus("Waiting for recording or pending capture");
		return;
	}
	_admittedAudio = _submittedAudio;
	const auto revision = _audioSchedule.Revision;
	audio::AudioHost::LatencyChange result;
	{
		std::scoped_lock lock(access.Mutex);
		result = _audio->ApplyLatencySettings(_admittedAudio.Value, _admittedAudio.Revision, error);
	}
	if (result == audio::AudioHost::LatencyChange::Deferred)
	{
		_SetDeviceStatus(error);
		return;
	}
	_audioSchedule.Attempted(revision);
	if (result == audio::AudioHost::LatencyChange::Applied)
	{
		_config->Audio = _admittedAudio.Value;
		const bool merged = _rig->MergeHardwarePreferences(_config->Audio, std::nullopt);
		_SetDeviceStatus(merged ? "Audio latency applied" : "Audio latency applied; rig update unavailable");
		_AcceptAudioDraft(_config->Audio, false, false);
	}
	else
	{
		if (!_audio->GetStreamParams().SampleRate) _ConfirmAudioUnavailable(access, effects);
		_SetDeviceStatus(error);
		_Notice("Audio latency", error);
	}
}

void SessionControl::_ApplyAudioCandidate(const audio::AudioStreamParams& actual, StationAccess access, const Effects& effects, std::string& error)
{
	const auto admittedRevision = _audioSchedule.Revision;
	const bool refresh = Current() == AudioRefresh || Current() == AudioRescan;
	_admittedAudio = refresh ? Candidate<io::UserConfig::AudioSettings>{_config->Audio, _submittedAudio.Revision} : _submittedAudio;
	if (Current() == AudioRescan && actual.SampleRate != 0u)
	{
		// Rescan preserves the current stream, including a startup fallback. Neither
		// the saved preferred device nor an unsaved draft chooses this replacement.
		auto& settings = _admittedAudio.Value;
		settings = _audio->GetUserConfig().Audio;
		settings.Name = actual.Name;
		settings.SampleRate = actual.SampleRate;
		settings.BufSize = actual.BufSize;
		settings.NumBuffers = actual.NumBuffers;
		settings.NumChannelsIn = actual.NumInputChannels;
		settings.NumChannelsOut = actual.NumOutputChannels;
	}
	const auto requested = _admittedAudio.Value;
	if (!refresh) _audioSchedule.Attempted(admittedRevision);
	// Recovery opens the configured device against fresh discovery in Reconfigure;
	// startup inventory may still describe the powered-off device as unavailable.
	if (!refresh && !_ValidateAudioDraft(error, effects))
	{
		audio::AudioDevice::LogLatencyRejection("draft-rejected", requested, _admittedAudio.Revision, error);
		_SetDeviceStatus(error);
		_Notice("Audio device", error);
	}
	else
	{
		_SetDeviceStatus("Changing audio device");
		const bool firstOpen = _audio->AwaitingFirstStream();
		const bool applied = _audio->Reconfigure(requested, error, _admittedAudio.Revision, &_pause);
		const auto acceptedParams = _audio->GetStreamParams();
		const auto freshInventory = _audio->GetAsioInventory();
		if (freshInventory.EnumerationError.empty()) _deviceInventory = freshInventory;
		_devicePageDirty = true;
		if (applied)
		{
			if (firstOpen) _SettleProgramRacks(access);
			_AcceptAudioCandidate(actual, access, effects, refresh);
			if (!_audio->GetStreamParams().SampleRate) return;
		}
		else
		{
			if (!acceptedParams.SampleRate)
			{
				_paused = false;
				_ConfirmAudioUnavailable(access, effects);
			}
			_SetDeviceStatus(error);
			_Notice("Audio device", error);
		}
		std::cout << "[DEVICES scene=" << _sceneIdentity << " operation=" << Identity() << "] audio " << (applied ? "applied " : "failed ")
			<< "requested='" << requested.Name << "' in=" << requested.NumChannelsIn << " out=" << requested.NumChannelsOut << " rate=" << requested.SampleRate << " buffer=" << requested.BufSize
			<< " actual='" << acceptedParams.Name << "' in=" << acceptedParams.NumInputChannels << " out=" << acceptedParams.NumOutputChannels << " rate=" << acceptedParams.SampleRate << " buffer=" << acceptedParams.BufSize << " " << error << std::endl;
	}

}

void SessionControl::_SettleProgramRacks(StationAccess access)
{
	// Synchronous window owner with admission closed, outside driver and
	// Scene locks. Refresh control identities after a park or successful retry.
	const auto stream = _audio->GetStreamParams();
	const bool retried = _audio->Fx.RetryPairOnUiThread(stream.SampleRate, stream.BufSize, stream.NumOutputChannels);
	if (retried || !_audio->Fx.ParkedReason.empty() || !_audio->Master.ParkedReason.empty())
	{
		std::scoped_lock lock(access.Mutex);
		_input->Knobs().RackChanged();
	}
}

void SessionControl::_AcceptAudioCandidate(const audio::AudioStreamParams& actual, StationAccess access, const Effects& effects, bool refresh)
{
	const auto previousMidi = _midiState.load(std::memory_order_acquire);
	// A retry from offline also needs serial startup. Keep open ports on a format change.
	if (!_InitInputs(false, actual.SampleRate != 0u))
	{
		CloseMidi();
		_midiState.store(std::make_shared<const MidiState>(), std::memory_order_release);
		_paused = false;
		_ConfirmAudioUnavailable(access, effects);
		return;
	}
	_explicitAudioRecovery.store(false, std::memory_order_release);
	const bool preservePreferences = Current() == AudioRescan && actual.SampleRate != 0u;
	// Rescan retains the previous running/paused state. A selected/recovered
	// replacement starts even when the previous stream was absent.
	if (!preservePreferences) RestoreRunningAudio();
	const auto acceptedParams = _audio->GetStreamParams();
	auto settings = _admittedAudio.Value; settings.Name = acceptedParams.Name; settings.SampleRate = acceptedParams.SampleRate; settings.BufSize = acceptedParams.BufSize; settings.NumBuffers = acceptedParams.NumBuffers; settings.NumChannelsIn = acceptedParams.NumInputChannels; settings.NumChannelsOut = acceptedParams.NumOutputChannels;
	const auto oldRate = actual.SampleRate ? actual.SampleRate : _config->Audio.SampleRate;
	if (!preservePreferences) (*_config).Audio = settings;
	auto& sizes = _acceptedBufferSizes[acceptedParams.Name];
	if (std::find(sizes.begin(), sizes.end(), acceptedParams.BufSize) == sizes.end()) { if (sizes.size() == 16u) sizes.erase(sizes.begin()); sizes.push_back(acceptedParams.BufSize); }
	const auto midiState = _midiState.load(std::memory_order_acquire);
	// No capture is active and all producers are excluded at this boundary.
	++_audioStreamEpoch;
	if (const auto currentRig = _rig->Accepted())
		for (const auto& runtime : currentRig->Triggers) if (runtime.Instance)
			runtime.Instance->ConfirmAudioAvailabilityOnJob(_audioStreamEpoch, acceptedParams.Name, acceptedParams.NumInputChannels);
	ConfirmMidiConnectionChange(previousMidi->Connection, midiState->Connection, midiState->ConnectedIds, access);
	const bool merged = _PublishAudioAvailability(access, effects,
		{acceptedParams.NumInputChannels, midiState->ConnectedIds, midiState->ConnectedSerialIds, true, false, true, oldRate},
		preservePreferences ? std::nullopt : std::optional{settings});
	_SetDeviceStatus(preservePreferences ? "Audio devices rescanned; current audio restored" :
		(!merged ? "Applied; rig update unavailable" : (acceptedParams.NumOutputChannels < actual.NumOutputChannels ? "Ready; unavailable output routes disconnected" : "Ready")));
	_Notice("Audio device", !merged ? "Audio device ready, but the rig could not be updated" :
		(acceptedParams.NumOutputChannels < actual.NumOutputChannels ? "Ready; unavailable output routes disconnected" : "Audio device ready"));
	_AcceptAudioDraft(settings, refresh, preservePreferences);
	_devicePageDirty = true;
}

bool SessionControl::_PublishAudioAvailability(StationAccess access, const Effects& effects,
	const RuntimeAvailability& availability, const std::optional<io::UserConfig::AudioSettings>& settings)
{
	std::scoped_lock lock(access.Mutex);
	// HUD edits copy these rig preferences, so merge them before publishing the routing snapshot.
	const bool merged = !settings || _rig->MergeHardwarePreferences(settings, std::nullopt);
	effects.ApplyRuntimeAvailabilityLocked(availability);
	return merged;
}

void SessionControl::_AcceptAudioDraft(const io::UserConfig::AudioSettings& settings, bool refresh, bool preservePreferences)
{
	// Rescans restore the stream without saving preferences. The UI keeps
	// any newer, unsubmitted edits separate from this accepted baseline.
	if (_submittedAudio.Revision == _admittedAudio.Revision && (preservePreferences || !refresh || _submittedAudio.Value == _admittedAudio.Value)) _submittedAudio.Value = settings;
	_presentation.AudioAccepted = Candidate<io::UserConfig::AudioSettings>{settings, _admittedAudio.Revision};
}

void SessionControl::_CaptureSession(const audio::AudioStreamParams& actual, StationAccess access, const Effects& effects)
{
	using Clock = std::chrono::steady_clock;
	SavePublicationResult outcome;
	_saveHoldStarted = {};
	_saveSnapshotDuration = {};
	const auto capture = [&]() -> io::IoSessionExporter::Publication {
		auto destination = io::IoSessionExporter::PrepareDestination(_pendingSaveFolder, true, outcome.File);
		if (!destination) return {};
		const auto before = effects.CheckEligibility();
		if (before.CaptureBusy || before.StructuralBusy || before.SaveRackBusy || IsReplacing())
		{
			outcome.File.Error = "Session capture is unavailable; retry Save";
			return {};
		}

		ReportFileStatus("Capturing session");
		_saveHoldStarted = Clock::now();
		if (!PauseAudio(*_audio, outcome.File.Error))
		{
			_SetDeviceStatus("Stopped: " + outcome.File.Error);
			_Notice("Audio", outcome.File.Error);
			outcome.File.Error = "Session capture could not start";
			return {};
		}
		const auto snapshotStarted = Clock::now();
		_input->SuspendMidiDispatch();
		for (const auto& station : access.Stations) if (station) station->ResetLiveMidiWhileQuiescent();
		if (!_audio->ApplyPendingRigWhileQuiescent())
		{
			outcome.File.Error = "Audio state is not ready for session capture";
			return {};
		}
		const auto after = effects.CheckEligibility();
		if (after.CaptureBusy || after.StructuralBusy || after.SaveRackBusy)
		{
			outcome.File.Error = "Save unavailable during capture or pending actions";
			return {};
		}
		_saveSession = _input->Knobs().Session();
		auto publication = effects.CaptureSession(std::move(destination), actual, outcome.File);
		_saveSnapshotDuration = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - snapshotStarted);
		return publication;
	};

	try
	{
		auto publication = capture();
		if (publication && !IsReplacing())
		{
			ReportFileStatus("Writing session");
			// Keep lifecycle admission and the audio hold on the window owner.
			// The publication owns snapshots only and never takes either lock.
			auto writeDefault = _pendingSaveAsDefault ? _defaultJamSaver : DefaultJamSaver{};
			_savePublication = std::async(std::launch::async,
				[publish = std::move(publication), writeDefault = std::move(writeDefault)]() mutable {
				const auto start = Clock::now();
				auto file = publish();
				const auto committed = Clock::now();
				auto defaultWrite = file.Success ? _WriteStartupDefault(writeDefault, file.Path) : DefaultJamWriteResult{};
				return SavePublicationResult{
					std::move(file), std::chrono::duration_cast<std::chrono::milliseconds>(committed - start),
					std::move(defaultWrite), std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - committed)
				};
			});
			return;
		}
		if (outcome.File.Error.empty()) outcome.File.Error = "Session capture cancelled";
	}
	catch (const std::exception& error) { outcome.File.Error = std::string("Session capture failed: ") + error.what(); }
	catch (...) { outcome.File.Error = "Session capture failed"; }
	_FinishSave(std::move(outcome), access);
}

void SessionControl::_PollSave(StationAccess access)
{
	using namespace std::chrono_literals;
	if (!_savePublication.valid() || _savePublication.wait_for(0ms) != std::future_status::ready) return;
	_FinishSave(_TakeSavePublication(), access);
}

SessionControl::SavePublicationResult SessionControl::_TakeSavePublication()
{
	SavePublicationResult outcome;
	try { outcome = _savePublication.get(); }
	catch (const std::exception& error) { outcome.File.Error = std::string("Session publication failed: ") + error.what(); }
	catch (...) { outcome.File.Error = "Session publication failed"; }
	return outcome;
}

void SessionControl::_RecordSaveOutcome(SavePublicationResult& publication)
{
	const auto& file = publication.File;
	CompleteSessionSave(file.Success, file.Path, file.Error, std::move(_pendingSaveFolder),
		std::exchange(_pendingSaveAsDefault, false), std::move(publication.DefaultWrite));
}

void SessionControl::_FinishSave(SavePublicationResult publication, StationAccess access)
{
	using Clock = std::chrono::steady_clock;
	const auto operation = Identity();
	const bool continueLoad = std::exchange(_loadAfterSave, false) && publication.File.Success;
	if (publication.File.Success && !publication.File.Cancelled && !IsReplacing())
	{
		std::scoped_lock lock(access.Mutex);
		if (_input->Knobs().Session() == _saveSession)
		{
			auto& file = publication.File;
			_input->Knobs().Saved(_saveSession, std::move(file.Controls));
			_audio->Fx.MonitorSend.SavedValue = file.MonitorSend;
			_audio->Fx.Trim.SavedValue = file.ReturnTrim;
			for (const auto& station : access.Stations)
				if (station)
					if (const auto it = file.StationSends.find(station->Id()); it != file.StationSends.end())
						station->FxSend.SavedValue = it->second;
		}
	}
	_RecordSaveOutcome(publication);
	const auto restartStarted = Clock::now();
	FinishOperation(nullptr, access, false);
	_loadPickerAfterSave = continueLoad && !IsReplacing();
	const auto finished = Clock::now();
	const auto milliseconds = [](auto duration) { return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count(); };
	if (_saveHoldStarted != Clock::time_point{})
		std::cout << "[SAVE scene=" << _sceneIdentity << " operation=" << operation << "]"
			<< " snapshot_ms=" << _saveSnapshotDuration.count() << " local_write_ms=" << publication.Duration.count()
			<< " local_default_ms=" << publication.DefaultDuration.count()
			<< " restart_ms=" << milliseconds(finished - restartStarted)
			<< " hold_ms=" << milliseconds(finished - _saveHoldStarted) << std::endl;
}

void SessionControl::_ResetWhileQuiescent(SessionResetMode mode, const Effects& effects)
{
	if (effects.CheckEligibility().StructuralBusy || !effects.ResetSessionWhileQuiescent)
	{
		ReportFileOutcome("Another operation is busy; retry Reset All");
		return;
	}
	effects.ResetSessionWhileQuiescent(mode);
	ClearJamDestination();
	ReportFileOutcome("Session reset");
}

void SessionControl::_ReconcileMidiDeviceRequestOnJob(StationAccess access, const Effects& effects, bool quitting)
{
	// OnJobTick holds the lifecycle owner lock; complete values are handed off by
	// UI atomics. Only this job owner mutates MIDI desired selection/endpoints.
	const auto desired = _pendingMidiDeviceRequest.exchange({}, std::memory_order_acq_rel);
	if (!desired) return;
	const auto complete = [this, &desired](std::string status, bool accepted = false, bool saved = false) {
		std::cout << "[MIDI scene=" << desired->SceneId << " operation=" << desired->OperationId << "] " << status << std::endl;
		_completedMidiDeviceRequest.store(std::make_shared<const MidiDeviceCompletion>(MidiDeviceCompletion{
			desired->SceneId, desired->OperationId, desired->DraftRevision, std::move(status), accepted, saved, desired->Desired}),
			std::memory_order_release);
	};
	if (quitting)
	{
		complete("MIDI change cancelled: session is stopping");
		return;
	}
	try
	{
		std::scoped_lock midiLock(_midiLifecycleMutex);
		const auto previous = _midiState.load(std::memory_order_acquire);
		const auto inventory = _input->InventoryMidiInputs();
		auto result = _input->ReconcileMidi(desired->Desired, _audio->GetMidiClockAnchor_Ref(),
			(_audio->GetStreamParams().SampleRate ? _audio->GetStreamParams().SampleRate : (*_config).Audio.SampleRate), inventory);
		if (!result.Accepted)
		{
			const auto error = result.Error.empty() ? (result.Inventory.Error.empty() ? "MIDI reconciliation failed" : result.Inventory.Error) : result.Error;
			const auto surviving = result.ConnectedRegistryIds;
			const auto serialIds = _input->ConnectedSerialDeviceIds();
			ConfirmMidiConnectionChange(previous->Connection, result, surviving, access);
			_midiState.store(std::make_shared<const MidiState>(MidiState{std::move(result), surviving, serialIds}), std::memory_order_release);
			if (surviving != previous->ConnectedIds)
			{
				std::scoped_lock sceneLock(access.Mutex);
				effects.ApplyRuntimeAvailabilityLocked({_audio->GetStreamParams().NumInputChannels, surviving, serialIds, false, true, false});
			}
			complete(error);
			return;
		}
		_midiActive.store(true, std::memory_order_release);
		const auto names = result.ConnectedRegistryIds;
		const auto serialIds = _input->ConnectedSerialDeviceIds();
		ConfirmMidiConnectionChange(previous->Connection, result, names, access);
		_midiState.store(std::make_shared<const MidiState>(MidiState{std::move(result), names, serialIds}), std::memory_order_release);
		bool merged = false;
		{
			std::scoped_lock sceneLock(access.Mutex);
			merged = _rig->MergeHardwarePreferences(std::nullopt, desired->Desired);
		}
		const auto inputs = _audio->GetStreamParams().NumInputChannels;
		{
		std::scoped_lock sceneLock(access.Mutex);
		effects.ApplyRuntimeAvailabilityLocked({inputs, names, serialIds});
		}
		complete(merged ? "MIDI desired selection accepted" : "MIDI applied, rig update unavailable", true, true);
	}
	catch (const std::exception& error)
	{
		complete(std::string("MIDI change failed: ") + error.what());
	}
}

void SessionControl::ReportFileStatus(const std::string& status)
{
	_SetFileStatus(status);
	std::cout << "[SESSION scene=" << _sceneIdentity << " operation=" << Identity() << "] " << status << std::endl;
}

void SessionControl::PumpOnJob(StationAccess access, const Effects& effects, bool quitting)
{
	_ReconcileMidiDeviceRequestOnJob(access, effects, quitting);
	// Don't open replacement ports against the previous reservations
	// between submission and acknowledgement of a routing edit.
	if (!AdmissionPending() && (!_rig || _rig->EditsEnabled())) _RefreshMidiIfNeeded(access, effects, quitting);
}

bool SessionControl::_InitInputs(bool generatedRig, bool refreshMidiOnly)
{
	try
	{
		std::scoped_lock midiLock(_midiLifecycleMutex);
		auto& clock = _audio->GetMidiClockAnchor_Ref();
		const auto rate = _audio->GetStreamParams().SampleRate;
		auto result = refreshMidiOnly
			? _input->RefreshMidi(clock, rate, _input->InventoryMidiInputs())
			: _input->Init(clock, rate, _midiInputInventory ? &*_midiInputInventory : nullptr, generatedRig);
		_midiInputInventory.reset();
		// Reconciliation errors are retryable by the existing inventory pump.
		if (!result.Accepted) _Notice("MIDI", result.Error.empty() ? result.Inventory.Error : result.Error);
		const auto ids = result.ConnectedRegistryIds;
		_midiState.store(std::make_shared<const MidiState>(MidiState{std::move(result), ids, _input->ConnectedSerialDeviceIds()}), std::memory_order_release);
		_midiActive.store(true, std::memory_order_release);
		return true;
	}
	catch (const std::exception& error)
	{
		// A partial startup needs full device recovery, including on repeated failure.
		std::string detail;
		_audio->SuspendResetStream(detail);
		RequireExplicitAudioRecovery();
		const auto message = std::string("Input startup failed: ") + error.what() +
			(detail.empty() ? ". Retry audio in settings." : ". " + detail);
		_SetDeviceStatus(message);
		_Notice("MIDI", message);
		return false;
	}
}

void SessionControl::CloseMidi()
{
	std::scoped_lock midiLock(_midiLifecycleMutex);
	_midiActive.store(false, std::memory_order_release);
	_input->CloseMidi();
}

void SessionControl::ReportFileOutcome(const std::string& status)
{
	_SetFileStatus(status);
	_Notice("JAM", status);
}

void SessionControl::SetRigSaveDialogOpenLocked(bool open)
{
	// Drain captured filename typing before every gate transition, including cancellation.
	actions::KeyAction discarded;
	while (_input->PumpGlobalKeyCapture(discarded)) {}
	_rigSaveDialogOpen = open;
}

SessionControl::Presentation SessionControl::TakePresentation()
{
	Presentation result;
	result.AudioPaused = _presentation.AudioPaused; result.AudioPauseEnabled = _presentation.AudioPauseEnabled;
	if (_audio && !_audio->IsCallbackRecoveryBlocked())
		if (auto actual = _audio->GetStreamParams(); actual.SampleRate) result.ActiveAudio = std::move(actual);
	result.RecordingCanStop = _presentation.RecordingCanStop;
	result.RecordingEnabled = _presentation.RecordingEnabled;
	result.RecordingModeEditable = _presentation.RecordingModeEditable;
	result.RecordingMode = _presentation.RecordingMode;
	result.RecordingAdcChannels = _presentation.RecordingAdcChannels;
	result.RecordingDacChannels = _presentation.RecordingDacChannels;
	result.RecordingStatus = _presentation.RecordingStatus;
	result.SceneId = _sceneIdentity; result.OperationId = Identity();
	result.SessionEnabled = _presentation.SessionEnabled; result.DefaultEnabled = _presentation.DefaultEnabled;
	result.DeviceStatus = _presentation.DeviceStatus; result.ActiveAudioStatus = _presentation.ActiveAudioStatus; result.FileStatus = _presentation.FileStatus;
	result.PagesChanged = std::exchange(_presentation.PagesChanged, false);
	if (result.PagesChanged) { result.Inventory = _deviceInventory; result.AcceptedBufferSizes = _acceptedBufferSizes; result.Midi = MidiSnapshot(); }
	result.AudioAccepted = std::exchange(_presentation.AudioAccepted, {});
	result.MidiAccepted = std::exchange(_presentation.MidiAccepted, {});
	result.Notices = std::exchange(_presentation.Notices, {});
	return result;
}
