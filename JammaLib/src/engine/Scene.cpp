#include "../../../console/DiagnosticThread.h"
// Scene wires job/UI concerns and off-callback presentation; it does not reconstruct
// NINJAM timing authority or mutate Timer/loop timing at the audio boundary.
#include "Scene.h"
#include "../io/ProjectCapture.h"
#include "../audio/PlaybackDelay.h"
#include "../graphics/MidiModel.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <cmath>
#include <iomanip>
#include <sstream>
#include "glm/ext.hpp"
#include "../utils/PathUtils.h"
#include "../utils/MathUtils.h"
#include "../midi/MidiTimestampMapper.h"
#include "../io/IoSessionExporter.h"
#include "../io/IoSessionLoader.h"
#include "../vst/Vst3Plugin.h"

using namespace engine;
using namespace base;
using namespace actions;
using namespace audio;
using namespace gui;
using namespace io;
using namespace midi;
using namespace graphics;
using namespace resources;
using namespace utils;
using namespace vst;
using namespace ninjam;
using namespace std::placeholders;

Scene::Scene(SceneParams params,
	UserConfig user, bool deferActivation) :
	Drawable(params),
	Moveable(params),
	Sizeable(params),
	_isSceneQuitting(false),
	_isSceneReset(true),
	_globalMidiQuantState(io::JamFile::GlobalMidiQuantState::Off),
	_transportOffsetLoopFrac(0.0),
	_quantisation(),
	_loggingConfig{},
	_stations(),
	_workspace(std::make_unique<gui::Workspace>(params.Size, _sceneIdentity, _quantisation, _stations)),
	_userConfig(user),
	_audioEngine(std::make_unique<audio::AudioHost>(user)),
	_inputSubsystem(std::make_unique<io::IoInputSubsystem>(user, io::LoggingConfig{})),
	_windowSubsystem(std::make_unique<vst::VstEditorWindowManager>()),
	_networkService(std::make_unique<ninjam::NinjamNetworkService>())
{
	_inputSubsystem->SetManualTriggerRouting(_manualRouting);
	_inputSubsystem->Knobs().Bind(_audioEngine->Fx, &_stations, &_audioEngine->Master);
	_operation.Bind(*_audioEngine, *_inputSubsystem, _rigCoordinator, _userConfig, _sceneIdentity);
	_operation.BindEffects(_ControlEffects());
	_operation.InitializeCandidates(user.Audio, user.Midi.Devices);
	_routingEditNow = std::move(params.RoutingEditNow);
	_quantisation.SetClock(std::make_shared<Timer>());
	_quantisation.SetLocalMasterTimingPublisher([this](const QuantisationTiming& timing,
		Timer::QuantisationType type, const LoopTake* take, const Loop* loop)
	{
		if (!_audioEngine->CanPublishLocalMasterTiming()) return std::uint64_t{0u};
        // Suspend following before the callback can prepare the new local ruler.
		_ApplyNinjamTimingUpdate(_networkService->BeginLocalTiming());
		const auto version=_audioEngine->PublishLocalMasterTiming(timing.SeedSamps,
			timing.MasterLoopSamps, type, take, loop, timing.Bpi);
        _networkService->BindLocalTimingVersion(version);
        return version;
	});
	_quantisation.SetSeedUsesPowers(_userConfig.Loop.SeedUsesPowers);

	GuiHudParams hudParams;
	hudParams.Size = params.Size;
	hudParams.MinSize = params.Size;
	hudParams.RoutingEditAvailabilityState = [this]() { return _RoutingEditAvailability(); };
	hudParams.CurrentRigRevision = [this]()
	{
		const auto accepted = _rigCoordinator.Accepted();
		return accepted ? accepted->Revision : 0u;
	};
	hudParams.AcceptTriggerInput = [this](std::uint64_t revision)
	{
		return _inputSubsystem && _inputSubsystem->TryAcceptUiRigTriggerInput(revision);
	};
	hudParams.ManualSelection = [this] { return _manualRouting.Applied(); };
	hudParams.ToggleManual = [this](std::uint64_t revision, const std::string& id)
	{
		const auto availability = _RoutingEditAvailability();
		if (availability != gui::RoutingEditAvailability::Ready && !_audioEngine->CallbackAdmissionIsQuiescent())
			return std::string("Manual selection unavailable while audio is inactive or the rig is applying");
		if (!_inputSubsystem->TryAcceptUiRigTriggerInput(revision) || !_manualRouting.Toggle(revision, id))
			return std::string("The trigger rig changed before Manual selection could apply");
		_contextualKeyboard.RetireControlGestures();
		return std::string{};
	};
	hudParams.DirectTriggerInput = [this](const auto& trigger, bool activate, auto revision, const auto& action)
	{
		return _manualRouting.Direct(trigger, activate, revision, action,
			_inputSubsystem->TryAcceptUiRigTriggerInput(revision));
	};
	hudParams.SubmitRigEdit = [this](const io::RigFile& candidate)
	{
		// HUD dispatch already owns the scene lock; the public entry locks for external callers.
		return _RequestRigEditLocked(candidate) == RigCoordinator::EditResult::Pending;
	};
	hudParams.SubmitTriggerRename = [this](const io::RigFile& candidate)
	{
		// Text acceptance also runs on blur/keyboard, outside HUD dispatch locking.
		return RequestRigEdit(candidate) == RigCoordinator::EditResult::Pending;
	};
	hudParams.TriggerLearnAdmission = [this]() -> std::string
	{
		if (_inputSubsystem->Knobs().Wiring()) return "Finish wiring before learning a trigger";
		if (_stationManagement.Busy() || _operation.RigSaveInProgress() || _operation.RigSaveDialogOpen() || _operation.Current() != SessionControl::None ||
			_workspace->Editor().IsEngaged() || _isSceneQuitting.load(std::memory_order_acquire)) return "Finish the current edit or save before learning";
		return {};
	};
	hudParams.TriggerLearnInput = [this](std::optional<io::TriggerBindingLearn::Request> request)
	{
		if (request) { if (request->Session) _inputSubsystem->RequestTriggerLearn(*request); else _inputSubsystem->EndTriggerLearn(); }
		return _inputSubsystem->TriggerLearnObservation();
	};
	hudParams.TriggerLearnDevices = [this] {
		const auto inputs = _operation.MidiSnapshot();
		return io::TriggerBindingLearn::Devices(_userConfig, inputs->Connection, inputs->ConnectedSerialIds);
	};
	_workspace->InitializeRacks(gui::VstRackControls::Host{
		_sceneMutex, _stations, *_windowSubsystem,
		[this]() { return !_isSceneQuitting.load(std::memory_order_acquire) &&
			!_operation.IsReplacing() && !_operation.HoldsWriter() &&
			_operation.Current() == SessionControl::None && _rigCoordinator.EditsEnabled(); },
		[this]() { CommitChanges(); }, {},
		[this](std::string title, std::string message, std::string accept) {
			return _workspace->Notices().Confirm(std::move(title),std::move(message),std::move(accept)); },
		[this](const std::wstring& error) { ReportRuntimeNotice("VST",utils::EncodeUtf8(error)); },
		{}, nullptr, {}, [this] {
			return _audioEngine->CallbackAdmissionIsQuiescent() && !_CaptureIsBusyLocked() && !_workspace->FreezeBusy() &&
				_audioEngine->Recording().Current() == audio::OutputRecorder::State::Idle;
		}, [this](const std::function<bool()>& edit) {
			return _operation.EditProgramFx([&] {
				return !_isSceneQuitting.load(std::memory_order_acquire) && edit();
			}, _ControlEffects());
		}}, _audioEngine.get(), &_inputSubsystem->Knobs());
	_workspace->Initialize(std::move(hudParams), _inputSubsystem->ForcedChannelOverride(),
		_transportOffsetLoopFrac, _globalMidiQuantState,
		[this](const auto& subtree) { _workspace->OnSettingsHidden(subtree); },
		[this](bool selection, GroupCommand command, std::size_t slot) { _ExecuteGroupCommandLocked(selection, command, slot); });
	_workspace->InitializeMuteGestures(_performanceGroups,
		[this](auto application) { _PublishGroupMuteApplication(std::move(application)); });
	_workspace->InitializeEditor(_sceneMutex, _stations,
		[this]() { _workspace->OnLoopGridEditorOpened({ _sceneMutex, _stations }, _WorkspaceInputPresentation()); });
	_workspace->Settings().SetAudioDraft(user.Audio);
	_workspace->Settings().SetMidiDraft(user.Midi.Devices);
	_workspace->MainPanel()->SetPageChangeGuard([this](SettingsPage current, SettingsPage requested) {
		return _RequestSettingsPage(current, requested);
	});

	_PublishAudioStations();

	_startupJobDiagnostics = params.StartupDiagnostics;
	_activationDeferred = deferActivation;
	if (_activationDeferred)
	{
		_audioEngine->CloseCallbackAdmission();
		_deferredJobStart = std::move(params.OnJobThreadStart);
	}
	else _StartJob(std::move(params.OnJobThreadStart));
}

void Scene::_StartJob(std::function<void()> onStart)
{
	_jobRunner = std::thread([this, onStart = std::move(onStart)]() mutable {
		this->_JobLoop(std::move(onStart));
	});
}

void Scene::ConnectNinjam(const std::string& host)
{
	ConnectNinjam(host, _networkService->TempoJoinOptions());
}

void Scene::ConnectNinjam(const std::string& host,
	const ninjam::NinjamTempoJoinOptions& options)
{
	const auto localTiming = _quantisation.CurrentTempoTiming(_CurrentSampleRate());
	++_ninjamJoinGeneration;
	if (options.PushLocalTempoOnJoin)
		++_ninjamTempoRequestId;
	{
		std::scoped_lock lock(_sceneMutex);
		_networkService->SetTempoJoinOptions(options);
		_ApplyNinjamTimingUpdate(_networkService->PrepareTempoSyncOnConnect(localTiming));
	}
	if (_loggingConfig.Event == "verbose")
		_ninjamDiagnosticPresenter.PresentConnect(_ninjamJoinGeneration, _ninjamTempoRequestId,
			options, localTiming, std::cout);
	_lastLoggedTempoRequestState = ninjam::TempoRequestState::Idle;
	_LogNinjamTempoJoinState();
	_networkService->Connect(host);
}

void Scene::DisconnectNinjam()
{
	// The window thread may already hold the lifecycle writer during session reset.
	// Exclude the whole job pump so a snapshot taken before Stop cannot restore timing.
	std::unique_lock lifecycle(_operation.LifecycleMutex(), std::defer_lock);
	if (!_operation.HoldsWriter()) lifecycle.lock();
	{
		std::scoped_lock lock(_sceneMutex);
		_ApplyNinjamTimingUpdate(_networkService->ResetTempoSyncOnDisconnect());
		_workspace->SynchronizeTempoPrompt(std::nullopt);
		_SetNinjamMetronomeSession(false);
	}
	if (_loggingConfig.Event == "verbose")
		std::cout << "[NINJAM][TimingPolicy] changed policy=no-sync reason=disconnect\n";
	_networkService->Disconnect();
}

void Scene::_HandleRemoteTempoSnapshot(const ninjam::NinjamRemoteSnapshot& snapshot,
	const std::optional<engine::QuantisationTiming>& localTiming,
	bool hasLocalContent)
{
	const auto liveTiming = _audioEngine->LatestNinjamTiming();
	NinjamTiming timing = liveTiming.value_or(ToDeviceTiming(snapshot.Timing, true,
		_CurrentSampleRate(), 0u, 0ul, 0u, 0u, 0u));
	if (auto clock = _quantisation.Clock())
		_ApplyNinjamTimingUpdate(_networkService->ObserveTiming(timing,
			localTiming, hasLocalContent, _userConfig, *clock));
}

void Scene::_ApplyRemoteTempoPromptDecision()
{
	const auto decision = _workspace->TakeTempoDecision();
	if (!decision) return;
	std::scoped_lock lock(_sceneMutex);
	if (auto clock = _quantisation.Clock())
		_ApplyNinjamTimingUpdate(_networkService->ResolveRemoteTempoPromptDecision(*decision,
			_quantisation.CurrentTempoTiming(_CurrentSampleRate()), *clock));
}

void Scene::_ApplyNinjamTimingUpdate(const ninjam::NinjamTimingUpdate& update)
{
	if (_loggingConfig.Event == "verbose"
		&& (update.DesiredTransport || update.PromptForTempoChange || update.TempoRequest))
	{
		const auto clock = _quantisation.Clock();
		_ninjamDiagnosticPresenter.PresentUpdate(update, Timer::GetTime(),
			{ clock ? clock->SeedSourceLength() : 0ul, clock ? clock->SampOffset() : 0u,
				0u, 0u, clock ? clock->SceneSamplePos() : 0u }, clock ? clock->QuantiseSamps() : 0u,
			_networkService->PendingRemoteTempoPrompt().has_value(), std::cout);
	}
	if (update.DesiredTransport.has_value())
	{
		auto desired = update.DesiredTransport.value();
        // Carry the grid's interpretation with the complete timing intent. The
        // job adopts only the audio receipt, even if newer intents are deferred.
        if (update.RemoteGrid) _desiredRemoteGrid = update.RemoteGrid;
        else if (desired.Intent == ninjam::NinjamDesiredTimingIntent::NoSync) _desiredRemoteGrid.reset();
        desired.GridOriginSamps = _desiredRemoteGrid ? _desiredRemoteGrid->OriginSamps : 0;
        desired.PreserveRecordedMaster = _desiredRemoteGrid && _desiredRemoteGrid->PreserveRecordedMaster;
		if (_audioEngine)
			_audioEngine->PublishDesiredTiming(desired);
		if (_loggingConfig.Event == "verbose"
			&& desired.Intent == ninjam::NinjamDesiredTimingIntent::NoSync
			&& update.NoSyncReason == ninjam::NinjamNoSyncReason::StayLocal)
		{
			std::cout << "[NINJAM][TimingPolicy] determined policy=no-sync reason=stay-local\n";
		}
	}

	if (update.TempoRequest.has_value())
		_networkService->SendTempoRequest(update.TempoRequest.value());
	_LogNinjamTempoJoinState();
}

void Scene::_LogNinjamTempoJoinState()
{
	if (_loggingConfig.Event != "verbose")
		return;
	const auto state = _networkService->TempoJoinRequestState();
	if (state == _lastLoggedTempoRequestState)
		return;

	_lastLoggedTempoRequestState = state;
	_ninjamDiagnosticPresenter.PresentTempoState(state, _networkService->TimingDiagnostics(),
		_ninjamJoinGeneration, _ninjamTempoRequestId, std::cout);
}

std::optional<std::shared_ptr<Scene>> Scene::FromFile(SceneParams sceneParams,
	io::JamFile jamStruct,
	io::RigFile rigStruct,
	std::wstring dir,
	std::function<bool(const io::RigFile&)> saveRig,
	io::IoSessionLoader::PreparedMedia* preparedMedia,
	io::IoSessionLoader::SkipCounts* skipped, const io::IoSessionLoader::AssetResolver& resolveAsset,
	io::IoSessionLoader::SkipCounts* recovered, const audio::AudioStreamParams& runtime)
{
	std::cout << "[LOAD] Constructing scene for JAM '" << jamStruct.Name << "' with "
		<< jamStruct.Stations.size() << " station descriptor(s) and " << rigStruct.Triggers.size()
		<< " rig trigger(s)." << std::endl;
	auto scene = std::make_shared<Scene>(sceneParams, rigStruct.User, preparedMedia != nullptr);
	// Partial installation can already have attached Scene-owned receivers.
	// Retire a rejected interactive candidate after releasing its writer.
	struct RejectCandidate
	{
		Scene& Candidate;
		bool Rejected;
		~RejectCandidate() { if (Rejected) Candidate.Shutdown(); }
	} reject{*scene, preparedMedia != nullptr};
	// Startup may already have a job thread. Interactive loads defer it until activation.
	std::unique_lock candidateLifecycle(scene->_operation.LifecycleMutex());
	scene->_operation.SetHardwarePreferenceSaver(std::move(saveRig));

	const auto restoreRate = runtime.SampleRate ? runtime.SampleRate : scene->_CurrentSampleRate();
	auto loaded = IoSessionLoader::Reconstruct(jamStruct, rigStruct, dir, preparedMedia, resolveAsset, restoreRate);
	if (skipped) *skipped = loaded.Skipped;
	if (recovered) *recovered = loaded.Recovered;
	if (loaded.FatalError)
	{
		std::cout << "Load: explicit JAM stereo state could not be reconstructed." << std::endl;
		return std::nullopt;
	}
	if (!scene->_rigCoordinator.BuildInitial(rigStruct,
		loaded.StationDescriptors,
		loaded.Stations,
		0u,
		{},
		loaded.TriggerParameters,
		{}))
	{
		std::cout << "[LOAD] Rig construction failed after station reconstruction." << std::endl;
		return std::nullopt;
	}
	const auto acceptedRig = scene->_rigCoordinator.Accepted();
	if (!acceptedRig)
		return std::nullopt;
	for (const auto& trigger : acceptedRig->Graph.Triggers)
	{
		const auto target = trigger.TargetName.value_or("<unbound>");
		if (trigger.Reason == io::RigFileRouting::Warning::TargetMissing)
			std::cout << "[LOAD] Warning: trigger '" << trigger.TriggerName << "' target '" << target
				<< "' was not found; leaving it unconnected." << std::endl;
		else if (trigger.Reason == io::RigFileRouting::Warning::TargetAmbiguous)
			std::cout << "[LOAD] Warning: trigger '" << trigger.TriggerName << "' target '" << target
				<< "' is ambiguous; leaving it unconnected." << std::endl;
	}
	if (loaded.Stations.empty())
	{
		std::cout << "Load: no constructible stations" << std::endl;
		return std::nullopt;
	}
	IoSessionLoader::RestoreTriggerHistories(jamStruct.TriggerHistories, *acceptedRig, loaded.Stations);
	for (auto& station : loaded.Stations)
		scene->_AddStation(std::move(station), false);
	scene->_performanceGroups.Groups().Mute.Restore(jamStruct.MuteGroups,
		jamStruct.MuteActiveGroup ? std::optional<std::size_t>(*jamStruct.MuteActiveGroup + 1u) : std::nullopt);
	scene->_performanceGroups.Groups().Selection.Restore(jamStruct.SelectionGroups,
		jamStruct.SelectionActiveGroup ? std::optional<std::size_t>(*jamStruct.SelectionActiveGroup + 1u) : std::nullopt);

	const bool hasLocalLoopContent = std::any_of(scene->_stations.begin(), scene->_stations.end(),
		[](const std::shared_ptr<Station>& station)
		{
			if (!station || station->IsRemote()) return false;
			const auto takes = station->GetLoopTakeSnapshot();
			return std::any_of(takes.begin(), takes.end(), [](const std::shared_ptr<LoopTake>& take)
				{ return take && take->HasRestorableLoopMaterial(); });
		});
	scene->_isSceneReset.store(!hasLocalLoopContent, std::memory_order_relaxed);
	if (!jamStruct.TransportInitialised || !hasLocalLoopContent)
	{
		// An empty local hierarchy cannot own a saved master. The first completed
		// recording seeds timing from its capture duration under the active policy.
		scene->_quantisation.Clear(false);
	}
	else
	{
		scene->_SetQuantisation(jamStruct.QuantiseSamps, jamStruct.Quantisation);
		if (jamStruct.Version == io::JamFile::VERSION_V)
		{
			auto clock = scene->_quantisation.Clock();
			if (!clock || !loaded.SavedMaster)
			{
				std::cout << "Load: invalid local transport state" << std::endl;
				return std::nullopt;
			}
			clock->SetSeedSourceLength(loaded.SavedMaster->LengthSamps);
			if (!clock->InitialiseAbsoluteSamplePos(loaded.SavedMaster->AbsoluteSamplePos))
			{
				std::cout << "Load: invalid local transport state" << std::endl;
				return std::nullopt;
			}
		}
	}
	scene->_quantisation.SetGlobalPhaseOffsetSamps(jamStruct.GlobalPhaseOffsetSamps, scene->_stations);
	scene->_quantisation.SetDefaultMidiQuantisationFraction(jamStruct.DefaultMidiQuantFraction, scene->_stations, false);
	scene->_quantisation.RestoreChosenMasterReference(jamStruct.ChosenMaster, jamStruct.MasterAudioLoopId,
		scene->_stations, restoreRate);
	if (scene->_workspace->Settings().Subdivision())
		scene->_workspace->Settings().Subdivision()->SetCurrentValue(
			midi::MidiQuantisation::FractionDisplayIndex(jamStruct.DefaultMidiQuantFraction), true);
	scene->_SetGlobalMidiQuantState(jamStruct.GlobalMidiQuantStateValue, true);
	scene->_SetTransportOffsetLoopFrac(jamStruct.TransportOffsetLoopFrac);
    scene->_audioEngine->InitialisePlaybackRate(jamStruct.PlaybackRate);
    scene->_ApplyNinjamTimingUpdate(scene->_networkService->SetLocalPlaybackRate(jamStruct.PlaybackRate));
    if (const auto clock = scene->_quantisation.Clock())
    {
        clock->SetMasterRecordingPlaybackRate(jamStruct.MasterRecordingPlaybackRate);
        if (jamStruct.MasterBeatsPerInterval) clock->SetMasterBeatsPerInterval(jamStruct.MasterBeatsPerInterval);
    }

	// The first Station commit seeds reopened prints from published stream revisions.
	// Finish the saved grid on the loading owner before that commit or any input.
	for (const auto& station : scene->_stations)
		for (const auto& take : station->GetLoopTakes())
			if (!take->FinishMidiRestore()) return std::nullopt;
	scene->_audioEngine->RestoreOutputGain(jamStruct.MasterOutputGain);
	// Use the retained stream's SDK format when available. Always defer
	// paired history admission until ASIO prepares the candidate device.
	const auto block = runtime.SampleRate ? runtime.BufSize : rigStruct.User.Audio.BufSize;
	scene->_audioEngine->Master.Restore(std::move(jamStruct.Master), restoreRate, block, 0u);
	scene->_audioEngine->Fx.Restore(std::move(jamStruct.Fx), restoreRate, block, 0u);
	scene->_inputSubsystem->Knobs().BeginSession();
	if (loaded.HasFrozenRacks) scene->CommitChanges(false);
	scene->_PublishAudioStations();
	scene->_audioEngine->PublishPendingRigSnapshot(acceptedRig);
	scene->_manualRouting.PublishRig(acceptedRig);
	scene->_inputSubsystem->RestoreKnobs(rigStruct.Controls);
	scene->_inputSubsystem->PublishRigInputDispatch(acceptedRig);
	if (scene->_workspace->Hud())
		scene->_workspace->Hud()->SetRoutingConfig(loaded.HudAudioInputCount, std::move(loaded.HudMidiInputs), *acceptedRig);
	if (!scene->_activationDeferred) scene->_inputSubsystem->OpenRigTriggerInput(acceptedRig->Revision);

	// Saved sessions always start locally.  NINJAM config/anchors are live
	// connection state and are intentionally never restored from a .jam.
	scene->InitReceivers();

	reject.Rejected = false;
	return scene;
}

