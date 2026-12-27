#pragma once

#include "SessionControls.h"
#include <atomic>
#include <functional>
#include <future>
#include <unordered_map>
#include <vector>
#include <utility>
#include "DeviceSelectionSchedule.h"
#include "RigCoordinator.h"
#include "../io/IoInputSubsystem.h"
#include "../io/IoSessionExporter.h"
#include "../io/ProjectExporter.h"
#include "../midi/MidiRefreshPolicy.h"
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include "../audio/AudioHost.h"

namespace io { class IoInputSubsystem; }

namespace engine
{
	// Non-audio session control: one admission/writer protocol spans schedule,
	// drain, hardware/file effects and restoration. Scene retains structural
	// eligibility, accepted publication/timing effects and top-level teardown.
	class SessionControl : public SessionControls
	{
	public:
		enum Kind { None, Audio, Midi, SavePreparing, Save, ExportReaper, PublishingReaper, LoadPicking, LoadPreflight, Load,
			ResetSession, AudioRefresh, AudioRescan, AudioReset };
		struct AudioRestoration { bool Success; bool AdmissionRestored; };
		Kind Current() const { return _kind; }
		std::uint64_t Identity() const { return _identity; }
		// Job/startup/teardown callers retain their existing lock scopes.
		std::mutex& LifecycleMutex() { return _lifecycleMutex; }
		bool HoldsWriter() const { return _writer.owns_lock(); }
		void AcquireSessionActivationWriter() { _writer = std::unique_lock(_lifecycleMutex); }
		bool SavePublishing() const noexcept { return _savePublication.valid(); }
		bool SessionLoadPending() const noexcept { return Current() == LoadPreflight || Current() == Load; }
		std::optional<std::uint64_t> LoadPreflightIdentity() const noexcept
		{ return Current() == LoadPreflight && !IsReplacing() ? std::optional{Identity()} : std::nullopt; }
		void ReleaseWriter() { if (_writer.owns_lock()) _writer.unlock(); }
		bool AdmissionPending() const { return _admissionPending.load(std::memory_order_acquire); }
		bool InputClosed() const { return _inputClosed; }
		// Caller resumes MIDI dispatch and applies hierarchy/notice effects first.