bool Scene::IsCameraTriggerKey(unsigned int key) const
{
	const auto rig = _rigCoordinator.Accepted();
	if (!rig) return false;
	for (const auto& trigger : rig->Rig.Triggers)
		for (const auto* bindings : { &trigger.ControlBindings.Activate, &trigger.ControlBindings.Ditch })
			for (const auto& binding : *bindings)
				if (binding.Source == io::RigFile::BindingSource::Keyboard &&
					(key == binding.Press.Code || key == binding.Release.Code)) return true;
	return false;
}

void Scene::OnCameraTriggerActivity()
{
	_workspace->OnCameraTriggerActivity();
}

bool Scene::PreservesCameraIdleForKey(unsigned int key) const noexcept
{
	// Modifiers alone do not navigate; the eventual modified action owns activity.
	if (key == 16u || key == 17u || key == 18u) return true;
	if (_workspace->PopupOpen() || _workspace->IsEditingText() || _workspace->Editor().IsEditingText()) return false;
	return key == 32u || key == 192u || key == 96u
		|| key == 8u || (key >= 112u && key <= 120u);
}

void Scene::OnHumanActivity()
{
	_workspace->OnHumanActivity();
}

void Scene::SetCameraInteractionEligibility(bool windowEligible, bool heldInteraction)
{
	_workspace->SetCameraInteractionEligibility(windowEligible, heldInteraction, *_cameraRecordings->Snapshot());
}

void Scene::UpdateCamera()
{
	if (!_isSceneQuitting.load(std::memory_order_acquire))
		if (const auto rig = _rigCoordinator.Accepted(); rig && _inputSubsystem->TryAcceptUiRigTriggerInput(rig->Revision))
		{
			base::Action release;
			release.SetActionTime(Timer::GetTime());
			_manualRouting.RunNormal(rig->Revision, [&] { _contextualKeyboard.Flush(*rig, release); });
		}
	// Keep camera state on the window thread; audio never reads or advances it.
	const auto now = Timer::GetTime();
	const auto frameTime = _workspace->BeginCameraPresentation(now);
	const auto deltaSeconds = frameTime.DeltaSeconds;
	const bool diagnosticDue = frameTime.DiagnosticDue;
	Camera::Presentation presentation;
	std::shared_ptr<const CameraRecordingObservation> recordings;
	bool controlsAvailable = false;
	{
		std::scoped_lock lock(_sceneMutex);
		presentation = _workspace->ObserveCameraLocked(_stations, diagnosticDue);
		controlsAvailable = !_operation.RigSaveDialogOpen() && !_operation.RigSaveInProgress() && !_stationManagement.Busy()
			&& _operation.Current() == SessionControl::None && !_operation.HoldsWriter();
		recordings = _cameraRecordings->Snapshot();
	}

	_workspace->AdvanceCamera(now, deltaSeconds, presentation, *recordings, controlsAvailable,
		{ _sceneMutex, _stations }, _WorkspaceInputPresentation());
}

void Scene::_ConsumeResetDecision()
{
	if (!_resetAllDecision || !_resetAllDecision->has_value()) return;
	const bool accepted = **_resetAllDecision;
	_resetAllDecision.reset();
	if (accepted) _operation.RequestReset(_ControlEffects(), _resetDecisionMode);
}

bool Scene::AdvanceUiAnimations()
{
	// Native picker/editor calls can pump Windows messages; never hold the
	// scene lock while processing a captured rack gesture.
	_workspace->PumpNativeControls();
	_ConsumeResetDecision();
	if (_quantisationInputResetRequested.exchange(false, std::memory_order_acq_rel))
		_workspace->ReleaseQuantisationInput({ _sceneMutex, _stations }, _WorkspaceInputPresentation());
	std::scoped_lock lock(_sceneMutex);
	_performanceGroups.Acknowledge(_audioEngine->GroupMuteReceipt());
	const auto accepted = _rigCoordinator.Accepted();
	// The UI owns the trigger-input close barrier. Retry a busy lifecycle
	// on the next frame, and bind only after the new profile is acknowledged.
	auto& knobs = _inputSubsystem->Knobs();
	if (knobs.Registration() && !knobs.RegistrationSubmitted()) knobs.Poll();
	if (accepted && knobs.Registration() && !knobs.RegistrationSubmitted() && _rigCoordinator.EditsEnabled())
	{
		auto candidate = accepted->Rig;
		candidate.Controls.push_back(*knobs.Registration());
		const auto result = _RequestRigEditLocked(candidate);
		if (result == RigCoordinator::EditResult::Pending)
			knobs.SubmitRegistration(_rigCoordinator.Staged()->Revision);
		else if (result != RigCoordinator::EditResult::EditsDisabled)
			knobs.RejectRegistration();
	}
	return _workspace->AdvancePresentationLocked(_stations, _performanceGroups.Groups(),
		{ .CtrlHeld = _workspace->CtrlHeld(), .Quitting = _isSceneQuitting.load(std::memory_order_acquire),
			.RigSaveInProgress = _operation.RigSaveInProgress(), .StationChangePending = _stationManagement.Busy(),
			.RigEditsEnabled = _rigCoordinator.EditsEnabled(), .StationControlsAvailable = _StationManagementAvailableLocked(),
			.RigRevision = accepted ? accepted->Revision : 0u, .GroupFeedback = _performanceGroups.Error(),
            .MasterSampleRate=_CurrentSampleRate(), .MasterConfig=&_userConfig });
}


void Scene::_HandleReclockArm()
{
	std::scoped_lock lock(_sceneMutex);
	if (_operation.Current() != SessionControl::None || _operation.HoldsWriter() || _stationManagement.Busy() ||
		_operation.RigSaveDialogOpen() || _operation.RigSaveInProgress() || _quantisation.IsArmedForReclock()) return;
	if (_quantisation.LocalMasterTimingPending()) return;
	_ApplyNinjamTimingUpdate(_networkService->BeginLocalTiming());
	std::cout << ">> Reclock armed <<" << std::endl;
	_quantisation.ArmReclock(_stations);
	_quantisation.SetRemoteMidiGrid({}, 0, _stations);
	_quantisation.SetMidiGrain(0u, "reclock arm", _stations);
	for (const auto& station : _stations)
		if (station && !station->IsRemote())
			for (const auto& take : station->GetLoopTakes()) take->SetMidiBaseGrid(0u, 0u);
}



ActionResult Scene::OnAction(GuiAction action)
{
	if (_activationDeferred || _isSceneQuitting.load(std::memory_order_acquire)) return ActionResult::NoAction();
	const bool rigSave = action.Index == GuiMainPanel::SaveRigControlIndex || action.Index == GuiMainPanel::SaveRigAsControlIndex || action.Index == GuiMainPanel::SaveRigDefaultControlIndex;
	if (_operation.HoldsWriter() && !SceneSettingsControls::IsOperationControl(action.Index) && !rigSave) return ActionResult::NoAction();
	if (action.Index == GuiMainPanel::LoadRigControlIndex) { _panelRigLoadRequested = true; return ActionResult::NoAction(); }
	const auto deviceChange = _workspace->Settings().DecodeDeviceChange(action);
	if (deviceChange)
	{
		if (const auto save = std::get_if<SceneSettingsControls::SaveSession>(&*deviceChange))
		{
			{ std::scoped_lock lock(_sceneMutex); _workspace->FlushFxLocked(); }
			_operation.RequestSave(save->ChooseFolder, save->AsDefault, _ControlEffects());
			return ActionResult::NoAction();
		}
		if (std::holds_alternative<SceneSettingsControls::ExportReaper>(*deviceChange))
		{ _operation.RequestReaperExport(_ControlEffects()); return ActionResult::NoAction(); }
		if (std::holds_alternative<SceneSettingsControls::LoadSession>(*deviceChange))
		{ _operation.RequestPanelLoad(); return ActionResult::NoAction(); }
		if (std::holds_alternative<SceneSettingsControls::RefreshMidi>(*deviceChange))
		{ _operation.RefreshMidiFromWindow(); return ActionResult::NoAction(); }
		if (std::holds_alternative<SceneSettingsControls::RefreshAudio>(*deviceChange))
		{ _operation.RefreshAudioFromWindow(); return ActionResult::NoAction(); }
		if (std::holds_alternative<SceneSettingsControls::ApplyAudio>(*deviceChange))
		{ _ApplyAudioSettings(); return ActionResult::NoAction(); }
	}
	if (action.ElementType == GuiAction::ACTIONELEMENT_BUTTON &&
		(action.Index == GuiMainPanel::SaveRigDefaultControlIndex || action.Index == GuiMainPanel::SaveRigControlIndex || action.Index == GuiMainPanel::SaveRigAsControlIndex))
	{
		const auto mode = action.Index == GuiMainPanel::SaveRigControlIndex ? RigSaveMode::Save :
			action.Index == GuiMainPanel::SaveRigAsControlIndex ? RigSaveMode::SaveAs : RigSaveMode::StartupDefault;
		if (_operation.Current() != SessionControl::None || _operation.HoldsWriter() || _operation.RigSaveInProgress() || _operation.RigSaveDialogOpen())
			_operation.ReportFileOutcome("Another operation is busy; retry Rig Save");
		else _operation.RequestRigSave(mode);
		return ActionResult::NoAction();
	}
	if (action.ElementType == GuiAction::ACTIONELEMENT_BUTTON &&
		(action.Index == GuiStationControls::CancelTakeDitchControlIndex || action.Index == GuiStationControls::ConfirmTakeDitchControlIndex))
	{
		_workspace->CloseTakeDitch();
		if (action.Index == GuiStationControls::ConfirmTakeDitchControlIndex) _ConfirmTakeDitch();
		else _CancelTakeDitch();
		return ActionResult::NoAction();
	}
	if (action.ElementType == GuiAction::ACTIONELEMENT_BUTTON &&
		(action.Index == GuiStationControls::CancelRemovalControlIndex || action.Index == GuiStationControls::DeleteRemovalControlIndex))
	{
		_workspace->CloseStationRemoval();
		if (action.Index == GuiStationControls::DeleteRemovalControlIndex) _AcceptStationRemoval(true);
		else { std::scoped_lock lock(_sceneMutex); if (!_stationManagement.Busy()) _stationManagement.Cancel(); }
		return ActionResult::NoAction();
	}
	if (deviceChange)
	{
		const auto rig = _rigCoordinator.Accepted();
		const auto draft = _workspace->Settings().EditDeviceDraft(*deviceChange, _operation.DeviceInventory(),
			rig ? rig->Rig.User.Serial.Devices : _userConfig.Serial.Devices, !_SessionHasTakes(), _CurrentSampleRate());
		using Draft = SceneSettingsControls::DraftChange;
		if (draft == Draft::Device) _operation.InvalidateDevicePages();
		_workspace->Settings().RefreshAudioApply(_operation.AudioApplyPending());
		if (draft == Draft::Midi) _operation.SubmitMidi(_workspace->Settings().MidiDraft(), _workspace->Settings().MidiDraftRevision());
		if (draft != Draft::None) return ActionResult::NoAction();
	}
	if (action.ElementType == GuiAction::ACTIONELEMENT_MIDIQUANTISATION)
	{
		_ForceGlobalMidiQuantStateMixedOnLocalEdit();
		return ActionResult::NoAction();
	}
	using Settings = SceneSettingsControls;
	const auto change = _workspace->Settings().Decode(action, _transportOffsetLoopFrac);
	if (!change) return ActionResult::NoAction();
	if (auto view = std::get_if<Settings::ViewModeChange>(&*change))
	{
		_workspace->SetViewMode(view->Value, { _sceneMutex, _stations }, _WorkspaceInputPresentation());
	}
	else if (std::holds_alternative<Settings::ToggleAudioPause>(*change))
		_operation.ToggleAudioPause({ _sceneMutex, _stations }, _ControlEffects());
	else if (const auto* recording = std::get_if<Settings::SetOutputRecording>(&*change))
		_operation.SetOutputRecording(recording->Start);
	else if (const auto* recordingMode = std::get_if<Settings::SetOutputRecordingMode>(&*change))
		_operation.SetOutputRecordingMode(recordingMode->Value);
	else if (auto quantisation = std::get_if<Settings::GlobalQuantisationChange>(&*change))
		_SetGlobalMidiQuantState(quantisation->Value);
	else if (auto subdivision = std::get_if<Settings::SubdivisionChange>(&*change))
	{
		std::scoped_lock lock(_sceneMutex);
		_quantisation.SetDefaultMidiQuantisationFraction(subdivision->Value, _stations);
	}
	else if (auto level = std::get_if<Settings::MetronomeLevelChange>(&*change))
		_audioEngine->SetMetronomeLevel(level->Value);
	else if (auto metronome = std::get_if<Settings::MetronomeChange>(&*change))
		_audioEngine->SetNinjamMetronomeEnabled(metronome->Enabled);
	else if (auto channel = std::get_if<Settings::ChannelChange>(&*change))
	{
		_inputSubsystem->SetForcedChannelOverride(channel->Value, SnapshotStations());
		_workspace->Settings().RefreshChannelPresentation(_inputSubsystem->ForcedChannelOverride());
	}
    else if (const auto rate = std::get_if<Settings::PlaybackRateChange>(&*change))
    {
        std::scoped_lock lock(_sceneMutex);
        _ApplyNinjamTimingUpdate(_networkService->SetLocalPlaybackRate(rate->Value));
    }
    else if (std::holds_alternative<Settings::RequestServerTempo>(*change))
    {
        std::scoped_lock lock(_sceneMutex);
        const auto rate = _audioEngine->ObservePlaybackRate();
        if (rate && rate->Settled() && !rate->Following && rate->MasterLength && rate->FullBpi
            && rate->Tempo > 0.0 && !_quantisation.LocalMasterTimingPending())
        {
            const QuantisationTiming timing{rate->Grain, rate->MasterLength, rate->FullBpi,
                static_cast<float>(rate->Tempo), rate->FullBpi};
            _ApplyNinjamTimingUpdate(_networkService->RequestServerTempo(timing, rate->Revision));
        }
    }
	else if (auto offset = std::get_if<Settings::OffsetChange>(&*change))
	{
		_SetTransportOffsetLoopFrac(offset->Value, false);
		_workspace->Settings().RefreshOffsetPresentation(_transportOffsetLoopFrac);
	}
	else if (std::holds_alternative<Settings::UseMaster>(*change)) _workspace->UseMaster({_sceneMutex,_stations},_WorkspaceInputPresentation());
	else if (std::holds_alternative<Settings::Reclock>(*change)) _HandleReclockArm();
	else if (std::holds_alternative<Settings::SyncToServer>(*change))
	{
		std::scoped_lock lock(_sceneMutex);
		if (!_quantisation.LocalMasterTimingPending())
		{
			_quantisation.CancelReclock();
			_ApplyNinjamTimingUpdate(_networkService->RequestSyncToServer());
		}
	}
	else if (const auto reset=std::get_if<Settings::ResetAll>(&*change))
	{
		if (_operation.Current() != SessionControl::None || _operation.HoldsWriter() || _stationManagement.Busy() ||
			_operation.RigSaveInProgress() || _operation.RigSaveDialogOpen())
		{ _operation.ReportFileOutcome("Another operation is busy; retry Reset All"); return ActionResult::NoAction(); }
        if(!_resetAllDecision)
        {
            _resetDecisionMode=reset->Mode;
            const bool remove=reset->Mode==SessionResetMode::RemoveStationVsts;
            _resetAllDecision=_workspace->Notices().Confirm(remove ? "Reset Session + VSTs?" : "Reset Session?",
                remove ? "Disconnect NINJAM, discard all takes, unload every station VST and reset mixer faders. Devices and input routing are retained. This cannot be undone."
                : "Disconnect NINJAM, discard all takes and reset mixer faders. Station VST instances, settings, routing and editors are retained. This cannot be undone.",
                remove ? "Reset Session + VSTs" : "Reset Session");
        }
	}
	else if (std::holds_alternative<Settings::TapTempo>(*change))
	{
		_quantisation.PulseOverlay();
		_HandleTapTempo(Timer::GetTime());
	}
	return ActionResult::NoAction();
}

void Scene::OnTick(Time,
	unsigned int samps,
	const std::optional<io::UserConfig>&,
	const std::optional<audio::AudioStreamParams>&)
{
	AudioHost::AdvanceBlock(_quantisation.Clock().get(), samps);
}

void Scene::_QueueJobs(std::vector<actions::JobAction> jobs)
{
	std::scoped_lock lock(_jobMutex);
	// Stamp origin before publication. Active and queued jobs never change origin.
	for (auto& job : jobs) job.StartupDiagnostic = _startupJobDiagnostics;
	_jobList.insert(_jobList.end(), std::make_move_iterator(jobs.begin()), std::make_move_iterator(jobs.end()));
}

void Scene::CompleteStartupWhenIdle(std::function<void()> complete)
{
	std::scoped_lock lock(_jobMutex);
	_startupJobDiagnostics = false;
	_startupComplete = std::move(complete);
}