		struct StationAccess
		{
			std::mutex& Mutex;
			const std::vector<std::shared_ptr<Station>>& Stations;
			std::vector<std::shared_ptr<Station>> Snapshot() const { std::scoped_lock lock(Mutex); return Stations; }
		};
		struct Eligibility { bool CaptureBusy, HasTakes, StructuralBusy; bool SaveRackBusy = false, MutePreview = false; };
		struct RuntimeAvailability
		{
			unsigned int Inputs;
			std::vector<std::string> Midi, Serial;
			bool ApplyWhileQuiescent = false, OpenInput = true, Present = true;
			std::optional<unsigned int> PreviousSampleRate;
			std::optional<io::UserConfig::AudioSettings> ConfirmedGeneratedAudio;
		};
		struct Effects
		{
			// Eligibility/export run outside Scene lock; runtime application holds it.
			// These synchronous effects never retain borrowed values or callbacks.
			std::function<Eligibility()> CheckEligibility;
			std::function<void(const RuntimeAvailability&)> ApplyRuntimeAvailabilityLocked;
			std::function<io::IoSessionExporter::Publication(std::shared_ptr<const io::IoSessionExporter::PreparedDestination>,
				const audio::AudioStreamParams&, io::IoSessionExporter::ExportResult&)> CaptureSession;
			std::function<void(SessionResetMode)> ResetSessionWhileQuiescent;
			std::function<io::ProjectSnapshot(unsigned int)> CaptureProject;
			std::function<bool()> HasCompletedLocal;
			std::function<std::shared_ptr<std::optional<unsigned int>>(std::string)> AskReaperExport;
		};
		template<class T> struct Candidate { T Value; std::uint64_t Revision = 0u; };
		struct Notice { std::string Title, Message; };
		struct MidiState;
		struct Presentation
		{
			std::uint64_t SceneId = 0u, OperationId = 0u;
			bool SessionEnabled = false, DefaultEnabled = false, PagesChanged = true;
			bool AudioPaused = false, AudioPauseEnabled = false;
			bool RecordingCanStop = false, RecordingEnabled = false, RecordingModeEditable = false;
			audio::OutputRecordingMode RecordingMode = audio::OutputRecordingMode::AllDeviceChannels;
			unsigned int RecordingAdcChannels = 0u, RecordingDacChannels = 0u;
			std::string RecordingStatus;
			std::string DeviceStatus, ActiveAudioStatus, FileStatus;
			std::optional<audio::AudioStreamParams> ActiveAudio;
			audio::AsioInventory Inventory;
			std::unordered_map<std::string, std::vector<unsigned int>> AcceptedBufferSizes;
			std::optional<Candidate<io::UserConfig::AudioSettings>> AudioAccepted;
			std::optional<Candidate<std::vector<io::UserConfig::MidiSettings>>> MidiAccepted;
			std::vector<Notice> Notices;
			std::shared_ptr<const MidiState> Midi;
		};
		using RigSaveMode = SessionControls::RigSaveMode;
		void BindEffects(Effects effects) { _effects = std::move(effects); }
		void RequestSessionLoad(std::wstring path) override { RequestSessionLoad(std::move(path), _effects); }
		void PickSessionForLoad() override { PickSessionForLoad(_effects); }
		bool BeginLoadDecision() override;
		void FinishLoadDecision(LoadDecision choice) override;
		bool ConsumeSavedLoadContinuation() override { return std::exchange(_loadPickerAfterSave, false); }
		midi::MidiConnectionResult GetMidiConnectionResult() const override { return MidiSnapshot()->Connection; }
		void Bind(audio::AudioHost& audio, io::IoInputSubsystem& input, RigCoordinator& rig, io::UserConfig& config, std::uint64_t sceneIdentity);
		void InitializeCandidates(io::UserConfig::AudioSettings audio, std::vector<io::UserConfig::MidiSettings> midi)
		{ _submittedAudio.Value = std::move(audio); _submittedMidi.Value = std::move(midi); }
		void SubmitAudio(io::UserConfig::AudioSettings value, std::uint64_t revision, DeviceSelectionSchedule::Edit edit)
		{ _audioDraftComplete = true; _submittedAudio = {std::move(value), revision}; _audioSchedule.Changed(edit); _devicePageDirty |= edit == DeviceSelectionSchedule::Edit::Device; }
		void HoldIncompleteAudioDraft(std::uint64_t revision);
		void SubmitMidi(std::vector<io::UserConfig::MidiSettings> value, std::uint64_t revision)
		{ _submittedMidi = {std::move(value), revision}; _midiDraftPending = true; }
		void RequestMidiRefresh() noexcept override { _midiRefreshRequested.store(true, std::memory_order_release); }
		void RequestAudioRefresh() noexcept override { _audioRefreshRequested.store(true, std::memory_order_release); _audioChangeHintRequested.store(true, std::memory_order_release); }
		void RefreshAudioFromWindow() noexcept { _manualAudioRefresh = true; RequestAudioRefresh(); }
		void RefreshMidiFromWindow() noexcept { _devicePageDirty = true; RequestMidiRefresh(); }
		void PumpOnWindow(StationAccess access, const Effects& effects, bool quitting);
		void PumpOnJob(StationAccess access, const Effects& effects, bool quitting);
		void RecoverSourcesLocked(StationAccess access, bool membershipBusy, bool quitting);
		void PumpMidi(StationAccess access);
		void PumpSerial(StationAccess access);
		void ConfirmMidiConnectionChange(const midi::MidiConnectionResult& previous, const midi::MidiConnectionResult& refreshed,
			const std::vector<std::string>& connectedIds, StationAccess access);
		// Caller holds LifecycleMutex through the conditional Scene commit/recovery tail.
		bool InitAudio(const std::shared_ptr<ninjam::NinjamController>& ninjam, const std::shared_ptr<utils::Timer>& clock,
			bool generatedRig, const audio::AsioInventory* inventory, bool exactSelection, StationAccess access, const Effects& effects,
			audio::AudioHost::InitialPlayback playback = audio::AudioHost::InitialPlayback::Playing);
		void CloseMidi();
		void CloseAudio() override;
		void ToggleAudioPause(StationAccess access, const Effects& effects);
		void StartPreparedSessionAudio(StationAccess access, const Effects& effects);
		void SetOutputRecording(bool start);
		void SetOutputRecordingMode(audio::OutputRecordingMode mode);
		void TransferOutputRecordingTo(SessionControl& successor) noexcept;
		void SetMidiInputInventory(midi::MidiInputInventory inventory) override { _midiInputInventory = std::move(inventory); }
		void SetHardwarePreferenceSaver(std::function<bool(const io::RigFile&)> saver) { _saveHardwarePreferences = std::move(saver); }
		bool SaveHardwarePreferences(const io::RigFile& rig) const { return _saveHardwarePreferences && _saveHardwarePreferences(rig); }
		void RequestReset(const Effects& effects,SessionResetMode mode=SessionResetMode::PreserveStationVsts);
		void ClearJamDestination() { _currentJamPath.clear(); _sessionSaveFolder.clear(); }
		void RequestReaperExport(const Effects& effects);
		void RequestSave(bool chooseFolder, bool asDefault, const Effects& effects);
		void PickSessionForLoad(const Effects& effects);
		void RequestSessionLoad(std::wstring path, const Effects& effects);
		std::wstring TakeSessionLoadPreflightPath() override;
		bool AdmitPreparedSessionLoad(std::wstring path, std::shared_ptr<const RigSnapshot> rig, const Effects& effects);
		std::wstring TakeReadySessionLoad() override;
		audio::AudioHost::InitialPlayback PlaybackForSessionLoad() const;
		bool RequestedPlaybackForSessionLoad() const noexcept
		{ return _playbackRequested.load(std::memory_order_acquire); }
		void SetOfflineLoadPlaybackIntent(bool requested) noexcept
		{ _playbackRequested.store(requested, std::memory_order_release); }
		void RequireExplicitAudioRecovery() noexcept
		{ _explicitAudioRecovery.store(true, std::memory_order_release); }
		void FinishSessionLoad(bool replaced, const std::string& error, StationAccess access);
		bool FinishOperation(std::string* restorationError, StationAccess access, bool reportInFileStatus = true);
		void CompleteSessionSave(bool success, const std::wstring& path, const std::string& error, std::wstring folder,
			bool asDefault, std::optional<DefaultJamWriteResult> defaultWrite = std::nullopt);
		const std::wstring& SessionSaveFolder() const noexcept { return _sessionSaveFolder; }
		void ReportFileStatus(const std::string& status);
		void ReportFileOutcome(const std::string& status) override;
		void SetSessionSaveFolder(std::wstring folder) override { _sessionSaveFolder = std::move(folder); }
		void SetDefaultJamSaver(std::wstring path, DefaultJamSaver saver, DefaultJamApplied applied = {}) override
		{
			_defaultJamPath = std::move(path);
			_defaultJamSaver = std::move(saver);
			_defaultJamApplied = std::move(applied);
		}
		void SetCurrentJamPath(std::wstring path) override { _currentJamPath = std::move(path); }
		const std::wstring& CurrentJamPath() const noexcept override { return _currentJamPath; }
		bool ConsumePanelLoadRequest() override { return std::exchange(_panelLoadRequested, false); }
		void RequestPanelLoad() { if (Current() == None) _panelLoadRequested = true; }
		bool IsReplacing() const noexcept { return _sessionReplacing.load(std::memory_order_acquire); }
		void BeginReplacement() noexcept { _sessionReplacing.store(true, std::memory_order_release); }
		void CloseSourceRecoveryGateLocked() noexcept { _sourceLossRecoveryGateClosed = true; }
		bool SourceRecoveryGateClosed() const noexcept { return _sourceLossRecoveryGateClosed; }
		bool RigSaveInProgress() const noexcept { return _rigSaveInProgress; }
		bool RigSaveDialogOpen() const noexcept { return _rigSaveDialogOpen; }
		void RequestRigSave(RigSaveMode mode) { _rigSaveMode = mode; _rigSaveRequested = true; }
		bool TakeRigSaveRequest() { return std::exchange(_rigSaveRequested, false); }
		RigSaveMode RequestedRigSaveMode() const noexcept override { return _rigSaveMode; }
		void BeginExplicitRigSaveLocked() { _rigSaveInProgress = true; }
		void SetRigSaveDialogOpenLocked(bool open);
		void QueueExplicitRigSaveLocked(std::function<void()> work) { _rigSaveInProgress = true; _explicitRigSaveJob = std::move(work); }
		std::function<void()> TakeExplicitRigSaveLocked() { return std::exchange(_explicitRigSaveJob, {}); }
		void FinishExplicitRigSaveLocked() { _rigSaveInProgress = false; }
		Presentation TakePresentation();
		const audio::AsioInventory& DeviceInventory() const noexcept { return _deviceInventory; }
		struct MidiState
		{
			midi::MidiConnectionResult Connection;
			std::vector<std::string> ConnectedIds;
			// Collected under _midiLifecycleMutex with MIDI setup; immutable after
			// publication, so availability readers never touch mutable serial ports.
			std::vector<std::string> ConnectedSerialIds;
		};
		std::shared_ptr<const MidiState> MidiSnapshot() const { return _midiState.load(std::memory_order_acquire); }

	private:
		friend class SourceLossIntegrationTestAccess;
		friend class OutputRecordingLifecycleTestAccess;
		Effects _effects; // Bound once by Scene; synchronous callbacks never outlive it.
		void Begin(Kind kind) { _kind = kind; }
		bool _RecordingStartAllowed(const audio::AudioStreamParams& actual) const;
		void _PumpOutputRecording(const audio::AudioStreamParams& actual);
		void NextIdentity() { ++_identity; }
		void RequestBoundary(io::IoInputSubsystem& input, std::uint64_t revision);
		bool TryAcquireBoundary(io::IoInputSubsystem& input);
		bool PauseAudio(audio::AudioHost& audio, std::string& error);
		bool _InitInputs(bool generatedRig, bool refreshMidiOnly = false);
		bool _ResumePausedAudio(audio::AudioHost::QuiescenceState& state, StationAccess access, std::string& error);
		AudioRestoration RestoreAudio(audio::AudioHost& audio, std::string& error);
		bool PlaybackRequested() const noexcept
		{ return _playbackRequested.load(std::memory_order_acquire) && !IsReplacing(); }
		void RestoreRunningAudio() { _pause.WasRunning = _pause.AdmissionWasOpen = true; }
		bool LoadReady() const { return _loadReady; }
		void MarkLoadReady() { _loadReady = true; }
		void Finish(io::IoInputSubsystem& input, std::optional<std::uint64_t> acceptedRevision);
		void FinishReplacement();