void Scene::OnJobTick(Time curTime)
{
	std::scoped_lock lifecycle(_operation.LifecycleMutex());
	if (_operation.IsReplacing() || _isSceneQuitting.load(std::memory_order_acquire)) return;
	const auto verboseTiming = _loggingConfig.Ninjam == "verbose";
	if (verboseTiming) _ninjamDiagnosticPresenter.ObserveJobTick(curTime);
	std::function<void()> save;
	{ std::scoped_lock lock(_sceneMutex); save = _operation.TakeExplicitRigSaveLocked(); }
	if (save) save();
	_audioEngine->CollectRetiredSnapshots();
	if (!_isSceneQuitting.load(std::memory_order_acquire))
		_inputSubsystem->AcknowledgeRigTriggerInputCloseFromJob();
	_operation.PumpOnJob({ _sceneMutex, _stations }, _ControlEffects(), _isSceneQuitting.load(std::memory_order_acquire));
	_PumpTriggerStructuralActions();
	_PumpSourceLossRecovery();
	{
		std::scoped_lock sceneLock(_sceneMutex);
		_manualRouting.Pump([this](const RigSnapshot& rig)
		{
			if (!_audioEngine->CallbackAdmissionIsQuiescent()) return;
			rig.ForEachTriggerInProcessingOrder([&](const auto& row) {
				row.Instance->OnTick(Timer::GetTime(), 0u, _userConfig, _audioEngine->GetStreamParams(), rig.Revision);
			});
		});
	}
	_AdvanceRigPublication();
	_operation.PumpMidi({ _sceneMutex, _stations });
	_operation.PumpSerial({ _sceneMutex, _stations });
	_ConsumeTriggerOutcomes();
	_UpdateRecordedPlaybackCompensation();

	const auto pumpStartedAt = verboseTiming ? Timer::GetTime() : Time{};
	auto pumpResult = _networkService->GetController()->Pump();
	if (verboseTiming)
		_ninjamDiagnosticPresenter.ObservePumpDuration(Timer::GetTime() - pumpStartedAt);
	{
		// Keep the station clock synced when local content seeds it without NINJAM.
		std::scoped_lock lock(_sceneMutex);
        if (_pendingTapSample && *_pendingTapSample <= _audioEngine->GetAudioSampleCounter())
        {
            const auto sample = *_pendingTapSample;
            _pendingTapSample.reset();
            _HandleTapSampleLocked(sample);
        }
        const auto localResult=_localTiming.Advance(_quantisation,*_audioEngine,_stations);

		if (!_networkService->HasConnectedTiming())
			_quantisation.ResetReclockIfEmpty(_stations);
		if (auto clock = _quantisation.Clock(); clock && !_quantisation.LocalMasterTimingPending() &&
			clock->QuantiseSamps() != _quantisation.EffectiveSamps())
			_SetMidiQuantisationGrain(clock->QuantiseSamps(), "clock geometry changed");
		_quantisation.AdoptRecordedMaster(_stations);
		const auto localTiming = _quantisation.CurrentTempoTiming(_CurrentSampleRate());

		bool hasLocalContent = false;
		for (const auto& station : _stations)
		{
			if (!station || station->IsRemote())
				continue;
			hasLocalContent = !station->GetLoopTakeSnapshot().empty();
			if (hasLocalContent)
				break;
		}
        if(localResult.State==LocalTiming::Outcome::Cancelled)
            if(auto clock=_quantisation.Clock()) _ApplyNinjamTimingUpdate(_networkService->RollbackLocalTiming(localResult.Version,localTiming,hasLocalContent,*clock));
		if (localResult.State!=LocalTiming::Outcome::Cancelled && localTiming && _quantisation.HasActivatedLocalMaster(_stations))
		{
			_quantisation.CancelReclock();
			_ApplyNinjamTimingUpdate(_networkService->PushActivatedLocalTempo(*localTiming));
		}
		if (pumpResult.TimingStatus.Changed)
		{
			_SetNinjamMetronomeSession(pumpResult.TimingStatus.IsAvailable);
			if (verboseTiming)
				_ninjamDiagnosticPresenter.PresentSessionEdge(pumpResult.TimingStatus,
					hasLocalContent, localTiming, std::cout);
			_ApplyNinjamTimingUpdate(_networkService->ObserveSessionStatus(
				pumpResult.TimingStatus, localTiming));
			if (!pumpResult.TimingStatus.IsAvailable)
				_UpdateRemoteStationsFromSnapshot({});
		}
		if (pumpResult.Snapshot.has_value())
			_HandleRemoteTempoSnapshot(pumpResult.Snapshot.value(), localTiming, hasLocalContent);
		else if (auto clock = _quantisation.Clock())
			_ApplyNinjamTimingUpdate(_networkService->TickTiming(
				localTiming, hasLocalContent, *clock));
		if (_loggingConfig.Ninjam == "verbose" && _audioEngine)
		{
			const auto receipt = _audioEngine->LastAppliedDesiredTiming();
			_ninjamDiagnosticPresenter.Present(_networkService->ObserveAppliedTimingReceipt(receipt), std::cout);
			const auto liveTiming = _audioEngine->LatestNinjamTiming();
			if (receipt && liveTiming && liveTiming->IsConnected
				&& _ninjamDiagnosticPresenter.PlaybackTraceDue(curTime))
			{
				_ninjamDiagnosticPresenter.PresentJobTrace(hasLocalContent, localTiming,
					_networkService->TempoJoinRequestState(), _networkService->PendingRemoteTempoPrompt().has_value(),
					pumpResult.Snapshot ? &pumpResult.Snapshot->Timing : nullptr, std::cout);
				// Job-owned hierarchy sampling; keep verbose output bounded to four takes.
				std::array<ninjam::NinjamPlaybackTakeDiagnostic, 4u> takes;
				std::size_t count = 0u;
				for (const auto& station : _stations)
				{
					if (!station || station->IsRemote()) continue;
					for (const auto& take : station->GetLoopTakes())
					{
						if (!take) continue;
						if (count == takes.size()) break;
						const auto restore = take->MappedMidiRestoreDiagnostic();
						const auto recording = take->RecordingGeometry();
						takes[count++] = { station->Name(), take->Id(), take->MidiPlayIndex(),
							take->MidiLoopLengthSamps(), take->MidiAnchorCorrection(), take->NumRecordedSamps(),
							restore.BeforeSamps, restore.TargetSamps, restore.Count, restore.ChangedCount,
							restore.LargestBackstepSamps, recording.IntervalLengthSamps, recording.Bpi };
					}
					if (count == takes.size()) break;
				}
				_ninjamDiagnosticPresenter.PresentPlayback(*liveTiming, *receipt,
					std::span<const ninjam::NinjamPlaybackTakeDiagnostic>{ takes.data(), count }, std::cout);
			}
		}
		_HandleAudioLocalContentState(hasLocalContent);
	}

	actions::JobAction job;

	{
		std::scoped_lock lock(_jobMutex);
		_ninjamDiagnosticPresenter.ObserveJobQueueDepth(_jobList.size());

		if (_jobList.empty())
		{
			if (auto complete = std::exchange(_startupComplete, {})) complete();
			return;
		}

		job = std::move(_jobList.front());
		_jobList.pop_front();

		// Run only the newest job,
		// removing previous identical jobs
		for (auto j = _jobList.begin(); j != _jobList.end();)
		{
			if (job == *j)
				j = _jobList.erase(j);
			else
				++j;
		}
	}

	console::DiagnosticThread::StartupScope startupDiagnostic(job.StartupDiagnostic);
	try
	{
		std::scoped_lock lock(_sceneMutex);
		auto receiver = job.Receiver.lock();
		// Retain the job for failure reporting and UI-thread plugin retirement.
		if (receiver && _JobReceiverAvailableLocked(receiver)) receiver->OnAction(job);
	}
	catch (const std::exception& error)
	{
		_FailJobThread("receiver", error.what(), &job);
	}
	catch (...)
	{
		_FailJobThread("receiver", "unknown exception", &job);
	}

	// Destroy PreInit'd VST plugins on the UI thread that initialized them.
	if (job.PreInitPlugin)
		vst::QueueForUiThreadDestroy(std::move(job.PreInitPlugin));
}

void Scene::_UpdateRecordedPlaybackCompensation()
{
	std::scoped_lock lock(_sceneMutex);
	unsigned int reference = 0u;
	for (const auto& station : _stations)
	{
		if (!station) continue;
		station->PollPlaybackPluginChanges();
		station->RefreshRackLatency();
		reference = std::max(reference, station->RecordedPlaybackLatencySamps());
	}
	if (reference > audio::PlaybackDelay::MaxDelaySamps)
	{
		if (_lastRejectedRecordedLatency != reference)
			std::cerr << "Recorded playback latency exceeds the supported compensation budget: "
				<< reference << " samples" << std::endl;
		_lastRejectedRecordedLatency = reference;
		return;
	}
	// Preflight the whole graph before publishing a newer reference. A running
	// audio transition may defer it; MIDI must keep the current reference too.
	for (const auto& station : _stations)
		if (station && !station->CanConfigureRecordedPlaybackCompensation(reference)) return;
	bool published = true;
	for (const auto& station : _stations)
		if (station) published &= station->ConfigureRecordedPlaybackCompensation(reference);
	if (published) _lastRejectedRecordedLatency.reset();
}

void Scene::_PumpTriggerStructuralActions()
{
	const auto accepted = _rigCoordinator.Accepted();
	if (!accepted)
	{
		std::scoped_lock lock(_sceneMutex);
		_workspace->Arp().Reset();
		return;
	}
	const auto streamParams = _audioEngine->GetStreamParams();
	std::scoped_lock lock(_sceneMutex);
	const auto forcedLiveCaptureChannel = _inputSubsystem->ForcedLiveCaptureChannel();
	accepted->ForEachTriggerInProcessingOrder([&](const auto& runtime) {
		if (runtime.Instance)
			runtime.Instance->ProcessStructuralActionsOnJob(_userConfig, streamParams, forcedLiveCaptureChannel);
	});
	// Publish the closing target before late recording ingress drains.
	_workspace->Arp().Pump(_sceneMutex, _stations, *accepted, _inputSubsystem->TeachingInputs(), _operation.HoldsWriter() || _inputSubsystem->ArpBlocked(),
		_inputSubsystem->ArpGateOpen(accepted->Revision));
	// Deferred punch transitions publish only a bounded audio revision. Refresh
	// current capture truth here so even a complete between-frame punch is retained.
	for (const auto& station : _stations)
		for (const auto& take : station->GetLoopTakeSnapshot())
			take->PublishCameraCaptureObservation();
}

void Scene::_AdvanceRigPublication()
{
	std::scoped_lock sceneLock(_sceneMutex);
	const auto staged = _rigCoordinator.Staged();
	if (staged)
	{
		const auto revision = staged->Revision;
		if (_rigTransitionRequestedRevision != revision)
		{
			const auto accepted = _rigCoordinator.Accepted();
			if (!accepted || !_inputSubsystem->RigTriggerInputReadyForAudioBoundary(accepted->Revision))
				return;
			if (staged->ReorderedFromRevision == accepted->Revision)
			{
				// A job producer may have admitted a press between the UI check and
				// acknowledging the close. Reopen before any control fence can run.
				if (!_manualRouting.CanReorderRig(accepted->Revision))
				{
					_rigCoordinator.CompleteTransition(revision, false, {});
					if (_stationManagement.Reordering) _stationManagement.Failed = true;
					_inputSubsystem->OpenRigTriggerInput(accepted->Revision);
					return;
				}
			}
			else if (!_manualRouting.PrepareRigChange(revision))
				return;
			if (!staged->RemovedStations.empty() && !_stationManagement.CancellationStarted)
			{
				const auto status = _stationManagement.Validate(_stations, accepted->Revision, true);
				std::vector<std::shared_ptr<LoopTake>> removed;
				for (const auto& station : _stationManagement.Scope)
					for (const auto& item : station) removed.push_back(item.Take);
				if (_quantisation.LocalMasterTimingPending() || status != StationManagement::Validation::Ready ||
					std::ranges::any_of(accepted->Triggers, [&](const auto& trigger) {
						return trigger.Instance->WouldCancelOtherCapture(removed);
					}))
				{
					_rigCoordinator.CompleteTransition(revision, false, {});
					if (status == StationManagement::Validation::Confirm)
					{
						_stationManagement.Candidate.reset();
						_stationManagement.NeedsConfirmation = true;
					}
					else _stationManagement.Failed = true;
					_inputSubsystem->OpenRigTriggerInput(accepted->Revision);
					return;
				}
				_quantisation.SuspendStationMasters(_stationManagement.Targets);
				for (const auto& station : _stationManagement.Targets)
				{
					station->FlushLiveHeldMidiNotes();
					station->BeginMembershipRemoval();
				}
				_stationManagement.CancellationStarted = true;
			}
			// A trigger has one receiver slot, even when its history spans
			// multiple outgoing Stations. Keep every owner blocked until promotion.
			do
			{
				if (_stationManagement.ReceiverIndex < staged->RemovedStations.size() && !_stationManagement.ReceiverRequested)
				{
					const auto removed = staged->RemovedStations[_stationManagement.ReceiverIndex];
					for (const auto& trigger : accepted->Triggers)
						if (trigger.BoundReceiver.get() == removed || std::ranges::any_of(trigger.Instance->GetTakes(),
							[&](const auto& take) { return take.Receiver.get() == removed; }))
							trigger.Instance->RequestReceiverRemoval(removed, revision);
					_stationManagement.ReceiverRequested = true;
				}
				if (_audioEngine->CallbackAdmissionIsQuiescent())
				{
					accepted->ForEachTriggerInProcessingOrder([&](const auto& trigger) {
						trigger.Instance->OnTick(Timer::GetTime(), 0u, _userConfig, _audioEngine->GetStreamParams(), accepted->Revision);
					});
				}
				if (!_stationManagement.ReceiverRequested) break;
				for (const auto& trigger : accepted->Triggers)
					if (trigger.Instance->ReceiverRemovalPending() && !trigger.Instance->ReceiverRemovalReady()) return;
				for (const auto& trigger : accepted->Triggers)
					if (trigger.Instance->ReceiverRemovalReady()) trigger.Instance->CompleteReceiverRemovalOnJob();
				_stationManagement.ReceiverRequested = false;
				++_stationManagement.ReceiverIndex;
			} while (_stationManagement.ReceiverIndex < staged->RemovedStations.size());
			_audioEngine->RequestRigTriggerTransition(revision, accepted, staged);
			_rigTransitionRequestedRevision = revision;
		}
		if (_audioEngine->CallbackAdmissionIsQuiescent()) _audioEngine->ApplyPendingRigWhileQuiescent();
		if (_audioEngine->RejectedRigRevision() == revision)
		{
			_inputSubsystem->Knobs().RejectRegistration(revision);
			_rigCoordinator.CompleteTransition(revision, false, {});
			_RejectStationMembershipLocked();
			_audioEngine->ClearRigTriggerTransition();
			_rigTransitionRequestedRevision = 0u;
			if (const auto accepted = _rigCoordinator.Accepted())
				_inputSubsystem->OpenRigTriggerInput(accepted->Revision);
			return;
		}
		if (_audioEngine->TransitionReadyRigRevision() != revision)
			return;
		const auto result = _rigCoordinator.CompleteTransition(revision, true, {});
		_audioEngine->ClearRigTriggerTransition();
		_rigTransitionRequestedRevision = 0u;
		if (result != RigCoordinator::EditResult::Pending)
		{
			_RejectStationMembershipLocked();
			_inputSubsystem->Knobs().RejectRegistration(revision);
			if (const auto accepted = _rigCoordinator.Accepted())
				_inputSubsystem->OpenRigTriggerInput(accepted->Revision);
			return;
		}
		_audioEngine->PublishPendingRigSnapshot(_rigCoordinator.Pending());
		return;
	}

	const auto pending = _rigCoordinator.Pending();
	if (!pending)
		return;
	if (_audioEngine->CallbackAdmissionIsQuiescent()) _audioEngine->ApplyPendingRigWhileQuiescent();
	const auto audioRevision = _audioEngine->AppliedRigRevision();
	if (audioRevision != pending->Revision ||
		!_rigCoordinator.ObserveAudioAcknowledgement(audioRevision))
		return;
	if (_rigCoordinator.InputAcknowledgement() != pending->Revision)
	{
		// A changed trigger map can reserve a previously eligible CC even
		// when no hardware controls were added. Retire that learn window.
		const auto& knobs = _inputSubsystem->Knobs();
		if (knobs.Profile() != pending->Rig.Controls ||
			(knobs.Wiring() && !knobs.RegistrationSubmitted() && !pending->ReorderedFromRevision))
			_inputSubsystem->RestoreKnobs(pending->Rig.Controls, pending->Revision);
		_inputSubsystem->PublishRigInputDispatch(pending);
		if (!_rigCoordinator.AcknowledgeInput(pending->Revision))
			return;
	}
	for (const auto& removed : pending->RemovedStations)
		for (const auto& trigger : pending->Triggers) trigger.Instance->ForgetRemovedReceiverOnJob(removed);
	for (const auto& update : pending->TriggerRouteUpdates)
		if (update.CandidateIndex < pending->Triggers.size()) pending->Triggers[update.CandidateIndex].Receiver.reset();
	if (!_rigCoordinator.PromoteAcknowledged())
		return;
	_manualRouting.PublishRig(pending);
	_userConfig.Loop.MidiSeamMergeWindowMs = pending->Rig.User.Loop.MidiSeamMergeWindowMs;
	for (const auto& station : _stations)
		if (station) station->SetSampleRate(station->GetSampleRate(), _userConfig.Loop.MidiSeamMergeWindowMs);
	if (pending->RenamedStation)
		_workspace->SetFeedback("Station renamed. Save both JAM session and rig explicitly for consistent reload.");
	if (pending->MembershipChange)
	{
		if (!pending->RemovedStations.empty()) _quantisation.FinishStationRemoval(true);
		_stationManagement.Committed = true;
	}
	_audioEngine->ReleaseRigSnapshotsBefore(pending->Revision);
	_rigCoordinator.ReleaseRetired();
	if (_workspace->Hud())
	{
		// Routing is published under the surrounding Scene lock; UI owns widgets.
		unsigned int audioInputs = _audioEngine->GetStreamParams().NumInputChannels;
		const auto midiState = _operation.MidiSnapshot();
		_workspace->Hud()->PublishRoutingConfig(audioInputs, midiState->ConnectedIds, pending);
	}
	if (!pending->MembershipChange) _inputSubsystem->OpenRigTriggerInput(pending->Revision);
}

RigCoordinator::EditResult Scene::RequestRigEdit(const io::RigFile& candidateRig, RigCoordinator::EditReceiptPtr* receipt)
{
	std::scoped_lock lock(_sceneMutex);
	return _RequestRigEditLocked(candidateRig, receipt);
}

std::string Scene::_RequestStationRenameLocked(const std::shared_ptr<Station>& station,
	std::uint64_t revision, const std::string& name)
{
	if (_operation.Current() != SessionControl::None || _stationManagement.Busy() ||
		_operation.HoldsWriter() || _operation.IsReplacing() ||
		_isSceneQuitting.load(std::memory_order_acquire) || _operation.RigSaveDialogOpen() || _operation.RigSaveInProgress() ||
		_RoutingEditAvailability() != gui::RoutingEditAvailability::Ready)
		return "Busy; keep the draft and retry";
	// Like station membership staging, metadata staging needs the Scene writer
	// lock, not the job lifecycle lock held throughout ordinary job ticks.
	const auto result = _rigCoordinator.SubmitStationRename(station, revision, name);
	if (result != RigCoordinator::EditResult::Pending) return "Invalid, duplicate, reserved or stale name";
	const auto staged = _rigCoordinator.Staged();
	const auto accepted = _rigCoordinator.Accepted();
	if (_audioEngine->AppliedRigRevision() != accepted->Revision ||
		!_inputSubsystem->RequestCloseRigTriggerInputFromUi(accepted->Revision))
	{
		_rigCoordinator.CompleteTransition(staged->Revision, false, {});
		return "Input transition busy; retry";
	}
	_rigTransitionRequestedRevision = 0u;
	return {};
}

RigCoordinator::EditResult Scene::_RequestRigEditLocked(const io::RigFile& candidateRig, RigCoordinator::EditReceiptPtr* receipt)
{
	if (receipt) receipt->reset();
	if (_operation.Current() != SessionControl::None || _operation.HoldsWriter() || _stationManagement.Busy() ||
		_operation.RigSaveDialogOpen() || _operation.RigSaveInProgress()) return RigCoordinator::EditResult::EditsDisabled;
	switch (_RoutingEditAvailability())
	{
	case gui::RoutingEditAvailability::Applying: return RigCoordinator::EditResult::EditsDisabled;
	case gui::RoutingEditAvailability::AudioCallbackInactive: return RigCoordinator::EditResult::AudioCallbackInactive;
	case gui::RoutingEditAvailability::TriggerBusy: return RigCoordinator::EditResult::TriggerBusy;
	case gui::RoutingEditAvailability::Ready: break;
	}
	std::unique_lock lifecycle(_operation.LifecycleMutex(), std::try_to_lock);
	if (!lifecycle.owns_lock() || !_rigCoordinator.EditsEnabled()) return RigCoordinator::EditResult::EditsDisabled;
	const auto accepted = _rigCoordinator.Accepted();
	const auto result = _rigCoordinator.SubmitCandidate(candidateRig, receipt);
	if (result == RigCoordinator::EditResult::ReinitialisationRequired)
		_workspace->SetFeedback("Device setup and defaults require scene reinitialisation; reload or restart with the updated rig.");
	if (result == RigCoordinator::EditResult::Pending)
	{
		const auto staged = _rigCoordinator.Staged();
		if (!accepted || !staged || _audioEngine->AppliedRigRevision() != accepted->Revision)
		{
			if (staged)
				_rigCoordinator.CompleteTransition(staged->Revision, false, {});
			return RigCoordinator::EditResult::TransitionRejected;
		}
		if (staged->ReorderedFromRevision == accepted->Revision && !_manualRouting.CanReorderRig(accepted->Revision))
		{
			_rigCoordinator.CompleteTransition(staged->Revision, false, {});
			return RigCoordinator::EditResult::TriggerBusy;
		}
		if (!_inputSubsystem->RequestCloseRigTriggerInputFromUi(accepted->Revision))
		{
			_rigCoordinator.CompleteTransition(staged->Revision, false, {});
			return RigCoordinator::EditResult::TransitionRejected;
		}
		_rigTransitionRequestedRevision = 0u;
	}
	return result;
}

gui::RoutingEditAvailability Scene::_RoutingEditAvailability()
{
	if (!_rigCoordinator.EditsEnabled())
		return gui::RoutingEditAvailability::Applying;
	const auto accepted = _rigCoordinator.Accepted();
	if (!accepted || !_inputSubsystem->TryAcceptUiRigTriggerInput(accepted->Revision))
		return gui::RoutingEditAvailability::Applying;

	const auto heartbeat = _audioEngine->AudioCallbackHeartbeat();
	const auto now = _routingEditNow ? _routingEditNow() : std::chrono::steady_clock::now();
	if (heartbeat != _lastAudioCallbackHeartbeat)
	{
		_lastAudioCallbackHeartbeat = heartbeat;
		_lastAudioCallbackHeartbeatAt = now;
	}
	constexpr auto heartbeatTimeout = std::chrono::milliseconds(500);
	if (heartbeat == 0u || _lastAudioCallbackHeartbeatAt == std::chrono::steady_clock::time_point{} ||
		now - _lastAudioCallbackHeartbeatAt > heartbeatTimeout)
		return gui::RoutingEditAvailability::AudioCallbackInactive;
	return gui::RoutingEditAvailability::Ready;
}

void Scene::_ConsumeTriggerOutcomes()
{
	const auto accepted = _rigCoordinator.Accepted();
	if (!accepted)
		return;
	for (auto observed = _triggerOutcomeCounts.begin(); observed != _triggerOutcomeCounts.end();)
	{
		const auto stillPublished = std::any_of(accepted->Triggers.begin(), accepted->Triggers.end(),
			[instance = observed->first](const RigSnapshotTrigger& runtime)
			{
				return runtime.Instance.get() == instance;
			});
		if (!stillPublished)
			observed = _triggerOutcomeCounts.erase(observed);
		else
			++observed;
	}
	for (const auto& runtime : accepted->Triggers)
	{
		if (!runtime.Instance)
			continue;
		const auto activation = runtime.Instance->ActivationOutcomeCount();
		const auto ditch = runtime.Instance->DitchOutcomeCount();
		auto& observed = _triggerOutcomeCounts[runtime.Instance.get()];
		if (activation > observed.first)
		{
			_isSceneReset.store(false, std::memory_order_relaxed);
			if (auto clock = _quantisation.Clock())
				_SetMidiQuantisationGrain(clock->QuantiseSamps(), "loop activated");
		}
		if (ditch > observed.second)
		{
			std::scoped_lock lock(_sceneMutex);
			_ResetIfEmpty();
		}
		observed = { activation, ditch };
	}
}

void Scene::InitReceivers()
{
	_workspace->InitReceivers(ActionReceiver::shared_from_this());
}

void Scene::Reset()
{
	// Reset also runs on the job thread; the controller/editor belong to UI.
	_quantisationInputResetRequested.store(true, std::memory_order_release);
	std::cout << "Reset" << std::endl;
	_ClearTimingState(true);
	_ClearStationQuantisation();
	_quantisation.ClearOverlay();
	_isSceneReset.store(true, std::memory_order_relaxed);
	// Reset callers share the structural scene lock, including trigger outcomes.
	_cameraRecordings->Reset(Timer::GetTime());
}

void Scene::_ResetSessionWhileQuiescent(SessionResetMode mode)
{
	// SessionControl owns the writer lease: job/input producers and audio readers
	// are stopped before resetting trigger queues or retiring take material.
    DisconnectNinjam();
    if(mode==SessionResetMode::RemoveStationVsts)
        for(const auto& station:SnapshotStations()) if(station && !station->IsRemote()) _windowSubsystem->CloseVstEditorsForStation(station);
    const bool removeVsts = mode == SessionResetMode::RemoveStationVsts;
    auto& fx = _audioEngine->Fx;
    const auto monitorSend = fx.MonitorSend.SavedValue;
    const auto trim = fx.Trim.SavedValue;
    const auto followDepth = fx.Configuration.FollowDepth;
    for (auto* bus : {&fx, &_audioEngine->Master})
    {
        if (!removeVsts)
        {
            bus->Automation.Reset();
            continue;
        }
        if (auto rack = bus->Current())
            for (std::size_t i = 0; i < rack->Chain->NumPlugins(); ++i)
                _windowSubsystem->CloseVstEditorForPlugin(rack->Chain->GetPlugin(i));
        bus->ClearAfterDrain();
    }
    fx.Configuration.FollowDepth = followDepth;
    fx.MonitorSend.SeedAfterDrain(monitorSend);
    fx.Trim.SeedAfterDrain(trim);
    _workspace->ResetRackControls(removeVsts);
    _workspace->ResetSessionEditor();
	_workspace->CancelBackgroundClick({ _sceneMutex, _stations });
	// Slider cancellation can notify Scene; finish it before taking the scene lock.
	_workspace->Settings().Offset()->ClearPointerState();
	std::vector<std::shared_ptr<LoopTake>> discarded;
	std::vector<JobAction> retainedJobs;
	{
		std::scoped_lock lock(_sceneMutex);
		for (const auto& station : _stations) station->FxSend.SeedAfterDrain(station->FxSend.SavedValue);
		++_ninjamJoinGeneration;
		++_ninjamTempoRequestId;
		_deferredRemoteSnapshot.reset();
		_UpdateRemoteStationsFromSnapshot({});
		if (_quantisation.LocalMasterTimingPending())
		{
			const auto version = _quantisation.PendingLocalMasterTimingVersion();
			_audioEngine->CancelLocalMasterTiming(version);
			_quantisation.CancelLocalMasterTiming(version);
		}
		if (const auto rig = _rigCoordinator.Accepted())
			for (const auto& runtime : rig->Triggers) if (runtime.Instance) runtime.Instance->Reset();
		_manualRouting.ResetAfterReadersStopped();
		_contextualKeyboard.ClearAfterReadersStopped();
		_soloHeld = _peekHeld = false;
		_RefreshAuditionLocked();
		_performanceGroups.ResetKeys();
		_performanceGroups.CancelPending();
		_audioEngine->PublishGroupMuteApplication(nullptr);
		_workspace->Arp().Reset(true);
		_workspace->OnFocusLostLocked({ _sceneMutex, _stations }, _WorkspaceInputPresentation());
		for (const auto& station : _stations)
		{
			if (!station || station->IsRemote()) continue;
			for (const auto& take : station->GetLoopTakeSnapshot())
			{
				if (!take) continue;
				take->DeSelect();
				if (station->DitchTake(take)) discarded.push_back(take);
			}
            station->DeSelect();
            station->SetRetainedMuted(false);
            // Update only existing mixer values; rebuilding channels erases cables.
			station->LiveArpeggiator().Clear();
			station->ResetMixerLevels();
			auto jobs = station->CommitChanges();
            if(mode==SessionResetMode::RemoveStationVsts) station->ResetVstRackAfterReadersStopped();
			retainedJobs.insert(retainedJobs.end(), std::make_move_iterator(jobs.begin()), std::make_move_iterator(jobs.end()));
		}
		// Resolving the saved jobs rebuilds automation from the surviving hierarchy.
		_inputSubsystem->Knobs().ResetSessionAfterDrain(removeVsts);
		_transportOffsetLoopFrac = 0.0;
		for (const auto& station : _stations) if (station) station->SetTransportOffsetLoopFrac(0.0);
		_audioEngine->PublishLocalTransportOffsetLoopFrac(0.0);
		// Retained stations must not pass discarded session phase to new takes.
		_quantisation.SetGlobalPhaseOffsetSamps(0, _stations);
		for (const auto& station : _stations) if (station) station->SetStationPhaseOffsetSamps(0);
		Reset(); // Remote authority is gone before the final local clock clear.
        _pendingTapSample.reset();
        _desiredRemoteGrid.reset();
        _appliedRemoteGrid.reset();
        _audioEngine->InitialisePlaybackRate(1.0);
        _ApplyNinjamTimingUpdate(_networkService->SetLocalPlaybackRate(1.0));
        if (const auto clock = _quantisation.Clock()) clock->SetMasterRecordingPlaybackRate(1.0);
		_workspace->InvalidateHover2d();
	}
	// Detached take jobs are rejected by _JobReceiverAvailableLocked. Preserve
	// surviving station rack jobs and editors, while closing retired take editors.
	for (const auto& take : discarded)
    { _windowSubsystem->CloseVstEditorsForTake(take); take->ForceUnloadAllVstPlugins(); }
	if (!retainedJobs.empty()) _QueueJobs(std::move(retainedJobs));
	_workspace->Settings().RefreshOffsetPresentation(_transportOffsetLoopFrac);
}

void Scene::InitGui()
{
	_workspace->Init();
}

void Scene::SetLogging(io::LoggingConfig config) noexcept
{
	_loggingConfig = config;
	if (_networkService)
		_networkService->SetTimingDiagnosticsEnabled(_loggingConfig.Ninjam == "verbose");
	if (_inputSubsystem)
		_inputSubsystem->SetLogging(_loggingConfig);
	if (_windowSubsystem)
		_windowSubsystem->SetLogging(_loggingConfig);
	for (auto& station : _stations)
	{
		if (station)
			station->SetLogging(_loggingConfig);
	}
}

bool Scene::InitGlobalKeyCapture()
{
	return _inputSubsystem->InitGlobalKeyCapture();
}

void Scene::CloseGlobalKeyCapture()
{
	_inputSubsystem->CloseGlobalKeyCapture();
	std::scoped_lock lock(_sceneMutex);
	_soloHeld = _peekHeld = false;
	_RefreshAuditionLocked();
}

bool Scene::PumpGlobalKeyCapture(actions::KeyAction& action) noexcept
{
	return _inputSubsystem->PumpGlobalKeyCapture(action);
}

void Scene::Shutdown(Scene* successor)
{
	_audioEngine->Recording().Stop();
	if (_workspace->Hud()) _workspace->Hud()->CancelTriggerRenames();
	for (const auto& station : _stations)
		if (auto label = station->GetGuiRack()->StationLabel()) label->Cancel();
	_workspace->ResetRackControls();
	_operation.BeginReplacement();
	_operation.ReleaseWriter();
	// Finish any admitted job tick before borrowing lifecycle state. No scene,
	// MIDI or application gate mutex is held while acquiring this owner boundary.
	std::unique_lock lifecycle(_operation.LifecycleMutex());
	_workspace->CancelBackgroundClick({ _sceneMutex, _stations });
	{
		// Recovery borrows callback-owned fields under this same lock. Finish
		// that borrow before teardown, and prevent a later job reopening admission.
		std::scoped_lock lock(_sceneMutex);
		// Publish the permanent close token before the job loop can exit and make
		// its final acknowledgement. Releasing quit first can strand that token.
		_inputSubsystem->CloseRigTriggerInputForever();
		_inputSubsystem->EndTriggerLearn();
		if (_workspace->Hud()) _workspace->Hud()->CancelTriggerLearn();
		_operation.CloseSourceRecoveryGateLocked(); // Permanent admission closure outlives recovery.
		_isSceneQuitting.store(true, std::memory_order_release);
	}
	_rigCoordinator.Shutdown();
	_audioEngine->ClearRigTriggerTransition();
	// RtAudio::Stop() waits for an in-flight callback to return.  Do this before
	// closing an editor or releasing a plugin: the callback can be dispatching
	// VST processing, MIDI, or recorded parameter automation.
	_operation.CloseAudio();
	CloseAllVstEditorWindows();
	lifecycle.unlock(); // Final job acknowledgement must run before join.

	if (_jobRunner.joinable())
		_jobRunner.join();
	else if (_activationDeferred)
		_inputSubsystem->AcknowledgeRigTriggerInputCloseFromJob();
	_workspace->FinishRenderer();
	assert(_inputSubsystem->RigTriggerInputReadyForShutdown());
	_inputSubsystem->PublishEmptyRigInputDispatch();
	CloseGlobalKeyCapture();
	_operation.CloseMidi();

	// No work from the outgoing session may survive a session replacement.
	// In particular, queued VST loads retain UI-thread-created plugin objects;
	// hand those objects back to the UI destroy queue before dropping the jobs.
	std::list<actions::JobAction> abandonedJobs;
	// The consumer thread is joined and Shutdown is called by the UI owner, so
	// there can be no concurrent queue reader or producer at this point.
	abandonedJobs.swap(_jobList);
	for (auto& job : abandonedJobs)
	{
		if (job.PreInitPlugin)
			vst::QueueForUiThreadDestroy(std::move(job.PreInitPlugin));
	}

	ForceUnloadAllVstPlugins();
	if (_stationManagement.Added) { _stationManagement.Added->ReleaseResources(); _stationManagement.Added->DetachGuiOwnershipForRetirement(); }
	_stationManagement.Finish();
	for (const auto& station : _retiredStations) { station->ReleaseResources(); station->ForceUnloadAllVstPlugins(); }
	_retiredStations.clear();
	_audioEngine->Close();
	_audioEngine->Fx.ClearAfterDrain();
	_audioEngine->Master.ClearAfterDrain();
	_contextualKeyboard.ClearAfterReadersStopped();
	_rigCoordinator.ReleaseAfterReadersStopped();

	// Action senders own their receivers.  These Scene-owned senders therefore
	// keep the Scene alive unless their receiver links are cleared after all
	// input and job readers have stopped.
	_workspace->ClearReceivers();
	for (const auto& station : _stations)
		if (station)
		{
			station->SetReceiver({});
			station->DetachGuiOwnershipForRetirement();
		}
	if (successor) _operation.TransferOutputRecordingTo(successor->_operation);
	else _audioEngine->Recording().Join();
}

void Scene::ForceUnloadAllVstPlugins()
{
	// Shutdown() stops the audio device before reaching here.  Releasing a VST
	// while its callback may call SetParameter/ProcessBlock is not safe.
	std::scoped_lock lock(_sceneMutex);
	for (auto& station : _stations)
	{
		if (station)
			station->ForceUnloadAllVstPlugins();
	}
}

void Scene::CommitChanges(bool prepareRackGroups)
{
	if (std::exchange(_committingUiChanges, true)) return;
	struct ResetUiCommit
	{
		bool& Active;
		~ResetUiCommit() { Active = false; }
	} reset{_committingUiChanges};
	std::vector<JobAction> syncJobs = {};
	std::vector<JobAction> jobList = {};
	StationManagement::Inventory closeStationEditors;
	std::vector<std::shared_ptr<LoopTake>> cancelledRecordings;
	std::vector<std::shared_ptr<Station>> reclaimStations;
	bool hoverChanged = false;

	{
		// Non-blocking: avoid holding up the audio thread. If the lock is
		// contended, pending snapshots remain unconsumed until next frame.
		if (!_sceneMutex.try_lock())
			return;

		std::lock_guard<std::mutex> lock(_sceneMutex, std::adopt_lock);

		if (_stationManagement.Committed) closeStationEditors = _stationManagement.Targets;
		if (_stationManagement.Failed) cancelledRecordings = std::move(_stationManagement.Cancelled);
		_CommitStationMembershipLocked();
		for (auto it = _retiredStations.begin(); it != _retiredStations.end();)
		{
			if (it->use_count() == 1u)
			{ reclaimStations.push_back(std::move(*it)); it = _retiredStations.erase(it); }
			else ++it;
		}
		std::optional<ninjam::NinjamRemoteSnapshot> pendingRemoteSnapshot = _stationManagement.Busy() ? std::nullopt : _networkService->GetController()->TakePendingSnapshot();
		if (!_stationManagement.Busy() && _deferredRemoteSnapshot)
		{
			if (!pendingRemoteSnapshot) pendingRemoteSnapshot = std::move(_deferredRemoteSnapshot);
			_deferredRemoteSnapshot.reset();
		}
		hoverChanged = pendingRemoteSnapshot.has_value();
		// CommitChanges is UI-owned: reconcile before resource traversal, VUs and drawing.
		if (_workspace->Hud() && _workspace->Hud()->ApplyPendingRoutingConfig())
			hoverChanged = true;
		if (_triggerMove)
		{
			const auto outcome = _triggerMove->Outcome.load(std::memory_order_acquire);
			if (outcome != RigCoordinator::EditOutcome::Pending)
			{
				_triggerMove.reset();
				const bool accepted = outcome == RigCoordinator::EditOutcome::Accepted;
				_workspace->CompleteMoveLocked(accepted, accepted ? "" : "Trigger move cancelled. Release active controls and finish recording before retrying.");
				hoverChanged = true;
			}
		}
		if (_workspace->Hud()) _workspace->Hud()->UpdateTriggerLearn();

		if (pendingRemoteSnapshot.has_value())
			_UpdateRemoteStationsFromSnapshot(pendingRemoteSnapshot.value());

		for (auto& station : _stations)
		{
			if (station->MembershipRemoving()) continue;
			_quantisation.RefreshMasterAudioReference(station);
			station->ReleaseRetiredAudioStates();
			auto jobs = station->CommitChanges();
			if (prepareRackGroups)
			{
				auto rackJobs = station->LiveRacks().TakeRackGroupJobs();
				jobList.insert(jobList.end(), std::make_move_iterator(rackJobs.begin()), std::make_move_iterator(rackJobs.end()));
			}
			if (!jobs.empty())
			{
				hoverChanged = true;
				for (auto& job : jobs)
				{
					switch (job.JobActionType)
					{
					case JobAction::JOB_UPDATELOOPS:
					case JobAction::JOB_ENDRECORDING:
						syncJobs.push_back(std::move(job));
						break;
					default:
						jobList.push_back(std::move(job));
						break;
					}
				}
			}
		}

		_workspace->SynchronizeTempoPrompt(_networkService->PendingRemoteTempoPrompt());

        if (const auto rate = _audioEngine->ObservePlaybackRate())
        {
            if (const auto applied = _audioEngine->LastAppliedDesiredTiming(); applied
                && (!_appliedRemoteGrid || applied->Version != _appliedRemoteGrid->Version
                    || applied->SessionEpoch != _appliedRemoteGrid->SessionEpoch))
            {
                const auto& previous = _appliedRemoteGrid;
                const bool changed = !previous || applied->Policy != previous->Policy
                    || applied->SourceLengthSamps != previous->SourceLengthSamps
                    || applied->RemoteLengthSamps != previous->RemoteLengthSamps
                    || applied->BeatsPerInterval != previous->BeatsPerInterval
                    || applied->TempoBpm != previous->TempoBpm || applied->GridOriginSamps != previous->GridOriginSamps;
                if (changed)
                {
                    if (applied->Policy == ninjam::NinjamLocalFollowPolicy::NoSync)
                        _quantisation.SetRemoteMidiGrid({}, 0, _stations);
                    else
                        _quantisation.SetRemoteMidiGrid({applied->RemoteLengthSamps, applied->BeatsPerInterval,
                            0u, applied->TempoBpm, applied->Generation}, applied->GridOriginSamps, _stations,
                            applied->PreserveRecordedMaster, applied->SourceLengthSamps);
                }
                _appliedRemoteGrid = applied;
            }
            _workspace->Settings().RefreshNinjamStatus(_networkService->LocalTempoState(),
                _networkService->HasConnectedTiming(), rate->Following, rate->Aligning);
            if (rate->UnsupportedRemoteRate)
                _ApplyNinjamTimingUpdate(_networkService->RejectUnsupportedFollow(rate->AuthorityVersion, rate->SessionEpoch));
            const bool canRequest = _networkService->HasConnectedTiming() && !rate->Following
                && rate->Settled() && rate->MasterLength && rate->FullBpi && rate->Tempo > 0.0
                && !_quantisation.LocalMasterTimingPending()
                && _networkService->LocalTempoState() == ninjam::NinjamLocalTempoState::StayLocal;
            _workspace->Settings().RefreshPlaybackRate(rate->Target, rate->Applied, rate->Following, canRequest,
                rate->Tempo, rate->FullBpi, rate->UnsupportedRemoteRate, rate->Aligning, rate->ControlPending);
        }

		// Completion/update payloads share structural ownership with start/end/ditch.
		// Keep validation and mutation under the same off-callback scene lock.
		for (auto& job : syncJobs)
		{
			auto receiver = job.Receiver.lock();
			if (receiver && _JobReceiverAvailableLocked(receiver))
				receiver->OnAction(job);
		}
		if (_soloHeld || _peekHeld) _RefreshAuditionLocked();
	}

	// Native/plugin teardown may synchronously dispatch focus messages. Keep strong
	// pins, but hold neither the scene nor editor registry mutex across that call.
	for (const auto& take : cancelledRecordings) _windowSubsystem->CloseVstEditorsForTake(take);
	for (const auto& station : closeStationEditors)
	{
		station->ReleaseMidiAfterAudioRemoval();
		_windowSubsystem->CloseVstEditorsForStation(station);
	}
	for (const auto& station : reclaimStations)
	{ station->ReleaseResources(); station->ForceUnloadAllVstPlugins(); }
	bool needsConfirmation;
	{ std::scoped_lock lock(_sceneMutex); needsConfirmation = std::exchange(_stationManagement.NeedsConfirmation, false); }
	if (needsConfirmation) _AcceptStationRemoval(false);
	// Prepare complete groups on the UI owner after releasing the Scene lock.
	// Admit each finished group independently of any later SDK initialization.
	std::vector<JobAction> readyJobs;
	for (auto& job : jobList)
	{
		if (job.VstRackLoad)
		{
			if (!readyJobs.empty()) _QueueJobs(std::exchange(readyJobs, {}));
			job.VstRackLoad->PrepareOnUiThread();
			readyJobs.push_back(std::move(job));
			_QueueJobs(std::exchange(readyJobs, {}));
			continue;
		}
		if (job.JobActionType == JobAction::JOB_LOADVST)
		{
			auto plugin = vst::MakePluginForPath(job.VstPath);
			if (plugin->PreInit(job.VstPath))
				job.PreInitPlugin = std::move(plugin);
			// If PreInit fails, fall back to a fresh plugin on the job thread.
		}
		readyJobs.push_back(std::move(job));
	}

	if (!readyJobs.empty()) _QueueJobs(std::move(readyJobs));

	if (hoverChanged)
		_workspace->InvalidateHover2d();
}

void Scene::InitResources(resources::ResourceLib& resourceLib, bool forceInit)
{
	ResourceUser::InitResources(resourceLib, forceInit);
	_workspace->InitNoticeResources(resourceLib, forceInit);
	// Initialize controls added by rig edits on the render thread before drawing them.
	{
		std::scoped_lock lock(_sceneMutex);
		if (_stationManagement.Added) _stationManagement.Added->InitResources(resourceLib, false);
		_workspace->InitDynamicResourcesLocked(resourceLib, _stations, _workspace->CtrlHeld(), _StationManagementAvailableLocked());
	}

	// Stations can be added after scene resources are initialised.
	auto stations = SnapshotStations();
	for (auto& station : stations)
	{
		if (station)
			station->InitResources(resourceLib, forceInit);
	}
}