		std::optional<midi::MidiInputInventory> _midiInputInventory;
		std::atomic<std::shared_ptr<const MidiState>> _midiState = std::make_shared<const MidiState>();
		// UI publishes complete desired set; job exchanges/accepts it and publishes completion.
		struct MidiDeviceRequest
		{
			std::uint64_t SceneId = 0u, OperationId = 0u, DraftRevision = 0u;
			std::vector<io::UserConfig::MidiSettings> Desired;
		};
		struct MidiDeviceCompletion
		{
			std::uint64_t SceneId = 0u, OperationId = 0u, DraftRevision = 0u;
			std::string Status;
			bool Accepted = false, PreferencesSaved = false;
			std::vector<io::UserConfig::MidiSettings> Desired;
		};
		std::atomic<std::shared_ptr<const MidiDeviceRequest>> _pendingMidiDeviceRequest;
		std::atomic<std::shared_ptr<const MidiDeviceCompletion>> _completedMidiDeviceRequest;
		std::atomic<bool> _sessionReplacing{ false }; // UI writes; job reads; dies after join.
		std::function<bool(const io::RigFile&)> _saveHardwarePreferences; // Immutable callback, serialized lifecycle callers; Scene bounds lifetime.
		// Submitted candidates, schedule, presentation and file paths are window-owned.
		DeviceSelectionSchedule _audioSchedule;
		std::unordered_map<std::string, std::vector<unsigned int>> _acceptedBufferSizes;
		audio::AsioInventory _deviceInventory;
		bool _midiDraftPending = false, _devicePageDirty = true;
		std::shared_ptr<const MidiState> _displayedMidiState;
		std::function<std::wstring(const std::wstring&)> _pickSessionDirectory;
		std::wstring _sessionSaveFolder, _pendingSaveFolder, _pendingLoadPath;
		// Window-owned. Only the detached export survives while the popup is open.
		std::shared_ptr<std::optional<unsigned int>> _reaperChoice;
		std::function<io::ProjectExporter::Result(bool)> _publishReaper;
		std::shared_ptr<const RigSnapshot> _pendingLoadRig;
		std::wstring _defaultJamPath, _currentJamPath;
		DefaultJamSaver _defaultJamSaver;
		DefaultJamApplied _defaultJamApplied;
		bool _pendingSaveAsDefault = false;
		bool _loadAfterSave = false, _loadPickerAfterSave = false;
		struct SavePublicationResult
		{
			io::IoSessionExporter::ExportResult File;
			std::chrono::milliseconds Duration{};
			DefaultJamWriteResult DefaultWrite;
			std::chrono::milliseconds DefaultDuration{};
		};
		std::future<SavePublicationResult> _savePublication;
		std::chrono::steady_clock::time_point _saveHoldStarted{};
		std::chrono::milliseconds _saveSnapshotDuration{};
		bool _panelLoadRequested = false;
		std::mutex _midiLifecycleMutex;
		std::atomic<bool> _midiRefreshRequested{ false };
		std::atomic<bool> _audioRefreshRequested{ false };
		std::atomic<bool> _audioChangeHintRequested{ false };
		bool _manualAudioRefresh = false; // Window owner only.
		bool _audioResetPending = false; // Window owner only; latched driver notification.
		bool _audioUnavailablePresentationPending = false; // Waits for an overlapping rig edit.
		friend class audio::AsioStreamTestAccess;
		std::atomic<bool> _midiActive{ false };
		midi::MidiRefreshPolicy _midiRefreshPolicy; // Job owner only; shutdown joins the job reader.
		std::uint64_t _sourceRecoveryHeartbeat = 0u; // Job owner only.
		std::chrono::steady_clock::time_point _sourceRecoveryHeartbeatAt{};
		bool _sourceLossRecoveryGateClosed = false; // Serialized by _sceneMutex.
		std::uint64_t _audioStreamEpoch = 0u; // Serialized lifecycle owner.