std::vector<std::shared_ptr<Station>> Scene::SnapshotStations() const
{
	std::lock_guard<std::mutex> lock(_sceneMutex);
	return _stations;
}

void Scene::_PrepareStation(const std::shared_ptr<Station>& station)
{
	station->SetCameraRecordingPublisher(_cameraRecordings);
	const std::weak_ptr<Scene> scene = std::dynamic_pointer_cast<Scene>(ActionReceiver::shared_from_this());
	station->RackTransferred = [scene, id = station->Id()](const LoopTake& from, const LoopTake& to) {
		const auto owner = scene.lock();
		if (!owner) return;
		const auto slots = to.GetVstRackSlots();
		owner->_inputSubsystem->Knobs().RelocateChildren([&](GroupTargetId& path, const std::string& plugin) {
			if (path.Kind != GroupTargetKind::Take || path.StationId != id || path.TakeId != from.Id() || plugin.empty()) return;
			if (std::ranges::count_if(slots, [&](const auto& slot) {
				return (slot.Plugin ? slot.Plugin->StateId() : slot.Identity) == plugin;
			}) == 1) path.TakeId = to.Id();
		});
	};
	station->SetArpReservation(_workspace->Arp().Reservation);
	station->SetReceiver(ActionReceiver::shared_from_this());
	station->SetLogging(_loggingConfig);
	station->SetClock(_quantisation.Clock());
	station->SetTransportOffsetLoopFrac(_transportOffsetLoopFrac);
	const auto stream = _audioEngine->GetStreamParams();
	station->SetupBuffers(stream.BufSize ? stream.BufSize : ChannelMixer::DefaultBufferSize);
	station->SetSampleRate(static_cast<float>(_CurrentSampleRate()), _userConfig.Loop.MidiSeamMergeWindowMs);
	station->SetNumAdcChannels(_audioEngine->GetChannelMixer()->Source()->NumOutputChannels(Audible::AUDIOSOURCE_ADC));
	// Before the device opens, the placeholder mixer has zero outputs. Trimming
	// here would erase saved cables before AudioHost publishes the real width.
	const auto outputs = _audioEngine->GetChannelMixer()->Sink()->NumInputChannels(Audible::AUDIOSOURCE_LOOPS);
	if (outputs || stream.SampleRate) station->SetNumDacChannels(outputs);
	station->Init();
	_workspace->AttachStationLabel(station, [this, target = std::weak_ptr(station)](const auto& name, auto revision) {
			std::scoped_lock lock(_sceneMutex);
			return _RequestStationRenameLocked(target.lock(), revision, name);
		});

	auto selectDepth = static_cast<unsigned int>(_workspace->PresentationMode());
	if (selectDepth > (unsigned int)DEPTH_LOOP)
		selectDepth = (unsigned int)DEPTH_LOOP;

	station->SetSelectDepth((SelectDepth)selectDepth);
	station->SetGlobalMidiQuantState(_globalMidiQuantState);
	_quantisation.InitialiseStationMidiGrid(station);

}

void Scene::_AddStation(std::shared_ptr<Station> station, bool publishAudioStations)
{
	_PrepareStation(station);
	{
		std::lock_guard<std::mutex> lock(_sceneMutex);
		_stations.push_back(station);
		_workspace->RegisterStationLocked(_stations.size() - 1u, station);
		if (publishAudioStations)
			_PublishAudioStations();
	}
}

void Scene::_SetQuantisation(unsigned int quantiseSamps, Timer::QuantisationType quantisation)
{
	_quantisation.SetSeedUsesPowers(_userConfig.Loop.SeedUsesPowers);
	_quantisation.Set(quantiseSamps, quantisation);
	_quantisation.SetMidiGrain(quantiseSamps, "scene quantisation set", _stations);
}

void Scene::_SetMidiQuantisationGrain(unsigned int grainSamps, const char* source)
{
	_quantisation.SetMidiGrain(grainSamps, source, _stations);
}

void Scene::_SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState state, bool fromLocalEdit)
{
	if ((_globalMidiQuantState == state) && !fromLocalEdit)
		return;

	_globalMidiQuantState = state;
	if (_workspace->Settings().GlobalQuantisation())
		_workspace->Settings().GlobalQuantisation()->SetCurrentValue(static_cast<unsigned int>(state), true);

	_ApplyGlobalMidiQuantStateToAllLoopTakes();
}

void Scene::_SetTransportOffsetLoopFrac(double loopFrac, bool updateInput)
{
	loopFrac = std::isfinite(loopFrac) ? std::clamp(loopFrac, -1.0, 1.0) : 0.0;
	const auto previousLoopFrac = _transportOffsetLoopFrac;
	_transportOffsetLoopFrac = loopFrac;

	for (auto& station : SnapshotStations())
	{
		if (station)
			station->SetTransportOffsetLoopFrac(loopFrac);
	}
	if (_audioEngine && previousLoopFrac != loopFrac)
		_audioEngine->PublishLocalTransportOffsetLoopFrac(loopFrac);

	if (updateInput && _workspace->Settings().Offset())
		_workspace->Settings().RefreshOffsetPresentation(loopFrac);
}

void Scene::_ApplyGlobalMidiQuantStateToAllLoopTakes()
{
	for (auto& station : SnapshotStations())
	{
		if (station)
			station->SetGlobalMidiQuantState(_globalMidiQuantState);
	}
}

void Scene::_ForceGlobalMidiQuantStateMixedOnLocalEdit()
{
	_SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed, true);
}

void Scene::_UpdateRemoteStationsFromSnapshot(const NinjamRemoteSnapshot& snapshot)
{
	if (_stationManagement.Busy()) { _deferredRemoteSnapshot = snapshot; return; }
	if (_networkService->UpdateRemoteStationsFromSnapshot(snapshot, _stations))
		_PublishAudioStations();
}



void Scene::_ClearTimingState(bool clearTapTempo)
{
	const auto hasConnectedTiming = _networkService->HasConnectedTiming();
	_quantisation.Clear(clearTapTempo, hasConnectedTiming);
	if (!hasConnectedTiming)
		_quantisation.SetMidiGrain(0u, "timing clear", _stations);
}

void Scene::_HandleAudioLocalContentState(bool hasLocalContent)
{
	if (hasLocalContent)
	{
		_isSceneReset.store(false, std::memory_order_relaxed);
		return;
	}

	// A connected empty scene still follows the accepted remote transport. Keep
	// the edge armed so a later physical-loss visit can clear local timing once.
	if (_networkService->HasConnectedTiming())
	{
		_isSceneReset.store(false, std::memory_order_relaxed);
		return;
	}

	if (_isSceneReset.exchange(true, std::memory_order_relaxed))
		return;

	// No local takes remain, so there is no station hierarchy to update. Keep
	// the destructive Quantiser cleanup on this job-owned edge and off OnTick.
	if (auto clock = _quantisation.Clock())
		std::cout << "MIDI timing reset: reason=empty-local clockLength="
			<< clock->SeedSourceLength() << " scene=" << clock->SceneSamplePos() << '\n';
	_quantisation.Clear(false);
}

void Scene::_ResetIfEmpty()
{
	if (_isSceneReset.load(std::memory_order_relaxed))
		return;
	for (const auto& station : _stations)
	{
		if (station && !station->IsRemote()
			&& !station->GetLoopTakeSnapshot().empty())
		{
			return;
		}
	}

	if (_networkService->HasConnectedTiming())
	{
		_isSceneReset.store(false, std::memory_order_relaxed);
		return;
	}
	Reset();
}

void Scene::_FailJobThread(const char* stage, const char* detail, const actions::JobAction* job) noexcept
{
	// Only the job owner writes the record. UI owns device teardown and joining.
	_operation.BeginReplacement();
	if (JobThreadFailed()) return;
	int formatted = std::snprintf(_jobThreadFailureDetail.data(), _jobThreadFailureDetail.size(),
		"[ERROR][job] stage=%s; worker stopped; shutdown requested; exception=%s", stage, detail);
	if (job)
	{
		try
		{
			const auto path = utils::EncodeUtf8(job->VstPath);
			formatted = std::snprintf(_jobThreadFailureDetail.data(), _jobThreadFailureDetail.size(),
				"[ERROR][job] stage=%s action=%d plugin='%s'; worker stopped; shutdown requested; exception=%s",
				stage, static_cast<int>(job->JobActionType), path.c_str(), detail);
		}
		catch (...) {} // Keep the bounded stage/detail record if path conversion fails.
	}
	if (formatted < 0 || static_cast<std::size_t>(formatted) >= _jobThreadFailureDetail.size())
	{
		constexpr std::string_view marker = " [detail truncated]";
		auto end = _jobThreadFailureDetail.size() - 1 - marker.size();
		while (end && (static_cast<unsigned char>(_jobThreadFailureDetail[end]) & 0xc0) == 0x80) --end;
		std::copy(marker.begin(), marker.end(), _jobThreadFailureDetail.data() + end);
		_jobThreadFailureDetail[end + marker.size()] = 0;
	}
	// Publish after all writes; this record never changes and survives ring loss/join.
	_jobThreadFailed.store(true, std::memory_order_release);
	try
	{
		std::optional<console::DiagnosticThread::StartupScope> origin;
		if (job) origin.emplace(job->StartupDiagnostic);
		std::cerr << _jobThreadFailureDetail.data() << std::endl;
	}
	catch (...) {} // The owner's modal/direct-file fallback never uses this stream.
}

void Scene::_JobLoop(std::function<void()> onStart) noexcept
{
	const char* stage = "initialize";
	try
	{
		if (onStart) onStart();
		stage = "pump";
		while (!_isSceneQuitting.load(std::memory_order_acquire) && !JobThreadFailed())
		{
			OnJobTick(Timer::GetTime());
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		if (!JobThreadFailed())
		{
			stage = "final-save";
			std::function<void()> save;
			{ std::scoped_lock lock(_sceneMutex); save = _operation.TakeExplicitRigSaveLocked(); }
			if (save) save();
		}
	}
	catch (const std::exception& error) { _FailJobThread(stage, error.what()); }
	catch (...) { _FailJobThread(stage, "unknown exception"); }
	// A failed worker cannot pump structural work. Wait only for UI Shutdown's
	// permanent input-close publication, then preserve the final producer barrier.
	while (!_isSceneQuitting.load(std::memory_order_acquire))
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	_inputSubsystem->AcknowledgeRigTriggerInputCloseFromJob();
}

void Scene::_PublishAudioStations()
{
	_performanceGroups.PrepareForTopology(_stations);
	_audioEngine->PublishGroupMuteApplication(nullptr);
	auto stations = std::make_shared<const std::vector<std::shared_ptr<Station>>>(_stations.begin(), _stations.end());
	_audioEngine->SetStations(stations, _rigCoordinator.Accepted() ? _rigCoordinator.Accepted()->TopologyRevision : 0u);
	// This is the last null publication in membership replacement. Rebase only
	// after new membership is published so restoration cannot be wiped or rejected as old topology.
	_performanceGroups.RepublishForTopology(_stations,
		[this](auto application) { _PublishGroupMuteApplication(std::move(application)); });
}

GroupTargetKind Scene::_GroupSelectionDepthLocked() const
{
	const auto depth = _workspace->SelectionDepth();
	return depth == base::DEPTH_STATION ? GroupTargetKind::Station :
		depth == base::DEPTH_LOOP ? GroupTargetKind::AudioLoop : GroupTargetKind::Take;
}

void Scene::_RestoreGroupSelectionDepthLocked()
{
	const auto active = _performanceGroups.Groups().Selection.ActiveSlot();
	if (!active) return;
	const auto snapshot = _performanceGroups.Groups().Selection.Get(*active);
	if (!snapshot) return;
	const auto depth = snapshot->Depth == GroupTargetKind::Station ? base::DEPTH_STATION :
		snapshot->Depth == GroupTargetKind::Take ? base::DEPTH_LOOPTAKE : base::DEPTH_LOOP;
	_workspace->SetSelectionDepthLocked(depth);
	for (const auto& station : _stations) station->SetSelectDepth(depth);
}

void Scene::_ExecuteGroupCommandLocked(bool selection, GroupCommand command, std::size_t slot)
{
	_performanceGroups.Acknowledge(_audioEngine->GroupMuteReceipt());
	_workspace->Editor().SelectionCommittedLocked({});
	_performanceGroups.Execute(selection, command, slot, _stations, _GroupSelectionDepthLocked(),
		[this](auto application) { _PublishGroupMuteApplication(std::move(application)); });
	_workspace->Editor().SelectionCommittedLocked({});
	if (selection && command == GroupCommand::RecallOrStore)
	{
		_RestoreGroupSelectionDepthLocked();
		_RefreshAuditionLocked();
		_workspace->SelectionFxLocked();
	}
	if (_workspace->SelectionPanel()) _workspace->SelectionPanel()->RefreshPerformanceGroups(_performanceGroups.Groups());
	_workspace->InvalidateHover2d();
}

std::shared_ptr<GuiElement> Scene::_ChildFromPath(std::vector<unsigned char> path)
{
	std::scoped_lock lock(_sceneMutex);
	return _ChildFromPathLocked(path);
}

std::shared_ptr<GuiElement> Scene::_ChildFromPathLocked(const std::vector<unsigned char>& path) const
{
	return HierarchySelection::Resolve(HierarchySelection::LockedStations(_stations), path);
}

unsigned int Scene::_CurrentSampleRate() const
{
	const auto streamRate = _audioEngine->GetStreamParams().SampleRate;
	if (streamRate > 0u)
		return streamRate;

	if (_userConfig.Audio.SampleRate > 0u)
		return _userConfig.Audio.SampleRate;

	return constants::DefaultSampleRate;
}

std::uint64_t Scene::_EstimatedAudioSampleAt(Time actionTime) const
{
	const auto sampleRate = _CurrentSampleRate();
	const auto anchor = midi::ReadMidiClockAnchor(_audioEngine->GetMidiClockAnchor(), {});
	const auto actionMicros = std::chrono::duration_cast<std::chrono::microseconds>(
		actionTime.time_since_epoch()).count();

	return MapMidiTimestampToAudioSample(sampleRate,
		anchor.Sample,
		anchor.SteadyMicros,
		actionMicros);
}

bool Scene::_HandleTapTempo(Time actionTime)
{
    std::scoped_lock lock(_sceneMutex);
    const auto sample = _EstimatedAudioSampleAt(actionTime);
    if (_audioEngine->RateHistory().Size() != 0u && sample > _audioEngine->GetAudioSampleCounter())
    {
        _pendingTapSample = sample;
        return false;
    }
    return _HandleTapSampleLocked(sample);
}

bool Scene::_HandleTapSampleLocked(std::uint64_t sample)
{
	const bool pushMaster = _networkService->HasConnectedTiming() && _quantisation.CanEditMasterTempo(_stations);
	const auto handled = _quantisation.HandleTapTempo(sample,
		_CurrentSampleRate(),
		_stations,
		_userConfig, pushMaster, _audioEngine->RateHistory().Size() ? &_audioEngine->RateHistory() : nullptr);
	if (handled)
	{
		_quantisation.UpdateStationHints(nullptr, _workspace->SelectionDepth(), false, _stations);
		for (const auto& station : _stations)
			if (station && !station->IsRemote())
				for (const auto& take : station->GetLoopTakes())
					if (take && _workspace->Settings().Subdivision())
					{
						_workspace->Settings().Subdivision()->SetCurrentValue(
							midi::MidiQuantisation::FractionDisplayIndex(_quantisation.DefaultMidiQuantisationFraction()), true);
						return handled;
					}
	}
	return handled;
}

bool Scene::HasSelection() const
{
	std::scoped_lock lock(_sceneMutex);
	return _HasSelection();
}

bool Scene::_HasSelection() const
{
	return HierarchySelection::HasSelection(HierarchySelection::LockedStations(_stations));
}

void Scene::_ClearStationQuantisation()
{
	_quantisation.ClearStationHints(_stations);
}

void Scene::OnInputFocusLost()
{
	_workspace->ResetKeyboardObservation();
	_manualRouting.RetireEndpoint(TRIGGER_KEY, std::nullopt, TRIGGER_INPUT_UI, false);
	_manualRouting.RetirePointers();
	_contextualKeyboard.FocusLost();
	_contextualKeyboard.RetireControlGestures();
	if (const auto rig = _rigCoordinator.Accepted(); rig && _inputSubsystem->TryAcceptUiRigTriggerInput(rig->Revision))
	{
		base::Action release;
		release.SetActionTime(Timer::GetTime());
		_manualRouting.RunNormal(rig->Revision, [&] { _contextualKeyboard.Flush(*rig, release); });
	}
	// Window-owned focus finalization synchronously notifies the settings owner,
	// which takes its own scene lock (e.g. SnapshotStations). Commit before locking.
	_workspace->Settings().Offset()->ClearPointerState();
	_workspace->CommitFocus();
	std::scoped_lock lock(_sceneMutex);

	// F10 is window-only even when the global audition hook is installed.
	if (!IsCameraTriggerKey(VK_F10) && _contextualKeyboard.Suppresses(VK_F10))
	{
		actions::KeyAction release; release.KeyChar = VK_F10; release.KeyActionType = KeyAction::KEY_UP;
		_contextualKeyboard.Observe(release, false);
	}
	if (!_inputSubsystem->HasGlobalKeyCapture())
	{
		// A contextual press may receive its physical key-up in another window.
		for (const auto key : {VK_F11, VK_F12})
			if (!IsCameraTriggerKey(key) && _contextualKeyboard.Suppresses(key))
			{
				actions::KeyAction release; release.KeyChar = key; release.KeyActionType = KeyAction::KEY_UP;
				_contextualKeyboard.Observe(release, false);
			}
		_soloHeld = _peekHeld = false;
		_RefreshAuditionLocked();
	}
	_workspace->FlushFxLocked();
	for (const auto key : {VK_INSERT, VK_PRIOR, VK_NEXT})
	{
		actions::KeyAction release; release.KeyChar = key; release.KeyActionType = KeyAction::KEY_UP;
		if (key == VK_INSERT) _inputSubsystem->HandleAutomationKey(release, _stations, {}, {});
		else _inputSubsystem->HandleChannelOverrideKey(release, _stations);
	}
	_performanceGroups.ResetKeys();
	_workspace->Arp().Reset();
	_workspace->OnFocusLostLocked({ _sceneMutex, _stations }, _WorkspaceInputPresentation());
}

bool Scene::_SessionHasTakes() const
{
	std::scoped_lock lock(_sceneMutex);
	for (const auto& station : _stations)
		if (station && !station->GetLoopTakeSnapshot().empty()) return true;
	return false;
}

bool Scene::_CaptureIsBusy() const
{
	std::scoped_lock lock(_sceneMutex);
    return _CaptureIsBusyLocked();
}

bool Scene::_CaptureIsBusyLocked() const
{
    if(_quantisation.LocalMasterTimingPending()) return true;
	if (_stationManagement.Busy() || _operation.RigSaveDialogOpen() || _operation.RigSaveInProgress()) return true;
	const auto rig = AcceptedRigSnapshot();
	if (rig) for (const auto& runtime : rig->Triggers)
		if (runtime.Instance && !runtime.Instance->CanApplyCaptureRouting()) return true;
	for (const auto& station : _stations)
		if (station && !station->IsRemote()) for (const auto& take : station->GetLoopTakeSnapshot())
			if (take && take->HasPendingTriggerCapture()) return true;
	return false;
}




// Membership presentation is committed only by the window owner.
bool Scene::_StationManagementAvailableLocked() const
{
	return _operation.Current() == SessionControl::None && !_operation.HoldsWriter() && !_stationManagement.Busy() && _rigCoordinator.EditsEnabled() && !_operation.RigSaveDialogOpen() && !_operation.RigSaveInProgress() &&
		std::none_of(_stations.begin(), _stations.end(), [](const auto& station) { return station->IsPresentationMoving(); }) &&
		!_workspace->PopupOpen() && !_workspace->Editor().IsEngaged() && !_workspace->IsEditingText() &&
		!_workspace->QuantisationOwnsPointer() && !_workspace->CameraDragging() && !_workspace->Touching() &&
		!_workspace->HasPointerCapture() && (!_workspace->Hud() || !_workspace->Hud()->HasCableDrag());
}

void Scene::_RequestMoveLocked(const gui::MoveGesture::Request& move)
{
	using Kind = gui::MoveGesture::Kind;
	const auto accepted = _rigCoordinator.Accepted();
	if (!accepted || accepted->Revision != move.RigRevision || !_StationManagementAvailableLocked() ||
		_isSceneQuitting.load(std::memory_order_acquire))
		return _workspace->CompleteMoveLocked(false, "Move unavailable while the session is busy.");
	if (move.Drop)
	{
		if (move.List != Kind::Takes || !move.Matches(_stations))
			return _workspace->CompleteMoveLocked(false, "Takes changed. Move cancelled.");
		return _MoveSelectionLocked(*move.Drop);
	}
	if (!move.ChangedPermutation())
		return _workspace->CompleteMoveLocked(false, "Invalid move.", true);
	if (move.List == Kind::Triggers)
	{
		const auto hud = _workspace->Hud();
		if (!hud || !hud->MatchesTriggerMove(move) || move.Items.size() != accepted->Rig.Triggers.size() ||
			move.Items.size() != accepted->Triggers.size())
			return _workspace->CompleteMoveLocked(false, "Trigger list changed. Move cancelled.", true);
		auto candidate = accepted->Rig;
		for (size_t i = 0; i < move.Items.size(); ++i)
		{
			const auto& runtime = accepted->Triggers[i];
			if (runtime.Id != move.Items[i].Id || runtime.Id != accepted->Rig.Triggers[i].Id ||
				!runtime.Instance || runtime.Instance != move.Items[i].Owner.lock())
				return _workspace->CompleteMoveLocked(false, "Trigger changed. Move cancelled.", true);
			candidate.Triggers[i] = accepted->Rig.Triggers[move.Order[i]];
		}
		RigCoordinator::EditReceiptPtr receipt;
		const auto result = _RequestRigEditLocked(candidate, &receipt);
		if (result == RigCoordinator::EditResult::Pending)
		{
			_triggerMove = std::move(receipt);
			return;
		}
		if (result == RigCoordinator::EditResult::ValidationFailed)
			return _workspace->CompleteMoveLocked(false, "Move would change an active monitor or a shared Manual release binding.");
		if (result == RigCoordinator::EditResult::TriggerBusy)
			return _workspace->CompleteMoveLocked(false, "Release active controls and finish recording before moving Triggers.");
		return _workspace->CompleteMoveLocked(false, result == RigCoordinator::EditResult::AudioCallbackInactive ?
			"Trigger move unavailable while audio is inactive." : "Rig edit unavailable. Retry the Trigger move.");
	}
	if (!move.Matches(_stations))
		return _workspace->CompleteMoveLocked(false, "Items changed. Move cancelled.", true);
	if (move.List == Kind::Takes)
	{
		const auto parent = move.Parent.lock();
		std::vector<std::string> ids;
		for (const auto index : move.Order) ids.push_back(move.Items[index].Id);
		// Undo still requires the exact post-move owners and order. A later
		// successful inverse can restore those owners at a newer display revision.
		if (!parent || !parent->ReorderTakes(move.Membership,
			move.Undo ? parent->TakeDisplayRevision() : move.DisplayRevision, ids))
			return _workspace->CompleteMoveLocked(false, "Takes changed. Move cancelled.", true);
		return _workspace->CompleteMoveLocked(true);
	}
	if (move.List != Kind::Stations) return _workspace->CompleteMoveLocked(false, "Move unavailable.");
	if (!_manualRouting.CanReorderRig(accepted->Revision))
		return _workspace->CompleteMoveLocked(false, "Release active controls and finish recording before moving Stations.");
	auto candidate = _stations;
	for (size_t i = 0; i < move.Order.size(); ++i) candidate[i] = _stations[move.Order[i]];
	if (_audioEngine->AppliedRigRevision() != accepted->Revision ||
		_rigCoordinator.SubmitInventory(candidate, {}, true) != RigCoordinator::EditResult::Pending)
		return _workspace->CompleteMoveLocked(false, "Station routing changed. Move cancelled.");
	const auto staged = _rigCoordinator.Staged();
	if (!_inputSubsystem->RequestCloseRigTriggerInputFromUi(accepted->Revision))
	{
		_rigCoordinator.CompleteTransition(staged->Revision, false, {});
		return _workspace->CompleteMoveLocked(false, "Trigger input busy. Retry the move.");
	}
	_stationManagement.Cancel();
	_stationManagement.Candidate = staged;
	_stationManagement.Reordering = true;
	_rigTransitionRequestedRevision = 0u;
}

void Scene::_MoveSelectionLocked(const gui::MoveGesture::Transfer& transfer)
{
	const auto destination = transfer.Destination.lock();
	const auto grabbed = transfer.Grabbed.lock();
	const auto rig = _rigCoordinator.Accepted();
	const auto depth = _workspace->SelectionDepth();
	if (!grabbed || !rig || !_StationManagementAvailableLocked() || _CaptureIsBusyLocked() ||
		!destination || destination->IsRemote() || !std::ranges::count(_stations, destination) ||
		(depth != DEPTH_LOOPTAKE && depth != DEPTH_LOOP))
		return _workspace->CompleteMoveLocked(false, "Finish recording or editing before moving material.");
	const auto view = HierarchySelection::BorrowLocked(_stations);
	auto selected = HierarchySelection::SelectedLocal(view, depth);
	if (!std::ranges::equal(selected, transfer.Selection, [](const auto& item, const auto& saved) {
		return item.Element() == saved.lock();
	})) return _workspace->CompleteMoveLocked(false, "Selection changed. Move cancelled.");
	if (depth == DEPTH_LOOPTAKE && !grabbed->IsSelected())
	{
		const auto owner = std::dynamic_pointer_cast<Station>(grabbed->Parent());
		if (!owner || owner == destination || owner->IsRemote() || !std::ranges::count(_stations, owner))
			return _workspace->CompleteMoveLocked(false, "Take changed. Move cancelled.");
		selected = {{{GroupTargetKind::Take, owner->Id(), grabbed->Id()}, owner, grabbed}};
	}
	if (std::ranges::none_of(selected, [&](const auto& item) { return item.Take == grabbed; }))
		return _workspace->CompleteMoveLocked(false, "Select loops before dragging their grip.");
	std::vector<TakeRemovalRequest> requests;
	for (const auto& item : selected)
	{
		if (item.Owner == destination) continue;
		if (requests.empty() || requests.back().Take != item.Take)
			requests.push_back(TakeRemovalRequest::Capture(item.Owner, item.Take, _stations));
		if (depth == DEPTH_LOOP && !requests.back().Include(item.Audio, item.Midi))
			return _workspace->CompleteMoveLocked(false, "Loops changed. Move cancelled.");
	}
	if (requests.empty()) return _workspace->CompleteMoveLocked(false, "Select takes or loops on another Station first.");

	_workspace->FlushFxLocked();
	auto& knobs = _inputSubsystem->Knobs();
	knobs.Poll();
	std::map<std::shared_ptr<Station>, Station::Removal> batches;
	auto& incoming = batches[destination];
	Trigger::MovedTargets movedTargets;
	std::vector<LoopTake::ChildEdit> edits;
	edits.reserve(requests.size());
	for (const auto& request : requests)
	{
		auto& outgoing = batches[request.Owner];
		outgoing.Moving = true;
		LoopTake::ChildEdit* remaining = nullptr;
		if (request.Whole())
		{
			outgoing.Whole.push_back(request.Take);
			movedTargets.push_back(request.Take.get());
		}
		else
		{
			auto edit = request.Take->PrepareChildRemoval(request.Audio, request.Midi);
			if (!edit) return _workspace->CompleteMoveLocked(false, "These loops share routing. Move the whole take instead.");
			remaining = &edits.emplace_back(std::move(*edit));
			outgoing.Partial.emplace(request.Take, remaining);
		}
		if (!destination->PrepareIncoming(incoming, request.Take, remaining))
			return _workspace->CompleteMoveLocked(false, "Check rack ownership, channel counts and take capacity before moving.");
		const auto& moved = incoming.Incoming.back();
		if (destination->FxSend.InUse() && (moved->FxSend.InUse() ||
			std::ranges::any_of(moved->GetLoops(), [](const auto& loop) { return loop->FxSend.InUse(); })))
			return _workspace->CompleteMoveLocked(false, "Close the destination Station send or the moving child sends first.");
	}
	std::ranges::sort(movedTargets);
	for (auto& [owner, batch] : batches)
		if (!owner->PrepareRemoval(batch))
			return _workspace->CompleteMoveLocked(false, batch.SeparatesAutomation ?
				"Keep local plug-ins and their MIDI automation together." : "Routing or capture is busy. Move cancelled.");
	auto inventory = std::make_shared<audio::StationInventory>();
	inventory->assign(_stations.begin(), _stations.end());
	inventory->TopologyRevision = rig->TopologyRevision;
	inventory->RecordedMasterCandidates = Station::OrderLocalRecordedMasterCandidates(*inventory);
	for (const auto& owner : _stations)
	{
		const auto batch = batches.find(owner);
		const auto material = owner->PublishedMaterial();
		inventory->MaterialGenerations.push_back(batch != batches.end() ? batch->second.Generation() :
			material ? material->Generation : 0u);
	}
	if (!_audioEngine->EditBetweenBlocks(std::move(inventory), [&] {
		if (_quantisation.LocalMasterTimingPending()) return false;
		for (const auto& runtime : rig->Triggers)
			if (runtime.Instance && !runtime.Instance->CanApplyCaptureRouting()) return false;
		for (const auto& request : requests) if (!request.Take->HasSettledPlayback()) return false;
		return true;
	}, [&] {
		// Copy the current playhead before removing the last stream from its source.
		destination->AdoptRemovalAtAudioBoundary(incoming);
		for (auto& [owner, batch] : batches) if (owner != destination) owner->AdoptRemovalAtAudioBoundary(batch);
		if (!movedTargets.empty()) for (const auto& runtime : rig->Triggers)
			if (runtime.Instance) runtime.Instance->AdoptHistoryMoveAtAudioBoundary(movedTargets, destination.get());
	}, [&] {
		for (auto& [owner, batch] : batches) owner->CommitRemoval(batch);
		if (!movedTargets.empty()) for (const auto& runtime : rig->Triggers)
			if (runtime.Instance) runtime.Instance->CommitHistoryMove(movedTargets, destination);
	})) return _workspace->CompleteMoveLocked(false, "Audio busy. Move cancelled.");
	for (auto& [owner, batch] : batches) if (owner != destination) owner->FinishRemoval(batch);
	destination->FinishRemoval(incoming);
	const auto relocate = [&](GroupTargetId& id) {
		for (size_t i = 0; i < requests.size(); ++i)
			if (requests[i].Contains(id))
			{
				id.StationId = destination->Id();
				id.TakeId = incoming.Incoming[i]->Id();
				break;
			}
	};
	_performanceGroups.Groups().Mute.Relocate(relocate);
	_performanceGroups.Groups().Selection.Relocate(relocate);
	knobs.RelocateChildren([&](GroupTargetId& path, const std::string&) { relocate(path); });
	knobs.Poll();
	HierarchySelection::Clear(view);
	for (const auto& item : selected) HierarchySelection::SetSelected(view, item.Element(), depth, true);
	_quantisation.ReconcileMasterMembership(_stations);
	_performanceGroups.Acknowledge(_audioEngine->GroupMuteReceipt());
	_performanceGroups.PrepareForTopology(_stations);
	_performanceGroups.RepublishForTopology(_stations,
		[this](auto application) { _PublishGroupMuteApplication(std::move(application)); });
	_workspace->CollapseRacksLocked(_stations);
	_workspace->InvalidateHierarchyPicksLocked(_stations);
	_RefreshAuditionLocked();
	_workspace->SelectionFxLocked();
	_workspace->CompleteMoveLocked(true, "Moved selection to " + destination->Name());
}

void Scene::_RequestStationControl(gui::GuiStationControls::Intent intent)
{
	if (intent.Remove)
	{
		{ std::scoped_lock lock(_sceneMutex);
			if (!_StationManagementAvailableLocked()) return;
			StationManagement::Inventory targets;
			if (_workspace->SelectionDepth() == DEPTH_STATION)
				for (const auto& item : HierarchySelection::SelectedFor(HierarchySelection::BorrowLocked(_stations),
					DEPTH_STATION, intent.Remove)) targets.push_back(item.Owner);
			if (targets.empty()) targets.push_back(intent.Remove);
			_stationManagement.Capture(std::move(targets), _rigCoordinator.Accepted()->Revision);
		}
		_AcceptStationRemoval(false);
		return;
	}
	std::scoped_lock lock(_sceneMutex);
	if (!_StationManagementAvailableLocked() || StationManagement::LocalCount(_stations) >= io::JamFile::MaxStations) return;
	StationParams params;
	params.Size = {136u, 300u}; params.FadeSamps = std::min(_userConfig.Loop.FadeSamps, constants::MaxLoopFadeSamps);
	const auto namingRig = _rigCoordinator.Accepted();
	for (size_t suffix = 1u;; ++suffix)
	{
		params.Name = "Station" + std::to_string(suffix);
		if (std::none_of(_stations.begin(), _stations.end(), [&](const auto& station) { return station->Name() == params.Name; }) &&
			std::none_of(namingRig->Rig.Triggers.begin(), namingRig->Rig.Triggers.end(),
				[&](const auto& trigger) { return trigger.StationTarget == params.Name; })) break;
	}
	auto station = std::make_shared<Station>(params, Station::GetMixerParams(params.Size, MergeMixBehaviourParams{}));
	_PrepareStation(station);
	auto candidate = _stations;
	auto firstRemote = std::find_if(candidate.begin(), candidate.end(), [](const auto& entry) { return entry->IsRemote(); });
	candidate.insert(intent.Prepend ? candidate.begin() : firstRemote, station);
	const auto accepted = _rigCoordinator.Accepted();
	if (_rigCoordinator.SubmitInventory(candidate) != RigCoordinator::EditResult::Pending)
	{ station->DetachGuiOwnershipForRetirement(); return; }
	if (!_inputSubsystem->RequestCloseRigTriggerInputFromUi(accepted->Revision))
	{ _rigCoordinator.CompleteTransition(_rigCoordinator.Staged()->Revision, false, {}); station->DetachGuiOwnershipForRetirement(); return; }
	_stationManagement.Candidate = _rigCoordinator.Staged();
	_stationManagement.Added = std::move(station);
	_rigTransitionRequestedRevision = 0u;
}

void Scene::_RequestTakeDitch(gui::GuiStationControls::Intent intent)
{
	std::scoped_lock lock(_sceneMutex);
	if (!_StationManagementAvailableLocked() || _workspace->PopupOpen() || !intent.TakeStation || !intent.Take ||
		std::find(_stations.begin(), _stations.end(), intent.TakeStation) == _stations.end()) return;
	const auto& takes = intent.TakeStation->GetLoopTakes();
	if (std::find(takes.begin(), takes.end(), intent.Take) == takes.end()) return;
	const auto accepted = _rigCoordinator.Accepted();
	if (!accepted || intent.TakeStation->IsRemote() || intent.Take->IsCaptureCancelled()) return;
	std::vector<TakeRemovalRequest> requests;
	if (!intent.Audio && !intent.Midi && !intent.ChooseMidi && _workspace->SelectionDepth() == DEPTH_LOOPTAKE)
		for (const auto& item : HierarchySelection::SelectedFor(HierarchySelection::BorrowLocked(_stations),
			DEPTH_LOOPTAKE, intent.Take))
			requests.push_back(TakeRemovalRequest::Capture(item.Owner, item.Take, _stations));
	const bool leaf = intent.Audio || intent.Midi;
	if (!leaf && !intent.ChooseMidi && _workspace->SelectionDepth() == DEPTH_LOOP) return;
	if (leaf && _workspace->SelectionDepth() == DEPTH_LOOP)
	{
		if ((intent.Audio && std::ranges::find(intent.Take->GetLoops(), intent.Audio) == intent.Take->GetLoops().end()) ||
			(intent.Midi && std::ranges::find(intent.Take->GetMidiLoops(), intent.Midi) == intent.Take->GetMidiLoops().end())) return;
		std::shared_ptr<GuiElement> grabbed = intent.Audio;
		if (intent.Midi) grabbed = intent.Midi->Model();
		// Selection traversal is already in Station, take, then child order.
		for (const auto& item : HierarchySelection::SelectedFor(HierarchySelection::BorrowLocked(_stations),
			DEPTH_LOOP, grabbed))
		{
			if (requests.empty() || requests.back().Take != item.Take)
				requests.push_back(TakeRemovalRequest::Capture(item.Owner, item.Take, _stations));
			if (!requests.back().Include(item.Audio, item.Midi)) return;
		}
	}
	if (requests.empty())
	{
		requests.push_back(TakeRemovalRequest::Capture(intent.TakeStation, intent.Take, _stations));
		if (leaf && !requests.front().Include(intent.Audio, intent.Midi)) return;
	}
	_workspace->OpenTakeDitch({std::move(requests), accepted->Revision}, intent.ChooseMidi, ActionReceiver::shared_from_this());
}

void Scene::_CancelTakeDitch()
{
	std::scoped_lock lock(_sceneMutex);
	_workspace->TakeDitchTargetLocked();
}

void Scene::_ConfirmTakeDitch()
{
	std::vector<std::shared_ptr<LoopTake>> ditched;
	std::vector<std::shared_ptr<vst::VstChain>> retired;
	{
		std::scoped_lock lock(_sceneMutex);
		auto target = _workspace->TakeDitchTargetLocked();
		const auto accepted = _rigCoordinator.Accepted();
		const auto current = [&] {
			return !target.Choosing && !target.Requests.empty() && !_quantisation.LocalMasterTimingPending() &&
				std::ranges::all_of(target.Requests, [&](const auto& request) { return request.Current(_stations); });
		};
		if (!_StationManagementAvailableLocked() || !accepted || accepted->Revision != target.Revision || !current())
		{
			_workspace->SetFeedback("Take changed or busy. Review deletion again.");
			return;
		}

		std::map<std::shared_ptr<Station>, Station::Removal> batches;
		std::vector<LoopTake::ChildEdit> edits;
		edits.reserve(target.Requests.size());
		for (const auto& request : target.Requests)
		{
			auto& batch = batches[request.Owner];
			if (request.Whole())
			{
				batch.Whole.push_back(request.Take);
				ditched.push_back(request.Take);
				continue;
			}
			auto edit = request.Take->PrepareChildRemoval(request.Audio, request.Midi);
			if (!edit || _CaptureIsBusyLocked())
			{
				_workspace->SetFeedback("Check recording, routing and plug-in outputs. A surviving instrument may need these lanes.");
				return;
			}
			auto& prepared = edits.emplace_back(std::move(*edit));
			batch.Partial.emplace(request.Take, &prepared);
			retired.insert(retired.end(), prepared.Retired.begin(), prepared.Retired.end());
		}

		// All potentially rejecting render and MIDI work precedes cancellation.
		for (auto& [owner, batch] : batches)
			if (!owner->PrepareRemoval(batch))
			{
				_workspace->SetFeedback("Check recording, routing or pending rack transfers. Review deletion again.");
				return;
			}
		auto inventory = std::make_shared<audio::StationInventory>();
		inventory->assign(_stations.begin(), _stations.end());
		inventory->TopologyRevision = accepted->TopologyRevision;
		inventory->RecordedMasterCandidates = Station::OrderLocalRecordedMasterCandidates(*inventory);
		for (const auto& owner : _stations)
		{
			const auto batch = batches.find(owner);
			if (batch != batches.end()) inventory->MaterialGenerations.push_back(batch->second.Generation());
			else
			{
				const auto material = owner->PublishedMaterial();
				inventory->MaterialGenerations.push_back(material ? material->Generation : 0u);
			}
		}
		std::vector<const base::TriggerPunchTarget*> captureCandidates;
		std::vector<std::pair<const Trigger*, std::vector<std::size_t>>> dependentCaptures;
		for (const auto& runtime : accepted->Triggers)
			if (runtime.Instance)
			{
				auto sessions = runtime.Instance->PrepareCaptureRemovalCheck(ditched, &captureCandidates);
				if (!sessions.empty()) dependentCaptures.emplace_back(runtime.Instance.get(), std::move(sessions));
			}
		if (!edits.empty())
			for (const auto& request : target.Requests) captureCandidates.push_back(request.Take.get());
		std::ranges::sort(captureCandidates);

		std::vector<const LoopTake*> protectedCaptures;
		for (const auto& owner : _stations)
			if (!owner->IsRemote()) for (const auto& take : owner->GetLoopTakes())
				if (take && (!edits.empty() || std::ranges::find(ditched, take) == ditched.end()) &&
					(take->IsArmed() || take->HasPendingTriggerCapture() ||
						std::ranges::binary_search(captureCandidates, static_cast<const base::TriggerPunchTarget*>(take.get()))))
					protectedCaptures.push_back(take.get());
		// New captures need the Scene owner lock. An existing Trigger can
		// still punch in its prepared target before the requested boundary.
		// The Scene lock pins structural identity. Recheck capture at the
		// audio boundary before the first cancellation.
		if (!current() || !_audioEngine->EditBetweenBlocks(std::move(inventory), [&] {
			if (_quantisation.LocalMasterTimingPending()) return false;
			// Other UI busy flags are pinned by the Scene lock. Check the
			// trigger and take flags directly without copying each snapshot.
			if (!edits.empty()) for (const auto& runtime : accepted->Triggers)
				if (runtime.Instance && !runtime.Instance->CanApplyCaptureRouting()) return false;
			for (const auto* take : protectedCaptures)
				if (take->IsArmed() || take->HasPendingTriggerCapture()) return false;
			// A trigger losing a live source would also ditch its dependent
			// recording on the next block, outside the confirmed scope.
			for (const auto& [trigger, sessions] : dependentCaptures)
				if (trigger->WouldCancelOtherCaptureAtAudioBoundary(sessions)) return false;
			for (const auto& request : target.Requests)
				if (!request.CaptureStillCovered()) return false;
			return true;
		}, [&] {
			for (auto& [owner, batch] : batches) owner->AdoptRemovalAtAudioBoundary(batch);
		}, [&] {
			for (auto& [owner, batch] : batches) owner->CommitRemoval(batch);
		}))
		{
			_workspace->SetFeedback("Audio busy or material changed. Finish other recordings and review deletion again.");
			return;
		}
		_performanceGroups.Acknowledge(_audioEngine->GroupMuteReceipt());
		// Master identity is Scene-owned. The callback retains its accepted clock geometry.
		for (const auto& take : ditched)
		{
			_quantisation.DetachTakeMaster(take);
			take->DeSelect();
		}
		if (!edits.empty()) _quantisation.ReconcileMasterMembership(_stations);
		for (auto& [owner, batch] : batches) owner->FinishRemoval(batch);
		for (const auto& request : target.Requests) request.Forget(_performanceGroups.Groups());
		_performanceGroups.PrepareForTopology(_stations);
		_performanceGroups.RepublishForTopology(_stations,
			[this](auto application) { _PublishGroupMuteApplication(std::move(application)); });
		_workspace->CollapseRacksLocked(_stations);
		_workspace->InvalidateHierarchyPicksLocked(_stations);
		_RefreshAuditionLocked();
	}
	// Native window teardown may synchronously reenter scene focus handling.
	for (const auto& take : ditched) _windowSubsystem->CloseVstEditorsForTake(take);
	for (auto& chain : retired)
	{
		for (size_t i = 0; i < chain->NumPlugins(); ++i)
			_windowSubsystem->CloseVstEditorForPlugin(chain->GetPlugin(i));
		vst::RackState::RetireChain(std::move(chain));
	}
}

void Scene::_AcceptStationRemoval(bool consent)
{
	std::scoped_lock lock(_sceneMutex);
	const auto accepted = _rigCoordinator.Accepted();
	if (_stationManagement.Busy()) return;
	if (!accepted || !_StationManagementAvailableLocked())
	{
		_stationManagement.Cancel();
		_workspace->SetFeedback("Station change busy. Review deletion again.");
		return;
	}
	const auto validation = _stationManagement.Validate(_stations, accepted->Revision, consent);
	if (validation == StationManagement::Validation::Confirm)
	{
		_stationManagement.Scope = _stationManagement.CurrentScope();
		std::vector<std::string> labels;
		size_t count = 0;
		for (size_t i = 0; i < _stationManagement.Targets.size(); ++i)
		{
			const auto& station = _stationManagement.Targets[i];
			const auto index = std::ranges::find(_stations, station) - _stations.begin();
			const auto takes = _stationManagement.Scope[i].size();
			count += takes;
			labels.push_back("Station " + std::to_string(index + 1) + " / " + std::to_string(takes) +
				(takes == 1 ? " take / " : " takes / ") + station->Name());
		}
		_workspace->OpenStationRemoval(labels, count, ActionReceiver::shared_from_this());
		return;
	}
	if (validation != StationManagement::Validation::Ready)
	{
		_stationManagement.Cancel();
		_workspace->SetFeedback(validation == StationManagement::Validation::FinalStation ?
			"Keep at least one local Station" : validation == StationManagement::Validation::RackBusy ?
			"Station racks are busy. Retry after loading finishes." : "Stations changed. Review deletion again.");
		return;
	}
	auto candidate = _stations;
	std::erase_if(candidate, [&](const auto& station) { return _stationManagement.Includes(station); });
	if (_rigCoordinator.SubmitInventory(candidate, _stationManagement.Targets) != RigCoordinator::EditResult::Pending ||
		!_inputSubsystem->RequestCloseRigTriggerInputFromUi(accepted->Revision))
	{
		if (const auto staged = _rigCoordinator.Staged()) _rigCoordinator.CompleteTransition(staged->Revision, false, {});
		_stationManagement.Cancel();
		_workspace->SetFeedback("Station change rejected. Please try again.");
		return;
	}
	_stationManagement.Candidate = _rigCoordinator.Staged();
	_rigTransitionRequestedRevision = 0u;
}

void Scene::_RejectStationMembershipLocked()
{
	if (!_stationManagement.Busy()) return;
	if (_stationManagement.Reordering)
	{
		_stationManagement.Failed = true;
		return;
	}
	// A rejected rig keeps its completed takes. A cancelled recording has
	// already lost its trigger session, so retire it before reopening input.
	for (size_t i = 0; i < _stationManagement.Targets.size(); ++i)
	{
		const auto& station = _stationManagement.Targets[i];
		if (_stationManagement.CancellationStarted)
			for (const auto& item : _stationManagement.Scope[i])
				if (item.Recording && item.Take->IsCaptureCancelled())
				{
					station->RetireCancelledRecording(item.Take);
					_stationManagement.Cancelled.push_back(item.Take);
				}
		station->SetMembershipRemoving(false);
	}
	_quantisation.FinishStationRemoval(false);
	_quantisation.ReconcileMasterMembership(_stations);
	_stationManagement.Failed = true;
}

void Scene::_CommitStationMembershipLocked()
{
	if (_stationManagement.Failed)
	{
		if (_stationManagement.Reordering)
		{
			_workspace->CompleteMoveLocked(false, "Station move cancelled. Release active controls and finish recording before retrying.");
			_stationManagement.Finish();
			return;
		}
		if (_stationManagement.Added)
		{ _stationManagement.Added->ReleaseResources(); _stationManagement.Added->DetachGuiOwnershipForRetirement(); }
		_stationManagement.Finish();
		_workspace->InvalidateHierarchyPicksLocked(_stations);
		_workspace->SetFeedback("Station change failed. Cancelled recordings cannot be recovered.");
		return;
	}
	if (!_stationManagement.Committed || !_stationManagement.Candidate) return;
	_performanceGroups.Acknowledge(_audioEngine->GroupMuteReceipt());
	_performanceGroups.PrepareForTopology(_stations);
	_audioEngine->PublishGroupMuteApplication(nullptr);
	const auto& outgoing = _stationManagement.Targets;
	const auto affectedBindings = _stationManagement.Candidate->TriggerRouteUpdates.size();
	for (const auto& removed : outgoing)
	{
		_performanceGroups.Groups().Forget([&](const GroupTargetId& id) { return id.StationId == removed->Id(); });
		removed->ClearPointerState();
		removed->DeSelect();
		for (const auto& take : removed->GetLoopTakeSnapshot()) { take->DeSelect(); take->DetachGuiOwnershipForRetirement(); }
		removed->DetachGuiOwnershipForRetirement();
		_retiredStations.push_back(removed);
	}
	_stations = *_stationManagement.Candidate->Stations;
	for (size_t i = 0u; i < _stations.size(); ++i) _stations[i]->SetIndex(static_cast<unsigned int>(i));
	const bool reordered = _stationManagement.Reordering;
	if (reordered)
	{
		// Capture each currently drawn X before clearing the preview offset.
		_workspace->LayoutStationsLocked(_stations, true);
		_workspace->SetFeedback({});
		_workspace->CompleteMoveLocked(true);
	}
	else _workspace->CompleteMembershipPresentationLocked(_stations, outgoing, _stationManagement.Added, affectedBindings);
	_PublishAudioStations();
	_inputSubsystem->OpenRigTriggerInput(_rigCoordinator.Accepted()->Revision);
	_stationManagement.Finish();
	if (!reordered) _ResetIfEmpty();
}

bool Scene::ConsumeRigSaveRequest()
{
	const bool requested = _operation.TakeRigSaveRequest();
	const bool captureBusy = requested && _CaptureIsBusy();
	std::scoped_lock lock(_sceneMutex);
	if (!requested) return false;
	if (captureBusy || !_StationManagementAvailableLocked() || _operation.RigSaveInProgress())
	{ _operation.ReportFileOutcome("Another operation is busy; retry Rig Save"); return false; }
	return true;
}

std::optional<io::RigFile> Scene::CaptureCommittedRig() const
{
	const auto capture = CaptureCommittedRigVersion();
	return capture ? std::optional(capture->Rig) : std::nullopt;
}

std::optional<Scene::CapturedRig> Scene::CaptureCommittedRigVersion() const
{
	std::scoped_lock lock(_sceneMutex);
	if (!_rigCoordinator.EditsEnabled() || _stationManagement.Busy()) return std::nullopt;
	const auto accepted = _rigCoordinator.Accepted();
	if (!accepted) return std::nullopt;
	auto rig = accepted->Rig;
	rig.User = _userConfig;
	return CapturedRig{std::move(rig), accepted->Revision, _sceneIdentity};
}

std::optional<Scene::CapturedRig> Scene::BeginExplicitRigSave()
{
	if (_CaptureIsBusy()) { _operation.ReportFileOutcome("Capture is busy; retry Rig Save"); return {}; }
	std::scoped_lock lock(_sceneMutex);
	if (!_rigCoordinator.EditsEnabled() || _stationManagement.Busy() || _operation.RigSaveInProgress() ||
		_operation.Current() != SessionControl::None || _workspace->PopupOpen() || _isSceneQuitting.load(std::memory_order_acquire)) return {};
	const auto accepted = _rigCoordinator.Accepted(); if (!accepted) return {};
	auto rig = accepted->Rig; rig.User = _userConfig; _operation.BeginExplicitRigSaveLocked();
	return CapturedRig{std::move(rig), accepted->Revision, _sceneIdentity};
}

void Scene::SetRigSaveDialogOpen(bool open)
{
	std::scoped_lock lock(_sceneMutex);
	_operation.SetRigSaveDialogOpenLocked(open);
}

void Scene::QueueExplicitRigSave(std::function<void()> work)
{
	std::scoped_lock lock(_sceneMutex);
	_operation.QueueExplicitRigSaveLocked(std::move(work));
}

void Scene::FinishExplicitRigSave()
{
	std::scoped_lock lock(_sceneMutex); _operation.FinishExplicitRigSaveLocked();
}

bool Scene::_JobReceiverAvailableLocked(const std::shared_ptr<base::ActionReceiver>& receiver) const
{
	for (auto element = std::dynamic_pointer_cast<base::GuiElement>(receiver); element; element = element->Parent())
		if (const auto station = std::dynamic_pointer_cast<Station>(element))
			return !station->MembershipRemoving() && std::find(_stations.begin(), _stations.end(), station) != _stations.end();
	// A detached engine child no longer has a membership owner. Late plugin or
	// structural jobs may release their values, but cannot mutate that hierarchy.
	return !std::dynamic_pointer_cast<LoopTake>(receiver) && !std::dynamic_pointer_cast<Loop>(receiver);
}

void Scene::_PublishGroupMuteApplication(std::shared_ptr<const GroupMuteApplication> application)
{
	if (!application) { _audioEngine->PublishGroupMuteApplication(nullptr); return; }
	auto stamped = std::make_shared<GroupMuteApplication>(*application);
	if (const auto rig = AcceptedRigSnapshot()) stamped->TopologyRevision = rig->TopologyRevision;
	_audioEngine->PublishGroupMuteApplication(std::move(stamped));
}
void Scene::Draw(DrawContext& ctx)
{
	_workspace->UpdateEditorUi();
	std::scoped_lock lock(_sceneMutex);
	if (_stationManagement.Busy()) _workspace->SetFeedback("Applying station change...");
	gui::Workspace::OverlayPresentation presentation;
	presentation.RigSaveEnabled = _rigCoordinator.EditsEnabled() && !_stationManagement.Busy() && !_operation.RigSaveInProgress() && !_operation.RigSaveDialogOpen();
	presentation.ForcedChannel = _inputSubsystem->ForcedChannelOverride();
	presentation.Stream = _audioEngine->GetStreamParams();
	for (auto channel = 0u; channel < presentation.Stream.NumInputChannels; ++channel)
		presentation.AudioPeaks.push_back(_audioEngine->GetAdcPeak(channel));
	for (const auto& name : _operation.MidiSnapshot()->ConnectedIds)
		presentation.MidiPeaks.push_back(_inputSubsystem->ConsumeMidiInputPeak(name));
	const auto tempo = _quantisation.CurrentTempoStatus(_CurrentSampleRate());
	if (tempo) presentation.Tempo = graphics::Compositor::Tempo{ tempo->Bpm, tempo->Bpi };
	if (auto hud = _workspace->Hud())
	{
		const auto clock = _quantisation.Clock();
		hud->SetClockStatus(clock ? clock->SeedSourceLength() : 0ul,
			_quantisation.DefaultMidiQuantisationFraction());
	}
	_UpdateArpContextLocked();
	_workspace->DrawOverlayLocked(ctx, _stations, presentation);
}

void Scene::DrawBackground(DrawContext& ctx)
{
	std::scoped_lock lock(_sceneMutex);
	_workspace->DrawBackground(ctx);
}

void Scene::Draw3d(DrawContext& ctx, unsigned int numInstances, base::DrawPass pass)
{
	std::scoped_lock lock(_sceneMutex);
	if (pass == PASS_SCENE) _quantisation.ApplyOverlayAlpha(_quantisation.OverlayAlpha(Timer::GetTime()), _stations);
	_workspace->DrawWorldLocked(ctx, pass, _stations, _performanceGroups.Groups(), {
		.HasSelection = _HasSelection(),
		.QuantisationResetRequested = _quantisationInputResetRequested.load(std::memory_order_acquire) });
}

void Scene::_InitResources(ResourceLib& resourceLib, bool forceInit)
{
	std::scoped_lock lock(_sceneMutex);
	_workspace->InitResourcesLocked(resourceLib, forceInit, _stations);
	ResourceUser::_InitResources(resourceLib, forceInit);
}

void Scene::_ReleaseResources()
{
	{ std::scoped_lock lock(_sceneMutex); for (const auto& station : _stations) station->FinishPresentationMove(); }
	_workspace->ReleaseResources();
	for (const auto& station : _retiredStations) station->ReleaseResources();
	for (auto& station : SnapshotStations()) station->ReleaseResources();
	Drawable::_ReleaseResources();
}

void Scene::AddChild(std::shared_ptr<base::GuiElement> child)
{
	_workspace->AddChild(std::move(child));
	_workspace->InvalidateHover2d();
}

gui::Workspace::InputPresentation Scene::_WorkspaceInputPresentation() const
{
	return { .Config = _userConfig, .SampleRate = _CurrentSampleRate(),
		.Quitting = _isSceneQuitting.load(std::memory_order_acquire), .WriterHeld = _operation.HoldsWriter(),
		.RigSaveDialogOpen = _operation.RigSaveDialogOpen(),
		.QuantisationResetRequested = _quantisationInputResetRequested.load(std::memory_order_acquire),
        .MasterChangeAllowedLocked = [this] { return _operation.Current()==SessionControl::None && !_operation.HoldsWriter() && !_CaptureIsBusyLocked() && _audioEngine->CanPublishLocalMasterTiming(); },
		.Verbose = IsUiVerbose() };
}

void Scene::_UpdateArpContextLocked()
{
	_workspace->Arp().Context(_operation.RigSaveDialogOpen() || _operation.HoldsWriter() ||
		_workspace->PopupOpen() || _workspace->IsEditingText() || _workspace->Editor().IsEditingText(),
		_workspace->Editor().IsEngaged());
}

void Scene::_CompleteWorkspaceInput()
{
	{ std::scoped_lock lock(_sceneMutex); _UpdateArpContextLocked(); }
	_ApplyRemoteTempoPromptDecision();
	auto commands = _workspace->TakeInputCommands();
	if (commands.CancelTakeDitch) _CancelTakeDitch();
	if (commands.CancelStationRemoval) { std::scoped_lock lock(_sceneMutex); if (!_stationManagement.Busy()) _stationManagement.Cancel(); }
	if (commands.MuteAll)
	{
		std::scoped_lock lock(_sceneMutex);
		_performanceGroups.Acknowledge(_audioEngine->GroupMuteReceipt());
		_performanceGroups.SetAllMuted(*commands.MuteAll, _stations,
			[this](auto application) { _PublishGroupMuteApplication(std::move(application)); });
	}
	if (commands.Move)
	{
		std::scoped_lock lock(_sceneMutex);
		_RequestMoveLocked(*commands.Move);
	}
	if (commands.StationControl)
	{
		if (commands.StationControl->Take) _RequestTakeDitch(std::move(*commands.StationControl));
		else _RequestStationControl(std::move(*commands.StationControl));
	}
	if (_soloHeld || _peekHeld) { std::scoped_lock lock(_sceneMutex); _RefreshAuditionLocked(); }
}

ActionResult Scene::OnAction(TouchAction action)
{
	if (!_operation.HoldsWriter() && !_operation.RigSaveDialogOpen() && !_workspace->PopupOpen())
	{
		std::scoped_lock lock(_sceneMutex);
		_UpdateArpContextLocked();
		if (action.State == actions::TouchAction::TOUCH_DOWN) _workspace->Arp().Refresh(_stations);
		if (_workspace->TouchArp(action)) return {true};
	}
	const auto result = _workspace->OnTouch(action, { _sceneMutex, _stations }, _WorkspaceInputPresentation());
	_CompleteWorkspaceInput();
	return result;
}

ActionResult Scene::OnAction(TouchMoveAction action)
{
	const auto result = _workspace->OnMove(action, { _sceneMutex, _stations }, _WorkspaceInputPresentation());
	_CompleteWorkspaceInput();
	return result;
}

void Scene::_RefreshAuditionLocked()
{
	if (!_soloHeld && !_peekHeld)
	{
		if (!_audition) return;
		_audition.reset();
	}
	else
	{
		auto hover = _peekHeld ? _workspace->PeekTargetLocked({ _sceneMutex, _stations }) : nullptr;
		auto mix = PerformanceGroupService::PrepareAudition(_stations, _GroupSelectionDepthLocked(), _peekHeld, hover.get());
		// Bound the two gate passes at adoption. Never publish a partial mix.
		if (mix.Excluded.size() > GroupMuteApplication::MaxTargets)
		{
			_soloHeld = _peekHeld = false;
			_workspace->SetFeedback("Too many targets to audition.");
			_RefreshAuditionLocked();
			return;
		}
		if (_audition && _audition->Targets == mix.Targets && _audition->Excluded == mix.Excluded) return;
		_audition = std::make_shared<const AuditionMix>(std::move(mix));
	}
	_audioEngine->PublishAudition(_audition);
}

void Scene::OnPointerLeave()
{
	std::scoped_lock lock(_sceneMutex);
	_workspace->ClearPointerPick();
	if (_peekHeld) _RefreshAuditionLocked();
}

void Scene::SetHover3d(std::vector<unsigned char> path, Action::Modifiers modifiers, std::optional<utils::Position2d> pointerPosition)
{
	_workspace->SetHover3d(std::move(path), modifiers, pointerPosition, { _sceneMutex, _stations }, _WorkspaceInputPresentation());
	if (_peekHeld) { std::scoped_lock lock(_sceneMutex); _RefreshAuditionLocked(); }
}

void Scene::ApplyDeferredHoverUpdates()
{
	if (_workspace->ApplyDeferredHoverUpdates({ _sceneMutex, _stations }, _WorkspaceInputPresentation()) && _peekHeld)
	{
		std::scoped_lock lock(_sceneMutex);
		_RefreshAuditionLocked();
	}
}

bool Scene::WiringShortcut(bool restore, const vst::IVstPlugin* editor)
{
	if (_operation.RigSaveDialogOpen() || _operation.HoldsWriter() || _workspace->PopupOpen() ||
		_workspace->IsEditingText() || _workspace->Editor().IsEngaged() || _isSceneQuitting.load()) return false;
	std::scoped_lock lock(_sceneMutex);
	_workspace->FlushFxLocked();
	_inputSubsystem->WiringShortcut(restore, editor);
	return true;
}

ActionResult Scene::OnAction(KeyAction action)
{
	_inputSubsystem->ObserveAuditionKey(action);
	const bool freshLearnKey = _workspace->PrepareKeyboard(action, { _sceneMutex, _stations });
	const bool gesture = _workspace->GestureOwnsKey(action);
	bool contextual = gesture || _operation.RigSaveDialogOpen() || _operation.HoldsWriter() ||
		_workspace->PopupOpen() || _workspace->IsEditingText() || _workspace->Editor().IsEngaged();
	bool arpConsumed = false;
	{
		std::scoped_lock lock(_sceneMutex);
		_UpdateArpContextLocked();
		if (action.KeyChar == VK_F10) _workspace->Arp().Refresh(_stations);
		// The accepted Rig can change between teaching-input pumps.
		const bool reserved = action.KeyChar == VK_F10 && IsCameraTriggerKey(VK_F10);
		arpConsumed = !gesture && _workspace->Arp().Key(action, contextual || reserved ||
			(action.KeyChar == VK_F10 && _contextualKeyboard.Suppresses(VK_F10)));
		contextual |= arpConsumed;
	}
	const auto inputRig = _rigCoordinator.Accepted();
	const bool admissionOpen = !_isSceneQuitting.load(std::memory_order_acquire) && inputRig &&
		_inputSubsystem->TryAcceptUiRigTriggerInput(inputRig->Revision);
	// Complete older physical releases before a fresh press can be admitted.
	// Observation follows this flush, so a current ordinary UP is queued once by
	// normal dispatch below; contextual/suppressed releases use the exact receipt.
	if (admissionOpen) _manualRouting.RunNormal(inputRig->Revision, [&] { _contextualKeyboard.Flush(*inputRig, action); });
	const bool wire = !contextual && action.KeyChar == 'W' && action.KeyActionType == KeyAction::KEY_DOWN &&
		(action.Modifiers == Action::MODIFIER_CTRL || action.Modifiers == (Action::MODIFIER_CTRL | Action::MODIFIER_ALT)) &&
		!(GetKeyState(VK_RMENU) & 0x8000);
	contextual |= wire; // Retain ownership of repeats and W-up after Ctrl is released.
	const bool suppressedKey = _contextualKeyboard.Observe(action, contextual, admissionOpen);
	if (admissionOpen && (contextual || suppressedKey))
		_manualRouting.RunNormal(inputRig->Revision, [&] { _contextualKeyboard.Flush(*inputRig, action); });
	static const std::string EmptyDevice;
	const auto keyState = action.KeyActionType == KeyAction::KEY_DOWN ? 1u : 0u;
	const auto time = std::chrono::duration_cast<std::chrono::microseconds>(action.GetActionTime().time_since_epoch()).count();
	const ManualTriggerRouting::PhysicalEdge keyEdge{TRIGGER_KEY, action.KeyChar, keyState,
		action.KeyChar, EmptyDevice, time, {}};
	const ManualTriggerRouting::NormalDispatch contextualRelease = contextual || suppressedKey ?
		ManualTriggerRouting::NormalDispatch{[](auto*) {}} : ManualTriggerRouting::NormalDispatch{};
	const bool manualRelease = inputRig &&
		_manualRouting.Route(inputRig->Revision, TRIGGER_INPUT_UI, keyEdge, false, admissionOpen, contextualRelease);
	// An admitted hold owns its release even after a modal or rig change.
	if (action.KeyActionType == KeyAction::KEY_UP &&
		((action.KeyChar == VK_F11 && _soloHeld) || (action.KeyChar == VK_F12 && _peekHeld)))
	{
		std::scoped_lock lock(_sceneMutex);
		(action.KeyChar == VK_F11 ? _soloHeld : _peekHeld) = false;
		_RefreshAuditionLocked();
		return {true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {}};
	}
	if (arpConsumed || (manualRelease && !contextual)) return {true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {}};
	if (_workspace->OwnsBackgroundClick() && action.KeyActionType == KeyAction::KEY_DOWN && action.KeyChar == 27u)
	{
		_workspace->CancelBackgroundClick({ _sceneMutex, _stations });
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	// A consumed physical press keeps its release even when focus changes.
	if (_performanceGroups.ConsumeRelease(action)) return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	if (_operation.RigSaveDialogOpen() || _operation.HoldsWriter() || _workspace->PopupOpen() || _workspace->IsEditingText() || _workspace->Editor().IsEngaged())
		_performanceGroups.BlockContextualPress(action);
	if (_isSceneQuitting.load(std::memory_order_acquire)) return ActionResult::NoAction();
	action.SetUserConfig(_userConfig);
	action.SetAudioParams(_audioEngine->GetStreamParams());

	if (contextual && action.KeyActionType == KeyAction::KEY_UP)
	{
		// These shortcut owners admitted their holds before a modal/text context.
		// Cleanup is explicit and never invokes ordinary trigger matching.
		std::scoped_lock lock(_sceneMutex);
		if (action.KeyChar == VK_INSERT)
		{
			_workspace->FlushFxLocked();
			_inputSubsystem->HandleAutomationKey(action, _stations, {}, {});
		}
		if (action.KeyChar == VK_PRIOR || action.KeyChar == VK_NEXT) _inputSubsystem->HandleChannelOverrideKey(action, _stations);
		if ((action.KeyChar == 192u || action.KeyChar == 96u) && _workspace->Hud()) _workspace->Hud()->SetCableRevealHeld(false);
	}
	if (wire && !suppressedKey)
	{
		if (freshLearnKey) WiringShortcut((action.Modifiers & Action::MODIFIER_ALT) != 0);
		return { true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
	}
	const auto result = _workspace->OnKeyboard(action, { _sceneMutex, _stations }, _WorkspaceInputPresentation(),
		contextual, suppressedKey, freshLearnKey,
		[this, &keyEdge, contextual, suppressedKey](gui::Workspace::KeyboardCommand command, const KeyAction& key, bool groupsEnabled) {
			return _HandleKeyboardCommand(command, key, keyEdge, groupsEnabled, contextual, suppressedKey);
		});
	_CompleteWorkspaceInput();
	return result;
}

std::optional<ActionResult> Scene::_HandleKeyboardCommand(gui::Workspace::KeyboardCommand command, const KeyAction& action,
	const ManualTriggerRouting::PhysicalEdge& keyEdge, bool groupsEnabled, bool contextual, bool suppressedKey)
{
	if (command == gui::Workspace::KeyboardCommand::TapTempo) { _HandleTapTempo(action.GetActionTime()); return std::nullopt; }
	if (command == gui::Workspace::KeyboardCommand::ObserveTriggerLearnKey)
	{
		_inputSubsystem->ObserveTriggerLearnKey(action.KeyChar);
		return std::nullopt;
	}

	if (auto overrideRes = _inputSubsystem->HandleChannelOverrideKey(action, SnapshotStations());
		overrideRes.IsEaten)
	{
		_workspace->Settings().RefreshChannelPresentation(_inputSubsystem->ForcedChannelOverride());
		return overrideRes;
	}

	if (groupsEnabled && !contextual && !suppressedKey && action.KeyActionType == KeyAction::KEY_DOWN &&
		(action.KeyChar == VK_F11 || action.KeyChar == VK_F12) && !IsCameraTriggerKey(action.KeyChar))
	{
		std::scoped_lock lock(_sceneMutex);
		(action.KeyChar == VK_F11 ? _soloHeld : _peekHeld) = true;
		return ActionResult{true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {}};
	}

	if (groupsEnabled)
	{
		std::scoped_lock lock(_sceneMutex);
		_performanceGroups.Acknowledge(_audioEngine->GroupMuteReceipt());
		_workspace->Editor().SelectionCommittedLocked({});
		if (_performanceGroups.HandleKey(action, _stations, _GroupSelectionDepthLocked(),
			[this](auto application) { _PublishGroupMuteApplication(std::move(application)); }))
		{
			_workspace->Editor().SelectionCommittedLocked({});
			if (_workspace->SelectionPanel()) _workspace->SelectionPanel()->RefreshPerformanceGroups(_performanceGroups.Groups());
			return ActionResult{ true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {} };
		}
	}

	// Ctrl+S saves a numbered session; Ctrl+Shift+S chooses its directory.
	if ((83 == action.KeyChar)
		&& (actions::KeyAction::KEY_UP == action.KeyActionType)
		&& (Action::MODIFIER_CTRL & action.Modifiers))
	{
		{ std::scoped_lock lock(_sceneMutex); _workspace->FlushFxLocked(); }
		_operation.RequestSave((action.Modifiers & Action::MODIFIER_SHIFT) != 0, false, _ControlEffects());
		return ActionResult::NoAction();
	}

	// Insert and Ctrl+Shift+X/[/] retain recording, delete and lane navigation.
	{
		auto hovered = _ChildFromPath(_workspace->CurrentHover());
		auto hoveredTake = std::dynamic_pointer_cast<LoopTake>(hovered);
		std::scoped_lock lock(_sceneMutex);
		if (action.KeyChar == 45u) _workspace->FlushFxLocked();
		auto automationRes = _inputSubsystem->HandleAutomationKey(action,
			_stations,
			_workspace->CurrentHover(),
			hoveredTake);
		if (automationRes.IsEaten)
			return automationRes;
	}

	auto result = ActionResult::NoAction();
	const auto inputRig = _rigCoordinator.Accepted();
	if (!contextual && !suppressedKey && inputRig && _inputSubsystem->TryAcceptUiRigTriggerInput(inputRig->Revision))
	{
		const auto normal = [&](std::vector<ManualTriggerRouting::NormalDestination>* recipients)
		{
			for (const auto& trigger : inputRig->InputDispatch.KeyboardTriggers)
			{
				if (!trigger) continue;
				std::optional<KeyboardTriggerReceipt> admitted, released;
				auto response = trigger->QueueInputEvent(TRIGGER_INPUT_UI, inputRig->Revision,
					keyEdge.Source, keyEdge.Value, keyEdge.State, action, keyEdge.Device, keyEdge.TimeUsec, {}, &admitted, &released);
				if (released) _contextualKeyboard.Retire(trigger, *released);
				if (admitted)
				{
					if (recipients) recipients->push_back({trigger, *admitted});
					const auto runtime = std::find_if(inputRig->Triggers.begin(), inputRig->Triggers.end(),
						[&](const auto& entry) { return entry.Instance == trigger; });
					if (runtime != inputRig->Triggers.end()) _contextualKeyboard.Record(*inputRig, *runtime, *admitted);
				}
				if (response.IsEaten) result = std::move(response);
			}
		};
		if (_manualRouting.Route(inputRig->Revision, TRIGGER_INPUT_UI, keyEdge, true, true, normal))
			result = {true, {}, {}, ACTIONRESULT_DEFAULT, nullptr, {}};
	}

	if (result.IsEaten) return result;
	return std::nullopt;

}

void Scene::SetRelativePointerHost(std::function<bool(int, utils::Position2d)> begin,
	std::function<void(int)> end, std::function<float()> logicalPixelScale)
{
	_workspace->SetRelativePointerHost(std::move(begin), std::move(end), std::move(logicalPixelScale),
		{ _sceneMutex, _stations }, _WorkspaceInputPresentation());
}

SessionControl::Effects Scene::_ControlEffects()
{
	return {
		[this] {
			const bool captureBusy = _CaptureIsBusy(), hasTakes = _SessionHasTakes();
			std::scoped_lock lock(_sceneMutex);
			const bool saveRackBusy = std::ranges::any_of(_stations, [](const auto& station) {
				return station && !station->IsRemote() && station->LiveRacks().HasPendingRackWorkForSave();
			});
			return SessionControl::Eligibility{captureBusy, hasTakes,
				_stationManagement.Busy() || _operation.RigSaveInProgress() || _operation.RigSaveDialogOpen(), saveRackBusy,
				_performanceGroups.MuteMarqueeActive()};
		},
		[this](const SessionControl::RuntimeAvailability& update) { _ApplyRuntimeAvailabilityLocked(update); },
		[this](std::shared_ptr<const io::IoSessionExporter::PreparedDestination> destination,
			const audio::AudioStreamParams& actual, io::IoSessionExporter::ExportResult& result) {
			bool restorationReady = true;
			bool cancelledPreview = false;
			{
				std::scoped_lock lock(_sceneMutex);
				_inputSubsystem->Knobs().Drain();
				if (_performanceGroups.MuteMarqueeActive())
				{
					cancelledPreview = true;
					restorationReady = _performanceGroups.CancelMuteMarquee(_stations,
						[this](auto application) { _PublishGroupMuteApplication(std::move(application)); });
				}
				restorationReady &= !_performanceGroups.MuteMarqueeActive();
			}
			if (!restorationReady || (cancelledPreview && !_audioEngine->ApplyPendingRigWhileQuiescent()))
			{
				result.Error = "Finish restoring mute preview before saving";
				return io::IoSessionExporter::Publication{};
			}
			return io::IoSessionExporter::CaptureForPublication(_stations, AcceptedRigSnapshot(), _quantisation,
				_globalMidiQuantState, _transportOffsetLoopFrac, _userConfig, actual, _audioEngine.get(), _sceneMutex,
				std::move(destination), &_performanceGroups.Groups(), result);
		},
		[this](SessionResetMode mode) { _ResetSessionWhileQuiescent(mode); },
		[this](unsigned int frequency) {
			return io::ProjectCapture::Capture(_stations, _sceneMutex, _quantisation, *_audioEngine, frequency ? frequency : _userConfig.Audio.SampleRate,
				[this] {
					if (_CaptureIsBusyLocked() || _performanceGroups.MuteMarqueeActive()) return true;
					std::scoped_lock jobs(_jobMutex);
					return !_jobList.empty();
				});
		},
		[this] {
			std::scoped_lock lock(_sceneMutex);
			for (const auto& station : _stations)
				if (station && !station->IsRemote())
					for (const auto& take : station->GetLoopTakes())
						if (take && take->HasCompletedTimingMaterial()) return true;
			return false;
		},
		[this](std::string message) {
			return ChooseRuntimeDialog("Export to REAPER?", std::move(message), {{"Cancel", 0u}, {"Export", 1u}});
		}
	};
}

void Scene::_ApplyRuntimeAvailabilityLocked(const SessionControl::RuntimeAvailability& update)
{
	if (const auto runtime = _rigCoordinator.RefreshRuntimeAvailability(update.Inputs, update.Midi, update.Serial, update.ConfirmedGeneratedAudio))
	{
		_audioEngine->PublishPendingRigSnapshot(runtime);
		if (update.ApplyWhileQuiescent) _audioEngine->ApplyPendingRigWhileQuiescent();
		_manualRouting.PublishRig(runtime);
		_inputSubsystem->PublishRigInputDispatch(runtime);
		if (update.OpenInput) _inputSubsystem->OpenRigTriggerInput(runtime->Revision);
		if (update.Present && _workspace->Hud()) _workspace->Hud()->PublishRoutingConfig(update.Inputs, update.Midi, runtime);
	}
	if (update.PreviousSampleRate && *update.PreviousSampleRate != _audioEngine->GetStreamParams().SampleRate)
	{
		_quantisation.Clear(true); _quantisation.Set(0u, Timer::QUANTISE_OFF);
		_quantisation.SetGlobalPhaseOffsetSamps(0, _stations);
		for (const auto& station : _stations) if (station) station->SetStationPhaseOffsetSamps(0);
		_transportOffsetLoopFrac = 0.0; _audioEngine->PublishLocalTransportOffsetLoopFrac(0.0);
		_ApplyNinjamTimingUpdate(_networkService->ResetTempoSyncOnDisconnect());
	}
}

bool Scene::_RequestSettingsPage(SettingsPage current, SettingsPage requested)
{
	if (current != SettingsPage::Audio || current == requested) return true;
	if (_audioLeavePage) return false;
	_workspace->MainPanel()->FinalizePageSettings(SettingsPage::Audio);
	const auto& settings = _workspace->Settings();
	if (!settings.AudioDraftChanged() && !_operation.AudioApplyPending()) return true;
	_audioLeavePage = requested;
	if (!_operation.AudioApplyPending())
	{
		const bool valid = settings.AudioDraftComplete();
		std::vector<GuiPopupAction> choices{{"Stay", 0u}, {"Revert", 1u}};
		if (valid) choices.push_back({"Apply", 2u});
		_audioLeaveChoice = ChooseRuntimeDialog("Audio settings",
			valid ? "Apply your audio changes before switching tabs?" :
				"Manual latency needs a valid sample count. Stay to finish editing or revert your changes.",
			std::move(choices));
	}
	return false;
}

void Scene::_ApplyAudioSettings()
{
	if (_operation.AudioApplyPending()) return;
	_workspace->MainPanel()->FinalizePageSettings(SettingsPage::Audio);
	auto& settings = _workspace->Settings();
	if (!settings.AudioDraftChanged() || !settings.AudioDraftComplete()) return;
	_operation.SubmitAudio(settings.AudioDraft(), settings.AudioDraftRevision());
	settings.RefreshAudioApply(true);
}

void Scene::_PumpAudioSettings()
{
	if (!_audioLeavePage) return;
	auto& settings = _workspace->Settings();
	if (_audioLeaveChoice)
	{
		if (!_audioLeaveChoice->has_value()) return;
		const auto choice = **_audioLeaveChoice;
		_audioLeaveChoice.reset();
		if (choice == 1u)
		{
			settings.RevertAudioDraft();
			_operation.InvalidateDevicePages();
		}
		else if (choice == 2u) _ApplyAudioSettings();
		else { _audioLeavePage.reset(); return; }
	}
	// Only leave after acceptance. A rejected request keeps the draft editable.
	if (_operation.AudioApplyPending()) return;
	const auto page = *_audioLeavePage;
	_audioLeavePage.reset();
	if (!settings.AudioDraftChanged()) _workspace->MainPanel()->SetPage(page);
}

void Scene::PumpDeviceAndFileControls()
{
	const bool quitting = _isSceneQuitting.load(std::memory_order_acquire);
	if (!quitting) _PumpAudioSettings();
	_operation.PumpOnWindow({ _sceneMutex, _stations }, _ControlEffects(), quitting);
	auto presentation = _operation.TakePresentation();
	if (!quitting && presentation.AudioAccepted) _ReportProgramRacks();
	_workspace->ApplyControlPresentation(std::move(presentation), ActionReceiver::shared_from_this());
	_workspace->Settings().RefreshAudioApply(_operation.AudioApplyPending());
}

void Scene::_PumpSourceLossRecovery()
{
	std::scoped_lock lock(_sceneMutex);
	_operation.RecoverSourcesLocked({ _sceneMutex, _stations }, _stationManagement.Busy(), _isSceneQuitting.load(std::memory_order_acquire));
}

void Scene::InitAudio(bool generatedRig, const audio::AsioInventory* inventory, bool exactSelection,
	audio::AudioHost::InitialPlayback playback)
{
	{
		std::scoped_lock lifecycle(_operation.LifecycleMutex());
		_InitAudioWithLifecycle(generatedRig, inventory, exactSelection, playback);
	}
	// Page finalization may reenter Scene; flush owned presentation after lifecycle release.
	_workspace->ApplyControlPresentation(_operation.TakePresentation(), ActionReceiver::shared_from_this());
}

void Scene::_InitAudioWithLifecycle(bool generatedRig, const audio::AsioInventory* inventory, bool exactSelection,
	audio::AudioHost::InitialPlayback playback, bool loadedSession)
{
	const bool applied = _operation.InitAudio(_networkService->GetController(), _quantisation.Clock(), generatedRig,
		inventory, exactSelection, {_sceneMutex, _stations}, _ControlEffects(), playback);
	_ReportProgramRacks();
	if (loadedSession && !_audioEngine->GetStreamParams().SampleRate) _operation.RequireExplicitAudioRecovery();
	if (!applied) return;
	CommitChanges(false); // Group SDK calls run at the next UI commit after lifecycle release.
	_PumpSourceLossRecovery();
}

void Scene::_ReportProgramRacks()
{
	// Window owner only. A mono device suspends a healthy stereo graph,
	// whereas a rejected graph stays parked until the user repairs it.
	const auto stream = _audioEngine->GetStreamParams();
	const auto issue = [&](const audio::ProgramFx& bus) -> std::string {
		if (!bus.ParkedReason.empty()) return "Saved rack bypassed and retained. " + bus.ParkedReason;
		if (stream.SampleRate && stream.NumOutputChannels < 2 && !bus.Configuration.Slots.empty())
			return "Rack suspended. Stereo output required.";
		return {};
	};
	std::string fxIssue, masterIssue;
	{
		std::scoped_lock lock(_sceneMutex);
		fxIssue = issue(_audioEngine->Fx);
		masterIssue = issue(_audioEngine->Master);
	}
	const bool fx = !fxIssue.empty(), master = !masterIssue.empty();
	if (fx) std::cout << "[Audio][FX A] " << fxIssue << std::endl;
	if (master) std::cout << "[Audio][Master] " << masterIssue << std::endl;
	if (fx || master)
		_workspace->SetSessionLoadStatus(!fx ? "Master rack bypassed" :
			!master ? "FX A rack bypassed" : "FX A and Master bypassed");
	else _workspace->SetSessionLoadStatus({});
}

bool Scene::ActivatePreparedSession(audio::AudioHost::InitialPlayback playback,
	const audio::AudioStreamParams& previousStream, bool previousTeardownConfirmed, bool requestedPlayback)
{
	assert(_activationDeferred);
	using Playback = audio::AudioHost::InitialPlayback;
	const auto rig = _rigCoordinator.Accepted();
	if (_isSceneQuitting.load(std::memory_order_acquire) || _operation.IsReplacing() || !rig) return false;
	{
		_operation.AcquireSessionActivationWriter();
		struct ReleaseWriter
		{
			SessionControl& Control;
			~ReleaseWriter() { Control.ReleaseWriter(); }
		} release{_operation};
		// The committed Scene needs its job owner before the driver can run.
		try { _StartJob(std::move(_deferredJobStart)); }
		catch (const std::exception& error)
		{
			std::cout << "[LOAD] Could not start the session job: " << error.what() << std::endl;
			return false;
		}
		// Use negotiated hardware from a running or paused outgoing scene without
		// replacing the accepted rig's preferred settings.
		if (playback != Playback::Offline && previousStream.SampleRate)
			_audioEngine->SelectRetainedStream(previousStream);
		if (!previousTeardownConfirmed) playback = Playback::Offline;
		_InitAudioWithLifecycle(false, nullptr, true,
			playback == Playback::Playing ? Playback::Paused : playback, true);
		if (!previousTeardownConfirmed) _audioEngine->BlockAudioAfterUnconfirmedTeardown();
		if (playback == Playback::Offline) _operation.SetOfflineLoadPlaybackIntent(requestedPlayback);
		if (playback == Playback::Playing) _operation.StartPreparedSessionAudio({_sceneMutex, _stations}, _ControlEffects());
		_activationDeferred = false;
	}
	_workspace->ApplyControlPresentation(_operation.TakePresentation(), ActionReceiver::shared_from_this());
	return !_operation.IsReplacing();
}

void Scene::FinishSessionLoad(bool replaced, const std::string& error) { _operation.FinishSessionLoad(replaced, error,
{
	_sceneMutex, _stations });
}

void Scene::_SetNinjamMetronomeSession(bool connected)
{
	if (_metronomeInNinjam == connected) return;
	_metronomeInNinjam = connected;
	if (connected)
		_localMetronomeEnabled = _audioEngine->NinjamMetronomeEnabled();
	const bool enabled = connected || _localMetronomeEnabled;
	_audioEngine->SetNinjamMetronomeEnabled(enabled);
	_workspace->Settings().Metronome()->SetToggleState(
		enabled ? gui::GuiToggleParams::TOGGLE_ON : gui::GuiToggleParams::TOGGLE_OFF, true);
}