		bool _rigSaveRequested = false; // Window owner only.
		RigSaveMode _rigSaveMode = RigSaveMode::StartupDefault; // Window owner only.
		std::function<void()> _explicitRigSaveJob; // Scene mutex handoff to existing job owner; drained on shutdown.
		bool _rigSaveInProgress = false; // Scene mutex; UI completion resets.
		bool _rigSaveDialogOpen = false; // Protected by _sceneMutex.

		audio::AudioHost* _audio = nullptr;
		io::IoInputSubsystem* _input = nullptr;
		RigCoordinator* _rig = nullptr;
		io::UserConfig* _config = nullptr;
		std::uint64_t _sceneIdentity = 0u;
		Candidate<io::UserConfig::AudioSettings> _submittedAudio, _admittedAudio;
		bool _audioDraftComplete = true;
		Candidate<std::vector<io::UserConfig::MidiSettings>> _submittedMidi;
		Presentation _presentation;
		std::uint64_t _admittedMidiRevision = 0u;
		void _UpdateWindowPresentation(const audio::AudioStreamParams& actual, bool inventoryBusy);
		bool _ScheduleWindowOperation(DeviceSelectionSchedule::Clock::time_point now, const audio::AudioStreamParams& actual, const Effects& effects, bool inventoryBusy);
		bool _ScheduleAudioRefresh(bool streamOpen);
		void _CompleteMidiRequest();
		void _AcceptAudioCandidate(const audio::AudioStreamParams& actual, StationAccess access, const Effects& effects, bool refresh);
		bool _PublishAudioAvailability(StationAccess access, const Effects& effects,
			const RuntimeAvailability& availability, const std::optional<io::UserConfig::AudioSettings>& settings);
		void _AcceptAudioDraft(const io::UserConfig::AudioSettings& settings, bool refresh, bool preservePreferences);
		bool _AdmitBoundary(StationAccess access, DeviceSelectionSchedule::Clock::time_point now);
		void _ApplyAdmittedOperation(const audio::AudioStreamParams& actual, DeviceSelectionSchedule::Clock::time_point now, StationAccess access, const Effects& effects);
		void _ApplyLatencyCandidate(DeviceSelectionSchedule::Clock::time_point now, StationAccess access, const Effects& effects);
		void _ConfirmAudioUnavailable(StationAccess access, const Effects& effects);
		void _ApplyAudioCandidate(const audio::AudioStreamParams& actual, DeviceSelectionSchedule::Clock::time_point now, StationAccess access, const Effects& effects, std::string& error);
		bool _PrepareCapture(StationAccess access, const Effects& effects, std::string& error);
		std::string _ProjectBlocker(const Effects& effects) const;
		void _ExportReaper(const audio::AudioStreamParams& actual, StationAccess access, const Effects& effects);
		void _FinishReaper(bool accepted);
		void _CaptureSession(const audio::AudioStreamParams& actual, StationAccess access, const Effects& effects);
		void _PollSave(StationAccess access);
		SavePublicationResult _TakeSavePublication();
		static DefaultJamWriteResult _WriteStartupDefault(const DefaultJamSaver& saveDefault, const std::wstring& path);
		void _RecordSaveOutcome(SavePublicationResult& publication);
		void _FinishSave(SavePublicationResult publication, StationAccess access);
		void _ResetWhileQuiescent(SessionResetMode mode, const Effects& effects);
		void _RefreshMidiIfNeeded(StationAccess access, const Effects& effects, bool quitting);
		void _ReconcileMidiDeviceRequestOnJob(StationAccess access, const Effects& effects, bool quitting);
		bool _ValidateAudioDraft(std::string& error, const Effects& effects) const;
		void _SetDeviceStatus(std::string text) { _presentation.DeviceStatus = std::move(text); }
		void _SetActiveAudioStatus(std::string text) { _presentation.ActiveAudioStatus = std::move(text); }
		void _SetFileStatus(std::string text) { _presentation.FileStatus = std::move(text); }
		void _SetSessionEnabled(bool enabled, bool defaults) { _presentation.SessionEnabled = enabled; _presentation.DefaultEnabled = defaults; }
		void _RefreshPresentation() { _presentation.PagesChanged = true; _displayedMidiState = MidiSnapshot(); _devicePageDirty = false; }
		void _Notice(std::string title, std::string message) { _presentation.Notices.push_back({std::move(title),std::move(message)}); }
		Kind _kind = None;
        SessionResetMode _resetMode=SessionResetMode::PreserveStationVsts;
		std::uint64_t _identity = 0u, _revision = 0u;
		std::mutex _lifecycleMutex;
		std::unique_lock<std::mutex> _writer;
		std::atomic<bool> _admissionPending{false}; // UI publishes; job acquires.
		audio::AudioHost::QuiescenceState _pause{};
		bool _paused = false, _inputClosed = false, _loadReady = false;
		std::atomic<bool> _playbackRequested{ true }; // Window owner publishes user intent.
		std::atomic<bool> _explicitAudioRecovery{ false }; // Loaded offline scenes do not auto-reconnect.
		bool _manualPlaybackTransition = false; // Prevent reentry from a driver call on the window owner.
	};
}
