#include "../gui/GuiHudTestAccess.h"
#include "../gui/WorkspaceTestAccess.h"
#include "../gui/LoopGridEditorTestAccess.h"
#include "gtest/gtest.h"
#include "SceneTestFixture.h"
#include "StationMidiInstrumentTestSupport.h"
#include "../midi/MidiTestSinks.h"
#include "engine/FreezeOperation.h"
#include "engine/PerformanceGroupController.h"
#include "io/FreezeFile.h"
#include "../vst/InertVstPlugin.h"
#include "../../TestPaths.h"
#include <algorithm>
#include <bitset>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>
#include <tuple>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include "engine/Scene.h"
#include "gui/GuiDropDown.h"
#include "gui/GuiScrollPanel.h"
#include "gui/GuiVstRack.h"
#include "gui/SceneSelector.h"
#include "graphics/Window.h"
#include "io/NativeMidiSidecar.h"
#include "io/IoSessionExporter.h"
#include "io/ProjectCapture.h"
#include "utils/StringUtils.h"

namespace gui
{
    class GuiMainPanelTestAccess
    {
    public:
        static std::shared_ptr<GuiButton> RigSaveButton(GuiMainPanel& panel) { panel.SetPage(SettingsPage::Session); return panel._saveRigButton; }
        static void RevealTimingButton(GuiMainPanel& panel, const std::shared_ptr<base::GuiElement>& button)
        {
            const auto content = panel._pageScroll->Content();
            const auto position = content->GlobalToLocal(button->GlobalPosition());
            const auto size = button->GetSize();
            panel._pageScroll->ScrollToVisible({position.X, position.Y,
                position.X + static_cast<int>(size.Width), position.Y + static_cast<int>(size.Height)});
        }
        static std::shared_ptr<GuiButton> OrdinaryRigSave(GuiMainPanel& panel) { return panel._ordinaryRigSaveButton; }
        static std::shared_ptr<GuiButton> RigSaveChoice(GuiMainPanel& panel, unsigned int choice) { return panel._additionalRigSaveButtons.at(choice); }

    };
}
namespace engine
{
    class NativeKeyboardWindow : public graphics::Window
    {
    public:
        NativeKeyboardWindow(Scene& scene, resources::ResourceLib& resources) : Window(scene, resources) {}
        std::bitset<256u> NativeKeys;
    protected:
        // Direct WindowProcedure calls do not update the OS queued key state.
        bool _IsNativeKeyDown(unsigned int key, bool) const override
        { return key < NativeKeys.size() && NativeKeys.test(key); }
    };

    class PressPickWindow : public graphics::Window
    {
    public:
        PressPickWindow(Scene& scene, resources::ResourceLib& resources) : Window(scene, resources) {}
        std::vector<unsigned char> PressPath;
        utils::Position2d PickPosition{};
        unsigned int PickCount = 0;
        bool FailPick = false;
    protected:
        std::optional<unsigned int> _PickPointerPress(utils::Position2d position) override
        {
            PickPosition = position;
            ++PickCount;
            if (FailPick) return std::nullopt;
            if (PressPath.empty()) return 0u; // Cleared picker pixel.
            unsigned int objectId = 0;
            for (unsigned int segment = 0; segment < 3u; ++segment)
                objectId |= (segment < PressPath.size() ? PressPath[segment] : 0xffu) << (16u - 8u * segment);
            return objectId;
        }
    };

    class RemoteSelectionStation : public Station
    {
    public:
        RemoteSelectionStation(StationParams params, audio::AudioMixerParams mixer) : Station(params, mixer) {}
        bool IsRemote() const noexcept override { return true; }
    };

    class SourceLossIntegrationTestAccess
    {
    public:
        static float OutputGain(const Scene& scene) { return scene._audioEngine->OutputGain(); }
        static void SetOutputGain(Scene& scene, float gain) { scene._audioEngine->SetOutputGain(gain); }
		static unsigned int InteractionSampleRate(Scene& scene)
		{
			std::scoped_lock lock(scene._sceneMutex);
			return scene._workspace->InteractionContextLocked(scene._WorkspaceInputPresentation().SampleRate).SampleRate;
		}
		static std::shared_ptr<base::GuiElement> SelectionHandle(Scene& scene) { return scene._workspace->SelectionPanel()->TryGetChild(1u); }
        static std::shared_ptr<gui::GuiMainPanel> SettingsPanel(Scene& scene) { return scene._workspace->MainPanel(); }
        static gui::Workspace& Workspace(Scene& scene) { return *scene._workspace; }
        static std::vector<unsigned char> CurrentHover(Scene& scene) { return scene._workspace->CurrentHover(); }
		struct MidiToken { std::uint64_t SceneId, OperationId, Revision; std::vector<io::UserConfig::MidiSettings> Desired; };
		static bool Quitting(const Scene& scene) { return scene._isSceneQuitting.load(std::memory_order_acquire); }
		static void PrepareMidiDraft(Scene& scene)
		{
			scene._workspace->Settings().SetMidiDraft({{"Keys", true, "keys"}});
			scene._operation.InitializeCandidates(scene._workspace->Settings().AudioDraft(), scene._workspace->Settings().MidiDraft());
			scene._operation._presentation.PagesChanged = true;
			scene._workspace->ApplyControlPresentation(scene._operation.TakePresentation(), scene.shared_from_this());
		}
		static void ToggleMidi(Scene& scene, bool enabled)
		{ scene._workspace->Settings().MidiDevice(0u)->SetToggleState(enabled ? gui::GuiToggleParams::TOGGLE_ON : gui::GuiToggleParams::TOGGLE_OFF, false); }
		static bool MidiEnabled(const Scene& scene) { return scene._workspace->Settings().MidiDraft().at(0u).Enabled; }
		static bool MidiOperation(const Scene& scene) { return scene._operation.Current() == SessionControl::Midi; }
		static MidiToken TakeMidiRequest(Scene& scene)
		{
			const auto request = scene._operation._pendingMidiDeviceRequest.exchange({}, std::memory_order_acq_rel);
			EXPECT_TRUE(request);
			return request ? MidiToken{request->SceneId, request->OperationId, request->DraftRevision, request->Desired} : MidiToken{};
		}
		static void CompleteMidi(Scene& scene, const MidiToken& token, unsigned int mismatch = 0u)
		{
			scene._operation._completedMidiDeviceRequest.store(std::make_shared<const SessionControl::MidiDeviceCompletion>(SessionControl::MidiDeviceCompletion{
				token.SceneId + (mismatch == 1u), token.OperationId + (mismatch == 2u), token.Revision + (mismatch == 3u),
				"Test-owned completion", true, true, token.Desired}), std::memory_order_release);
		}
		static std::uint64_t AudioRevision(const Scene& scene) { return scene._workspace->Settings().AudioDraftRevision(); }
		static void FocusAudioText(Scene& scene, const std::string& text)
		{
			scene._workspace->MainPanel()->SetPage(gui::SettingsPage::Audio);
			auto field = scene._workspace->Settings().AudioInput(0u);
			ASSERT_TRUE(scene._workspace->RequestFocus(field));
			field->SetText(text, false);
		}
		static SessionControl::Presentation AudioCompletion(Scene& scene, io::UserConfig::AudioSettings settings, std::uint64_t revision)
		{
			scene._operation._presentation.AudioAccepted = SessionControl::Candidate<io::UserConfig::AudioSettings>{std::move(settings), revision};
			scene._operation._presentation.PagesChanged = true;
			return scene._operation.TakePresentation();
		}
		static void ApplyPresentation(Scene& scene, SessionControl::Presentation presentation)
		{ scene._workspace->ApplyControlPresentation(std::move(presentation), scene.shared_from_this()); }
		static bool ControlIdle(const Scene& scene) { return scene._operation.Current() == SessionControl::None && !scene._operation.HoldsWriter(); }
        static gui::RuntimeDialogChoice PumpReaperWarning(Scene& scene)
        {
            auto effects = scene._ControlEffects();
            auto& control = scene._operation;
            control.PumpOnWindow({scene._sceneMutex, scene._stations}, effects, false);
            if (control._reaperChoice) EXPECT_FALSE(control.HoldsWriter());
            return control._reaperChoice;
        }
		static bool InputGateOpen(Scene& scene) { const auto rig = scene.AcceptedRigSnapshot(); return rig && scene._inputSubsystem->TryAcceptUiRigTriggerInput(rig->Revision); }
		static bool JobStarted(const Scene& scene) { return scene._jobRunner.joinable(); }
		static bool AudioQuiescent(const Scene& scene) { return scene._audioEngine->CallbackAdmissionIsQuiescent(); }
        static utils::Position2d CanvasPoint(Scene& scene, utils::Position2d offset = {})
        {
            // The former (560,300) lies inside stacked Inputs at 800x600.
            // These tests need actual free canvas before supplying a picker path.
            const auto point = utils::Position2d{560,200} + offset;
            EXPECT_TRUE(utils::Size2d::RectTest(scene._sizeParams.Size, point));
            EXPECT_FALSE(scene._workspace->Hud()->CapturesPointer(scene._workspace->Hud()->GlobalToLocal(point)));
            EXPECT_FALSE(scene._workspace->SelectionPanel()->RouteHitTest(scene._workspace->SelectionPanel()->GlobalToLocal(point)));
            EXPECT_FALSE(scene._workspace->MainPanel()->RouteHitTest(scene._workspace->MainPanel()->GlobalToLocal(point)));
            return point;
        }
        static std::shared_ptr<gui::GuiButton> RigSaveButton(Scene& scene)
        { return gui::GuiMainPanelTestAccess::RigSaveButton(*scene._workspace->MainPanel()); }
        static std::shared_ptr<gui::GuiButton> RigSaveChoice(Scene& scene, unsigned int choice)
        { return gui::GuiMainPanelTestAccess::RigSaveChoice(*scene._workspace->MainPanel(), choice); }
        static std::shared_ptr<gui::GuiButton> OrdinaryRigSave(Scene& scene)
        { return gui::GuiMainPanelTestAccess::OrdinaryRigSave(*scene._workspace->MainPanel()); }
        static std::shared_ptr<gui::GuiButton> SessionButton(Scene& scene, unsigned int command)
        {
            for (const auto& entry : scene._workspace->Settings().SettingsEntries())
                if (entry.Command == command) return std::dynamic_pointer_cast<gui::GuiButton>(entry.Control);
            return {};
        }
        static void PickDirectory(Scene& scene, std::function<std::wstring(const std::wstring&)> pick)
        { scene._operation._pickSessionDirectory = std::move(pick); }
        static void Save(Scene& scene, bool choose = false) { scene._operation.RequestSave(choose, false, scene._ControlEffects()); }
        static void SetProjectGrid(Scene& scene)
        {
            std::scoped_lock lock(scene._sceneMutex);
            SetClock(scene);
            const auto clock = scene._quantisation.Clock();
            clock->SetMasterBeatsPerInterval(4);
            // The offline fixture has no device callback to adopt local timing.
            auto& host = *scene._audioEngine;
            host.ApplyDesiredTimingAtAudioBoundary(0u, 48000u, &scene._stations, clock.get());
            host.ApplyLocalTransportOffsetAtAudioBoundary(scene._stations, clock.get());
            host.PublishPlaybackRateReceipt(clock.get(), 48000u);
            EXPECT_TRUE(host.LocalTimingSettledAfterReadersStopped());
        }
        static void FailProjectCapture(Scene& scene)
        {
            auto effects = scene._ControlEffects();
            effects.CaptureProject = [&](unsigned int) -> io::ProjectSnapshot {
                EXPECT_TRUE(scene._audioEngine->CallbackAdmissionIsQuiescent());
                throw std::runtime_error("fixture capture failure");
            };
            scene._operation.Begin(SessionControl::ExportReaper);
            scene._operation._ExportReaper(scene._audioEngine->GetStreamParams(), {scene._sceneMutex, scene._stations}, effects);
        }
        static void FinishPickedSave(Scene& scene, bool success, std::wstring folder, std::wstring path)
        { scene._operation.CompleteSessionSave(success, path, "test failure", std::move(folder), false); scene._operation.Begin(SessionControl::None); }
        static std::wstring PendingFolder(Scene& scene) { return scene._operation._pendingSaveFolder; }
        static std::wstring SaveFolder(Scene& scene) { return scene._operation.SessionSaveFolder(); }
        static std::string FileStatus(Scene& scene) { return scene._operation.TakePresentation().FileStatus; }
        static void SetFileControls(Scene& scene, bool enabled) { scene._workspace->Settings().SetSessionEnabled(enabled, enabled); scene._workspace->MainPanel()->SetRigSaveEnabled(enabled); }
        static gui::RuntimeDialogDecision ResetDecision(Scene& scene) { return scene._resetAllDecision; }
        static void ResolveReset(Scene& scene, bool accept) { ASSERT_TRUE(scene._resetAllDecision); *scene._resetAllDecision = accept; scene.AdvanceUiAnimations(); }
        static bool StartDelayedSave(Scene& scene, std::shared_future<void> release)
        {
            auto effects = scene._ControlEffects();
            effects.CaptureSession = [release](auto, const auto&, auto&) {
                return io::IoSessionExporter::Publication{[release] {
                    release.get();
                    io::IoSessionExporter::ExportResult result;
                    result.Error = "Injected publication failure";
                    return result;
                }};
            };
            auto& operation = scene._operation;
            operation.Begin(SessionControl::Save);
            operation.NextIdentity();
            operation._writer = std::unique_lock(operation.LifecycleMutex());
            operation._pendingSaveFolder = TestPaths::FixtureDirectory().wstring();
            operation._CaptureSession(scene._audioEngine->GetStreamParams(), {scene._sceneMutex, scene._stations}, effects);
            return operation.SavePublishing();
        }
        static bool WaitForSave(Scene& scene)
        { return scene._operation._savePublication.wait_for(std::chrono::seconds(5)) == std::future_status::ready; }
        static bool PlaybackRequested(Scene& scene) { return scene._operation.PlaybackRequested(); }
        static unsigned long ClockLength(Scene& scene) { return scene._quantisation.Clock()->SeedSourceLength(); }
        static void SetClock(Scene& scene) { scene._quantisation.Clock()->SetSeedSourceLength(96000ul); }
        static void SetResetQuantisationState(Scene& scene)
        {
            scene._quantisation.SetGlobalPhaseOffsetSamps(321, scene._stations);
            scene._quantisation.SetDefaultMidiQuantisationFraction(midi::MidiQuantisationFraction::Sixth, scene._stations, false);
            scene._SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::All);
        }
        static std::int32_t GlobalPhase(Scene& scene) { return scene._quantisation.GlobalPhaseOffsetSamps(); }
        static midi::MidiQuantisationFraction DefaultFraction(Scene& scene) { return scene._quantisation.DefaultMidiQuantisationFraction(); }
        static io::JamFile::GlobalMidiQuantState GlobalQuantisationState(Scene& scene) { return scene._globalMidiQuantState; }
        static unsigned int DisplayedQuantisation(Scene& scene)
        { return scene._workspace->Settings().GlobalQuantisation()->CurrentValue(); }

        static bool ReclockArmed(Scene& scene) { return scene._quantisation.IsArmedForReclock(); }
        static std::uint64_t ReclockGeneration(Scene& scene) { return scene._quantisation.ReclockGeneration(); }
        static bool RigSaveRequested(const Scene& scene) { return scene._operation._rigSaveRequested; }
        static void ChooseAudio(Scene& scene, int index) { scene._workspace->Settings().AudioDevice()->SetSelectedIndex(index, true); }
        static void ChooseSampleRate(Scene& scene, int index) { scene._workspace->Settings().AudioSampleRate()->SetSelectedIndex(index, true); }
        static std::string SampleRateText(const Scene& scene) { return scene._workspace->Settings().AudioSampleRate()->SelectedText(); }
        static void RefreshDevicePage(Scene& scene)
        {
            scene._operation._presentation.PagesChanged = true;
            scene._workspace->ApplyControlPresentation(scene._operation.TakePresentation(), scene.shared_from_this());
        }
        static io::UserConfig::AudioSettings SubmittedAudio(const Scene& scene) { return scene._operation._submittedAudio.Value; }
		static bool AudioApplyPending(const Scene& scene) { return scene._operation.AudioApplyPending(); }
		static bool AudioDraftChanged(const Scene& scene) { return scene._workspace->Settings().AudioDraftChanged(); }
		static bool AudioDraftComplete(const Scene& scene) { return scene._workspace->Settings().AudioDraftComplete(); }
		static std::shared_ptr<gui::GuiNumericInput> AudioInput(Scene& scene, std::size_t index)
		{ return scene._workspace->Settings().AudioInput(index); }
		static bool AudioApplyEnabled(const Scene& scene)
		{ return scene._workspace->Settings().AudioApplyButton()->IsEnabled(); }
		static gui::RuntimeDialogChoice AudioLeaveChoice(const Scene& scene) { return scene._audioLeaveChoice; }
		static std::optional<gui::SettingsPage> AudioLeavePage(const Scene& scene) { return scene._audioLeavePage; }
		static void RequestSettingsPage(Scene& scene, gui::SettingsPage page)
		{
			actions::GuiAction action;
			action.ElementType = actions::GuiAction::ACTIONELEMENT_RADIO;
			action.Index = 1u;
			action.Data = actions::GuiAction::GuiInt{static_cast<int>(page)};
			EXPECT_TRUE(scene._workspace->MainPanel()->OnAction(action).IsEaten);
		}
		static void ApplyAudio(Scene& scene)
		{
			actions::GuiAction action;
			action.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
			action.Index = 7205u;
			scene.OnAction(action);
		}
		static void ResolveAudioLeave(Scene& scene, unsigned int choice)
		{
			ASSERT_TRUE(scene._audioLeaveChoice);
			*scene._audioLeaveChoice = choice;
		}
		static void PumpAudioSettings(Scene& scene) { scene._PumpAudioSettings(); }
		static void CompleteAudioApply(Scene& scene, bool accepted)
		{
			auto& operation = scene._operation;
			operation._audioSchedule.Attempted(operation._audioSchedule.Revision);
			if (accepted)
			{
				const auto& candidate = operation._submittedAudio;
				ApplyPresentation(scene, AudioCompletion(scene, candidate.Value, candidate.Revision));
			}
			scene._workspace->Settings().RefreshAudioApply(false);
			scene._PumpAudioSettings();
		}
		static bool ScheduleAudioRefresh(Scene& scene, SessionControl::Eligibility eligibility = {}, bool inventoryBusy = false)
		{
			SessionControl::Effects effects;
			effects.CheckEligibility = [eligibility] { return eligibility; };
			return scene._operation._ScheduleWindowOperation(scene._audioEngine->GetStreamParams(), effects, inventoryBusy);
		}
		static bool AudioRefreshPending(const Scene& scene) { return scene._operation._audioRefreshRequested.load(); }
		static bool AudioRefreshOperation(const Scene& scene) { return scene._operation.Current() == SessionControl::AudioRefresh; }
		static bool ScheduleRefreshWithOpenStream(Scene& scene) { return scene._operation._ScheduleAudioRefresh(true); }
		static bool ManualAudioRescanOperation(const Scene& scene) { return scene._operation.Current() == SessionControl::AudioRescan; }
		static void RequestManualAudioRescan(Scene& scene) { scene._operation.RefreshAudioFromWindow(); }
		static SessionControl::Presentation DevicePresentation(Scene& scene) { return scene._operation.TakePresentation(); }
		static io::UserConfig::AudioSettings ConfiguredAudio(const Scene& scene) { return scene._userConfig.Audio; }
		static void SetHostInventory(Scene& scene, audio::AsioInventory inventory) { scene._audioEngine->_asioInventory = std::move(inventory); }
		static bool ValidateAudioDraft(Scene& scene, bool hasTakes, std::string& error)
		{
			SessionControl::Effects effects;
			effects.CheckEligibility = [hasTakes] { return SessionControl::Eligibility{false, hasTakes, false}; };
			return scene._operation._ValidateAudioDraft(error, effects);
		}
		static void FinishTestAudioRefresh(Scene& scene) { scene._operation.Begin(SessionControl::None); }
		static void AcceptRescannedAudioDraft(Scene& scene, const io::UserConfig::AudioSettings& settings)
		{
			scene._operation._admittedAudio.Revision = scene._workspace->Settings().AudioDraftRevision();
			scene._operation._submittedAudio = {scene._workspace->Settings().AudioDraft(), scene._operation._admittedAudio.Revision};
			scene._operation._AcceptAudioDraft(settings, true, true);
			scene._operation._presentation.PagesChanged = true;
			scene._workspace->ApplyControlPresentation(scene._operation.TakePresentation(), scene.shared_from_this());
		}
		static io::UserConfig::AudioSettings FailAudioRefreshWithoutHardware(Scene& scene, audio::AudioStreamParams actual = {})
		{
			// The existing uncertain-backend guard rejects before constructing any
			// RtAudio object. Exercise request choice/failure scheduling hermetically.
			scene._audioEngine->_backendLifetimeUncertain = true;
			std::string error;
			scene._operation._ApplyAudioCandidate(actual,
				{scene._sceneMutex, scene._stations}, scene._operation._effects, error);
			EXPECT_FALSE(error.empty());
			scene._audioEngine->_backendLifetimeUncertain = false;
			return scene._operation._admittedAudio.Value;
		}
		static void SetUnsubmittedAudioDraft(Scene& scene, io::UserConfig::AudioSettings draft)
		{ scene._operation._submittedAudio = {std::move(draft), 123u}; }
        static void AudioChannels(Scene& scene, unsigned int input, double value) { scene._workspace->Settings().AudioInput(input)->SetValue(value, true); }
        static std::shared_ptr<Station> RemovalTarget(Scene& scene)
        { std::scoped_lock lock(scene._sceneMutex); return scene._stationManagement.Targets.empty() ? nullptr : scene._stationManagement.Targets.front(); }
        static std::shared_ptr<gui::GuiButton> RemovalButton(Scene& scene, unsigned int ordinal)
        {
            if (!scene._workspace->StationRemovalConfirmation()) return {};
            for (unsigned int index = 0u; index < 256u; ++index)
            {
                const auto child = scene._workspace->StationRemovalConfirmation()->TryGetChild(static_cast<unsigned char>(index));
                if (!child) break;
                if (const auto button = std::dynamic_pointer_cast<gui::GuiButton>(child))
                    if (ordinal-- == 0u) return button;
            }
            return {};
        }
        static void BeginDeviceWriter(Scene& scene)
        { scene._operation._writer = std::unique_lock(scene._operation.LifecycleMutex()); scene._operation.Begin(SessionControl::Save); }
        static void EndDeviceWriter(Scene& scene)
        { scene._operation.Begin(SessionControl::None); scene._operation.ReleaseWriter(); }
        static std::unique_lock<std::mutex> ExcludeJob(Scene& scene)
        { return std::unique_lock(scene._operation.LifecycleMutex()); }
        static std::string StartedAudioSelection(Scene& scene,
            const audio::AsioInventory& inventory, const audio::AudioStreamParams& params)
        {
            scene._operation._deviceInventory = inventory;
            scene._workspace->Settings().SetAudioDraftFromStream(params);
            scene._operation._presentation.PagesChanged = true;
            scene._workspace->ApplyControlPresentation(scene._operation.TakePresentation(), scene.shared_from_this());
            return scene._workspace->Settings().AudioDevice()->SelectedText();
        }
        static io::UserConfig::AudioSettings AudioDraft(const Scene& scene) { return scene._workspace->Settings().AudioDraft(); }
        static void WhileSceneLocked(Scene& scene, const std::function<void()>& callback)
        {
            std::scoped_lock lock(scene._sceneMutex);
            callback();
        }
        static bool ControlHeld(const Scene& scene) { return scene._workspace->CtrlHeld(); }
        static void SetDepth(Scene& scene, unsigned int depth) { scene._workspace->UpdateSelectDepth(depth, { scene._sceneMutex, scene._stations }, scene._WorkspaceInputPresentation()); }
        static void AddStation(Scene& scene, const std::shared_ptr<Station>& station)
        {
            std::scoped_lock lock(scene._sceneMutex);
            scene._stations.push_back(station);
        }
        static auto BackgroundPreview(const Scene& scene)
        {
            return gui::WorkspaceTestAccess::BackgroundPreview(*scene._workspace,
                scene._quantisationInputResetRequested.load(std::memory_order_acquire));
        }
        static bool SelectionPreviewActive(const Scene& scene)
        { return BackgroundPreview(scene) == gui::SceneSelector::BackgroundCommand::SelectAll; }
        static void SelectionSlot(Scene& scene, GroupCommand command)
        {
            std::scoped_lock lock(scene._sceneMutex);
            scene._ExecuteGroupCommandLocked(true, command, 1u);
        }
        static void SelectTakeDepth(Scene& scene) { scene._workspace->UpdateSelectDepth(Scene::VIEW_LOOPTAKE, { scene._sceneMutex, scene._stations }, scene._WorkspaceInputPresentation()); }
        static void RefreshRackVisibility(Scene& scene)
        {
            std::scoped_lock lock(scene._sceneMutex);
            gui::WorkspaceTestAccess::SetProjection(*scene._workspace, glm::mat4(1.0f));
            scene._workspace->UpdateRackVisibilityLocked(scene._stations, scene._workspace->Editor().IsEngaged());
        }
        static bool ItemMutePressed(const Scene& scene) { return scene._workspace->IsSelectionMutePressed(); }
        static bool ItemMutePainting(const Scene& scene) { return scene._workspace->IsPaintingMute(); }
        static bool BackgroundPreviewActive(const Scene& scene) { return BackgroundPreview(scene).has_value(); }
        static graphics::Camera::Pose CameraPose(const Scene& scene) { return gui::WorkspaceTestAccess::Camera(*scene._workspace).CurrentPose(); }
        static bool BackgroundOwned(const Scene& scene) { return scene._workspace->OwnsBackgroundClick(); }
        static bool CameraBackgroundActive(const Scene& scene) { return gui::WorkspaceTestAccess::Camera(*scene._workspace).IsBackgroundDragging(); }
        static bool CameraPointerHeld(const Scene& scene) { return gui::WorkspaceTestAccess::Camera(*scene._workspace).IsBackgroundPointerHeld(); }
        static void SetSaveTiming(Scene& scene)
        { scene._quantisation.ApplyTiming({16u,128ul,8u,120.0f,4u},"marquee save fixture"); }
        static std::vector<GroupTargetId> MarqueeAt(Scene& scene, utils::Rect2d rectangle, base::SelectDepth depth)
        { return gui::WorkspaceTestAccess::MarqueeTargets(*scene._workspace,scene._stations,rectangle,depth); }
        static void MarqueeCamera(Scene& scene, bool top)
        {
            auto& camera=gui::WorkspaceTestAccess::Camera(*scene._workspace);
            camera.SetViewTarget(top ? graphics::Camera::View::TopDown : graphics::Camera::View::Front,
                top ? graphics::Camera::Pose{{0,500,0},{0,-1,0},{0,0,-1}} : graphics::Camera::Pose{{0,0,500},{0,0,-1},{0,1,0}});
            for (unsigned int i=0u;i<20u;++i) camera.TickBackgroundDrag(0.05f);
            gui::WorkspaceTestAccess::SetProjection(*scene._workspace,
                glm::ortho(-1000.0f,1000.0f,-1000.0f,1000.0f,-10000.0f,10000.0f)*camera.ViewMatrix());
        }
        static bool GlobalMuteCommand(Scene& scene, bool muted)
        {
            std::scoped_lock lock(scene._sceneMutex);
            return scene._performanceGroups.SetAllMuted(muted,scene._stations,
                [&](auto image){scene._PublishGroupMuteApplication(std::move(image));});
        }
        static void ConnectMasterTiming(Scene& scene)
        {
            auto options=scene._networkService->TempoJoinOptions(); options.PushLocalTempoOnJoin=false;
            scene._networkService->SetTempoJoinOptions(options);
            scene._networkService->PrepareTempoSyncOnConnect(scene._quantisation.CurrentTempoTiming(scene._CurrentSampleRate()));
        }
        static std::uint64_t MasterTempoSends(const Scene& scene) { return scene._networkService->TimingDiagnostics().TempoRequestsSent; }
        static ninjam::NinjamLocalTempoState MasterFollowState(const Scene& scene) { return scene._networkService->LocalTempoState(); }
        static void PumpMasterJob(Scene& scene)
        {
            // Existing completion runs at the end of the real job owner's idle pump.
            auto completed=std::make_shared<std::atomic_bool>(false);
            scene.CompleteStartupWhenIdle([completed] { completed->store(true,std::memory_order_release); });
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
            while(!completed->load(std::memory_order_acquire) && !scene.JobThreadFailed() && std::chrono::steady_clock::now()<deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            ASSERT_FALSE(scene.JobThreadFailed()) << scene.JobThreadFailureDetail();
            ASSERT_TRUE(completed->load(std::memory_order_acquire));
        }
        static bool RequestResetDuringMaster(Scene& scene)
        { scene._operation.RequestReset(scene._ControlEffects()); return scene._operation.Current()==SessionControl::ResetSession; }
        static bool MarqueeActive(const Scene& scene) { return scene._performanceGroups.MuteMarqueeActive(); }
        static void PrepareMasterOnly(Scene& scene)
        {
            std::scoped_lock lock(scene._sceneMutex); const auto clock=scene._quantisation.Clock();
            scene._audioEngine->ApplyLocalMasterTimingAtAudioBoundary(scene._stations,clock.get());
            scene._localTiming.Advance(scene._quantisation,*scene._audioEngine,scene._stations);
        }
        static void ActivateMasterAudioOnly(Scene& scene)
        { std::scoped_lock lock(scene._sceneMutex); scene._audioEngine->ApplyLocalMasterTimingAtAudioBoundary(scene._stations,scene._quantisation.Clock().get()); }
        static std::uint64_t ActivatedMasterVersion(const Scene& scene) { return scene._audioEngine->LastActivatedLocalMasterTimingVersion(); }
        static auto ChosenMaster(const Scene& scene) { return scene._quantisation.ExportChosenMasterReference(scene._stations); }
        static auto AssignMaster(Scene& scene,const std::shared_ptr<LoopTake>& take)
        {
            std::scoped_lock lock(scene._sceneMutex);
            return scene._quantisation.SetMasterFromTarget(take,base::DEPTH_LOOPTAKE,scene._stations,scene._CurrentSampleRate(),scene._userConfig,true);
        }
        static auto MasterClock(const Scene& scene)
        { const auto clock=scene._quantisation.Clock(); return std::tuple{clock->SeedSourceLength(),clock->AbsoluteSamplePos(),clock->QuantiseSamps(),scene._quantisation.GlobalPhaseOffsetSamps()}; }
        static std::uint64_t MasterVersion(const Scene& scene) { return scene._quantisation.PendingLocalMasterTimingVersion(); }
        static bool MasterPending(const Scene& scene) { return scene._quantisation.LocalMasterTimingPending(); }
        static std::string MasterStatus(const Scene& scene) { return scene._quantisation.MasterStatus(); }
        static void ActivateMaster(Scene& scene)
        {
            std::scoped_lock lock(scene._sceneMutex); const auto clock=scene._quantisation.Clock();
            scene._audioEngine->ApplyLocalMasterTimingAtAudioBoundary(scene._stations,clock.get());
            scene._localTiming.Advance(scene._quantisation,*scene._audioEngine,scene._stations);
            scene._audioEngine->ApplyLocalMasterTimingAtAudioBoundary(scene._stations,clock.get());
            scene._localTiming.Advance(scene._quantisation,*scene._audioEngine,scene._stations);
        }
        static utils::Position2d MasterButtonPoint(Scene& scene)
        {
            auto panel=scene._workspace->MainPanel(); panel->SetPage(gui::SettingsPage::Timing); panel->SetExpanded(true);
            for(unsigned int frame=0u;frame<20u;++frame) panel->AdvanceAnimation(0.05f);
            const auto button=scene._workspace->Settings().MasterButton();
            gui::GuiMainPanelTestAccess::RevealTimingButton(*panel, button);
            const auto size=button->GetSize();
            const auto point=button->GlobalPosition()+utils::Position2d{static_cast<int>(size.Width/2u),static_cast<int>(size.Height/2u)};
            EXPECT_TRUE(panel->RouteHitTest(panel->GlobalToLocal(point))); return point;
        }
        static bool DesiredMute(Scene& scene, const GroupTargetId& target)
        { return scene._performanceGroups.DesiredMuted(target,scene._stations); }
        static void MoveCameraAway(Scene& scene)
        {
            auto& camera=gui::WorkspaceTestAccess::Camera(*scene._workspace);
            auto pose=camera.CurrentPose(); pose.Eye.X+=100000.0f;
            camera.SetViewTarget(camera.CurrentView(),pose);
            for(unsigned int frame=0u;frame<20u;++frame) camera.TickBackgroundDrag(0.05f);
        }
        static void PrepareHudPresentation(Scene& scene)
        { std::scoped_lock lock(scene._sceneMutex); scene._workspace->Hud()->PrepareOverdubSourcesLocked({}); }
        static auto BorrowMute(Scene& scene) { return scene._audioEngine->_groupMuteApplication.borrow(); }
        static void AdoptBorrowedMute(Scene& scene, const GroupMuteApplication* image)
        { scene._audioEngine->ApplyBorrowedGroupMuteAtAudioBoundary(image); }
        static std::uint64_t MuteReceipt(const Scene& scene) { return scene._audioEngine->GroupMuteReceipt(); }
        static bool ApplyMuteBoundary(Scene& scene)
        {
            scene._audioEngine->CloseCallbackAdmission();
            return scene._audioEngine->ApplyPendingRigWhileQuiescent();
        }
        static void Confirm(Scene& scene, const midi::MidiConnectionResult& previous,
            const midi::MidiConnectionResult& refreshed, const std::vector<std::string>& names)
        {
            scene._operation.ConfirmMidiConnectionChange(previous, refreshed, names, { scene._sceneMutex, scene._stations });
        }
        static void StageRemoteGrid(Scene& scene, const ninjam::NinjamTimingUpdate& update)
        { std::scoped_lock lock(scene._sceneMutex); scene._ApplyNinjamTimingUpdate(update); }
        static void DeferRemoteGridBoundary(Scene& scene)
        {
            std::scoped_lock lock(scene._sceneMutex);
            scene._audioEngine->_playbackControlPending = true;
            scene._audioEngine->PublishPlaybackRateReceipt(scene._quantisation.Clock().get(), 48000u);
        }
        static bool AcceptRemoteGrid(Scene& scene, const ninjam::NinjamDesiredTransportState& desired)
        {
            std::scoped_lock lock(scene._sceneMutex);
            const auto clock = scene._quantisation.Clock();
            scene._audioEngine->PublishDesiredTiming(desired);
            const auto accepted = scene._audioEngine->ApplyDesiredTimingAtAudioBoundary(0u, 48000u, &scene._stations, clock.get());
            scene._audioEngine->PublishPlaybackRateReceipt(clock.get(), 48000u);
            return accepted;
        }
        static void RemoteGrid(Scene& scene, const engine::RemoteTransportGeometry& geometry, std::int64_t origin)
        { std::scoped_lock lock(scene._sceneMutex); scene._quantisation.SetRemoteMidiGrid(geometry, origin, scene._stations); }
        static auto& Performance(Scene& scene) { return scene._inputSubsystem->Knobs(); }
        static void ExpireWire(Scene& scene) { Performance(scene)._deadline = {}; Performance(scene).Poll(); }
        static void InstallControlPort(Scene& scene)
        {
            auto& router = scene._inputSubsystem->_midiRouter;
            auto endpoint = std::make_shared<midi::MidiRouter::MidiInputEndpoint>();
            endpoint->ConfiguredName = "keys";
            router._midiInputs.store(std::make_shared<std::vector<std::shared_ptr<midi::MidiRouter::MidiInputEndpoint>>>(
                std::vector{endpoint}));
            router._PublishKnobLookup();
        }
        static bool RouteControl(Scene& scene, std::uint8_t cc, std::uint8_t value, bool insert = false)
        {
            auto& router = scene._inputSubsystem->_midiRouter;
            return router._midiInputs.load()->front()->Controls.Route({32u, 0xb3, cc, value}, *router.Knobs.Sequence(), insert);
        }
        static void PumpControls(Scene& scene) { scene._inputSubsystem->_midiRouter._PumpKnobs(); }
        static bool DeliverInstrumentControl(Scene& scene, std::uint8_t cc, std::uint8_t value)
        {
            if (RouteControl(scene, cc, value)) return false;
            auto& router = scene._inputSubsystem->_midiRouter;
            auto routing = std::make_shared<RigSnapshot>(*scene.AcceptedRigSnapshot());
            routing->InputDispatch.LiveMidi = {{"keys", {scene._stations.front()}}};
            router.PublishRigInputDispatch(routing);
            const auto publication = router._rigInputDispatch.load();
            auto input = router._midiInputs.load()->front();
            if (!input->LiveIngress.Push({{32u, 0xb3, cc, value}, publication->Revision, publication->LiveMidi.Generation,
                input->NextLiveSequence++})) return false;
            router._DispatchAvailableLiveMidi();
            return true;
        }
        static auto& Program(Scene& scene) { return *scene._audioEngine; }
        static auto& Wiring(Scene& scene) { return scene._audioEngine->Fx.Configuration.Controls; }
        static void RestoreWiring(Scene& scene) { scene._inputSubsystem->Knobs().RestoreJobs(); }
        static io::IoSessionExporter::ExportResult SaveOffline(Scene& scene, const std::wstring& directory,
            std::unique_lock<std::mutex>& jobExclusion, std::function<void()> afterCapture = {})
        {
            auto effects=scene._ControlEffects(); const auto capture=effects.CaptureSession;
            io::IoSessionExporter::ExportResult result;
            effects.CaptureSession=[&](auto destination, const auto& actual, auto& captureResult) {
                auto publication = capture(std::move(destination), actual, captureResult);
                if (!publication)
                {
                    result = captureResult;
                    return io::IoSessionExporter::Publication{};
                }
                return io::IoSessionExporter::Publication{[&result, publication = std::move(publication)]() mutable {
                    result = publication();
                    return result;
                }};
            };
            auto& operation = scene._operation;
            operation.Begin(SessionControl::Save);
            // These fixtures exclude the job while staging pending audio state.
            // Transfer that same lease into Save instead of taking it twice.
            operation._writer = std::move(jobExclusion);
            operation._pendingSaveFolder = directory;
            const SessionControl::StationAccess access{scene._sceneMutex, scene._stations};
            operation._CaptureSession(scene._audioEngine->GetStreamParams(), access, effects);
            if (operation._savePublication.valid())
            {
                if (afterCapture) afterCapture();
                operation._savePublication.wait();
                operation._PollSave(access);
            }
            jobExclusion = std::unique_lock(operation.LifecycleMutex());
            return result;
        }
        static PerformanceGroupController& Groups(Scene& scene) { return scene._performanceGroups; }
        static bool Export(Scene& scene, const std::wstring& directory, const PerformanceGroups* groups = nullptr)
        {
            return io::IoSessionExporter::ExportSessionToDirectory(scene.SnapshotStations(), scene.AcceptedRigSnapshot(),
                scene._quantisation, scene._globalMidiQuantState, scene._transportOffsetLoopFrac,
                scene._userConfig, scene._audioEngine->GetStreamParams(), nullptr, scene._sceneMutex, nullptr, directory, groups);
        }
        static std::vector<utils::Position2d> MoveGrips(Scene& scene, bool takes = false)
        {
            std::scoped_lock lock(scene._sceneMutex);
            auto& controls = gui::WorkspaceTestAccess::StationControls(*scene._workspace);
            const auto view = glm::scale(glm::mat4(1.0f), glm::vec3(0.0005f, 0.001f, 0.001f));
            controls.Update(scene._stations, view, {1200, 800}, true, !takes, takes,
                scene._StationManagementAvailableLocked());
            std::vector<utils::Position2d> points;
            for (const auto& grip : controls.Grips())
                if (grip.IsTake == takes) points.push_back(grip.Centre());
            return points;
        }
        static void Manage(Scene& scene, bool prepend, std::shared_ptr<Station> remove = {})
        {
			// Existing topology tests have no render pump; finish the previous
			// presentation interval before their next independent operation.
			FinishMotion(scene);
			scene._RequestStationControl({prepend, std::move(remove)});
		}
		static void FinishMotion(Scene& scene)
		{ std::scoped_lock lock(scene._sceneMutex); for (const auto& station : scene._stations) station->FinishPresentationMove(); }
		static bool ControlsAvailable(Scene& scene)
		{ std::scoped_lock lock(scene._sceneMutex); return scene._StationManagementAvailableLocked(); }
		static bool ConfirmationOpen(const Scene& scene) { return scene._workspace->PopupOpen(); }
		static auto MaterialSnapshot(Scene& scene)
		{
			std::scoped_lock lock(scene._sceneMutex);
			return scene._audioEngine->PinMaterialLocked();
		}
		static void DragMaterial(Scene& scene, const std::shared_ptr<Station>& destination, bool loops)
		{
			actions::KeyAction ctrl;
			ctrl.KeyChar = VK_CONTROL;
			ctrl.KeyActionType = actions::KeyAction::KEY_DOWN;
			scene.OnAction(ctrl);
			auto& controls = gui::WorkspaceTestAccess::StationControls(*scene._workspace);
			const auto view = glm::scale(glm::mat4(1.f), glm::vec3(.0005f, .001f, .001f));
			controls.Update(scene._stations, view, {1200, 800}, true, false, !loops, true, loops);
			ASSERT_EQ(1u, controls.Grips().size());
			const auto& grip = controls.Grips().front();
			ASSERT_TRUE(grip.IsTake && grip.Button->IsVisible());
			const auto owner = grip.Station.lock();
			const auto start = grip.Centre();
			const auto dx = *controls.StationX(*destination) - *controls.StationX(*owner);
			const auto end = start + utils::Position2d{dx, 0};
			ASSERT_TRUE(scene.OnAction(test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN, start, 0, 1)).IsEaten);
			ASSERT_TRUE(scene.OnAction(test::MakeSceneTouchMove(end, 1)).IsEaten);
			EXPECT_EQ(1u, owner->NumTakes());
			EXPECT_EQ(0u, destination->NumTakes());
			ASSERT_TRUE(scene.OnAction(test::MakeSceneTouch(actions::TouchAction::TOUCH_UP, end, 0, 0)).IsEaten);
			ctrl.KeyActionType = actions::KeyAction::KEY_UP;
			scene.OnAction(ctrl);
		}
		static void RequestTakeDitch(Scene& scene, const std::shared_ptr<Station>& station, const std::shared_ptr<LoopTake>& take)
		{ scene._RequestTakeDitch({ false, {}, station, take }); }
		static void RequestLoop(Scene& scene, const std::shared_ptr<Station>& station, const std::shared_ptr<LoopTake>& take,
			const std::shared_ptr<Loop>& loop)
		{ scene._RequestTakeDitch({false, {}, station, take, loop}); }
		static void RequestStream(Scene& scene, const std::shared_ptr<Station>& station, const std::shared_ptr<LoopTake>& take,
			const std::shared_ptr<midi::MidiLoop>& stream)
		{ scene._RequestTakeDitch({false, {}, station, take, {}, stream}); }
		static void AnswerDitch(Scene& scene, bool yes)
		{
			actions::GuiAction action;
			action.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
			action.Index = yes ? gui::GuiStationControls::ConfirmTakeDitchControlIndex : gui::GuiStationControls::CancelTakeDitchControlIndex;
			scene.OnAction(action);
		}
		static void AdvanceAcceptedRevision(Scene& scene)
		{
			std::scoped_lock lock(scene._sceneMutex);
			const auto accepted = scene._rigCoordinator.Accepted();
			const auto updated = scene._rigCoordinator.RefreshRuntimeAvailability(accepted->AvailableAdcChannels, accepted->AvailableMidiDevices);
			ASSERT_TRUE(updated);
			ASSERT_GT(updated->Revision, accepted->Revision);
			scene._audioEngine->PublishPendingRigSnapshot(updated);
			scene._inputSubsystem->PublishRigInputDispatch(updated);
		}
        static void ConfirmRemoval(Scene& scene) { scene._workspace->CloseTopPopup(); scene._AcceptStationRemoval(true); }
        static bool Busy(Scene& scene) { std::scoped_lock lock(scene._sceneMutex); return scene._stationManagement.Busy(); }
        static void Recover(Scene& scene) { scene._PumpSourceLossRecovery(); }
        static bool RecoveryGateIsClosed(Scene& scene)
        {
            std::scoped_lock lock(scene._sceneMutex);
            return scene._operation.SourceRecoveryGateClosed();
        }
		static void ExpectUncoveredRackPoint(Scene& scene, utils::Position2d point)
		{
			for (const auto& panel : {scene._workspace->MainPanel(), scene._workspace->SelectionPanel()})
				EXPECT_FALSE(panel->RouteHitTest(panel->GlobalToLocal(point)));
			if (const auto hud = scene._workspace->Hud())
				EXPECT_FALSE(hud->CapturesPointer(hud->GlobalToLocal(point)));
		}
		static void CollapseCapturedRack(Scene& scene)
		{
			std::scoped_lock lock(scene._sceneMutex);
			scene._workspace->CollapseRacksLocked(scene._stations);
			EXPECT_FALSE(gui::WorkspaceTestAccess::HasCapture(*scene._workspace));
		}
		static midi::LoopGridEditor& Editor(Scene& scene) { return scene._workspace->Editor(); }
		static void AdvanceEditor(Scene& scene)
		{
			for (auto i = 0u; i < 20u; ++i)
			{ gui::WorkspaceTestAccess::Camera(*scene._workspace).TickBackgroundDrag(0.05f); scene._workspace->Editor().Tick(0.05f); }
		}
		static std::size_t EditorSelectionHistory(const Scene& scene)
		{ return midi::LoopGridEditorTestAccess::SelectionHistorySize(scene._workspace->Editor()); }
		static std::shared_ptr<gui::GuiSlider> PhaseSetting(Scene& scene)
		{
			// FreshScene's compact window is not a dependable settings input viewport.
			scene.SetSize({1200u, 900u});
			auto panel = scene._workspace->MainPanel();
			panel->SetPage(gui::SettingsPage::Timing); panel->SetExpanded(true);
			// AdvanceAnimation bounds each frame to .05s, even for a large argument.
			for (unsigned int frame = 0u; frame < 16u && panel->TransitionValue() < 1.0f; ++frame)
				panel->AdvanceAnimation(0.05f);
			EXPECT_FLOAT_EQ(1.0f, panel->TransitionValue());
			return scene._workspace->Settings().Offset();
		}
		static utils::Position2d PhasePoint(Scene& scene)
		{
			const auto slider = PhaseSetting(scene);
			const auto point = slider->GlobalPosition() + utils::Position2d{static_cast<int>(slider->GetSize().Width / 2u), 10};
			const auto panel = scene._workspace->MainPanel();
			EXPECT_TRUE(panel->RouteHitTest(panel->GlobalToLocal(point)));
			return point;
		}
		static unsigned int ForcedChannel(const Scene& scene) { return scene._inputSubsystem->ForcedChannelOverride(); }
        static void OpenKeyboardModal(Scene& scene) { scene._workspace->OpenPopup(std::make_shared<gui::GuiPopup>()); }
        static void CloseKeyboardModal(Scene& scene) { scene._workspace->ClosePopups(); }

		static void StaleProjection(Scene& scene) { gui::WorkspaceTestAccess::SetProjection(*scene._workspace, glm::mat4(0.0f)); }
		static bool HasCurrentProjection(const Scene& scene)
		{
			const auto aspect = static_cast<float>(scene._sizeParams.Size.Width) / scene._sizeParams.Size.Height;
			const auto current = gui::WorkspaceTestAccess::Camera(*scene._workspace).Projection(aspect, gui::Workspace::StationCentre(scene._stations)) * gui::WorkspaceTestAccess::Camera(*scene._workspace).ViewMatrix();
			return scene._workspace->ViewProjection() == current;
		}
		static std::shared_ptr<gui::GuiHud> PrepareHud(Scene& scene)
		{
			std::scoped_lock lock(scene._sceneMutex);
			const bool alreadyClosed = (scene._audioEngine->_callbackAdmission.load(std::memory_order_acquire)
				& audio::AudioHost::_CallbackAdmissionClosed) != 0u;
			scene._audioEngine->CloseCallbackAdmission();
			scene._audioEngine->PublishPendingRigSnapshot(scene._rigCoordinator.Accepted());
			scene._audioEngine->ApplyPendingRigWhileQuiescent();
			if (!alreadyClosed) scene._audioEngine->ReopenCallbackAdmission();
			EXPECT_EQ(scene._rigCoordinator.Accepted()->Revision, scene._audioEngine->AppliedRigRevision());
			// Supply only the liveness hint. Publication still runs through the real
			// producer gate, stopped-reader barrier and input acknowledgement.
			AudioHeartbeat(scene);
			scene._workspace->Hud()->SetCableRevealHeld(true);
            std::vector<gui::GuiHud::StationAnchor> anchors;
            for(std::size_t index=0u;index<scene._stations.size();++index)
                if(const auto& station=scene._stations[index]) anchors.push_back({index,station->Name(),glm::dvec2{600.0+200.0*static_cast<double>(index),350.0},glm::vec4{1.0f}});
            scene._workspace->Hud()->SetStationAnchors(std::move(anchors));
			return scene._workspace->Hud();
		}
        static void ObserveHudRigSubmission(Scene& scene, std::optional<RigCoordinator::EditResult>& result)
        {
            std::scoped_lock lock(scene._sceneMutex);
            gui::GuiHudTestAccess::SetSubmitRigEdit(*scene._workspace->Hud(), [&scene, &result](const io::RigFile& candidate) {
                result = scene._RequestRigEditLocked(candidate);
                return *result == RigCoordinator::EditResult::Pending;
            });
        }
		static ManualTriggerRouting& Manual(Scene& scene) { return scene._manualRouting; }
		static void AudioHeartbeat(Scene& scene)
		{ scene._audioEngine->_audioCallbackHeartbeat.fetch_add(1u); }
		static void PublishRecoveredAudio(Scene& scene, const io::UserConfig::AudioSettings& settings)
		{
			auto lifecycle = ExcludeJob(scene);
			scene._audioEngine->CloseCallbackAdmission();
			const auto accepted = scene._rigCoordinator.Accepted();
			ASSERT_TRUE(scene._inputSubsystem->RequestCloseRigTriggerInputFromUi(accepted->Revision));
			ASSERT_TRUE(scene._operation._PublishAudioAvailability({scene._sceneMutex, scene._stations},
				scene._ControlEffects(), {settings.NumChannelsIn, {}, {}, true, false, true}, settings));
			ASSERT_TRUE(scene._inputSubsystem->OpenRigTriggerInput(scene._rigCoordinator.Accepted()->Revision));
			std::scoped_lock lock(scene._sceneMutex);
			ASSERT_TRUE(scene._workspace->Hud()->ApplyPendingRoutingConfig());
			AudioHeartbeat(scene);
		}
		static void AddHudTrigger(Scene& scene)
		{
			std::scoped_lock lock(scene._sceneMutex);
			gui::GuiHudTestAccess::AddTrigger(*scene._workspace->Hud());
		}
		static gui::RoutingEditAvailability RoutingAvailability(Scene& scene)
		{ std::scoped_lock lock(scene._sceneMutex); return scene._RoutingEditAvailability(); }
		static void PumpMembership(Scene& scene) { scene._AdvanceRigPublication(); }
		static auto HoldAudioReader(Scene& scene)
		{
			auto& host = *scene._audioEngine;
			return host.ReopenCallbackAdmission() && host.TryEnterCallback() ?
				std::make_unique<audio::AudioHost::CallbackLease>(host) : nullptr;
		}
		static bool ConfirmAtNextBlock(Scene& scene)
		{
			auto& host = *scene._audioEngine;
			host.CloseCallbackAdmission();
			auto reader = HoldAudioReader(scene);
			if (!reader) return false;
			std::promise<void> started;
			auto ready = started.get_future();
			auto boundary = std::async(std::launch::async, [&, prior = std::move(reader)]() mutable {
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
				started.set_value();
				while (!host._pendingBlockEdit.load(std::memory_order_acquire))
				{
					if (std::chrono::steady_clock::now() >= deadline) return false;
					std::this_thread::yield();
				}
				prior.reset();
				if (!host.TryEnterCallback()) return false;
				audio::AudioHost::CallbackLease lease(host);
				host.AdoptPreparedEditAtAudioBoundary();
				return true;
			});
			ready.wait();
			AnswerDitch(scene, true);
			const auto claimed = boundary.get();
			host.CloseCallbackAdmission();
			return claimed;
		}
		static void AudioBoundary(Scene& scene)
		{
			std::scoped_lock lock(scene._sceneMutex);
			const bool alreadyClosed = (scene._audioEngine->_callbackAdmission.load(std::memory_order_acquire)
				& audio::AudioHost::_CallbackAdmissionClosed) != 0u;
			scene._audioEngine->CloseCallbackAdmission();
			scene._audioEngine->ApplyPendingRigWhileQuiescent();
			if (!alreadyClosed) scene._audioEngine->ReopenCallbackAdmission();
		}
        static void CloseRecoveryGate(Scene& scene)
        {
            std::scoped_lock lock(scene._sceneMutex);
            scene._audioEngine->CloseCallbackAdmission();
            scene._operation.CloseSourceRecoveryGateLocked();
        }
		static void PumpTriggerStructuralActions(Scene& scene) { scene._PumpTriggerStructuralActions(); }
        static void StartRecording(Scene& scene, const std::shared_ptr<Trigger>& trigger,
            const io::UserConfig& cfg)
        {
            // The real job runner also consumes structural commands. Keep the
            // test's simulated audio/job handoff in the same critical section
            // as Scene's production structural pump.
            std::scoped_lock lock(scene._sceneMutex);
            trigger->AddInputChannel(0u);
            base::Action action;
            trigger->QueueExternalControlAction(true, true, action);
            trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt);
            trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
            trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt);
        }
    };
}

class SceneRoutingIntegrationTest : public testing::Test
{
protected:
	static void LayoutHud(const std::shared_ptr<base::GuiElement>& element)
	{
		if (auto stack = std::dynamic_pointer_cast<gui::GuiStackPanel>(element)) stack->ComputeLayout();
		if (auto scroll = std::dynamic_pointer_cast<gui::GuiScrollPanel>(element))
			if (scroll->Content()) LayoutHud(scroll->Content());
		for (unsigned int i = 0; i < 256; ++i)
		{ auto child = element->TryGetChild(static_cast<unsigned char>(i)); if (!child) break; LayoutHud(child); }
	}
	static void Settle(const std::shared_ptr<engine::Scene>& scene)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while ((!scene->CaptureCommittedRig() || engine::SourceLossIntegrationTestAccess::Busy(*scene)) && std::chrono::steady_clock::now() < deadline)
		{ engine::SourceLossIntegrationTestAccess::AudioBoundary(*scene); scene->CommitChanges(); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
	}
    static void ExecuteReset(const std::shared_ptr<engine::Scene>& scene,bool removeVsts,std::unique_lock<std::mutex>& job)
    {
        using Access=engine::SourceLossIntegrationTestAccess;
        actions::GuiAction reset; reset.ElementType=actions::GuiAction::ACTIONELEMENT_BUTTON; reset.Index=removeVsts ? 7215u : 7214u;
        scene->OnAction(reset); ASSERT_TRUE(Access::ResetDecision(*scene)); Access::ResolveReset(*scene,true);
        scene->PumpDeviceAndFileControls(); job.unlock();
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
        while(!Access::ControlIdle(*scene) && std::chrono::steady_clock::now()<deadline)
        { scene->PumpDeviceAndFileControls(); std::this_thread::yield(); }
        ASSERT_TRUE(Access::ControlIdle(*scene)); job=Access::ExcludeJob(*scene); scene->CommitChanges();
    }
    static io::JamFile::Station Station(std::string name)
	{
		io::JamFile::Station station{};
		station.Name = std::move(name);
		return station;
	}

	static io::RigFile::Trigger Trigger(std::string name, std::string target)
	{
		io::RigFile::Trigger trigger{};
		trigger.Id = name + "-id";
		trigger.Name = std::move(name);
		if (!target.empty()) trigger.StationTarget = std::move(target);
		return trigger;
	}

    class ScopedMuteDirectory
    {
    public:
        explicit ScopedMuteDirectory(const std::string& prefix) : Path(TestPaths::FixtureDirectory() /
            (prefix+std::to_string(utils::Timer::GetTime().time_since_epoch().count())))
        { if (!std::filesystem::create_directory(Path)) throw std::runtime_error("Mute fixture directory already exists"); }
        ~ScopedMuteDirectory() { std::error_code error; std::filesystem::remove_all(Path,error); }
        const std::filesystem::path Path;
    };

	static std::shared_ptr<engine::Scene> FreshScene(std::vector<io::JamFile::Station> stations,
		std::vector<io::RigFile::Trigger> triggers,
		std::function<bool(const io::RigFile&)> saveRig = [](const io::RigFile&) { return true; },
		std::vector<io::JamFile::TriggerHistory> histories = {},
		std::function<std::chrono::steady_clock::time_point()> routingNow = [] {
			return std::chrono::steady_clock::time_point{std::chrono::seconds(1)}; },
		std::function<void()> onJobStart = {})
	{
		io::JamFile jam{};
		jam.Stations = std::move(stations);
		jam.TriggerHistories = std::move(histories);
		auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)).value();
		rig.Triggers = std::move(triggers);
		for (const auto& trigger : rig.Triggers)
			for (const auto& id : trigger.CaptureInputs.Midi)
				if (std::none_of(rig.User.Midi.Devices.begin(), rig.User.Midi.Devices.end(),
					[&id](const auto& device) { return device.Id == id; }))
					rig.User.Midi.Devices.push_back({ id, true, id });
		engine::SceneParams params({ "" }, {}, { 640u, 480u });
		// No audio callback runs here; test-owned time keeps routing independent
		// of layout, gesture duration and machine scheduling.
		params.RoutingEditNow = std::move(routingNow);
		params.OnJobThreadStart = std::move(onJobStart);
		auto scene = engine::Scene::FromFile(params, std::move(jam), std::move(rig), L"", std::move(saveRig));
		return scene.has_value() ? scene.value() : nullptr;
	}

	static std::vector<std::pair<std::string, std::size_t>> Memberships(const std::shared_ptr<engine::Scene>& scene)
	{
		std::vector<std::pair<std::string, std::size_t>> result;
		const auto stations = scene->SnapshotStations();
		const auto rig = scene->AcceptedRigSnapshot();
		for (std::size_t stationIndex = 0u; stationIndex < stations.size(); ++stationIndex)
		{
			const auto count = rig ? static_cast<std::size_t>(std::count_if(rig->Triggers.begin(),
				rig->Triggers.end(), [stationIndex](const engine::RigSnapshotTrigger& trigger)
				{
					return trigger.StationIndex == stationIndex;
				})) : 0u;
			result.emplace_back(stations[stationIndex]->Name(), count);
		}
		return result;
	}

    static void CancelBackgroundPress(engine::Scene& scene, const actions::TouchAction& press,
        int cancellation, int chordButton)
    {
        switch (cancellation)
        {
        case 0:
            scene.OnAction(test::MakeSceneTouchMove({}, 0u));
            break;
        case 1:
            scene.OnInputFocusLost();
            break;
        case 2:
        {
            actions::KeyAction escape;
            escape.KeyChar = 27u;
            escape.KeyActionType = actions::KeyAction::KEY_DOWN;
            scene.OnAction(escape);
            break;
        }
        case 3:
            scene.Reset();
            break;
        case 4:
        {
            auto chord = press;
            chord.Index = chordButton;
            chord.MouseButtonsDown = 3u;
            scene.OnAction(chord);
            break;
        }
        }
    }
};

TEST_F(SceneRoutingIntegrationTest, StartedAudioSelectionShowsResolvedDeviceAndNegotiatedGeometry)
{
	io::RigFile rig{};
	rig.Name = "Audio selection";
	rig.User.Audio = { "default", 44100u, 64u, 10u, 20u, 4u, 8u, 8u };
	io::JamFile jam{};
	jam.Stations = { Station("Mic") };
	engine::SceneParams params({ "" }, {}, { 640u, 480u });
	unsigned int saves = 0u;
	auto created = engine::Scene::FromFile(params, jam, rig, L"",
		[&saves](const io::RigFile&) { ++saves; return true; });
	ASSERT_TRUE(created.has_value());
	auto scene = *created;
	audio::AsioInventory inventory;
	inventory.Devices = {{ 0u, "Primary ASIO device", true, "", 18u, 20u, {44100u, 48000u}, 48000u }};
	const audio::AudioStreamParams actual{ "Primary ASIO device", 48000u, 2u, 128u, 177u, 177u, 8u, 8u };
	EXPECT_EQ("Primary ASIO device", engine::SourceLossIntegrationTestAccess::StartedAudioSelection(*scene, inventory, actual));
	const auto draft = engine::SourceLossIntegrationTestAccess::AudioDraft(*scene);
	EXPECT_EQ(48000u, draft.SampleRate);
	EXPECT_EQ(128u, draft.BufSize);
	EXPECT_EQ(2u, draft.NumBuffers);
	EXPECT_EQ(8u, draft.NumChannelsIn);
	EXPECT_EQ(8u, draft.NumChannelsOut);
	ASSERT_TRUE(scene->AcceptedRigSnapshot());
	EXPECT_EQ("default", scene->AcceptedRigSnapshot()->Rig.User.Audio.Name);
	EXPECT_EQ(64u, scene->AcceptedRigSnapshot()->Rig.User.Audio.BufSize);
	EXPECT_EQ(0u, saves);
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, AudioDraftRequiresApplyAndTabLeaveCanStayRevertOrApply)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		audio::AsioInventory inventory;
		inventory.Devices = {{0u, "Test ASIO", true, "", 2u, 2u, {44100u}, 44100u}};
		Access::StartedAudioSelection(*scene, inventory, {"Test ASIO", 44100u, 2u, 128u, 0u, 0u, 2u, 2u});
		auto panel = Access::SettingsPanel(*scene);
		panel->SetPage(gui::SettingsPage::Audio);
		EXPECT_FALSE(Access::AudioDraftChanged(*scene));
		EXPECT_FALSE(Access::AudioApplyEnabled(*scene));

		Access::RequestSettingsPage(*scene, gui::SettingsPage::Timing);
		EXPECT_EQ(gui::SettingsPage::Timing, panel->Page());
		EXPECT_FALSE(Access::AudioLeaveChoice(*scene));

		panel->SetPage(gui::SettingsPage::Audio);
		auto inputCount = Access::AudioInput(*scene, 0u);
		ASSERT_TRUE(inputCount);
		ASSERT_TRUE(inputCount->RequestFocus());
		inputCount->SetText(inputCount->Value() == 1.0 ? "2" : "1", false);
		EXPECT_FALSE(Access::AudioDraftChanged(*scene));
		EXPECT_FALSE(Access::AudioApplyPending(*scene));
		EXPECT_EQ(Access::ConfiguredAudio(*scene), Access::SubmittedAudio(*scene));

		Access::RequestSettingsPage(*scene, gui::SettingsPage::Timing);
		ASSERT_TRUE(Access::AudioLeaveChoice(*scene));
		ASSERT_EQ(gui::SettingsPage::Audio, panel->Page());
		ASSERT_EQ(gui::SettingsPage::Timing, Access::AudioLeavePage(*scene));
		ASSERT_TRUE(Access::AudioDraftChanged(*scene));
		ASSERT_TRUE(Access::AudioApplyEnabled(*scene));
		EXPECT_FALSE(Access::AudioApplyPending(*scene));
		Access::ResolveAudioLeave(*scene, 0u); // Stay
		Access::PumpAudioSettings(*scene);
		EXPECT_EQ(gui::SettingsPage::Audio, panel->Page());
		EXPECT_FALSE(Access::AudioLeavePage(*scene));
		ASSERT_TRUE(Access::AudioDraftChanged(*scene));
		EXPECT_EQ(Access::ConfiguredAudio(*scene), Access::SubmittedAudio(*scene));

		Access::RequestSettingsPage(*scene, gui::SettingsPage::Timing);
		ASSERT_TRUE(Access::AudioLeaveChoice(*scene));
		Access::ResolveAudioLeave(*scene, 1u); // Revert
		Access::PumpAudioSettings(*scene);
		EXPECT_EQ(gui::SettingsPage::Timing, panel->Page());
		EXPECT_FALSE(Access::AudioDraftChanged(*scene));
		EXPECT_FALSE(Access::AudioApplyPending(*scene));

		panel->SetPage(gui::SettingsPage::Audio);
		actions::GuiAction manualLatency;
		manualLatency.ElementType = actions::GuiAction::ACTIONELEMENT_RADIO;
		manualLatency.Index = 7220u;
		manualLatency.Data = actions::GuiAction::GuiInt{1};
		scene->OnAction(manualLatency);
		ASSERT_TRUE(Access::AudioDraftChanged(*scene));
		EXPECT_FALSE(Access::AudioDraftComplete(*scene));
		EXPECT_FALSE(Access::AudioApplyEnabled(*scene));
		Access::RequestSettingsPage(*scene, gui::SettingsPage::Timing);
		ASSERT_TRUE(Access::AudioLeaveChoice(*scene));
		Access::ResolveAudioLeave(*scene, 2u); // An invalid apply request must be ignored.
		Access::PumpAudioSettings(*scene);
		EXPECT_EQ(gui::SettingsPage::Audio, panel->Page());
		EXPECT_FALSE(Access::AudioApplyPending(*scene));
		EXPECT_FALSE(Access::AudioLeavePage(*scene));
		Access::RequestSettingsPage(*scene, gui::SettingsPage::Timing);
		ASSERT_TRUE(Access::AudioLeaveChoice(*scene));
		Access::ResolveAudioLeave(*scene, 1u);
		Access::PumpAudioSettings(*scene);
		EXPECT_EQ(gui::SettingsPage::Timing, panel->Page());

		panel->SetPage(gui::SettingsPage::Audio);
		Access::RefreshDevicePage(*scene);
		inputCount = Access::AudioInput(*scene, 0u);
		inputCount->SetValue(1.0, true);
		Access::ApplyAudio(*scene);
		ASSERT_TRUE(Access::AudioApplyPending(*scene));
		EXPECT_EQ(gui::SettingsPage::Audio, panel->Page());
		Access::RequestSettingsPage(*scene, gui::SettingsPage::Timing);
		EXPECT_TRUE(Access::AudioApplyPending(*scene));
		EXPECT_FALSE(Access::AudioLeaveChoice(*scene));
		EXPECT_EQ(gui::SettingsPage::Audio, panel->Page());
		Access::CompleteAudioApply(*scene, false);
		EXPECT_EQ(gui::SettingsPage::Audio, panel->Page());
		EXPECT_TRUE(Access::AudioApplyEnabled(*scene));
		Access::RequestSettingsPage(*scene, gui::SettingsPage::Timing);
		ASSERT_TRUE(Access::AudioLeaveChoice(*scene));
		Access::ResolveAudioLeave(*scene, 2u);
		Access::PumpAudioSettings(*scene);
		ASSERT_TRUE(Access::AudioApplyPending(*scene));
		EXPECT_EQ(1u, Access::SubmittedAudio(*scene).NumChannelsIn);
		Access::CompleteAudioApply(*scene, true);
		EXPECT_EQ(gui::SettingsPage::Timing, panel->Page());
		EXPECT_FALSE(Access::AudioDraftChanged(*scene));
		EXPECT_FALSE(Access::AudioApplyEnabled(*scene));
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SampleRateChoicesFollowDeviceAndSupersedePendingRate)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		audio::AsioInventory inventory;
		inventory.Devices = {{0u, "Device A", true, "", 2u, 2u, {44100u, 48000u}, 44100u},
			{1u, "Device B", true, "", 2u, 2u, {32000u, 96000u}, 96000u},
			{2u, "Device C", true, "", 2u, 2u, {44100u, 48000u}, 48000u}};
		const audio::AudioStreamParams actual{"Device A", 44100u, 2u, 128u, 0u, 0u, 2u, 2u};
		Access::StartedAudioSelection(*scene, inventory, actual);
		EXPECT_EQ("44100 Hz", Access::SampleRateText(*scene));
		Access::ChooseSampleRate(*scene, 1);
		EXPECT_EQ(48000u, Access::AudioDraft(*scene).SampleRate);
		const auto pendingRevision = Access::AudioRevision(*scene);
		Access::ChooseAudio(*scene, 2);
		EXPECT_GT(Access::AudioRevision(*scene), pendingRevision);
		// C also supports 48000 Hz, but a pending edit on A must not carry over.
		EXPECT_EQ(44100u, Access::AudioDraft(*scene).SampleRate);
		Access::RefreshDevicePage(*scene);
		EXPECT_EQ("44100 Hz", Access::SampleRateText(*scene));
		Access::ChooseSampleRate(*scene, 1);

		Access::ChooseAudio(*scene, 1);
		EXPECT_EQ("Device B", Access::AudioDraft(*scene).Name);
		EXPECT_EQ(96000u, Access::AudioDraft(*scene).SampleRate);
		// The old dropdown can still send an action until the next UI refresh.
		Access::ChooseSampleRate(*scene, 0);
		EXPECT_EQ(96000u, Access::AudioDraft(*scene).SampleRate);
		Access::RefreshDevicePage(*scene);
		EXPECT_EQ("96000 Hz", Access::SampleRateText(*scene));
		Access::ChooseSampleRate(*scene, 0);
		EXPECT_EQ(32000u, Access::AudioDraft(*scene).SampleRate);
		EXPECT_EQ(44100u, Access::SubmittedAudio(*scene).SampleRate);
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, DeviceWithIncompatibleRateKeepsRunningRateVisibleWithTakes)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		audio::AsioInventory inventory;
		inventory.Devices = {{0u, "Device A", true, "", 2u, 2u, {44100u}, 44100u},
			{1u, "Device B", true, "", 2u, 2u, {48000u}, 48000u}};
		const audio::AudioStreamParams actual{"Device A", 44100u, 2u, 128u, 0u, 0u, 2u, 2u};
		Access::StartedAudioSelection(*scene, inventory, actual);
		auto station = scene->SnapshotStations().front();
		station->AddTake();
		scene->CommitChanges();
		const auto beforeSelection = Access::SubmittedAudio(*scene);
		Access::ChooseAudio(*scene, 1);
		EXPECT_EQ("Device B", Access::AudioDraft(*scene).Name);
		EXPECT_EQ(44100u, Access::AudioDraft(*scene).SampleRate);
		EXPECT_EQ(beforeSelection, Access::SubmittedAudio(*scene));
		Access::RefreshDevicePage(*scene);
		EXPECT_EQ("44100 Hz (unavailable)", Access::SampleRateText(*scene));
		const auto revision = Access::AudioRevision(*scene);
		Access::ChooseSampleRate(*scene, 1);
		EXPECT_EQ(revision, Access::AudioRevision(*scene));
		EXPECT_EQ(44100u, Access::AudioDraft(*scene).SampleRate);
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ChannelControlsUseSelectedDeviceLimits)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		audio::AsioInventory inventory;
		inventory.Devices = {{0u, "Device A", true, "", 4u, 6u, {44100u}, 44100u},
			{1u, "Device B", true, "", 1u, 2u, {44100u}, 44100u}};
		const audio::AudioStreamParams actual{"Device A", 44100u, 2u, 128u, 0u, 0u, 2u, 2u};
		Access::StartedAudioSelection(*scene, inventory, actual);
		Access::AudioChannels(*scene, 0u, 99.0);
		Access::AudioChannels(*scene, 1u, 99.0);
		EXPECT_EQ(4u, Access::AudioDraft(*scene).NumChannelsIn);
		EXPECT_EQ(6u, Access::AudioDraft(*scene).NumChannelsOut);

		Access::ChooseAudio(*scene, 1);
		Access::RefreshDevicePage(*scene);
		Access::AudioChannels(*scene, 0u, 99.0);
		Access::AudioChannels(*scene, 1u, 99.0);
		EXPECT_EQ(1u, Access::AudioDraft(*scene).NumChannelsIn);
		EXPECT_EQ(2u, Access::AudioDraft(*scene).NumChannelsOut);
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, HaloSelectionIncludesMidiOnlyModelsAndClearsOnDeselect)
{
	auto scene = FreshScene({ Station("Keys") }, {});
	ASSERT_TRUE(scene);
	const auto stations = scene->SnapshotStations();
	ASSERT_EQ(1u, stations.size());
	auto station = stations.front();
	auto take = station->AddTake();
	take->Record({}, station->Name(), { 0u }, { "Keys" });
	scene->CommitChanges();
	ASSERT_EQ(1u, take->GetMidiLoops().size());
	auto model = take->GetMidiLoops().front()->Model();
	ASSERT_TRUE(model);
	station->DeSelect();
	take->DeSelect();
	EXPECT_FALSE(scene->HasSelection());

	// A MIDI model can be selected independently of its aggregate take state.
	model->Select();
	EXPECT_TRUE(scene->HasSelection());
	model->DeSelect();
	EXPECT_FALSE(scene->HasSelection());
	take->Select();
	EXPECT_TRUE(scene->HasSelection());
	take->DeSelect();
	EXPECT_FALSE(scene->HasSelection());
	station->Select();
	EXPECT_TRUE(scene->HasSelection());
	station->DeSelect();
	EXPECT_FALSE(scene->HasSelection());
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ConfiguredMissingMidiSourceCreatesEditableTakeThroughActivateControl)
{
    auto configured = Trigger("record", "Keys");
    configured.CaptureInputs.Midi = { "missing" };
    auto scene = FreshScene({ Station("Keys") }, { configured });
    ASSERT_TRUE(scene);
    // This test simulates both owners; exclude the real structural job consumer.
    auto jobExclusion = engine::SourceLossIntegrationTestAccess::ExcludeJob(*scene);
    auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
    auto station = scene->SnapshotStations().front();
    station->SetAllowedMidiChannels({ 1 });
    // Confirm the real empty inventory, without manually adding a runtime source.
    engine::SourceLossIntegrationTestAccess::Confirm(*scene, {}, {}, {});
    io::UserConfig cfg;
    cfg.Trigger = { 0u, 0u };
    base::Action action;
	std::uint32_t boundary = 0u;
    auto press = [&](bool down) {
        trigger->QueueExternalControlAction(true, down, action);
		station->BeginCaptureAudioBoundary(boundary, boundary, boundary);
        trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt, 0u, boundary);
        trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
        trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt);
        scene->CommitChanges();
    };
    press(true); press(false);
    ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    ASSERT_EQ(1u, station->GetLoopTakeSnapshot().size());
    auto take = station->GetLoopTakeSnapshot().front();
    EXPECT_TRUE(take->GetLoops().empty());
    ASSERT_EQ(16u, take->GetMidiLoops().size());
    ASSERT_EQ(16u, take->MidiLoopDevices().size());
    ASSERT_EQ(16u, take->MidiLoopChannels().size());
    for (auto stream = 0u; stream < 16u; ++stream)
    {
        EXPECT_EQ("missing",take->MidiLoopDevices()[stream]);
        EXPECT_EQ(stream,take->MidiLoopChannels()[stream]);
    }
    trigger->OnTick(utils::Timer::GetTime(), 256u, cfg, std::nullopt);
	boundary += 256u;
    press(true); press(false);
	station->CompleteMidiIngressPump(boundary + 4410u);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    for (const auto& stream : take->GetMidiLoops())
    {
        EXPECT_GT(stream->CompletedLengthForEditor(), 0u);
        EXPECT_EQ(0u, stream->EventCount());
    }
    jobExclusion.unlock();
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SimultaneousCaptureStartsAppendByTriggerIdAcrossRigFileOrders)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto first = Trigger("a", "Keys");
	auto second = Trigger("z", "Keys");
	first.CaptureInputs.Midi = {"first"};
	second.CaptureInputs.Midi = {"second"};
	for (const bool reversed : {false, true})
	{
		SCOPED_TRACE(reversed);
		auto scene = FreshScene({Station("Keys")}, reversed
			? std::vector{second, first} : std::vector{first, second});
		ASSERT_TRUE(scene);
		auto job = Access::ExcludeJob(*scene);
		const auto rig = scene->AcceptedRigSnapshot();
		ASSERT_EQ(reversed ? second.Id : first.Id, rig->Triggers.front().Id);
		const auto station = scene->SnapshotStations().front();
		const auto when = utils::Timer::GetTime();
		io::UserConfig cfg;
		cfg.Trigger = {0u, 0u};
		base::Action action;
		Access::WhileSceneLocked(*scene, [&] {
			station->BeginCaptureAudioBoundary(0u, 0u, 0u);
			for (const auto& row : rig->Triggers)
				ASSERT_TRUE(row.Instance->QueueExternalControlAction(true, true, action, rig->Revision).IsEaten);
			for (const auto& row : rig->Triggers)
				row.Instance->OnTick(when, 0u, cfg, std::nullopt, rig->Revision, 0u);
		});
		Access::PumpTriggerStructuralActions(*scene);
		scene->CommitChanges();
		const auto takes = station->GetLoopTakeSnapshot();
		ASSERT_EQ(2u, takes.size());
		ASSERT_FALSE(takes[0]->MidiLoopDevices().empty());
		ASSERT_FALSE(takes[1]->MidiLoopDevices().empty());
		EXPECT_EQ("first", takes[0]->MidiLoopDevices().front());
		EXPECT_EQ("second", takes[1]->MidiLoopDevices().front());
		job.unlock();
		scene->Shutdown();
	}
}

TEST_F(SceneRoutingIntegrationTest, SuccessfulMidiConnectionLossCancelsCaptureThroughStoppedRecovery)
{
    auto configured = Trigger("record", "Keys");
    configured.CaptureInputs.Audio = { {0u} };
    configured.CaptureInputs.Midi = { "lost" };
    auto scene = FreshScene({ Station("Keys") }, { configured });
    ASSERT_TRUE(scene);
    auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
    ASSERT_TRUE(trigger);
    // This fixture simulates the job/audio owners; exclude the real job runner.
    auto jobExclusion = engine::SourceLossIntegrationTestAccess::ExcludeJob(*scene);
    // Boundary route setup substitutes actual successfully opened capture names.
    trigger->AddMidiInputDevice("lost");
    trigger->AddInputChannel(0u);
    base::Action action;
    io::UserConfig cfg;
    trigger->QueueExternalControlAction(true, true, action);
    trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt);
    trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
    trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt);
    ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    midi::MidiConnectionResult previous;
    previous.Connected.push_back({ 0u, "lost", "lost 0" });
    previous.ConnectedRegistryIds = { "lost" };
    midi::MidiConnectionResult failed;
    failed.Inventory.Error = "transient inventory failure";
    engine::SourceLossIntegrationTestAccess::Confirm(*scene, previous, failed, {});
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
    midi::MidiConnectionResult reopened;
    reopened.Connected = previous.Connected;
    reopened.ConnectedRegistryIds = previous.ConnectedRegistryIds;
    engine::SourceLossIntegrationTestAccess::Confirm(*scene, previous, reopened, { "lost" });
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
    engine::SourceLossIntegrationTestAccess::Confirm(*scene, reopened, {}, {});
    ASSERT_TRUE(trigger->HasPendingSourceLoss());
    for (unsigned int step = 0u; step < 4u; ++step)
        engine::SourceLossIntegrationTestAccess::Recover(*scene);
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState());
    EXPECT_TRUE(trigger->GetTakes().empty());
    jobExclusion.unlock();
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ResetRetiresSixtyFourRestoredHistoryPinsAndAllowsRecording)
{
    struct SidecarCleanup
    {
        std::filesystem::path Path;
        ~SidecarCleanup() { std::error_code error; std::filesystem::remove(Path, error); }
    } sidecar{ TestPaths::FixtureDirectory() / ("jamma-source-loss-" + utils::GetGuid() + ".jammidi") };
    io::NativeMidiSidecar::Stream contents;
    contents.LogicalLength = 100u;
    contents.Events.push_back({ 0u, 0x90u, 60u, 100u });
    {
        std::ofstream output(sidecar.Path, std::ios::binary);
        ASSERT_TRUE(output);
        ASSERT_TRUE(io::NativeMidiSidecar::ToStream(contents, output));
    }
    auto descriptor = Station("restored-reset");
    auto configured = Trigger("restored-trigger", descriptor.Name);
    configured.Id = "restored-trigger-id";
    io::JamFile::TriggerHistory history;
    history.TriggerId = configured.Id;
    for (unsigned int index = 0u; index < 64u; ++index)
    {
        io::JamFile::LoopTake take{};
        take.Name = "restored-" + std::to_string(index);
        // Station::FromFile uses this persisted name as LoopTakeParams::Id.
        take.MidiPlayLength = 100u;
        take.MidiStreams.push_back({ sidecar.Path.string(), 0u, "healthy", 100u, 0u });
        descriptor.LoopTakes.push_back(take);
        history.Takes.push_back({ static_cast<unsigned int>(engine::TriggerTake::SOURCE_ADC), "", take.Name });
    }
    auto scene = FreshScene({ descriptor }, { configured }, {}, { history });
    ASSERT_TRUE(scene);
    auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
    auto station = scene->SnapshotStations().front();
    ASSERT_EQ(64u, trigger->GetTakes().size());
    ASSERT_EQ(64u, station->GetLoopTakeSnapshot().size());
    const auto externallyRetainedTarget = station->GetLoopTakeSnapshot().front();
    ASSERT_EQ(history.Takes.front().TargetTakeId, externallyRetainedTarget->Id());
    ASSERT_EQ(station, trigger->GetTakes().front().Receiver);
    station->Reset();
    scene->CommitChanges();
    io::UserConfig cfg;
    for (unsigned int step = 0u; step < 130u; ++step)
        engine::SourceLossIntegrationTestAccess::Recover(*scene);
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_FALSE(trigger->HasPendingSourceLoss());
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::RecoveryGateIsClosed(*scene));
    EXPECT_TRUE(externallyRetainedTarget->IsTriggerCaptureInactive());
    engine::SourceLossIntegrationTestAccess::StartRecording(*scene, trigger, cfg);
    EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ShutdownPreventsRecoveryFromReopeningAdmission)
{
    auto scene = FreshScene({ Station("shutdown") }, {});
    ASSERT_TRUE(scene);
    engine::SourceLossIntegrationTestAccess::CloseRecoveryGate(*scene);
    scene->Shutdown();
    engine::SourceLossIntegrationTestAccess::Recover(*scene);
    EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::RecoveryGateIsClosed(*scene));
}

TEST_F(SceneRoutingIntegrationTest, TakeClicksSelectAndToggleMuteWithoutChangingSibling)
{
	auto scene = FreshScene({ Station("Keys") }, {});
	ASSERT_TRUE(scene);
	const auto station = scene->SnapshotStations().front();
	const auto take = station->AddTake();
	const auto sibling = station->AddTake();
	scene->CommitChanges();
	actions::GuiAction view;
	view.ElementType = actions::GuiAction::ACTIONELEMENT_RADIO;
	view.Index = 100u;
	view.Data = actions::GuiAction::GuiInt{ engine::Scene::VIEW_LOOPTAKE };
	scene->OnAction(view);
	std::vector<unsigned char> pickPath;
	for (const auto index : take->GlobalId())
		pickPath.push_back(static_cast<unsigned char>(index + 1u));
	scene->SetHover3d(pickPath, base::Action::MODIFIER_NONE);

	actions::TouchAction click;
	click.Touch = actions::TouchAction::TOUCH_MOUSE;
	click.Position = { -100, -100 }; // Avoid the 2D controls; use the picked take.
	click.Modifiers = base::Action::MODIFIER_NONE;
	click.Index = 0;
	click.State = actions::TouchAction::TOUCH_DOWN;
	scene->OnAction(click);
	click.State = actions::TouchAction::TOUCH_UP;
	scene->OnAction(click);
	EXPECT_TRUE(take->IsSelected());
	EXPECT_FALSE(sibling->IsSelected());

	click.Index = 1;
	for (const bool muted : { true, false })
	{
		const auto before=take->IsMuted();
		click.State = actions::TouchAction::TOUCH_DOWN;
		scene->OnAction(click);
		click.State = actions::TouchAction::TOUCH_UP;
		scene->OnAction(click);
        EXPECT_EQ(muted,engine::SourceLossIntegrationTestAccess::DesiredMute(*scene,{engine::GroupTargetKind::Take,station->Id(),take->Id(),{}}));
        EXPECT_EQ(before,take->IsMuted());
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
		EXPECT_EQ(muted, take->IsMuted());
		EXPECT_FALSE(sibling->IsMuted());
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ExpandedRackSuppressesOtherStationsAndRestoresOnLeavingView)
{
	auto scene = FreshScene({ Station("Keys"), Station("Bass") }, {});
	ASSERT_TRUE(scene);
	scene->SetSize({ 640, 480 });
	const auto stations = scene->SnapshotStations();
	const auto rack = stations[0]->GetGuiRack();
	const auto otherRack = stations[1]->GetGuiRack();
	rack->SetPosition({ 100, 100 });
	otherRack->SetPosition({ 300, 100 });
	scene->AdvanceUiAnimations();
	auto& controls = engine::SourceLossIntegrationTestAccess::Workspace(*scene).Racks();
	const auto ownView = controls.LiveView(stations[0]);
	const auto otherView = controls.LiveView(stations[1]);
	ASSERT_TRUE(ownView && otherView);
	const auto otherPanel = otherView->Parent();
	ASSERT_TRUE(otherPanel && otherPanel->IsVisible());
	const auto arrow = otherPanel->TryGetChild(1u);
	ASSERT_TRUE(arrow);
	const auto arrowPoint = arrow->Position() + utils::Position2d{16, 10};
	ASSERT_EQ(arrow, otherPanel->FindTopmostDescendant(arrowPoint));
	rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	scene->AdvanceUiAnimations();
	ASSERT_EQ(gui::GuiRackParams::RACK_CHANNELS, rack->GetRackState());
	EXPECT_TRUE(rack->GetMasterSlider()->Parent()->IsVisible());
	EXPECT_FALSE(otherRack->GetMasterSlider()->Parent()->IsVisible());
	EXPECT_TRUE(ownView->Parent()->IsVisible());
	EXPECT_FALSE(otherPanel->IsVisible());
	EXPECT_FALSE(otherPanel->FindTopmostDescendant(arrowPoint));

	// Closing just the router still leaves an expanded channel rack.
	rack->SetRackState(gui::GuiRackParams::RACK_ROUTER, true);
	scene->AdvanceUiAnimations();
	EXPECT_FALSE(otherPanel->IsVisible());
	rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	scene->AdvanceUiAnimations();
	EXPECT_FALSE(otherRack->GetMasterSlider()->Parent()->IsVisible());
	EXPECT_FALSE(otherPanel->IsVisible());
	rack->SetRackState(gui::GuiRackParams::RACK_MASTER, true);
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(otherRack->GetMasterSlider()->Parent()->IsVisible());
	EXPECT_EQ(arrow, otherPanel->FindTopmostDescendant(arrowPoint));

	const auto grid = rack->VstRack();
	grid->SetChannelsCollapsed(false);
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(grid->IsPresented());
	EXPECT_TRUE(ownView->Parent()->IsVisible());
	EXPECT_FALSE(otherRack->MasterControlsVisible());
	EXPECT_FALSE(otherPanel->IsVisible());
	grid->SetChannelsCollapsed(true);
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(otherRack->MasterControlsVisible());
	EXPECT_TRUE(otherPanel->IsVisible());

	rack->SetRackState(gui::GuiRackParams::RACK_ROUTER, true);
	rack->SetPosition({ -10000, 100 });
	scene->AdvanceUiAnimations();
	EXPECT_EQ(gui::GuiRackParams::RACK_MASTER, rack->GetRackState());
	EXPECT_TRUE(otherRack->GetMasterSlider()->Parent()->IsVisible());
	EXPECT_TRUE(otherPanel->IsVisible());
	rack->SetPosition({ 100, 100 });
	scene->AdvanceUiAnimations();
	EXPECT_EQ(gui::GuiRackParams::RACK_MASTER, rack->GetRackState());
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, TakeFadersRouterAndMidiGridEachNeedTheWholeStack)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Keys"), Station("Bass") }, {});
	ASSERT_TRUE(scene);
	scene->SetSize({ 1280, 900 });
	const auto stations = scene->SnapshotStations();
	const auto first = stations[0]->AddTake();
	const auto second = stations[0]->AddTake();
	const auto other = stations[1]->AddTake();
	scene->CommitChanges();
	Access::SelectTakeDepth(*scene);
	scene->AdvanceUiAnimations();
	const auto rack = first->GetGuiRack();
	const auto sibling = second->GetGuiRack();
	const auto peer = other->GetGuiRack();
	const auto view = Access::Workspace(*scene).Racks().LiveView(stations[1]);
	ASSERT_TRUE(view && view->Parent()->IsVisible());
	const auto slider = sibling->GetMasterSlider();
	const auto point = slider->Position() + utils::Position2d{10, 10};
	ASSERT_EQ(slider, sibling->FindTopmostDescendant(point));

	rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	scene->AdvanceUiAnimations();
	ASSERT_TRUE(rack->MasterControlsVisible());
	EXPECT_FALSE(sibling->FindTopmostDescendant(point));
	EXPECT_FALSE(peer->MasterControlsVisible());
	EXPECT_FALSE(view->Parent()->IsVisible());

	rack->SetRackState(gui::GuiRackParams::RACK_ROUTER, true);
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(rack->MasterControlsVisible());
	EXPECT_FALSE(sibling->FindTopmostDescendant(point));
	EXPECT_FALSE(peer->MasterControlsVisible());
	rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	scene->AdvanceUiAnimations();
	EXPECT_FALSE(sibling->FindTopmostDescendant(point));
	rack->SetRackState(gui::GuiRackParams::RACK_MASTER, true);
	scene->AdvanceUiAnimations();
	EXPECT_EQ(slider, sibling->FindTopmostDescendant(point));

	// The restored row can now open its MIDI grid.
	sibling->VstRack()->SetChannelsCollapsed(false);
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(sibling->VstRack()->IsPresented());
	EXPECT_FALSE(sibling->VstRack()->ChannelsCollapsed());
	EXPECT_FALSE(rack->MasterControlsVisible());
	EXPECT_FALSE(peer->MasterControlsVisible());
	sibling->VstRack()->SetChannelsCollapsed(true);
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(rack->MasterControlsVisible());
	EXPECT_TRUE(peer->MasterControlsVisible());
	EXPECT_TRUE(view->Parent()->IsVisible());
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, OpeningDropDownsKeepsTheStationRackVisible)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Keys") }, {});
	ASSERT_TRUE(scene);
	scene->SetSize({ 1200, 800 });
	auto& workspace = Access::Workspace(*scene);
	const auto station = scene->SnapshotStations().front();
	scene->AdvanceUiAnimations();
	const auto liveView = workspace.Racks().LiveView(station);
	ASSERT_TRUE(liveView && liveView->Parent());
	const auto panel = liveView->Parent();
	ASSERT_TRUE(panel->IsVisible());

	const auto collapser = panel->TryGetChild(1u);
	ASSERT_TRUE(collapser);
	actions::GuiAction expand;
	expand.ElementType = actions::GuiAction::ACTIONELEMENT_TOGGLE;
	expand.Index = collapser->Index();
	panel->OnAction(expand);
	workspace.Racks().Pump();
	scene->AdvanceUiAnimations();
	const auto mode = std::dynamic_pointer_cast<gui::GuiDropDown>(panel->TryGetChild(2u));
	const auto templateView = panel->TryGetChild(4u);
	ASSERT_TRUE(mode && mode->IsVisible());
	ASSERT_TRUE(templateView && templateView->IsVisible());

	mode->Open();
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(mode->IsOpen());
	EXPECT_TRUE(panel->IsVisible());
	EXPECT_TRUE(templateView->IsVisible());
	mode->Close();

	auto params = gui::GuiDropDownParams::PanelInput(160u);
	params.Items = { "Device A", "Device B" };
	auto device = std::make_shared<gui::GuiDropDown>(params);
	device->SetPopupManager(&workspace.Popups());
	device->Open();
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(device->IsOpen());
	EXPECT_TRUE(panel->IsVisible());
	device->Close();

	workspace.OpenPopup(std::make_shared<gui::GuiPopup>());
	scene->AdvanceUiAnimations();
	EXPECT_FALSE(panel->IsVisible());
	workspace.CloseTopPopup();
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(panel->IsVisible());
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SelectingAnotherTakeCollapsesRackButHoverAndRackInputPreserveIt)
{
	auto scene = FreshScene({ Station("Keys") }, {});
	ASSERT_TRUE(scene);
	scene->SetSize({ 1280, 900 });
	const auto station = scene->SnapshotStations().front();
	const auto take = station->AddTake();
	const auto sibling = station->AddTake();
	scene->CommitChanges();
	actions::GuiAction view;
	view.ElementType = actions::GuiAction::ACTIONELEMENT_RADIO;
	view.Index = 100u;
	view.Data = actions::GuiAction::GuiInt{ engine::Scene::VIEW_LOOPTAKE };
	scene->OnAction(view);
	const auto rack = take->GetGuiRack();
	rack->SetPosition({ 500, 400 });
	rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
	const auto stationRack = station->GetGuiRack();
	const auto stationGrid = stationRack->VstRack(); ASSERT_TRUE(stationGrid);
	const auto takeGrid = rack->VstRack(); ASSERT_TRUE(takeGrid);
	stationGrid->SetChannelsCollapsed(false); takeGrid->SetChannelsCollapsed(false);
	// Opening a Take grid deliberately closes its Station sibling. Rack input
	// must preserve this accepted state, rather than reopen the sibling.
	ASSERT_TRUE(stationGrid->ChannelsCollapsed());
	ASSERT_FALSE(takeGrid->ChannelsCollapsed());
	const auto allowed = station->AllowedMidiChannels();
	const auto midiRoutes = station->MidiChannelRoutes();
	const auto gain = stationRack->GetMasterSlider()->Value();
	scene->AdvanceUiAnimations();
	ASSERT_EQ(gui::GuiRackParams::RACK_CHANNELS, rack->GetRackState());

	std::vector<unsigned char> pickPath;
	for (const auto index : sibling->GlobalId())
		pickPath.push_back(static_cast<unsigned char>(index + 1u));
	scene->SetHover3d(pickPath, base::Action::MODIFIER_NONE);
	EXPECT_EQ(gui::GuiRackParams::RACK_CHANNELS, rack->GetRackState());

	// Exercise the scene's actual press/release capture path for the master.
	const auto slider = rack->GetMasterSlider();
	const auto sliderPosition = slider->GlobalPosition();
	actions::TouchAction click;
	click.Touch = actions::TouchAction::TOUCH_MOUSE;
	click.Position = { sliderPosition.X + 10, sliderPosition.Y + 10 };
	click.Index = 0;
	click.State = actions::TouchAction::TOUCH_DOWN;
	const auto rackPress = scene->OnAction(click);
	ASSERT_TRUE(rackPress.IsEaten);
	EXPECT_EQ(slider, rackPress.ActiveElement.lock());
	click.State = actions::TouchAction::TOUCH_UP;
	scene->OnAction(click);
	EXPECT_EQ(gui::GuiRackParams::RACK_CHANNELS, rack->GetRackState());
	EXPECT_TRUE(stationGrid->ChannelsCollapsed());
	EXPECT_FALSE(takeGrid->ChannelsCollapsed());

	actions::TouchMoveAction move;
	move.Touch = actions::TouchAction::TOUCH_MOUSE;
	move.Position = { -100, -100 };
	scene->OnAction(move);
	scene->SetHover3d(pickPath, base::Action::MODIFIER_NONE);
	click.Position = { -100, -100 };
	click.State = actions::TouchAction::TOUCH_DOWN;
	scene->OnAction(click);
	click.State = actions::TouchAction::TOUCH_UP;
	scene->OnAction(click);
	EXPECT_TRUE(sibling->IsSelected());
	EXPECT_EQ(gui::GuiRackParams::RACK_MASTER, rack->GetRackState());
	EXPECT_TRUE(sibling->GetGuiRack()->GetMasterSlider()->Parent()->IsVisible());
	EXPECT_TRUE(stationGrid->ChannelsCollapsed()); EXPECT_TRUE(takeGrid->ChannelsCollapsed());
	EXPECT_EQ(allowed, station->AllowedMidiChannels()); EXPECT_EQ(midiRoutes, station->MidiChannelRoutes());
	EXPECT_DOUBLE_EQ(gain, stationRack->GetMasterSlider()->Value());

	// A background click clears selection and restores every master control.
	rack->SetRackState(gui::GuiRackParams::RACK_ROUTER, true);
	// The station faders are already MASTER; its grid can still be independently open.
	stationGrid->SetChannelsCollapsed(false); takeGrid->SetChannelsCollapsed(false);
	scene->AdvanceUiAnimations();
	scene->SetHover3d({}, base::Action::MODIFIER_NONE);
	click.State = actions::TouchAction::TOUCH_DOWN;
	scene->OnAction(click);
	click.State = actions::TouchAction::TOUCH_UP;
	scene->OnAction(click);
	EXPECT_FALSE(scene->HasSelection());
	EXPECT_TRUE(stationGrid->ChannelsCollapsed()); EXPECT_TRUE(takeGrid->ChannelsCollapsed());
	EXPECT_TRUE(stationRack->GetMasterSlider()->Parent()->IsVisible());
	EXPECT_EQ(gui::GuiRackParams::RACK_MASTER, rack->GetRackState());
	EXPECT_TRUE(sibling->GetGuiRack()->GetMasterSlider()->Parent()->IsVisible());
	stationGrid->SetChannelsCollapsed(false);
	EXPECT_FALSE(stationGrid->ChannelsCollapsed()); // Explicit collapse does not disable reopening.
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SuppressedRackFinishesSingleAndLinkedFaderDrags)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	for (const bool linked : {false, true})
	{
		SCOPED_TRACE(linked);
		auto scene = FreshScene({Station("Keys"), Station("Bass")}, {});
		ASSERT_TRUE(scene);
		auto exclusion = Access::ExcludeJob(*scene);
		scene->SetSize({1280, 900});
		Access::SetDepth(*scene, engine::Scene::VIEW_STATION);
		const auto stations = scene->SnapshotStations();
		stations[0]->Select();
		if (linked) stations[1]->Select();
		else stations[1]->DeSelect();
		const auto rack = stations[0]->GetGuiRack();
		const auto otherRack = stations[1]->GetGuiRack();
		rack->SetPosition({500, 350});
		otherRack->SetPosition({800, 350});
		Access::RefreshRackVisibility(*scene);
		const auto slider = rack->GetMasterSlider();
		const double start = stations[0]->MasterLevelForExport();
		const double peerStart = stations[1]->MasterLevelForExport();
		actions::TouchAction press;
		press.State = actions::TouchAction::TOUCH_DOWN;
		press.Position = slider->GlobalPosition() + utils::Position2d{10, 10};
		Access::ExpectUncoveredRackPoint(*scene, press.Position);
		const auto down = scene->OnAction(press);
		ASSERT_TRUE(down.IsEaten);
		ASSERT_EQ(slider, down.ActiveElement.lock());
		actions::TouchMoveAction move;
		move.MouseButtonsDown = 1u;
		move.Position = press.Position + utils::Position2d{0, -20};
		scene->OnAction(move);
		const double published = stations[0]->MasterLevelForExport();
		const double peerPublished = stations[1]->MasterLevelForExport();
		ASSERT_NE(start, published);
		EXPECT_EQ(linked, peerPublished != peerStart);

		otherRack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
		Access::RefreshRackVisibility(*scene);
		EXPECT_FALSE(rack->MasterControlsVisible());
		EXPECT_FALSE(slider->Dragging());
		EXPECT_FALSE(Access::Workspace(*scene).HasPointerCapture());
		press.State = actions::TouchAction::TOUCH_UP;
		EXPECT_TRUE(scene->OnAction(press).IsEaten);
		EXPECT_DOUBLE_EQ(published, stations[0]->MasterLevelForExport());
		EXPECT_DOUBLE_EQ(peerPublished, stations[1]->MasterLevelForExport());

		otherRack->SetRackState(gui::GuiRackParams::RACK_MASTER, true);
		Access::RefreshRackVisibility(*scene);
		actions::KeyAction undo;
		undo.KeyChar = 'Z';
		undo.KeyActionType = actions::KeyAction::KEY_UP;
		undo.Modifiers = base::Action::MODIFIER_CTRL;
		EXPECT_TRUE(scene->OnAction(undo).IsEaten);
		EXPECT_DOUBLE_EQ(start, stations[0]->MasterLevelForExport());
		EXPECT_DOUBLE_EQ(peerStart, stations[1]->MasterLevelForExport());
		exclusion.unlock();
		scene->Shutdown();
	}
}

TEST_F(SceneRoutingIntegrationTest, SharedRackCollapseCancelsChannelOwnerCableAndFooterCapture)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    for (const auto target : {0u, 1u, 2u, 3u})
    {
        auto scene = FreshScene({Station("Keys")}, {}); ASSERT_TRUE(scene);
        auto exclusion = Access::ExcludeJob(*scene);
        scene->SetSize({1280u, 900u});
        auto station = scene->SnapshotStations().front(); station->Select();
        station->SetAllowedMidiChannels({2, 5});
        const auto rack = station->GetGuiRack(); const auto grid = rack->VstRack(); ASSERT_TRUE(grid);
        rack->SetPosition({800, 300}); // Grid extends left of its fader; keep the full grid in free client space.
        gui::GuiVstRack::Model model; model.Editable = true; model.Revision = 1u;
        grid->Update(model, [](auto) {}); grid->SetChannelsCollapsed(false);
        const auto channels = grid->ChannelsPanel();
        // Footer identities are semantic command indices after GuiRack::Init.
        const auto controlIndex = target < 2u ? 0u : target == 2u ? gui::GuiRack::MidiDeselectAllIndex : gui::GuiRack::MidiSelectAllIndex;
        const auto control = channels->TryGetChild(static_cast<unsigned char>(controlIndex));
        ASSERT_TRUE(control); EXPECT_EQ(channels, control->Parent());
        if (target >= 2u)
        {
            const auto footer = std::dynamic_pointer_cast<gui::GuiButton>(control); ASSERT_TRUE(footer);
            EXPECT_EQ(target == 2u ? "None" : "All", footer->Text());
        }
        else ASSERT_TRUE(std::dynamic_pointer_cast<gui::GuiToggle>(control));
        actions::TouchAction down; down.State = actions::TouchAction::TOUCH_DOWN;
        const auto local = utils::Position2d{10, 10};
        down.Position = control->GlobalPosition() + local;
        SCOPED_TRACE(::testing::Message() << "target " << target << " at " << down.Position.X << "," << down.Position.Y);
        ASSERT_GE(down.Position.X, 0); ASSERT_LT(down.Position.X, 1280);
        ASSERT_GE(down.Position.Y, 0); ASSERT_LT(down.Position.Y, 900);
        Access::ExpectUncoveredRackPoint(*scene, down.Position);
        const auto press = scene->OnAction(down); ASSERT_TRUE(press.IsEaten);
        auto captured = press.ActiveElement.lock(); ASSERT_TRUE(captured);
        if (target < 2u) ASSERT_EQ(grid, captured); // Grid owns channel press/drag.
        else ASSERT_EQ(control, captured); // All/None footer owns its own press.
        if (target == 1u)
        {
            actions::TouchMoveAction move; move.MouseButtonsDown = 1u;
            move.Position = down.Position + utils::Position2d{20, 0}; scene->OnAction(move);
            ASSERT_TRUE(grid->HasCableDrag());
        }
        const auto allowed = station->AllowedMidiChannels(); const auto routes = station->MidiChannelRoutes();
        Access::CollapseCapturedRack(*scene);
        EXPECT_TRUE(grid->ChannelsCollapsed()); EXPECT_FALSE(grid->HasCableDrag());
        EXPECT_FALSE(channels->IsVisible()); EXPECT_EQ(base::GuiElement::STATE_NORMAL, control->GetState());
        actions::TouchAction up = down; up.State = actions::TouchAction::TOUCH_UP;
        up.Position = control->GlobalPosition() + local;
        EXPECT_TRUE(scene->OnAction(up).IsEaten); // Removed capture's delayed release is consumed.
        EXPECT_TRUE(station->IsSelected()); EXPECT_EQ(allowed, station->AllowedMidiChannels());
        EXPECT_EQ(routes, station->MidiChannelRoutes());
        grid->SetChannelsCollapsed(false); EXPECT_FALSE(grid->ChannelsCollapsed());
        exclusion.unlock(); scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, FreshScenesResolveReorderedAndAdditionalStationsByName)
{
	auto reordered = FreshScene({ Station("Bass"), Station("Drums") },
		{ Trigger("drums", "Drums"), Trigger("bass", "Bass") });
	ASSERT_TRUE(reordered);
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{ { "Bass", 1u }, { "Drums", 1u } }),
		Memberships(reordered));
	reordered->Shutdown();

	auto additional = FreshScene({ Station("Drums"), Station("Unused"), Station("Bass") },
		{ Trigger("bass", "Bass") });
	ASSERT_TRUE(additional);
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{
		{ "Drums", 0u }, { "Unused", 0u }, { "Bass", 1u } }), Memberships(additional));
	additional->Shutdown();
}

static std::shared_ptr<engine::LoopTake> AddCompletedSourceChoiceTake(
	const std::shared_ptr<engine::Station>& station, bool includeMidi, bool includeAudio, bool siblingMidi);

TEST_F(SceneRoutingIntegrationTest, RestoresDistinctHistoriesToTriggersWithSharedStation)
{
	// Restoration must pin real saved material; nonexistent IDs are correctly
	// retired by the independently running source-loss owner.
	struct SidecarCleanup
	{
		std::filesystem::path Path;
		~SidecarCleanup() { std::error_code error; std::filesystem::remove(Path, error); }
	} sidecar{ std::filesystem::temp_directory_path() / ("jamma-history-" + utils::GetGuid() + ".jammidi") };
	io::NativeMidiSidecar::Stream contents;
	contents.LogicalLength = 100u;
	contents.Events.push_back({ 0u, 0x90u, 60u, 100u });
	{
		std::ofstream output(sidecar.Path, std::ios::binary);
		ASSERT_TRUE(output);
		ASSERT_TRUE(io::NativeMidiSidecar::ToStream(contents, output));
	}
	const auto addSavedTakes = [&sidecar](io::JamFile::Station& descriptor, std::initializer_list<const char*> names)
	{
		for (const auto name : names)
		{
			io::JamFile::LoopTake take{};
			take.Name = name;
			take.MidiPlayLength = 100u;
			take.MidiStreams.push_back({ sidecar.Path.string(), 0u, "healthy", 100u, 0u });
			descriptor.LoopTakes.push_back(std::move(take));
		}
	};
	auto bass = Station("Bass");
	auto drums = Station("Drums");
	addSavedTakes(bass, { "bass-source", "bass-target", "other-source", "other-target" });
	addSavedTakes(drums, { "drums-source", "drums-target" });
	bass.TakeDisplayOrder = { "other-target", "other-source", "bass-target", "bass-source" };
	auto drumTrigger = Trigger("drums", "Drums"); drumTrigger.Id = "drums-id";
	auto firstBassTrigger = Trigger("bass-first", "Bass"); firstBassTrigger.Id = "bass-first-id";
	auto secondBassTrigger = Trigger("bass-second", "Bass"); secondBassTrigger.Id = "bass-second-id";
	// Station order differs from trigger order, and two triggers share Bass.
	// Own the first job tick until the drop so lifecycle try-lock admission
	// is deterministic. The normal pump then owns the transition.
	std::promise<void> releaseJob;
	auto scene = FreshScene({ bass, drums }, { drumTrigger, firstBassTrigger, secondBassTrigger }, {}, {
		{ "drums-id", { { static_cast<unsigned int>(engine::TriggerTake::SOURCE_ADC), "drums-source", "drums-target" } } },
		{ "bass-first-id", { { static_cast<unsigned int>(engine::TriggerTake::SOURCE_ADC), "bass-source", "bass-target" } } },
		{ "bass-second-id", { { static_cast<unsigned int>(engine::TriggerTake::SOURCE_ADC), "other-source", "other-target" } } } },
		[] { return std::chrono::steady_clock::time_point{std::chrono::seconds(1)}; },
		[ready = releaseJob.get_future().share()] { ready.wait_for(std::chrono::seconds(5)); });
	ASSERT_TRUE(scene);
	const auto restoredStations = scene->SnapshotStations();
	ASSERT_EQ(2u, restoredStations.size());
	ASSERT_EQ(4u, restoredStations[0]->GetLoopTakeSnapshot().size());
	ASSERT_EQ(2u, restoredStations[1]->GetLoopTakeSnapshot().size());
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{ { "Bass", 2u }, { "Drums", 1u } }),
		Memberships(scene));
	const auto rig = scene->AcceptedRigSnapshot();
	ASSERT_TRUE(rig);
	ASSERT_EQ(3u, rig->Triggers.size());
	ASSERT_TRUE(rig->Triggers[0].Instance);
	ASSERT_TRUE(rig->Triggers[1].Instance);
	ASSERT_TRUE(rig->Triggers[2].Instance);
	ASSERT_EQ(1u, rig->Triggers[0].Instance->GetTakes().size());
	EXPECT_EQ("drums-source", rig->Triggers[0].Instance->GetTakes()[0].SourceTakeId);
	ASSERT_EQ(1u, rig->Triggers[1].Instance->GetTakes().size());
	EXPECT_EQ("bass-source", rig->Triggers[1].Instance->GetTakes()[0].SourceTakeId);
	EXPECT_EQ("bass-target", rig->Triggers[1].Instance->GetTakes()[0].TargetTakeId);
	ASSERT_EQ(1u, rig->Triggers[2].Instance->GetTakes().size());
	EXPECT_EQ("other-source", rig->Triggers[2].Instance->GetTakes()[0].SourceTakeId);

	// Move two selected cards, including the clipped card above the viewport.
	// The drag uses the restored MIDI material and its real Trigger histories.
	using Access = engine::SourceLossIntegrationTestAccess;
	using Rail = gui::GuiHudTestAccess;
	scene->SetSize({1200u, 480u});
	auto hud = Access::PrepareHud(*scene);
	scene->CommitChanges();
	LayoutHud(hud);
	const auto source = restoredStations[0]->GetLoopTakeSnapshot().front();
	std::shared_ptr<engine::LoopTake> armed;
	Access::WhileSceneLocked(*scene, [&] {
		ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); // Let the job pump acknowledge manual fences without a device.
		// An idle restored take can carry history but cannot be armed.
		armed = AddCompletedSourceChoiceTake(restoredStations[1], true, false, false);
		ASSERT_TRUE(rig->Triggers[0].Instance->BindNextOverdubSource(restoredStations[1], armed))
			<< rig->Triggers[0].Instance->NextOverdubSourceStatus();
	});
	auto& manual = Access::Manual(*scene);
	const std::vector<std::string> selected{"drums-id", "bass-first-id"};
	for (const auto& id : selected) ASSERT_TRUE(manual.Toggle(rig->Revision, id));
	const auto applied = [&](std::uint64_t revision) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < deadline)
		{
			const auto view = manual.Applied();
			if (view && view->RigRevision == revision && view->Selected == selected) return true;
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		return false;
	};
	// Acknowledge just the Manual fence while quiescent. Only the real job
	// thread may acknowledge the rig input gate.
	Access::WhileSceneLocked(*scene, [&] {
		for (const auto& row : rig->Triggers)
			row.Instance->OnTick(utils::Timer::GetTime(), 0u, io::UserConfig{}, {}, rig->Revision);
		manual.Pump();
	});
	ASSERT_TRUE(applied(rig->Revision));
	const auto oldGrip = Rail::GripOwner(*hud, 1);
	actions::KeyAction modifier;
	modifier.KeyChar = VK_CONTROL;
	modifier.KeyActionType = actions::KeyAction::KEY_DOWN;
	scene->OnAction(modifier);
	scene->AdvanceUiAnimations();
	EXPECT_FALSE(oldGrip.lock()->IsVisible());
	modifier.KeyActionType = actions::KeyAction::KEY_UP;
	scene->OnAction(modifier);
	modifier.KeyChar = VK_MENU;
	modifier.KeyActionType = actions::KeyAction::KEY_DOWN;
	scene->OnAction(modifier);
	scene->AdvanceUiAnimations();
	ASSERT_TRUE(oldGrip.lock()->IsVisible());
	EXPECT_EQ(22u, oldGrip.lock()->GetSize().Width);
	EXPECT_EQ(22u, oldGrip.lock()->GetSize().Height);
	{
		gui::MoveGesture edge;
		const auto first = Rail::Grip(*hud, 0);
		const auto press = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN, first, 0, 1);
		ASSERT_TRUE(edge.Press(press, base::DEPTH_STATION, restoredStations, {}, *hud));
		ASSERT_TRUE(edge.Captured());
		EXPECT_FALSE(edge.DraggedTrigger());
		const utils::Position2d bottom{first.X, hud->TriggerViewport().Bottom};
		edge.Move(test::MakeSceneTouchMove(bottom, 1), *hud);
		EXPECT_EQ(0u, edge.DraggedTrigger());
		for (int frame = 0; frame < 12; ++frame) edge.Advance(0.15f, hud->GetSize(), *hud);
		EXPECT_GT(Rail::Scroll(*hud), 0);
		EXPECT_EQ(0, hud->ScrollTriggers(1));
		EXPECT_TRUE(hud->TriggerViewport().Contains(Rail::Grip(*hud, 1))); // Leading selected card.
		const auto outside = bottom - utils::Position2d{0, 300};
		edge.Move(test::MakeSceneTouchMove(outside, 1), *hud);
		edge.Move(test::MakeSceneTouchMove(outside + utils::Position2d{0, 142}, 1), *hud);
		edge.Advance(0.2f, hud->GetSize(), *hud);
		EXPECT_FALSE(edge.Release(test::MakeSceneTouch(actions::TouchAction::TOUCH_UP, outside, 0, 0)));
		EXPECT_FALSE(edge.DraggedTrigger());
		edge.Advance(0.2f, hud->GetSize(), *hud);
		hud->ScrollTriggers(-Rail::Scroll(*hud));
	}
	const auto scroll = hud->ScrollTriggers(110);
	ASSERT_GT(scroll, 0);
	const auto start = Rail::Grip(*hud, 1);
	ASSERT_TRUE(hud->TriggerViewport().Contains(start));
	EXPECT_FALSE(hud->TriggerGripAt(Rail::Grip(*hud, 0)));
	const auto end = start + utils::Position2d{0, -110};
	const auto down = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN, start, 0, 1);
	const auto up = test::MakeSceneTouch(actions::TouchAction::TOUCH_UP, end, 0, 0);
	ASSERT_TRUE(scene->OnAction(down).IsEaten);
	actions::KeyAction escape;
	escape.KeyChar = VK_ESCAPE;
	escape.KeyActionType = actions::KeyAction::KEY_DOWN;
	ASSERT_TRUE(scene->OnAction(escape).IsEaten);
	escape.KeyActionType = actions::KeyAction::KEY_UP;
	scene->OnAction(escape);
	ASSERT_TRUE(scene->OnAction(up).IsEaten);
	EXPECT_EQ(rig, scene->AcceptedRigSnapshot());
	ASSERT_TRUE(scene->OnAction(down).IsEaten);
	ASSERT_TRUE(scene->OnAction(test::MakeSceneTouchMove(end, 1)).IsEaten);
	EXPECT_LT(Rail::Grip(*hud, 1).Y, start.Y);
	EXPECT_EQ(rig, scene->AcceptedRigSnapshot());
	ASSERT_TRUE(scene->OnAction(up).IsEaten);
	releaseJob.set_value();
	Settle(scene);
	const auto moved = scene->AcceptedRigSnapshot();
	ASSERT_EQ(rig->Revision + 1, moved->Revision);
	const auto processingIds = [](const engine::RigSnapshot& snapshot) {
		std::vector<std::string> ids;
		snapshot.ForEachTriggerInProcessingOrder([&](const auto& row) { ids.push_back(row.Id); });
		return ids;
	};
	const std::vector<std::string> expectedProcessingOrder{"bass-first-id", "bass-second-id", "drums-id"};
	EXPECT_EQ(expectedProcessingOrder, processingIds(*rig));
	EXPECT_EQ(expectedProcessingOrder, processingIds(*moved));
	ASSERT_TRUE(applied(moved->Revision));
	{
		auto idle = Access::ExcludeJob(*scene);
		scene->CommitChanges();
	}
	EXPECT_TRUE(oldGrip.expired());
	EXPECT_EQ(scroll, Rail::Scroll(*hud));
	EXPECT_EQ(gui::RoutingEditAvailability::Ready, Access::RoutingAvailability(*scene));
	const size_t order[] = {2, 0, 1};
	for (size_t i = 0; i < 3; ++i)
	{
		const auto& previous = rig->Triggers[order[i]];
		EXPECT_EQ(previous.Instance, moved->Triggers[i].Instance);
		EXPECT_EQ(previous.BoundReceiver, moved->Triggers[i].BoundReceiver);
		EXPECT_EQ(rig->Rig.Triggers[order[i]], moved->Rig.Triggers[i]);
	}
	Access::WhileSceneLocked(*scene, [&] { EXPECT_EQ(armed, moved->Triggers[1].Instance->NextOverdubSource()); });
	EXPECT_EQ("bass-target", moved->Triggers[2].Instance->GetTakes().at(0).TargetTakeId);
	std::stringstream saved;
	const auto committed = scene->CaptureCommittedRig();
	ASSERT_TRUE(committed && io::RigFile::ToJsonStream(*committed, saved));
	const auto reloaded = io::RigFile::FromStream(std::move(saved));
	ASSERT_TRUE(reloaded);
	EXPECT_EQ(moved->Rig.Triggers, reloaded->Triggers);

	// Reopen the independent files together. The selected MIDI source is
	// first in storage, last on screen and owned by the now-last card.
	ScopedMuteDirectory directory("moved-history-");
	engine::PerformanceGroups groups;
	engine::SelectionGroupSnapshot group;
	group.Targets.push_back({{engine::GroupTargetKind::Take, restoredStations[0]->Id(), source->Id(), {}}, true});
	ASSERT_TRUE(groups.Selection.Store(1u, group));
	{
		auto idle = Access::ExcludeJob(*scene);
		Access::SetSaveTiming(*scene);
		ASSERT_TRUE(Access::Export(*scene, directory.Path.wstring(), &groups));
	}
	scene->Shutdown();
	std::ifstream file(directory.Path / "session.jam");
	std::stringstream json;
	json << file.rdbuf();
	const auto jam = io::JamFile::FromStream(std::move(json));
	ASSERT_TRUE(jam && jam->SelectionGroups[0]);
	engine::SceneParams params({ "" }, {}, {640u, 480u});
	auto reopened = engine::Scene::FromFile(params, *jam, *reloaded, directory.Path.wstring());
	ASSERT_TRUE(reopened);
	const auto members = (*reopened)->SnapshotStations();
	const auto loaded = (*reopened)->AcceptedRigSnapshot();
	EXPECT_EQ(expectedProcessingOrder, processingIds(*loaded));
	Access::WhileSceneLocked(**reopened, [&] {
		EXPECT_EQ("bass-target", loaded->Triggers.at(2).Instance->GetTakes().at(0).TargetTakeId);
		auto& controller = Access::Groups(**reopened);
		ASSERT_TRUE(controller.Groups().Selection.Get(1u));
		ASSERT_TRUE(controller.Execute(true, engine::GroupCommand::RecallOrStore, 1u,
			members, engine::GroupTargetKind::Take, {}));
		const auto& visible = members.at(0)->GetLoopTakesInDisplayOrder();
		ASSERT_EQ(4u, visible.size());
		EXPECT_EQ("bass-source", visible.back()->Id());
		EXPECT_EQ(visible.back(), members.at(0)->GetLoopTakeSnapshot().at(0));
		EXPECT_TRUE(visible.back()->IsSelected());
		EXPECT_FALSE(visible.front()->IsSelected());
	});
	(*reopened)->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, FreshScenesLeaveRenamedMissingAmbiguousAndFewerTargetsUnbound)
{
	auto renamed = FreshScene({ Station("Renamed") }, { Trigger("old", "Original") });
	ASSERT_TRUE(renamed);
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{ { "Renamed", 0u } }), Memberships(renamed));
	renamed->Shutdown();

	auto missing = FreshScene({ Station("Present") }, { Trigger("missing", "Absent") });
	ASSERT_TRUE(missing);
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{ { "Present", 0u } }), Memberships(missing));
	missing->Shutdown();

	auto ambiguous = FreshScene({ Station("Dup"), Station("Dup") }, { Trigger("ambiguous", "Dup") });
	ASSERT_TRUE(ambiguous);
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{ { "Dup", 0u }, { "Dup", 0u } }),
		Memberships(ambiguous));
	ambiguous->Shutdown();

	auto fewer = FreshScene({ Station("Only") },
		{ Trigger("only", "Only"), Trigger("removed", "Removed") });
	ASSERT_TRUE(fewer);
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{ { "Only", 1u } }), Memberships(fewer));
	fewer->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, InitialNullTargetRemainsUnboundWithoutSaving)
{
	auto legacy = Trigger("legacy", "");
	legacy.StationTarget.reset();
	unsigned int saves = 0u;
	auto scene = FreshScene({ Station("Station") }, { legacy }, [&saves](const io::RigFile&)
	{
		++saves;
		return false;
	});
	ASSERT_TRUE(scene);
	EXPECT_EQ(0u, saves);
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{ { "Station", 0u } }), Memberships(scene));
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, CloseAudioAndShutdownAreRepeatable)
{
	auto scene = FreshScene({ Station("Station") }, { Trigger("trigger", "Station") });
	ASSERT_TRUE(scene);
	EXPECT_NO_THROW(scene->Controls().CloseAudio());
	EXPECT_NO_THROW(scene->Controls().CloseAudio());
	EXPECT_NO_THROW(scene->Shutdown());
	EXPECT_NO_THROW(scene->Shutdown());
	EXPECT_EQ(engine::RigCoordinator::EditResult::EditsDisabled,
		scene->RequestRigEdit(io::RigFile{}));
}

TEST_F(SceneRoutingIntegrationTest, FirstWirePublishesNewRigControlBeforeCommittingTheBinding)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	for (const bool cancelBeforeSubmission : {false, true})
	{
		SCOPED_TRACE(cancelBeforeSubmission);
		auto trigger = Trigger("record", "Local");
		trigger.CaptureInputs.Midi = {"keys"};
		auto scene = FreshScene({Station("Local")}, {trigger});
		ASSERT_TRUE(scene);
		Access::PrepareHud(*scene);
		const auto station = scene->SnapshotStations().front();
		const auto rig = scene->AcceptedRigSnapshot();
		std::shared_ptr<test::station_midi::StationMidiInstrumentFakePlugin> instrument;
		Access::WhileSceneLocked(*scene, [&] {
			station->SetNumBusChannels(2u);
			station->SetNumDacChannels(2u);
			station->SetupBuffers(128u);
			station->CommitChanges();
			test::station_midi::AllowAllMidiChannels(station);
			instrument = test::station_midi::AddPlugin(station, L"wire-fixture.dll");
			ASSERT_TRUE(station->SetMidiChannelRoute(3u, {{instrument->StateId()}}, station->RackRevision()));
			station->DeSelect();
			Access::InstallControlPort(*scene);
			Access::PumpControls(*scene);
			Access::Performance(*scene).TouchSend(engine::SendSource::Whole(station), vst::IVstPlugin::NextGesture());
			if (Access::AudioQuiescent(*scene)) ASSERT_TRUE(Access::Program(*scene).ReopenCallbackAdmission());
		});
		ASSERT_TRUE(scene->WiringShortcut(false));
		Access::WhileSceneLocked(*scene, [&] {
			auto& knobs = Access::Performance(*scene);
			ASSERT_TRUE(knobs.Wiring()) << knobs.Status;
			ASSERT_TRUE(Access::RouteControl(*scene, 22u, 80u));
			Access::PumpControls(*scene);
			EXPECT_TRUE(knobs.Registration());
			EXPECT_TRUE(Access::Wiring(*scene).empty());
			EXPECT_TRUE(Access::RouteControl(*scene, 22u, 81u));
			EXPECT_FALSE(Access::RouteControl(*scene, 23u, 80u));
		});
		if (cancelBeforeSubmission)
		{
			ASSERT_TRUE(scene->WiringShortcut(false));
			scene->AdvanceUiAnimations();
		}
		else
		{
			const auto submitted = [&] {
				bool value = false;
				Access::WhileSceneLocked(*scene, [&] { value = Access::Performance(*scene).RegistrationSubmitted(); });
				return value;
			};
			const auto submitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (!submitted() && std::chrono::steady_clock::now() < submitDeadline)
			{
				scene->AdvanceUiAnimations();
				std::this_thread::yield();
			}
			ASSERT_TRUE(submitted());
			EXPECT_EQ(rig->Revision, Access::Program(*scene).AppliedRigRevision());
			EXPECT_FALSE(scene->CaptureCommittedRig());
			ASSERT_TRUE(scene->WiringShortcut(false)); // Submitted wires cannot be cancelled with Ctrl+W.
			Access::WhileSceneLocked(*scene, [&] {
				EXPECT_TRUE(Access::RouteControl(*scene, 22u, 82u));
				EXPECT_FALSE(Access::RouteControl(*scene, 23u, 82u));
				Access::ExpireWire(*scene);
				EXPECT_TRUE(Access::Performance(*scene).RegistrationSubmitted());
				EXPECT_TRUE(Access::Performance(*scene).Status.starts_with("Wire submitted"));
				EXPECT_TRUE(Access::Wiring(*scene).empty());
			});
			Settle(scene);
		}
		const auto captured = scene->CaptureCommittedRig();
		ASSERT_TRUE(captured);
		std::stringstream rigBytes;
		ASSERT_TRUE(io::RigFile::ToJsonStream(*captured, rigBytes));
		const auto saved = io::RigFile::FromStream(std::move(rigBytes));
		ASSERT_TRUE(saved);
		auto job = Access::ExcludeJob(*scene);
		Access::WhileSceneLocked(*scene, [&] {
			if (cancelBeforeSubmission)
			{
				EXPECT_TRUE(saved->Controls.empty());
				EXPECT_TRUE(Access::Wiring(*scene).empty());
				EXPECT_TRUE(Access::DeliverInstrumentControl(*scene, 22u, 91u));
			}
			else
			{
				ASSERT_EQ(saved->Controls.size(), 1u) << Access::Performance(*scene).Status;
				const auto& input = saved->Controls.front();
				EXPECT_EQ(input.Device, "keys");
				EXPECT_EQ(input.Channel, 3u);
				EXPECT_EQ(input.CC, 22u);
				ASSERT_TRUE(Access::Wiring(*scene).contains(input.Id));
				EXPECT_EQ(Access::Wiring(*scene).at(input.Id).Type, midi::PerformanceKnobs::Job::Send);
				EXPECT_FALSE(Access::DeliverInstrumentControl(*scene, 22u, 91u));
			}
			EXPECT_TRUE(Access::DeliverInstrumentControl(*scene, 23u, 92u));
			test::station_midi::RenderStationBlock(station, 0u);
			EXPECT_EQ(std::ranges::any_of(instrument->Events, [](const auto& event) {
				return event.MessageType() == 0xb0u && event.data1 == 22u && event.data2 == 91u;
			}), cancelBeforeSubmission);
			EXPECT_TRUE(std::ranges::any_of(instrument->Events, [](const auto& event) {
				return event.MessageType() == 0xb0u && event.data1 == 23u && event.data2 == 92u;
			}));
			EXPECT_FALSE(Access::Performance(*scene).Wiring());
			EXPECT_FLOAT_EQ(station->FxSend.Value(), 0.f);
		});
		job.unlock();
		scene->Shutdown();
	}
}

TEST_F(SceneRoutingIntegrationTest, RoutingEditIsRejectedWhenAudioCallbackIsInactive)
{
	auto scene = FreshScene({ Station("Station") }, { Trigger("trigger", "Station") });
	ASSERT_TRUE(scene);
	EXPECT_EQ(engine::RigCoordinator::EditResult::AudioCallbackInactive,
		scene->RequestRigEdit(io::RigFile{}));
	EXPECT_EQ((std::vector<std::pair<std::string, std::size_t>>{ { "Station", 1u } }),
		Memberships(scene));
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, RoutingEditLivenessExpiresAndRecoversOnNewHeartbeat)
{
    auto now = std::chrono::steady_clock::time_point{std::chrono::seconds(1)};
    auto scene = FreshScene({ Station("Station") }, { Trigger("trigger", "Station") },
        [](const io::RigFile&) { return true; }, {}, [&now] { return now; });
    ASSERT_TRUE(scene);
    using Availability = gui::RoutingEditAvailability;
    using Access = engine::SourceLossIntegrationTestAccess;
    EXPECT_EQ(Availability::AudioCallbackInactive, Access::RoutingAvailability(*scene));
    Access::AudioHeartbeat(*scene);
    EXPECT_EQ(Availability::Ready, Access::RoutingAvailability(*scene));
    now += std::chrono::milliseconds(500);
    EXPECT_EQ(Availability::Ready, Access::RoutingAvailability(*scene));
    now += std::chrono::milliseconds(1);
    EXPECT_EQ(engine::RigCoordinator::EditResult::AudioCallbackInactive,
        scene->RequestRigEdit(io::RigFile{}));
    Access::AudioHeartbeat(*scene);
    EXPECT_EQ(Availability::Ready, Access::RoutingAvailability(*scene));
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, TriggerAddUsesRecoveredAudioPreferences)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	using Result = engine::RigCoordinator::EditResult;
	std::optional<Result> submission;
	auto scene = FreshScene({Station("Mic"), Station("Station2")}, {Trigger("Trig1", "Station1")});
	ASSERT_TRUE(scene);
	EXPECT_EQ(gui::RoutingEditAvailability::AudioCallbackInactive, Access::RoutingAvailability(*scene));
	auto recovered = scene->AcceptedRigSnapshot()->Rig.User.Audio;
	recovered.Name = "Recovered ASIO";
	recovered.BufSize = 512u;
	recovered.NumChannelsIn = recovered.NumChannelsOut = 2u;
	ASSERT_NO_FATAL_FAILURE(Access::PublishRecoveredAudio(*scene, recovered));
	Access::ObserveHudRigSubmission(*scene, submission);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	do
	{
		Access::AddHudTrigger(*scene);
		if (submission != Result::EditsDisabled) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	} while (std::chrono::steady_clock::now() < deadline);
	ASSERT_EQ(Result::Pending, submission);
	Settle(scene);
	const auto accepted = scene->AcceptedRigSnapshot();
	ASSERT_EQ(2u, accepted->Rig.Triggers.size());
	EXPECT_FALSE(accepted->Rig.Triggers.back().StationTarget);
	EXPECT_EQ(recovered, accepted->Rig.User.Audio);
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, StoppedStreamMembershipPreservesSelectionAndRouteIdentity)
{
 using Access = engine::SourceLossIntegrationTestAccess;
 auto scene = FreshScene({Station("A"), Station("B")}, {Trigger("record", "B")});
 ASSERT_TRUE(scene);
 auto before = scene->SnapshotStations();
 auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
 {
  auto exclusion = Access::ExcludeJob(*scene);
  before[1]->Select();
  before[0]->SetAllowedMidiChannels({9});
  before[1]->AddTake(); scene->CommitChanges();
  Access::RemoteGrid(*scene, {88200u, 4u, 0u, 120.0f, 1u}, 1234);
 }
 engine::SourceLossIntegrationTestAccess::Manage(*scene, true);
 const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
 while (engine::SourceLossIntegrationTestAccess::Busy(*scene) && std::chrono::steady_clock::now() < deadline)
 { scene->CommitChanges(); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
 auto added = scene->SnapshotStations();
 ASSERT_EQ(3u, added.size());
 EXPECT_EQ(before[0], added[1]); EXPECT_EQ(before[1], added[2]);
 EXPECT_TRUE(before[1]->IsSelected()); EXPECT_FALSE(added[0]->IsSelected());
 EXPECT_EQ(trigger, scene->AcceptedRigSnapshot()->Triggers.front().Instance);
 EXPECT_EQ(before[1], scene->AcceptedRigSnapshot()->Triggers.front().BoundReceiver);
 EXPECT_EQ((std::vector<int>{9}), before[0]->AllowedMidiChannels());
 {
  // Source recovery also retires Station render states on the Scene job thread.
  auto exclusion = Access::ExcludeJob(*scene);
  auto newTake = added[0]->AddTake(); added[0]->CommitChanges();
  const auto grid = newTake->ResolvedMidiQuantisation();
  EXPECT_TRUE(grid.HasRemoteGrid()); EXPECT_EQ(88200u, grid.RemoteIntervalSamps); EXPECT_EQ(1234, grid.RemoteOriginSamps);
 }
 engine::SourceLossIntegrationTestAccess::Manage(*scene, false, added[0]);
 engine::SourceLossIntegrationTestAccess::ConfirmRemoval(*scene);
 const auto deleteDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
 while (engine::SourceLossIntegrationTestAccess::Busy(*scene) && std::chrono::steady_clock::now() < deleteDeadline)
 { scene->CommitChanges(); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
 EXPECT_EQ(2u, scene->SnapshotStations().size());
 EXPECT_TRUE(before[1]->IsSelected());
 scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, StationBatchPinsConsentAndDrainsSharedHistoryBeforeOnePromotion)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("A"), Station("B"), Station("C")}, {Trigger("keep", "B"), Trigger("remove", "C")});
	ASSERT_TRUE(scene);
	auto job = Access::ExcludeJob(*scene);
	const auto stations = scene->SnapshotStations();
	const auto original = scene->AcceptedRigSnapshot();
	const auto shared = original->Triggers[0].Instance;
	ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
	Access::SetDepth(*scene, engine::Scene::VIEW_STATION);
	for (const auto& station : stations) station->Select();
	Access::Manage(*scene, false, stations[0]);
	EXPECT_FALSE(Access::ConfirmationOpen(*scene));
	EXPECT_FALSE(Access::Busy(*scene));

	stations[1]->DeSelect();
	Access::Manage(*scene, false, stations[2]);
	ASSERT_TRUE(Access::ConfirmationOpen(*scene)); // Both empty, still needs consent.
	stations[2]->DeSelect();
	stations[1]->Select();
	io::UserConfig cfg{};
	cfg.Audio.NumChannelsIn = 1u;
	Access::StartRecording(*scene, original->Triggers[1].Instance, cfg);
	ASSERT_EQ(1u, stations[2]->NumTakes());
	Access::ConfirmRemoval(*scene);
	ASSERT_TRUE(Access::ConfirmationOpen(*scene)); // A new recording changes scope.
	ASSERT_FALSE(Access::Busy(*scene));
	EXPECT_FALSE(stations[2]->MembershipRemoving());
	Access::ConfirmRemoval(*scene);
	ASSERT_TRUE(Access::Busy(*scene));
	const auto first = stations[0]->AddTake(); // Late growth before input drains.
	job.unlock();
	Settle(scene);
	job.lock();
	ASSERT_TRUE(Access::ConfirmationOpen(*scene));
	EXPECT_FALSE(stations[0]->MembershipRemoving());
	EXPECT_FALSE(stations[2]->MembershipRemoving());
	const auto survivor = stations[1]->AddTake();
	ASSERT_EQ(1u, stations[2]->GetLoopTakeSnapshot().size());
	shared->RestoreTakes({
		{engine::TriggerTake::SOURCE_ADC, "", first->Id(), stations[0]},
		{engine::TriggerTake::SOURCE_ADC, "", survivor->Id(), stations[1]},
		{engine::TriggerTake::SOURCE_ADC, "", stations[2]->GetLoopTakeSnapshot().front()->Id(), stations[2]}});
	Access::ConfirmRemoval(*scene);
	ASSERT_TRUE(Access::Busy(*scene));
	job.unlock();
	Settle(scene);
	job.lock();
	ASSERT_FALSE(Access::Busy(*scene));
	ASSERT_EQ(1u, scene->SnapshotStations().size());
	EXPECT_EQ(stations[1], scene->SnapshotStations().front());
	const auto accepted = scene->AcceptedRigSnapshot();
	EXPECT_EQ(stations[1], accepted->Triggers[0].BoundReceiver);
	EXPECT_FALSE(accepted->Triggers[1].BoundReceiver);
	ASSERT_EQ(1u, shared->GetTakes().size());
	EXPECT_EQ(stations[1], shared->GetTakes().front().Receiver);
	EXPECT_TRUE(original->Triggers[1].Instance->GetTakes().empty());
	job.unlock();
	scene->Shutdown();
}

static std::shared_ptr<engine::LoopTake> AddCompletedSourceChoiceTake(
	const std::shared_ptr<engine::Station>& station, bool includeMidi, bool includeAudio, bool siblingMidi);

TEST_F(SceneRoutingIntegrationTest, RejectedStationBatchReopensAllOwnersAfterSeparateAudioAcknowledgements)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("A"), Station("B"), Station("C")}, {Trigger("record", "A")});
	ASSERT_TRUE(scene);
	auto job = Access::ExcludeJob(*scene);
	const auto stations = scene->SnapshotStations();
	const auto rig = scene->AcceptedRigSnapshot();
	const auto trigger = rig->Triggers.front().Instance;
	const auto chosen = AddCompletedSourceChoiceTake(stations[0], false, true, false);
	scene->CommitChanges();
	ASSERT_EQ(engine::Quantiser::MasterOutcome::Applying, Access::AssignMaster(*scene, chosen).Outcome);
	Access::ActivateMaster(*scene);
	ASSERT_TRUE(Access::ChosenMaster(*scene));
	ASSERT_TRUE(trigger->BindNextOverdubSource(stations[0], chosen));
	Access::SetDepth(*scene, engine::Scene::VIEW_STATION);
	stations[0]->Select();
	stations[1]->Select();
	const auto take = stations[1]->AddTake();
	const auto recording = stations[0]->AddTake();
	recording->Record({0u}, stations[0]->Name(), {}, {});
	ASSERT_TRUE(recording->IsArmed());
	trigger->RestoreTakes({{engine::TriggerTake::SOURCE_ADC, "", take->Id(), stations[1]}});
	Access::Manage(*scene, false, stations[1]);
	Access::ConfirmRemoval(*scene);
	ASSERT_TRUE(Access::Busy(*scene));
	ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
	auto reader = Access::HoldAudioReader(*scene);
	ASSERT_TRUE(reader);
	// Only the job producer may acknowledge input closure. Its stopped-driver
	// recovery cannot borrow the trigger while this callback lease is held.
	job.unlock();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (!trigger->ReceiverRemovalPending() && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	job.lock();
	io::UserConfig cfg{};
	for (unsigned owner = 0; owner < 2; ++owner)
	{
		Access::PumpMembership(*scene);
		ASSERT_TRUE(trigger->ReceiverRemovalPending());
		EXPECT_TRUE(stations[0]->MembershipRemoving());
		EXPECT_TRUE(stations[1]->MembershipRemoving());
		EXPECT_TRUE(trigger->NextOverdubSourceInvalid());
		EXPECT_EQ(nullptr, trigger->NextOverdubSource());
		EXPECT_EQ(stations, scene->SnapshotStations());
		trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt);
		trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt, rig->Revision);
		ASSERT_TRUE(trigger->ReceiverRemovalReady());
	}
	Access::PumpMembership(*scene);
	// A late edge makes CanApplyCaptureRouting reject the actual audio transition.
	trigger->QueueExternalControlAction(true, true, base::Action{}, rig->Revision);
	reader.reset();
	Access::AudioBoundary(*scene);
	Access::PumpMembership(*scene);
	scene->CommitChanges();
	EXPECT_FALSE(Access::Busy(*scene));
	EXPECT_EQ(stations, scene->SnapshotStations());
	EXPECT_EQ(rig, scene->AcceptedRigSnapshot());
	EXPECT_FALSE(stations[0]->MembershipRemoving());
	EXPECT_FALSE(stations[1]->MembershipRemoving());
	EXPECT_FALSE(take->IsCaptureCancelled());
	EXPECT_TRUE(recording->IsCaptureCancelled());
	ASSERT_EQ(1u, stations[0]->NumTakes());
	ASSERT_TRUE(Access::ChosenMaster(*scene));
	EXPECT_EQ(chosen->Id(), Access::ChosenMaster(*scene)->TakeId);
	EXPECT_EQ(chosen, trigger->NextOverdubSource());
	EXPECT_EQ(1u, stations[1]->NumTakes());
	ASSERT_EQ(1u, trigger->GetTakes().size());
	EXPECT_EQ(take->Id(), trigger->GetTakes().front().TargetTakeId);
	job.unlock();
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ActiveStationDeletionCancelsAndUnbindsWithoutSelectingNeighbour)
{
 auto scene = FreshScene({Station("A"), Station("B")}, {Trigger("record", "A")});
 ASSERT_TRUE(scene);
 auto station = scene->SnapshotStations().front();
 auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
 io::UserConfig cfg{}; cfg.Audio.NumChannelsIn = 1u;
 engine::SourceLossIntegrationTestAccess::StartRecording(*scene, trigger, cfg);
 ASSERT_EQ(1u, station->NumTakes());
 station->Select();
 engine::SourceLossIntegrationTestAccess::Manage(*scene, false, station);
 EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::Busy(*scene)); // Consent has not stopped recording.
 EXPECT_FALSE(station->MembershipRemoving());
 engine::SourceLossIntegrationTestAccess::ConfirmRemoval(*scene);
 const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
 while (engine::SourceLossIntegrationTestAccess::Busy(*scene) && std::chrono::steady_clock::now() < deadline)
 { scene->CommitChanges(); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
 EXPECT_EQ(1u, scene->SnapshotStations().size());
 EXPECT_FALSE(scene->HasSelection());
 EXPECT_FALSE(scene->AcceptedRigSnapshot()->Triggers.front().BoundReceiver);
 EXPECT_FALSE(scene->AcceptedRigSnapshot()->Rig.Triggers.front().StationTarget);
 EXPECT_TRUE(trigger->GetTakes().empty());
 std::weak_ptr<engine::Station> retired = station;
 station.reset();
 const auto retireDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
 while (!retired.expired() && std::chrono::steady_clock::now() < retireDeadline)
 { scene->CommitChanges(); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
 EXPECT_TRUE(retired.expired()) << "Removal must retire without another edit";
 scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SavedJamAndExplicitRigReproduceAddedMembershipAndBindings)
{
 auto scene = FreshScene({Station("A")}, {Trigger("record", "A")});
 ASSERT_TRUE(scene);
 engine::SourceLossIntegrationTestAccess::Manage(*scene, true);
 const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
 while (engine::SourceLossIntegrationTestAccess::Busy(*scene) && std::chrono::steady_clock::now() < deadline)
 { scene->CommitChanges(); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
 ASSERT_EQ(2u, scene->SnapshotStations().size());
 const auto phase = engine::SourceLossIntegrationTestAccess::PhaseSetting(*scene);
 phase->SetValue(-0.375, false);
 for (const auto& station : scene->SnapshotStations()) EXPECT_DOUBLE_EQ(-0.375, station->TransportOffsetLoopFrac());
 const auto rig = scene->CaptureCommittedRig(); ASSERT_TRUE(rig);
 std::stringstream rigJson; ASSERT_TRUE(io::RigFile::ToJsonStream(*rig, rigJson));
 auto savedRig = io::RigFile::FromStream(std::move(rigJson)); ASSERT_TRUE(savedRig);
 const auto directory = std::filesystem::temp_directory_path() / ("jamma-station-save-" + std::to_string(utils::Timer::GetTime().time_since_epoch().count()));
 std::filesystem::create_directories(directory);
 ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::Export(*scene, directory.wstring()));
 std::ifstream file(directory / "session.jam"); std::stringstream jamJson; jamJson << file.rdbuf(); file.close();
 auto savedJam = io::JamFile::FromStream(std::move(jamJson)); ASSERT_TRUE(savedJam);
 EXPECT_EQ(2u, savedJam->Stations.size());
 EXPECT_DOUBLE_EQ(-0.375, savedJam->TransportOffsetLoopFrac);
 const std::vector<int> allChannels{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
 EXPECT_EQ(allChannels, savedJam->Stations.front().AllowedMidiChannels);
 for (const auto& route : savedJam->Stations.front().MidiChannelRoutes) EXPECT_TRUE(route.PluginIds.empty());
 // The loaded original retains its saved disabled channels, independently of creation defaults.
 EXPECT_TRUE(savedJam->Stations.back().AllowedMidiChannels.empty());
 engine::SceneParams params({ "" }, {}, {640u, 480u});
 auto reloaded = engine::Scene::FromFile(params, *savedJam, *savedRig, directory.wstring()); ASSERT_TRUE(reloaded);
 EXPECT_DOUBLE_EQ(-0.375, engine::SourceLossIntegrationTestAccess::PhaseSetting(*reloaded.value())->Value());
 for (const auto& station : reloaded.value()->SnapshotStations()) EXPECT_DOUBLE_EQ(-0.375, station->TransportOffsetLoopFrac());
 EXPECT_EQ(scene->SnapshotStations()[0]->Name(), reloaded.value()->SnapshotStations()[0]->Name());
 EXPECT_EQ(allChannels, reloaded.value()->SnapshotStations()[0]->AllowedMidiChannels());
 EXPECT_TRUE(reloaded.value()->SnapshotStations()[1]->AllowedMidiChannels().empty());
 for (const auto& route : reloaded.value()->SnapshotStations()[0]->MidiChannelRoutes()) EXPECT_TRUE(route.PluginIds.empty());
 EXPECT_EQ("A", reloaded.value()->AcceptedRigSnapshot()->Rig.Triggers.front().StationTarget); // frozen target lives in Rig
 reloaded.value()->Shutdown(); scene->Shutdown();
 std::filesystem::remove_all(directory);
}

TEST_F(SceneRoutingIntegrationTest, DeletedStationOrphanReconnectsThroughLockedSceneHudDispatch)
{
 std::optional<engine::RigCoordinator::EditResult> submission;
 auto scene = FreshScene({Station("A"), Station("B")}, {Trigger("record", "A")});
 ASSERT_TRUE(scene);
 engine::SourceLossIntegrationTestAccess::Manage(*scene, false, scene->SnapshotStations()[0]);
 Settle(scene);
 ASSERT_EQ(1u, scene->SnapshotStations().size());
 ASSERT_FALSE(scene->AcceptedRigSnapshot()->Triggers[0].BoundReceiver);
 engine::SourceLossIntegrationTestAccess::Manage(*scene, false);
 Settle(scene);
 ASSERT_EQ(2u, scene->SnapshotStations().size());
 const auto replacement = scene->SnapshotStations()[1];
 scene->SetSize({1200, 800});
 auto hud = engine::SourceLossIntegrationTestAccess::PrepareHud(*scene);
 LayoutHud(hud);
 engine::SourceLossIntegrationTestAccess::ObserveHudRigSubmission(*scene, submission);
 const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
 unsigned int attempts = 0u;
 do
 {
     ++attempts;
     submission.reset();
     std::vector<gui::CableInteraction::Endpoint> endpoints;
     std::vector<gui::CableInteraction::Cable> cables;
     gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
     const auto source = std::find_if(endpoints.begin(), endpoints.end(), [](const auto& e) { return e.Kind == gui::CableInteraction::EndpointKind::TriggerOutput; });
     const auto target = std::find_if(endpoints.begin(), endpoints.end(), [](const auto& e) { return e.Kind == gui::CableInteraction::EndpointKind::Station && e.StationIndex == 1u; });
     ASSERT_NE(endpoints.end(), source); ASSERT_NE(endpoints.end(), target);
     actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 0;
     touch.Position = source->Position; touch.State = actions::TouchAction::TOUCH_DOWN;
     EXPECT_TRUE(scene->OnAction(touch).IsEaten);
     ASSERT_TRUE(hud->HasCableDrag());
     actions::TouchMoveAction move; move.Touch = actions::TouchAction::TOUCH_MOUSE;
     move.Position = target->Position; move.MouseButtonsDown = 1u;
     scene->OnAction(move);
     touch.Position = target->Position; touch.State = actions::TouchAction::TOUCH_UP;
     EXPECT_NO_THROW(scene->OnAction(touch));
     EXPECT_FALSE(hud->HasCableDrag());
     // A live job may own lifecycle admission during release. Retry only that
     // explicit rejection; missing dispatch and every other result remain failures.
     if (submission != engine::RigCoordinator::EditResult::EditsDisabled) break;
     std::this_thread::sleep_for(std::chrono::milliseconds(1));
 } while (std::chrono::steady_clock::now() < deadline);
 SCOPED_TRACE(::testing::Message() << "gesture attempts=" << attempts
     << " submission=" << (submission ? static_cast<int>(*submission) : -1));
 ASSERT_EQ(engine::RigCoordinator::EditResult::Pending, submission);
 Settle(scene);
 EXPECT_EQ(replacement, scene->AcceptedRigSnapshot()->Triggers[0].BoundReceiver);
 EXPECT_EQ(replacement->Name(), scene->AcceptedRigSnapshot()->Rig.Triggers[0].StationTarget);
 EXPECT_NO_THROW(scene->OnInputFocusLost());
 EXPECT_FALSE(hud->HasCableDrag());
 scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, PublicRoutingSubmissionAndFocusLossRemainSafe)
{
 auto scene = FreshScene({Station("A"), Station("B")}, {Trigger("record", "A")});
 ASSERT_TRUE(scene);
 auto hud = engine::SourceLossIntegrationTestAccess::PrepareHud(*scene);
 auto candidate = scene->AcceptedRigSnapshot()->Rig;
 candidate.Triggers[0].StationTarget = "B";
 auto result = scene->RequestRigEdit(candidate);
 const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
 while (result == engine::RigCoordinator::EditResult::EditsDisabled && std::chrono::steady_clock::now() < deadline)
 { std::this_thread::sleep_for(std::chrono::milliseconds(1)); result = scene->RequestRigEdit(candidate); }
 ASSERT_EQ(engine::RigCoordinator::EditResult::Pending, result);
 EXPECT_NO_THROW(scene->OnInputFocusLost());
 Settle(scene);
 EXPECT_EQ(scene->SnapshotStations()[1], scene->AcceptedRigSnapshot()->Triggers[0].BoundReceiver);
 scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, FocusLossPreservesMidiChannelToggleSelection)
{
 auto scene = FreshScene({Station("A")}, {});
 ASSERT_TRUE(scene);
 actions::GuiAction action;
 action.ElementType = actions::GuiAction::ACTIONELEMENT_RADIO; action.Index = 7001u;
 action.Data = actions::GuiAction::GuiInt(7);
 scene->OnAction(action);
 EXPECT_EQ(7u, engine::SourceLossIntegrationTestAccess::ForcedChannel(*scene));
 EXPECT_NO_THROW(scene->OnInputFocusLost());
 EXPECT_EQ(7u, engine::SourceLossIntegrationTestAccess::ForcedChannel(*scene));
 scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, PhaseSliderSceneCaptureFocusLossRestoresAcceptedBaseline)
{
 using Access = engine::SourceLossIntegrationTestAccess;
 auto scene = FreshScene({Station("A")}, {}); ASSERT_TRUE(scene);
 auto exclusion = Access::ExcludeJob(*scene);
 const auto field = Access::PhaseSetting(*scene);
 field->SetValue(0.125, false);
 auto point = Access::PhasePoint(*scene);
 actions::TouchAction press; press.State = actions::TouchAction::TOUCH_DOWN; press.Position = point;
 const auto captured = scene->OnAction(press);
 ASSERT_EQ(field, captured.ActiveElement.lock());
 actions::TouchMoveAction move; move.MouseButtonsDown = 1u; move.Position = point + utils::Position2d{20, 0};
 scene->OnAction(move);
 EXPECT_GT(field->Value(), 0.125);
 EXPECT_DOUBLE_EQ(field->Value(), scene->SnapshotStations()[0]->TransportOffsetLoopFrac());
 EXPECT_NO_THROW(scene->OnInputFocusLost());
 EXPECT_DOUBLE_EQ(0.125, scene->SnapshotStations()[0]->TransportOffsetLoopFrac());
 EXPECT_DOUBLE_EQ(0.125, field->Value());
 press.State = actions::TouchAction::TOUCH_UP; press.Position = move.Position;
 scene->OnAction(press); // Delayed release must not replay a canceled phase preview.
 EXPECT_DOUBLE_EQ(0.125, field->Value());
 exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, GroupMoveUndoPrecedesLinkedGainUndoAfterReselection)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("A"), Station("B"), Station("C")}, {});
	ASSERT_TRUE(scene);
	Access::AudioBoundary(*scene); // Apply the initial rig before requesting a Station move.
	scene->SetSize({1200, 800});
	const auto original = scene->SnapshotStations();
	auto a = original.at(0), b = original.at(1), c = original.at(2);
	a->Select();
	b->Select();
	a->SetMasterGain(.75);
	b->SetMasterGain(.375);
	auto gain = gui::LinkedGain::Capture(original, base::DEPTH_STATION, a->GetGuiRack()->GetMasterSlider());
	ASSERT_TRUE(gain);
	a->SetMasterGain(.5);
	gain->Apply(original, false);
	auto& history = Access::Workspace(*scene).Undo();
	history.Add(gain->Finish());
	const auto previous = history.NextUndo();
	ASSERT_TRUE(previous);
	const auto linked = b->MasterLevelForExport();
	ASSERT_LT(linked, .375);

	actions::KeyAction ctrl;
	ctrl.KeyChar = VK_CONTROL;
	ctrl.KeyActionType = actions::KeyAction::KEY_DOWN;
	scene->OnAction(ctrl);
	const auto grips = Access::MoveGrips(*scene);
	ASSERT_EQ(3u, grips.size());
	scene->OnAction(test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN, grips[0], 0, 1));
	scene->OnAction(test::MakeSceneTouchMove(grips[2], 1));
	scene->OnAction(test::MakeSceneTouch(actions::TouchAction::TOUCH_UP, grips[2], 0, 0));
	ctrl.KeyActionType = actions::KeyAction::KEY_UP;
	scene->OnAction(ctrl);
	Settle(scene);
	ASSERT_EQ((std::vector{c, a, b}), scene->SnapshotStations());
	Access::FinishMotion(*scene);
	a->DeSelect();
	b->DeSelect();
	c->Select();
	actions::KeyAction undo;
	undo.KeyChar = 'Z';
	undo.KeyActionType = actions::KeyAction::KEY_UP;
	undo.Modifiers = base::Action::MODIFIER_CTRL;
	const auto move = history.NextUndo();
	ASSERT_NE(previous, move);
	ASSERT_TRUE(scene->OnAction(undo).IsEaten);
	EXPECT_EQ(move, history.NextUndo());
	Settle(scene);
	ASSERT_EQ(original, scene->SnapshotStations());
	EXPECT_EQ(previous, history.NextUndo());
	EXPECT_EQ(linked, b->MasterLevelForExport());
	Access::FinishMotion(*scene);
	ASSERT_TRUE(scene->OnAction(undo).IsEaten);
	EXPECT_EQ(.75, a->MasterLevelForExport());
	EXPECT_EQ(.375, b->MasterLevelForExport());
	EXPECT_TRUE(c->IsSelected());
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, StationGripCommitsOncePreservesRoutesRoundTripsAndUndoes)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("A"), Station("B"), Station("C")},
		{Trigger("record", "A"), Trigger("missing", "Gone"), Trigger("unbound", "")});
	ASSERT_TRUE(scene);
	Access::AudioBoundary(*scene); // Apply the initial rig before requesting a Station move.
	scene->SetSize({1200, 800});
	engine::StationParams remoteParams;
	remoteParams.Name = "A"; // Must not make the local rig target ambiguous.
	remoteParams.Size = {160u, 320u};
	remoteParams.ModelPosition = {1800, 0, 0};
	auto remote = std::make_shared<engine::RemoteSelectionStation>(remoteParams,
		engine::Station::GetMixerParams(remoteParams.Size, audio::MergeMixBehaviourParams{}));
	Access::AddStation(*scene, remote);
	const auto before = scene->SnapshotStations();
	const auto old = scene->AcceptedRigSnapshot();
	before[1]->Select();
	actions::KeyAction ctrl;
	ctrl.KeyChar = VK_CONTROL;
	ctrl.KeyActionType = actions::KeyAction::KEY_DOWN;
	scene->OnAction(ctrl);
	const auto points = Access::MoveGrips(*scene);
	ASSERT_EQ(3u, points.size());
	ASSERT_TRUE(scene->OnAction(test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN, points[0], 0, 1)).IsEaten);
	ASSERT_TRUE(scene->OnAction(test::MakeSceneTouchMove(points[2], 1)).IsEaten);
	EXPECT_FLOAT_EQ(before[2]->ModelPosition().X, before[0]->PresentationModelPosition().X);
	EXPECT_EQ(before, scene->SnapshotStations());
	ctrl.KeyActionType = actions::KeyAction::KEY_UP;
	scene->OnAction(ctrl);
	actions::KeyAction plain;
	plain.KeyChar = 'Z';
	EXPECT_FALSE(scene->OnAction(plain).IsEaten); // Only the undo chord belongs to the move.
	plain.KeyActionType = actions::KeyAction::KEY_UP;
	EXPECT_FALSE(scene->OnAction(plain).IsEaten);
	ASSERT_TRUE(scene->OnAction(test::MakeSceneTouch(actions::TouchAction::TOUCH_UP, points[2], 0, 0)).IsEaten);
	Settle(scene);
	const auto after = scene->SnapshotStations();
	ASSERT_EQ((std::vector{before[1], before[2], before[0], before[3]}), after);
	EXPECT_TRUE(before[1]->IsSelected());
	EXPECT_FLOAT_EQ(1800.0f, remote->ModelPosition().X);
	EXPECT_EQ(before[0], old->Stations->front());
	const auto accepted = scene->AcceptedRigSnapshot();
	EXPECT_EQ(old->Revision + 1, accepted->Revision);
	for (size_t i = 0; i < old->Triggers.size(); ++i)
	{
		EXPECT_EQ(old->Triggers[i].Instance, accepted->Triggers[i].Instance);
		EXPECT_EQ(old->Triggers[i].BoundReceiver, accepted->Triggers[i].BoundReceiver);
		EXPECT_EQ(old->Rig.Triggers[i].StationTarget, accepted->Rig.Triggers[i].StationTarget);
	}
	EXPECT_EQ(2u, accepted->Triggers[0].StationIndex);
	ScopedMuteDirectory directory("station-order-");
	ASSERT_TRUE(Access::Export(*scene, directory.Path.wstring()));
	std::ifstream file(directory.Path / "session.jam");
	std::stringstream json;
	json << file.rdbuf();
	const auto jam = io::JamFile::FromStream(std::move(json));
	ASSERT_TRUE(jam);
	auto restored = engine::Scene::FromFile(engine::SceneParams({""}, {}, {640u, 480u}), *jam, accepted->Rig, directory.Path.wstring());
	ASSERT_TRUE(restored);
	EXPECT_EQ(after[0]->Id(), (*restored)->SnapshotStations()[0]->Id());
	EXPECT_EQ(before[0]->Id(), (*restored)->SnapshotStations()[2]->Id());
	EXPECT_EQ((*restored)->SnapshotStations()[2], (*restored)->AcceptedRigSnapshot()->Triggers[0].BoundReceiver);
	(*restored)->Shutdown();

	Access::FinishMotion(*scene);
	actions::KeyAction undo;
	undo.KeyChar = 'Z';
	undo.KeyActionType = actions::KeyAction::KEY_UP;
	undo.Modifiers = base::Action::MODIFIER_CTRL;
	ASSERT_TRUE(scene->OnAction(undo).IsEaten);
	Settle(scene);
	EXPECT_EQ(before, scene->SnapshotStations());
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, StationMotionPreservesFinalTopologyAndAppendLeavesSurvivorsStill)
{
 auto scene = FreshScene({Station("A"), Station("B")}, {Trigger("record", "B")});
 ASSERT_TRUE(scene);
 const auto original = scene->SnapshotStations();
 engine::SourceLossIntegrationTestAccess::Manage(*scene, true);
 Settle(scene);
 auto prepended = scene->SnapshotStations(); ASSERT_EQ(3u, prepended.size());
 EXPECT_FLOAT_EQ(-50.0f, prepended[0]->ModelPosition().X);
 EXPECT_FLOAT_EQ(-650.0f, prepended[0]->PresentationModelPosition().X);
 EXPECT_FLOAT_EQ(-50.0f, original[0]->PresentationModelPosition().X);
 EXPECT_FLOAT_EQ(550.0f, original[0]->ModelPosition().X);
 EXPECT_EQ(original[1], scene->AcceptedRigSnapshot()->Triggers[0].BoundReceiver);
 EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::ControlsAvailable(*scene));
 ASSERT_TRUE(scene->CaptureCommittedRig()); // Saved identities are final during motion.
 engine::SourceLossIntegrationTestAccess::Manage(*scene, false);
 Settle(scene);
 auto appended = scene->SnapshotStations(); ASSERT_EQ(4u, appended.size());
 for (size_t i = 0; i < 3; ++i) EXPECT_FALSE(appended[i]->IsPresentationMoving());
 EXPECT_FLOAT_EQ(appended[3]->ModelPosition().X + 600.0f, appended[3]->PresentationModelPosition().X);
 engine::SourceLossIntegrationTestAccess::Manage(*scene, false, appended[0]);
 Settle(scene);
 auto deleted = scene->SnapshotStations(); ASSERT_EQ(3u, deleted.size());
 EXPECT_EQ(original[0], deleted[0]);
 EXPECT_FLOAT_EQ(-50.0f, deleted[0]->ModelPosition().X);
 EXPECT_FLOAT_EQ(550.0f, deleted[0]->PresentationModelPosition().X);
 EXPECT_EQ(original[1], scene->AcceptedRigSnapshot()->Triggers[0].BoundReceiver);
 engine::SourceLossIntegrationTestAccess::FinishMotion(*scene);
 EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::ControlsAvailable(*scene));
 scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, UiFrameRefreshesCameraProjectionWithoutGraphicsResources)
{
 auto scene = FreshScene({Station("A")}, {});
 ASSERT_TRUE(scene);
 scene->SetSize({1200, 800});
 // Represent the previous frame's projection before camera/frame preparation.
 engine::SourceLossIntegrationTestAccess::StaleProjection(*scene);
 EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::HasCurrentProjection(*scene));
 scene->AdvanceUiAnimations();
 EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::HasCurrentProjection(*scene));
 scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, DeviceGuiDispatchIsIsolatedFromStationCommands)
{
    auto scene = FreshScene({Station("A"), Station("B")}, {});
    ASSERT_TRUE(scene);
    auto jobExclusion = engine::SourceLossIntegrationTestAccess::ExcludeJob(*scene);
    audio::AsioInventory inventory;
    inventory.Devices = {{0u, "Device A", true, "", 18u, 20u, {44100u}, 44100u},
                         {1u, "Device B", true, "", 18u, 20u, {44100u}, 44100u}};
    const audio::AudioStreamParams actual{"Device A", 44100u, 2u, 128u, 0u, 0u, 2u, 2u};
    engine::SourceLossIntegrationTestAccess::StartedAudioSelection(*scene, inventory, actual);
    auto target = scene->SnapshotStations().back();
    target->AddTake(); scene->CommitChanges();
    engine::SourceLossIntegrationTestAccess::Manage(*scene, false, target);
    ASSERT_EQ(target, engine::SourceLossIntegrationTestAccess::RemovalTarget(*scene));
    // Exercise registered widgets/bindings, including device IDs 7200/1/2.
    engine::SourceLossIntegrationTestAccess::ChooseAudio(*scene, 1);
    engine::SourceLossIntegrationTestAccess::AudioChannels(*scene, 0u, 7.0);
    engine::SourceLossIntegrationTestAccess::AudioChannels(*scene, 1u, 8.0);
    EXPECT_EQ("Device B", engine::SourceLossIntegrationTestAccess::AudioDraft(*scene).Name);
    EXPECT_EQ(7u, engine::SourceLossIntegrationTestAccess::AudioDraft(*scene).NumChannelsIn);
    EXPECT_EQ(8u, engine::SourceLossIntegrationTestAccess::AudioDraft(*scene).NumChannelsOut);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::RigSaveRequested(*scene));
    EXPECT_EQ(target, engine::SourceLossIntegrationTestAccess::RemovalTarget(*scene));
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::Busy(*scene));
    const auto click = [](const std::shared_ptr<gui::GuiButton>& button) {
        actions::TouchAction action; action.Position = {2,2}; action.Index = 0;
        action.State = actions::TouchAction::TOUCH_DOWN; button->OnAction(action);
        action.State = actions::TouchAction::TOUCH_UP; button->OnAction(action);
    };
    auto cancel = engine::SourceLossIntegrationTestAccess::RemovalButton(*scene, 0u);
    ASSERT_TRUE(cancel); click(cancel);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::RemovalTarget(*scene));
    auto save = engine::SourceLossIntegrationTestAccess::RigSaveButton(*scene);
    ASSERT_TRUE(save); click(save);
    EXPECT_TRUE(scene->ConsumeRigSaveRequest());
    EXPECT_EQ(engine::Scene::RigSaveMode::StartupDefault,scene->Controls().RequestedRigSaveMode());
    auto loadRig = engine::SourceLossIntegrationTestAccess::RigSaveChoice(*scene, 0u);
    auto saveAsRig = engine::SourceLossIntegrationTestAccess::RigSaveChoice(*scene, 1u);
    ASSERT_NE(save->Parent(), loadRig->Parent());
    ASSERT_EQ(loadRig->Parent(), saveAsRig->Parent());
    click(loadRig);
    EXPECT_TRUE(scene->ConsumePanelRigLoadRequest());
    EXPECT_FALSE(scene->ConsumeRigSaveRequest());
    click(saveAsRig);
    EXPECT_TRUE(scene->ConsumeRigSaveRequest());
    EXPECT_EQ(engine::Scene::RigSaveMode::SaveAs, scene->Controls().RequestedRigSaveMode());
    engine::SourceLossIntegrationTestAccess::Manage(*scene, false, target);
    cancel = engine::SourceLossIntegrationTestAccess::RemovalButton(*scene, 0u);
    auto remove = engine::SourceLossIntegrationTestAccess::RemovalButton(*scene, 1u);
    ASSERT_TRUE(cancel); ASSERT_TRUE(remove);
    jobExclusion.unlock();
    engine::SourceLossIntegrationTestAccess::BeginDeviceWriter(*scene);
    click(cancel); click(remove); click(save);
    EXPECT_EQ(target, engine::SourceLossIntegrationTestAccess::RemovalTarget(*scene));
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::Busy(*scene));
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::RigSaveRequested(*scene));
    engine::SourceLossIntegrationTestAccess::EndDeviceWriter(*scene);
    click(remove);
    EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::Busy(*scene));
    EXPECT_EQ("Device B", engine::SourceLossIntegrationTestAccess::AudioDraft(*scene).Name);
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, PluginFocusLossDefersSceneEntryUntilStateCallUnlocks)
{
    auto scene = FreshScene({ Station("Keys") }, {});
    ASSERT_TRUE(scene);
    actions::KeyAction heldShortcut; heldShortcut.KeyChar = VK_INSERT; heldShortcut.KeyActionType = actions::KeyAction::KEY_DOWN;
    scene->OnAction(heldShortcut); ASSERT_TRUE(midi::MidiRouter::IsAutomationRecordHeld());
    resources::ResourceLib resources;
    graphics::Window window(*scene, resources);
    const auto host = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(host, nullptr);
    SetWindowLongPtrW(host, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&window));
    actions::KeyAction control;
    control.KeyChar = 17u;
    control.KeyActionType = actions::KeyAction::KEY_DOWN;
    window.OnAction(control);
    ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ControlHeld(*scene));
    engine::SourceLossIntegrationTestAccess::OpenKeyboardModal(*scene);
    actions::KeyAction modalKey;
    modalKey.KeyChar = VK_F12;
    window.OnAction(modalKey);
    EXPECT_FALSE(scene->PeekHeld());
    modalKey.KeyActionType = actions::KeyAction::KEY_UP;
    window.OnAction(modalKey);
    modalKey.KeyChar = 76u; modalKey.KeyActionType = actions::KeyAction::KEY_DOWN;
    window.OnAction(modalKey);
    engine::SourceLossIntegrationTestAccess::CloseKeyboardModal(*scene);
    modalKey.KeyActionType = actions::KeyAction::KEY_UP;
    window.OnAction(modalKey); EXPECT_FALSE(window.ConsumeJamLoadRequest());
    engine::SourceLossIntegrationTestAccess::OpenKeyboardModal(*scene);
    modalKey.KeyChar = 192u; modalKey.KeyActionType = actions::KeyAction::KEY_DOWN;
    window.OnAction(modalKey);
    engine::SourceLossIntegrationTestAccess::CloseKeyboardModal(*scene);
    modalKey.KeyActionType = actions::KeyAction::KEY_UP;
    window.OnAction(modalKey); EXPECT_FALSE(window.ConsumeConsoleToggleRequest());
    engine::SourceLossIntegrationTestAccess::OpenKeyboardModal(*scene);
    modalKey.KeyChar = VK_INSERT; window.OnAction(modalKey); EXPECT_FALSE(midi::MidiRouter::IsAutomationRecordHeld());
    engine::SourceLossIntegrationTestAccess::CloseKeyboardModal(*scene);
    scene->OnAction(heldShortcut); ASSERT_TRUE(midi::MidiRouter::IsAutomationRecordHeld());
    actions::TouchAction press;
    press.Touch = actions::TouchAction::TOUCH_MOUSE;
    press.State = actions::TouchAction::TOUCH_DOWN;
    press.Index = 0;
    press.Position = { 320, 240 };
    window.OnAction(press);
    // Mirror Kontakt's synchronous native notification inside the Scene-locked
    // group state pump. Any Scene/capture/modifier dispatch here re-locks Scene.
    engine::SourceLossIntegrationTestAccess::WhileSceneLocked(*scene, [&] {
        graphics::Window::WindowProcedure(host, WM_KILLFOCUS, 0, 0);
        graphics::Window::WindowProcedure(host, WM_CAPTURECHANGED, 0, 0);
        graphics::Window::WindowProcedure(host, WM_CANCELMODE, 0, 0);
        graphics::Window::WindowProcedure(host, WM_ACTIVATEAPP, FALSE, 0);
        graphics::Window::WindowProcedure(host, WM_ACTIVATE, WA_INACTIVE, 0);
        graphics::Window::WindowProcedure(host, WM_SHOWWINDOW, FALSE, 0);
        graphics::Window::WindowProcedure(host, WM_KILLFOCUS, 0, 0);
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::ControlHeld(*scene));
        EXPECT_EQ(window.Modifiers(), base::Action::MODIFIER_NONE);
    });
    EXPECT_TRUE(window.ProcessDeferredInputLoss());
    EXPECT_FALSE(window.CancelMouseCapture());
    EXPECT_FALSE(midi::MidiRouter::IsAutomationRecordHeld());
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::ControlHeld(*scene));
    EXPECT_EQ(window.Modifiers(), base::Action::MODIFIER_NONE);
    EXPECT_FALSE(window.ProcessDeferredInputLoss());
    DestroyWindow(host);
}

TEST_F(SceneRoutingIntegrationTest, EditorFocusLossClearsAltLearnOverlayWithoutAltKeyUp)
{
    auto scene = FreshScene({Station("Keys")}, {Trigger("record", "Keys")});
    ASSERT_TRUE(scene);
    resources::ResourceLib resources;
    graphics::Window window(*scene, resources);
    const auto hud = engine::SourceLossIntegrationTestAccess::Workspace(*scene).Hud();
    const auto rail = hud->TryGetChild(1u);
    ASSERT_TRUE(rail);
    const auto scroll = std::dynamic_pointer_cast<gui::GuiScrollPanel>(rail->TryGetChild(1u));
    ASSERT_TRUE(scroll && scroll->Content());
    const auto card = scroll->Content()->TryGetChild(0u);
    ASSERT_TRUE(card);
    const auto learn = card->TryGetChild(0u);
    ASSERT_TRUE(learn && learn->IsVisible() && learn->IsEnabled());

    const auto host = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(host, nullptr);
    SetWindowLongPtrW(host, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&window));
    graphics::Window::WindowProcedure(host, WM_SYSKEYDOWN, VK_MENU, 1u << 29u);
    graphics::Window::WindowProcedure(host, WM_SYSKEYDOWN, '1', 1u << 29u);
    EXPECT_EQ(base::Action::MODIFIER_ALT, window.Modifiers());
    EXPECT_FALSE(learn->IsVisible());
    EXPECT_FALSE(learn->IsEnabled());

    graphics::Window::WindowProcedure(host, WM_KILLFOCUS, 0, 0);
    EXPECT_EQ(base::Action::MODIFIER_NONE, window.Modifiers());
    EXPECT_TRUE(window.ProcessDeferredInputLoss());
    EXPECT_TRUE(learn->IsVisible());
    EXPECT_TRUE(learn->IsEnabled());
    DestroyWindow(host);
}

TEST_F(SceneRoutingIntegrationTest, GroupFunctionKeyAndFocusLossDoNotReachConfiguredTrigger)
{
    auto triggerConfig = Trigger("Record", "Keys");
    triggerConfig.ControlBindings.Activate.push_back({io::RigFile::BindingSource::Keyboard, "keyboard",
        {112u, 1u}, {112u, 0u}});
    triggerConfig.ControlBindings.Ditch.push_back({io::RigFile::BindingSource::Keyboard, "keyboard",
        {113u, 1u}, {113u, 0u}});
    auto scene = FreshScene({ Station("Keys") }, { triggerConfig });
    ASSERT_TRUE(scene);
    const auto rig = scene->AcceptedRigSnapshot();
    ASSERT_TRUE(rig && rig->Triggers.size() == 1u);
    actions::KeyAction key;
    key.KeyChar = 112u;
    key.KeyActionType = actions::KeyAction::KEY_DOWN;
    EXPECT_TRUE(scene->OnAction(key).IsEaten);
    EXPECT_TRUE(scene->OnAction(key).IsEaten); // Suppressed repeat.
    scene->OnInputFocusLost();
    key.KeyActionType = actions::KeyAction::KEY_UP;
    EXPECT_TRUE(scene->OnAction(key).IsEaten);
    const auto trigger = rig->Triggers[0].Instance;
    ASSERT_TRUE(trigger);
    engine::SourceLossIntegrationTestAccess::WhileSceneLocked(*scene, [&] {
        trigger->OnTick(utils::Timer::GetTime(), 0u, io::UserConfig{},
            scene->GetAudioStreamParams(), rig->Revision);
    });
    EXPECT_EQ(trigger->GetState(), engine::TRIGSTATE_DEFAULT);
    EXPECT_TRUE(trigger->GetTakes().empty());
    EXPECT_TRUE(scene->SnapshotStations()[0]->GetLoopTakeSnapshot().empty());
}

TEST_F(SceneRoutingIntegrationTest, QuickLearnSystemKeyDoesNotLatchAuditionOrStealRigKeys)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Keys")}, {});
    ASSERT_TRUE(scene);
    Access::AudioBoundary(*scene);
    auto station = scene->SnapshotStations().front();
    station->DeSelect();
    resources::ResourceLib resources;
    graphics::Window window(*scene, resources);
    const auto host = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(nullptr, host);
    SetWindowLongPtrW(host, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&window));
    EXPECT_EQ(0, graphics::Window::WindowProcedure(host, WM_SYSKEYDOWN, VK_F10, 0));
    EXPECT_EQ(0, graphics::Window::WindowProcedure(host, WM_SYSKEYDOWN, VK_F10, 1u << 30u));
    EXPECT_TRUE(scene->CapturesContextualKeyboard(VK_F10));
    scene->OnInputFocusLost(); // No system-key release arrives while unfocused.
    EXPECT_FALSE(scene->CapturesContextualKeyboard(VK_F10));
    EXPECT_EQ(0, graphics::Window::WindowProcedure(host, WM_SYSKEYDOWN, VK_F10, 0));
    EXPECT_TRUE(scene->CapturesContextualKeyboard(VK_F10));
    EXPECT_EQ(0, graphics::Window::WindowProcedure(host, WM_SYSKEYUP, VK_F10, 0));
    EXPECT_FALSE(scene->CapturesContextualKeyboard(VK_F10));
    Access::AudioBoundary(*scene);
    EXPECT_FALSE(station->AuditionExcludedAudio);
    EXPECT_FALSE(scene->PeekHeld());
    DestroyWindow(host);

    for (const auto code : {VK_F10, VK_F11, VK_F12})
    {
        auto config = Trigger("Record", "Keys");
        config.ControlBindings.Activate.push_back(io::TriggerBindingLearn::Keyboard(code));
        auto bound = FreshScene({Station("Keys")}, {config});
        ASSERT_TRUE(bound);
        Access::AudioBoundary(*bound);
        ASSERT_TRUE(bound->IsCameraTriggerKey(code));
        actions::KeyAction key;
        key.KeyChar = code;
        key.KeyActionType = actions::KeyAction::KEY_DOWN;
        bound->OnAction(key);
        Access::AudioBoundary(*bound);
        EXPECT_FALSE(bound->PeekHeld());
        EXPECT_FALSE(bound->SnapshotStations().front()->AuditionExcludedAudio);
        key.KeyActionType = actions::KeyAction::KEY_UP;
        bound->OnAction(key);
    }
}

TEST_F(SceneRoutingIntegrationTest, PeekOverridesLiveSoloUntilReleaseWithoutChangingMutes)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    scene->SetSize({800, 600});
    auto station = scene->SnapshotStations().front();
    auto take = station->AddTake();
    auto first = take->AddLoop(0u, station->Id());
    auto second = take->AddLoop(1u, station->Id());
    auto other = station->AddTake();
    other->Record({}, station->Name(), {0u, 1u}, {"Keys"});
    scene->CommitChanges();
    ASSERT_TRUE(first && second);
    ASSERT_EQ(2u, other->GetMidiLoops().size());
    auto stream = other->GetMidiLoops().front();
    const auto key = [&](unsigned code, bool down) {
        actions::KeyAction action;
        action.KeyChar = code;
        action.KeyActionType = down ? actions::KeyAction::KEY_DOWN : actions::KeyAction::KEY_UP;
        scene->OnAction(action);
        Access::AudioBoundary(*scene);
    };
    station->Select();
    take->SetGroupSelected(true);
    first->Select();
    second->DeSelect();
    other->SetGroupSelected(false);
    Access::SetDepth(*scene, base::DEPTH_STATION);
    key(VK_F11, true);
    EXPECT_FALSE(stream->AuditionExcludedAudio);
    Access::SetDepth(*scene, base::DEPTH_LOOPTAKE);
    scene->CommitChanges();
    Access::AudioBoundary(*scene);
    EXPECT_TRUE(stream->AuditionExcludedAudio);
    EXPECT_FALSE(second->AuditionExcludedAudio);
    Access::SetDepth(*scene, base::DEPTH_LOOP);
    Access::SelectionSlot(*scene, engine::GroupCommand::Store);
    scene->CommitChanges();
    Access::AudioBoundary(*scene);
    EXPECT_FALSE(first->AuditionExcludedAudio);
    EXPECT_TRUE(second->AuditionExcludedAudio);
    const auto hover = [&](const auto& item) {
        std::vector<unsigned char> path;
        for (auto index : item->GlobalId()) path.push_back(static_cast<unsigned char>(index + 1u));
        scene->SetHover3d(path, base::Action::MODIFIER_NONE);
        Access::AudioBoundary(*scene);
    };
    hover(stream->Model());
    key(VK_F12, true);
    EXPECT_FALSE(stream->AuditionExcludedAudio);
    EXPECT_TRUE(other->GetMidiLoops().back()->AuditionExcludedAudio);
    key(VK_CONTROL, true);
    scene->SetHover3d({}, base::Action::MODIFIER_CTRL);
    Access::AudioBoundary(*scene);
    EXPECT_TRUE(station->AuditionExcludedAudio);
    hover(second);
    EXPECT_FALSE(second->AuditionExcludedAudio);
    key(VK_CONTROL, false);
    hover(second);
    EXPECT_TRUE(first->AuditionExcludedAudio);
    EXPECT_FALSE(second->AuditionExcludedAudio);
    EXPECT_FALSE(station->AuditionExcludedAudio);
    EXPECT_FALSE(take->AuditionExcludedAudio);
    for (auto depth : {base::DEPTH_LOOPTAKE, base::DEPTH_STATION})
    {
        Access::SetDepth(*scene, depth);
        scene->CommitChanges();
        Access::AudioBoundary(*scene);
        EXPECT_FALSE(first->AuditionExcludedAudio);
        EXPECT_EQ(stream->AuditionExcludedAudio, depth == base::DEPTH_LOOPTAKE);
    }
    scene->OnPointerLeave();
    Access::AudioBoundary(*scene);
    EXPECT_TRUE(station->AuditionExcludedAudio);
    first->DeSelect();
    Access::SelectionSlot(*scene, engine::GroupCommand::RecallOrStore);
    second->Mute();
    Access::OpenKeyboardModal(*scene);
    key(VK_F12, false);
    EXPECT_FALSE(scene->PeekHeld());
    Access::CloseKeyboardModal(*scene);
    EXPECT_FALSE(first->AuditionExcludedAudio);
    EXPECT_TRUE(second->AuditionExcludedAudio);
    scene->OnInputFocusLost(); // Focused fallback without a hook.
    Access::AudioBoundary(*scene);
    EXPECT_FALSE(second->AuditionExcludedAudio);
    EXPECT_TRUE(second->IsMuted());
    key(VK_F11, false);

    Access::OpenKeyboardModal(*scene);
    key(VK_F12, true);
    EXPECT_FALSE(scene->PeekHeld());
    Access::CloseKeyboardModal(*scene);
    scene->OnInputFocusLost(); // The blocked press is released outside Jamma.
    key(VK_F12, true);
    EXPECT_TRUE(scene->PeekHeld());
    key(VK_F12, false);
}

TEST_F(SceneRoutingIntegrationTest, InWindowItemMiddlePaintUsesSelectionThresholdWithoutGlobalCapture)
{
    for (const bool initiallyMuted : { false, true })
    {
        auto scene = FreshScene({ Station("Local") }, {});
        ASSERT_TRUE(scene);
        scene->SetSize({ 800, 600 });
        auto station = scene->SnapshotStations().front();
        auto audioTake = station->AddTake();
        audioTake->AddLoop(0u, station->Id());
        auto midiTake = station->AddTake();
        midiTake->Record({}, station->Name(), { 0u }, { "Keys" });
        auto untouched = station->AddTake();
        untouched->AddLoop(0u, station->Id());
        scene->CommitChanges();
        engine::SourceLossIntegrationTestAccess::SelectTakeDepth(*scene);
        auto audioLoop = audioTake->GetLoops().front();
        const auto midiModel = midiTake->GetMidiLoops().front()->Model();
        ASSERT_TRUE(midiModel);
        audioTake->SetGroupMutedAudio(initiallyMuted);
        audioLoop->SetGroupMutedAudio(initiallyMuted);
        midiTake->SetGroupMutedAudio(initiallyMuted);
        untouched->SetGroupMutedAudio(initiallyMuted);
        audioTake->Select();
        untouched->Select(); // Crossing the paint threshold must never expand this selection.
        const auto pickPath = [](const auto& item) {
            std::vector<unsigned char> path;
            for (const auto index : item->GlobalId()) path.push_back(static_cast<unsigned char>(index + 1u));
            return path;
        };
        const auto audioPath = pickPath(audioLoop);
        const auto midiPath = pickPath(midiModel);
        scene->SetHover3d(audioPath, base::Action::MODIFIER_NONE);
        // Valid client point; the picker reports this actual loop.
        auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
            engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 1, 2u);
        ASSERT_TRUE(scene->OnAction(click).IsEaten);
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::ItemMutePressed(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::ItemMutePainting(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
        EXPECT_EQ(initiallyMuted, audioTake->IsMuted());
        EXPECT_EQ(initiallyMuted, midiTake->IsMuted());
        EXPECT_TRUE(audioTake->IsPicking3d());
        EXPECT_FALSE(midiTake->IsPicking3d());
        auto move = test::MakeSceneTouchMove(click.Position, 2u);
        scene->OnAction(move);
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::ItemMutePressed(*scene));
        move.Position.X += 5;
        scene->OnAction(move);
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::ItemMutePainting(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::ItemMutePressed(*scene));
        EXPECT_EQ(initiallyMuted,audioTake->IsMuted());
        EXPECT_EQ(!initiallyMuted,engine::SourceLossIntegrationTestAccess::DesiredMute(*scene,{engine::GroupTargetKind::Take,station->Id(),audioTake->Id(),{}}));
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
        EXPECT_EQ(!initiallyMuted, audioTake->IsMuted());
        EXPECT_EQ(initiallyMuted, midiTake->IsMuted());
        EXPECT_EQ(initiallyMuted, untouched->IsMuted());
        scene->SetHover3d(midiPath, base::Action::MODIFIER_NONE);
        EXPECT_EQ(initiallyMuted,midiTake->IsMuted());
        EXPECT_EQ(!initiallyMuted,engine::SourceLossIntegrationTestAccess::DesiredMute(*scene,{engine::GroupTargetKind::Take,station->Id(),midiTake->Id(),{}}));
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
        EXPECT_EQ(!initiallyMuted, midiTake->IsMuted());
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
        scene->SetHover3d({}, base::Action::MODIFIER_NONE); // Passing through background keeps item paint ownership.
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        scene->SetHover3d(audioPath, base::Action::MODIFIER_NONE);
        EXPECT_EQ(!initiallyMuted, audioTake->IsMuted()); // Revisit does not toggle direction.
        EXPECT_EQ(initiallyMuted, untouched->IsMuted());
        click.Position = move.Position;
        click.State = actions::TouchAction::TOUCH_UP;
        click.MouseButtonsDown = 0u;
        scene->OnAction(click);
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::ItemMutePainting(*scene));
        EXPECT_EQ(!initiallyMuted, audioTake->IsMuted());
        EXPECT_EQ(!initiallyMuted, midiTake->IsMuted());
        EXPECT_EQ(initiallyMuted, untouched->IsMuted());
        scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, SettingsPanelClearsSceneHoverAndLeavingRestoresIt)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    scene->SetSize({ 800, 600 });
    auto station = scene->SnapshotStations().front();
    std::vector<unsigned char> stationPath;
    for (const auto index : station->GlobalId()) stationPath.push_back(static_cast<unsigned char>(index + 1u));
    const auto canvas = engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene);
    scene->SetHover3d(stationPath, base::Action::MODIFIER_NONE, canvas);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::CurrentHover(*scene).empty());

    const auto panel = engine::SourceLossIntegrationTestAccess::SettingsPanel(*scene);
    const auto bounds = panel->PresentedFrameBounds();
    ASSERT_FALSE(bounds.IsEmpty());
    const utils::Position2d background{ bounds.Left + 3, bounds.Bottom + 3 };
    ASSERT_TRUE(panel->RouteHitTest(background));
    scene->SetHover3d(stationPath, base::Action::MODIFIER_NONE, background);
    EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::CurrentHover(*scene).empty());

    scene->SetHover3d(stationPath, base::Action::MODIFIER_NONE, canvas);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::CurrentHover(*scene).empty());
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, RawStationPickBelowSelectionDepthDoesNotBecomeGlobalMiddleGesture)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    scene->SetSize({ 800, 600 });
    auto station = scene->SnapshotStations().front();
    auto take = station->AddTake();
    scene->CommitChanges();
        engine::SourceLossIntegrationTestAccess::SelectTakeDepth(*scene);
    take->SetGroupMutedAudio(true);
    std::vector<unsigned char> stationPath;
    for (const auto index : station->GlobalId()) stationPath.push_back(static_cast<unsigned char>(index + 1u));
    scene->SetHover3d(stationPath, base::Action::MODIFIER_NONE);
    auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
        engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 1, 2u);
    scene->OnAction(click);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
    click.State = actions::TouchAction::TOUCH_UP;
    click.MouseButtonsDown = 0u;
    scene->OnAction(click);
    ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
    EXPECT_TRUE(take->IsMuted());
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, StationTemplateCollapserReceivesWindowPressAndRelease)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("Keys")}, {Trigger("source", "Keys")});
	ASSERT_TRUE(scene);
	resources::ResourceLib resources;
	engine::PressPickWindow window(*scene, resources);
	window.Resize({1400u, 1000u});
	Settle(scene);
	auto hud = Access::PrepareHud(*scene);
	LayoutHud(hud);
	const auto station = scene->SnapshotStations().front();
	auto& workspace = Access::Workspace(*scene);
	scene->AdvanceUiAnimations();
	const auto live = workspace.Racks().LiveView(station);
	ASSERT_TRUE(live && live->Parent());
	const auto panel = live->Parent();
	const auto collapser = panel->TryGetChild(1u);
	const auto mode = panel->TryGetChild(2u);
	ASSERT_TRUE(collapser && mode);
	ASSERT_TRUE(collapser->IsEnabled());
	EXPECT_FALSE(mode->IsVisible());

	const auto size = collapser->GetSize();
	actions::TouchAction click;
	click.Touch = actions::TouchAction::TOUCH_MOUSE;
	click.Index = 0;
	click.Position = collapser->GlobalPosition() +
		utils::Position2d{static_cast<int>(size.Width / 2u), static_cast<int>(size.Height / 2u)};
	click.State = actions::TouchAction::TOUCH_DOWN;
	EXPECT_EQ(collapser, window.OnAction(click).ActiveElement.lock());
	scene->AdvanceUiAnimations();
	EXPECT_TRUE(gui::WorkspaceTestAccess::HasCapture(workspace));
	click.State = actions::TouchAction::TOUCH_UP;
	window.OnAction(click);
	scene->AdvanceUiAnimations();
	EXPECT_FALSE(gui::WorkspaceTestAccess::HasCapture(workspace));
	EXPECT_TRUE(mode->IsVisible());
	EXPECT_EQ(42u, mode->GetSize().Height);
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, WindowFreshPressPickWinsOverStaleBackgroundAndItemHover)
{
    for (const bool initiallyMuted : { false, true })
    {
        auto scene = FreshScene({ Station("Local") }, {});
        ASSERT_TRUE(scene);
        resources::ResourceLib resources;
        engine::PressPickWindow window(*scene, resources);
        window.Resize({ 800, 600 });
        auto station = scene->SnapshotStations().front();
        auto take = station->AddTake();
        take->AddLoop(0u, station->Id());
        auto untouched = station->AddTake();
        scene->CommitChanges();
        engine::SourceLossIntegrationTestAccess::SelectTakeDepth(*scene);
        take->SetGroupMutedAudio(initiallyMuted);
        take->GetLoops().front()->SetGroupMutedAudio(initiallyMuted);
        untouched->SetGroupMutedAudio(initiallyMuted);
        for (const auto index : take->GetLoops().front()->GlobalId())
            window.PressPath.push_back(static_cast<unsigned char>(index + 1u));
        scene->SetHover3d({}, base::Action::MODIFIER_NONE); // Previous rendered hover was background.
        auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
            engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 1, 0u);
        EXPECT_TRUE(window.OnAction(click).IsEaten);
        EXPECT_EQ(1u, window.PickCount);
        EXPECT_EQ(click.Position, window.PickPosition);
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::ItemMutePressed(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
        auto move = test::MakeSceneTouchMove(click.Position + utils::Position2d{5, 0}, 2u);
        window.OnAction(move);
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::ItemMutePainting(*scene));
        EXPECT_EQ(initiallyMuted,take->IsMuted());
        EXPECT_EQ(!initiallyMuted,engine::SourceLossIntegrationTestAccess::DesiredMute(*scene,{engine::GroupTargetKind::Take,station->Id(),take->Id(),{}}));
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
        EXPECT_EQ(!initiallyMuted, take->IsMuted());
        EXPECT_EQ(initiallyMuted, untouched->IsMuted());
        click.State = actions::TouchAction::TOUCH_UP;
        click.Position = move.Position;
        window.OnAction(click);
        // The inverse stale-hover case must acquire a genuine background press.
        window.PressPath.clear();
        click.Position = engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene) + utils::Position2d{20, 0};
        click.State = actions::TouchAction::TOUCH_DOWN;
        window.OnAction(click);
        EXPECT_EQ(2u, window.PickCount);
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
        click.State = actions::TouchAction::TOUCH_UP;
        window.OnAction(click);
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
        EXPECT_FALSE(take->IsMuted());
        EXPECT_FALSE(untouched->IsMuted());
        scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, InWindowBackgroundGesturesPreviewAndApplyOnlyStationaryRelease)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    scene->SetSize({ 800, 600 });
    auto station = scene->SnapshotStations().front();
    auto take = station->AddTake();
    take->AddLoop(0u, station->Id());
    take->CommitChanges();
    scene->CommitChanges();
    auto loop = take->GetLoops().front();
    // This test isolates background click admission; its one-pixel drags stay outside the station band.
    engine::SourceLossIntegrationTestAccess::MarqueeCamera(*scene,false);
    for (const bool mute : { false, true })
    {
        for (int movement = 0; movement < 5; ++movement)
        {
            take->SetGroupMutedAudio(!mute);
            loop->SetGroupMutedAudio(!mute);
            scene->SetHover3d({}, base::Action::MODIFIER_NONE);
            const auto pose = engine::SourceLossIntegrationTestAccess::CameraPose(*scene);
            // Empty space inside the pass-through HUD.
            auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
                engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 1, 2u);
            click.Modifiers = mute ? base::Action::MODIFIER_ALT : base::Action::MODIFIER_NONE;
            ASSERT_TRUE(scene->OnAction(click).IsEaten);
            ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
            EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
            EXPECT_EQ(!mute, take->IsMuted());
            auto move = test::MakeSceneTouchMove(click.Position, click.MouseButtonsDown);
            scene->OnAction(move); // A duplicate position is not movement.
            EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
            if (movement == 1 || movement == 2)
            {
                move.Position.X += 1;
                scene->OnAction(move);
                EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
                EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
                if (movement == 2) // Returning to the origin does not restore the click.
                {
                    move.Position = click.Position;
                    scene->OnAction(move);
                    EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
                }
                click.Position = move.Position;
            }
            else if (movement == 4)
            {
                move.IsRelative = true;
                move.RelativeDelta = { 1, 0 };
                scene->OnAction(move);
                EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
            }
            else if (movement == 3) click.Position.X += 1; // Missing MOVE event.
            click.State = actions::TouchAction::TOUCH_UP;
            click.Modifiers = base::Action::MODIFIER_NONE; // Command was latched at press.
            click.MouseButtonsDown = 0u;
            EXPECT_TRUE(scene->OnAction(click).IsEaten);
            EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
            EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
            EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::CameraBackgroundActive(*scene));
            const auto after = engine::SourceLossIntegrationTestAccess::CameraPose(*scene);
            EXPECT_EQ(pose.Eye, after.Eye);
            EXPECT_EQ(pose.Forward, after.Forward);
            EXPECT_EQ(pose.Up, after.Up);
            ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
            EXPECT_EQ(movement == 0 ? mute : !mute, take->IsMuted());
            EXPECT_EQ(movement == 0 ? mute : !mute, loop->IsMuted());
        }
    }
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, NativeBackgroundMiddleAndAltMiddleUseClickCommands)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    resources::ResourceLib resources;
    engine::NativeKeyboardWindow window(*scene, resources);
    window.Resize({ 800, 600 });
    auto take = scene->SnapshotStations().front()->AddTake();
    scene->CommitChanges();
    const auto host = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(host, nullptr);
    SetWindowLongPtrW(host, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&window));
    for (const bool mute : { false, true })
    {
        take->SetGroupMutedAudio(!mute);
        scene->SetHover3d({}, base::Action::MODIFIER_NONE);
        window.NativeKeys.set(VK_MENU, mute);
        if (mute) graphics::Window::WindowProcedure(host, WM_SYSKEYDOWN, VK_MENU, 1u << 29u);
        graphics::Window::WindowProcedure(host, WM_MBUTTONDOWN,
            MK_MBUTTON, MAKELPARAM(560, 400));
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::CameraPointerHeld(*scene));
        window.NativeKeys.reset(VK_MENU);
        if (mute) graphics::Window::WindowProcedure(host, WM_SYSKEYUP, VK_MENU, 1u << 29u);
        graphics::Window::WindowProcedure(host, WM_MBUTTONUP, 0, MAKELPARAM(560, 400));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
        EXPECT_EQ(mute, take->IsMuted());
    }
    SetWindowLongPtrW(host, GWLP_USERDATA, 0);
    DestroyWindow(host);
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, NativeSystemAltEdgeReleaseSnapsCapturedEditorWithoutBackgroundAction)
{
    auto scene = FreshScene({Station("Keys")}, {}); ASSERT_TRUE(scene); scene->SetSize({1280u, 900u});
    resources::ResourceLib resources; engine::NativeKeyboardWindow window(*scene, resources); window.Resize({1280u, 900u});
    auto excludeJob = engine::SourceLossIntegrationTestAccess::ExcludeJob(*scene);
    const auto station = scene->SnapshotStations().front(); station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed); auto take = station->AddTake();
    take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
    take->Record({}, station->Name(), {0u}, {"source"}); take->Play(0u, 100u, 0u);
    auto settings = take->ResolvedMidiQuantisation(); settings.Enabled = true; settings.GrainSamps = 10u;
    settings.Fraction = midi::MidiQuantisationFraction::Whole; take->SetMidiQuantisation(settings);
    const auto loop = take->GetMidiLoops().front();
    const std::array events{midi::MidiEvent::MakeNoteOn(40u, 0u, 60u, 80u), midi::MidiEvent::MakeNoteOff(60u, 0u, 60u)};
    loop->ReplaceRecordedEvents(events.data(), events.size(), 100u);
    ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(), take->MidiQuantisationTransportStartSamps())); scene->CommitChanges();
    ASSERT_TRUE(loop->UpdateModelFromEvents(100u, true)); take->Select();
    auto& editor = engine::SourceLossIntegrationTestAccess::Editor(*scene); ASSERT_TRUE(editor.Open(take, nullptr, loop));
    engine::SourceLossIntegrationTestAccess::AdvanceEditor(*scene); ASSERT_TRUE(editor.IsReady()); loop->Model()->SetEditorPitchRange(48,24);
    const auto edge = midi::LoopGridEditorTestAccess::MidiPoint(editor, 0.60, 60);
    const auto drag = midi::LoopGridEditorTestAccess::MidiPoint(editor, 0.67, 60); ASSERT_TRUE(edge); ASSERT_TRUE(drag);
    ASSERT_GE(edge->X, 0); ASSERT_LT(edge->X, 1280); ASSERT_GE(edge->Y, 0); ASSERT_LT(edge->Y, 900);
    engine::SourceLossIntegrationTestAccess::ExpectUncoveredRackPoint(*scene, *edge);
    ASSERT_EQ(1u, loop->Model()->NoteInstanceCount());
    ASSERT_TRUE(loop->Model()->EditorNoteMatches(0u, midi::MidiNote{40u,20u,0u,60u,80u,0u},100u));
    const auto hit = midi::LoopGridEditorTestAccess::MidiHitPoint(editor, *edge); ASSERT_TRUE(hit);
    ASSERT_EQ(60u, hit->Pitch); ASSERT_GE(hit->Sample,58u); ASSERT_LE(hit->Sample,61u);
    SCOPED_TRACE(testing::Message() << "native pick sample=" << hit->Sample << " U=" << hit->U
        << " precise=" << hit->EdgePosition() << " pixels/sample=" << midi::LoopGridEditorTestAccess::MidiPixelsPerSample(editor));
    ASSERT_TRUE(hit->PickSample.has_value());
    ASSERT_LE(std::abs(hit->EdgePosition()-60.0)*midi::LoopGridEditorTestAccess::MidiPixelsPerSample(editor),6.0);
    ASSERT_TRUE(midi::LoopGridEditorTestAccess::HasMidiEdgeAt(editor,*edge));
    const auto host = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(nullptr, host); SetWindowLongPtrW(host, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&window));
    const auto revision = loop->Revision(); window.NativeKeys.set(VK_MENU);
    EXPECT_EQ(0, graphics::Window::WindowProcedure(host, WM_SYSKEYDOWN, VK_MENU, 1u << 29u));
    ASSERT_TRUE(editor.IsReady()); ASSERT_EQ(base::Action::MODIFIER_ALT,window.Modifiers());
    ASSERT_TRUE(midi::LoopGridEditorTestAccess::HasMidiEdgeAt(editor,*edge));
    graphics::Window::WindowProcedure(host, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(edge->X, 900 - edge->Y));
    SCOPED_TRACE(testing::Message() << "edge=" << edge->X << "," << edge->Y
        << " hit=" << hit->Sample << " ready=" << editor.IsReady()
        << " feedback=" << midi::LoopGridEditorTestAccess::Feedback(editor));
    ASSERT_TRUE(editor.OwnsPointer()); EXPECT_FALSE(editor.IsOrbitDragging());
    graphics::Window::WindowProcedure(host, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(drag->X, 900 - drag->Y));
    EXPECT_EQ(revision, loop->Revision()); window.NativeKeys.reset(VK_MENU);
    EXPECT_EQ(0, graphics::Window::WindowProcedure(host, WM_SYSKEYUP, VK_MENU, 1u << 29u));
    EXPECT_TRUE(editor.OwnsPointer()); EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
    graphics::Window::WindowProcedure(host, WM_LBUTTONUP, 0, MAKELPARAM(drag->X, 900 - drag->Y));
    EXPECT_FALSE(editor.OwnsPointer()); EXPECT_EQ(revision + 1u, loop->Revision());
    midi::MidiLoop::EditState edited; ASSERT_TRUE(loop->SnapshotForEdit(edited));
    EXPECT_EQ(40u, edited.Events[0].sampleOffset); EXPECT_EQ(70u, edited.Events[1].sampleOffset);
    EXPECT_TRUE(edited.Events[0].HasExactTiming()); EXPECT_TRUE(edited.Events[1].HasExactTiming()); EXPECT_FALSE(take->IsMuted());
    SetWindowLongPtrW(host, GWLP_USERDATA, 0); DestroyWindow(host); excludeJob.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, NativeAltLeftBackgroundPreviewsAndSelectsAllWithoutMuting)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    resources::ResourceLib resources;
    engine::NativeKeyboardWindow window(*scene, resources);
    window.Resize({ 800, 600 });
    auto take = scene->SnapshotStations().front()->AddTake();
    scene->CommitChanges();
    engine::SourceLossIntegrationTestAccess::SelectTakeDepth(*scene);
    scene->SetHover3d({}, base::Action::MODIFIER_NONE);
    const auto host = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    ASSERT_NE(host, nullptr);
    SetWindowLongPtrW(host, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&window));
    window.NativeKeys.set(VK_MENU);
    graphics::Window::WindowProcedure(host, WM_SYSKEYDOWN, VK_MENU, 1u << 29u);
    graphics::Window::WindowProcedure(host, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(560, 400));
    EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
    EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::SelectionPreviewActive(*scene));
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::CameraPointerHeld(*scene));
    EXPECT_FALSE(take->IsSelected());
    window.NativeKeys.reset(VK_MENU);
    graphics::Window::WindowProcedure(host, WM_SYSKEYUP, VK_MENU, 1u << 29u);
    graphics::Window::WindowProcedure(host, WM_LBUTTONUP, 0, MAKELPARAM(560, 400));
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundPreviewActive(*scene));
    EXPECT_TRUE(take->IsSelected());
    EXPECT_FALSE(take->IsMuted());
    SetWindowLongPtrW(host, GWLP_USERDATA, 0);
    DestroyWindow(host);
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, BackgroundSelectAllUsesCurrentDepthAndPreservesMuteAndRemoteSelection)
{
    for (const auto depth : { engine::Scene::VIEW_STATION, engine::Scene::VIEW_LOOPTAKE, engine::Scene::VIEW_LOOP })
    {
        auto scene = FreshScene({ Station("Local"), Station("Second") }, {});
        ASSERT_TRUE(scene);
        // The UI commit may skip a frame when the job owns the Scene mutex.
        auto setup = engine::SourceLossIntegrationTestAccess::ExcludeJob(*scene);
        scene->SetSize({ 800, 600 });
        auto station = scene->SnapshotStations().front();
        auto audioTake = station->AddTake();
        audioTake->AddLoop(0u, station->Id());
        auto midiTake = station->AddTake();
        midiTake->Record({}, station->Name(), { 0u }, { "Keys" });
        auto emptyTake = station->AddTake();
        scene->CommitChanges();
        ASSERT_EQ(1u, audioTake->GetLoops().size());
        ASSERT_EQ(1u, midiTake->GetMidiLoops().size());
        auto audioLoop = audioTake->GetLoops().front();
        const auto midiModel = midiTake->GetMidiLoops().front()->Model();
        ASSERT_TRUE(audioLoop->Model());
        ASSERT_TRUE(midiModel);
        audioTake->SetGroupMutedAudio(true);
        audioLoop->SetGroupMutedAudio(true);
        midiTake->SetGroupMutedAudio(false);
        midiTake->AcquireTriggerSourceMuteAudio();
        engine::StationParams params;
        params.Id = "remote";
        params.Size = { 160u, 320u };
        auto remote = std::make_shared<engine::RemoteSelectionStation>(params,
            engine::Station::GetMixerParams(params.Size, audio::MergeMixBehaviourParams{}));
        auto remoteSelected = remote->AddTake();
        auto remoteUnselected = remote->AddTake();
        remote->CommitChanges();
        remote->Select();
        remoteSelected->Select();
        remoteUnselected->DeSelect();
        remoteSelected->SetGroupMutedAudio(true);
        engine::SourceLossIntegrationTestAccess::AddStation(*scene, remote);
        setup.unlock();
        engine::SourceLossIntegrationTestAccess::SetDepth(*scene, depth);
        const auto rack = station->GetGuiRack();
        rack->SetPosition({ -1000, -1000 });
        rack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
        const auto grid = rack->VstRack(); ASSERT_TRUE(grid); grid->SetChannelsCollapsed(false);
        scene->SetHover3d({}, base::Action::MODIFIER_NONE);
        auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
            engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 0, 1u);
        click.Modifiers = base::Action::MODIFIER_ALT;
        ASSERT_TRUE(scene->OnAction(click).IsEaten);
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::SelectionPreviewActive(*scene));
        EXPECT_FALSE(audioTake->IsSelected());
        click.State = actions::TouchAction::TOUCH_UP;
        click.MouseButtonsDown = 0u;
        scene->OnAction(click);
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::SelectionPreviewActive(*scene));
        EXPECT_EQ(depth == engine::Scene::VIEW_STATION, station->IsSelected());
        EXPECT_EQ(depth == engine::Scene::VIEW_STATION, scene->SnapshotStations()[1]->IsSelected());
        EXPECT_TRUE(audioTake->IsSelected());
        EXPECT_TRUE(midiTake->IsSelected());
        EXPECT_TRUE(audioLoop->IsSelected());
        EXPECT_TRUE(midiModel->IsSelected());
        EXPECT_EQ(depth != engine::Scene::VIEW_LOOP, emptyTake->IsSelected());
        EXPECT_TRUE(audioTake->IsMuted());
        EXPECT_TRUE(audioLoop->IsMuted());
        EXPECT_TRUE(midiTake->IsMuted()); // Temporary source suppression survives selection.
        EXPECT_FALSE(midiTake->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
        midiTake->ReleaseTriggerSourceMuteAudio();
        EXPECT_FALSE(midiTake->IsMuted());
        EXPECT_EQ(gui::GuiRackParams::RACK_MASTER, rack->GetRackState());
        EXPECT_TRUE(grid->ChannelsCollapsed());
        EXPECT_TRUE(remote->IsSelected());
        EXPECT_TRUE(remoteSelected->IsSelected());
        EXPECT_FALSE(remoteUnselected->IsSelected());
        EXPECT_TRUE(remoteSelected->IsMuted());
        scene->ApplyDeferredHoverUpdates();
        EXPECT_TRUE(audioTake->IsSelected()); // Selection survives committed hover refresh.
        EXPECT_TRUE(midiModel->IsSelected());
        scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, BackgroundSelectAllMovementKeepsPreviewButDoesNotSelectOrPan)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    scene->SetSize({ 800, 600 });
    auto take = scene->SnapshotStations().front()->AddTake();
    scene->CommitChanges();
    for (const bool returnToOrigin : { false, true })
    {
        scene->SetHover3d({}, base::Action::MODIFIER_NONE);
        const auto pose = engine::SourceLossIntegrationTestAccess::CameraPose(*scene);
        auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
            engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 0, 1u);
        click.Modifiers = base::Action::MODIFIER_ALT;
        scene->OnAction(click);
        auto move = test::MakeSceneTouchMove(click.Position + utils::Position2d{1, 0}, 1u);
        scene->OnAction(move);
        if (returnToOrigin) { move.Position = click.Position; scene->OnAction(move); }
        EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::SelectionPreviewActive(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::CameraPointerHeld(*scene));
        click.Position = move.Position;
        click.State = actions::TouchAction::TOUCH_UP;
        click.MouseButtonsDown = 0u;
        scene->OnAction(click);
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        EXPECT_FALSE(take->IsSelected());
        EXPECT_EQ(pose.Eye, engine::SourceLossIntegrationTestAccess::CameraPose(*scene).Eye);
    }
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, BackgroundSelectAllCancelsOnLossEscapeResetAndChord)
{
    for (int cancellation = 0; cancellation < 5; ++cancellation)
    {
        SCOPED_TRACE(cancellation);
        auto scene = FreshScene({ Station("Local") }, {});
        ASSERT_TRUE(scene);
        scene->SetSize({ 800, 600 });
        auto take = scene->SnapshotStations().front()->AddTake();
        scene->CommitChanges();
        auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
            engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 0, 1u);
        click.Modifiers = base::Action::MODIFIER_ALT;
        scene->SetHover3d({}, base::Action::MODIFIER_NONE);
        scene->OnAction(click);
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::SelectionPreviewActive(*scene));
        CancelBackgroundPress(*scene, click, cancellation, 1);
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::SelectionPreviewActive(*scene));
        click.State = actions::TouchAction::TOUCH_UP;
        click.MouseButtonsDown = 0u;
        scene->OnAction(click);
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        EXPECT_FALSE(take->IsSelected());
        scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, AltLeftItemSelectsOnlyItsPressedTarget)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    resources::ResourceLib resources;
    engine::PressPickWindow window(*scene, resources);
    window.Resize({ 800, 600 });
    auto station = scene->SnapshotStations().front();
    auto take = station->AddTake();
    take->AddLoop(0u, station->Id());
    take->CommitChanges();
    auto other = station->AddTake();
    scene->CommitChanges();
    engine::SourceLossIntegrationTestAccess::SelectTakeDepth(*scene);
    for (const auto index : take->GetLoops().front()->GlobalId())
        window.PressPath.push_back(static_cast<unsigned char>(index + 1u));
    auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
        engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 0, 0u);
    click.Modifiers = base::Action::MODIFIER_ALT;
    window.OnAction(click);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
    click.State = actions::TouchAction::TOUCH_UP;
    window.OnAction(click);
    EXPECT_TRUE(take->IsSelected());
    EXPECT_FALSE(other->IsSelected());
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, BackgroundUnmuteCancelsOnCaptureLossFocusLossEscapeResetAndChord)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    scene->SetSize({ 800, 600 });
    auto take = scene->SnapshotStations().front()->AddTake();
    scene->CommitChanges();
    for (int cancellation = 0; cancellation < 5; ++cancellation)
    {
        SCOPED_TRACE(cancellation);
        take->SetGroupMutedAudio(true);
        scene->SetHover3d({}, base::Action::MODIFIER_NONE);
        auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
            engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 1, 2u);
        scene->OnAction(click);
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        CancelBackgroundPress(*scene, click, cancellation, 0);
        click.State = actions::TouchAction::TOUCH_UP;
        click.MouseButtonsDown = 0u;
        scene->OnAction(click);
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
        EXPECT_TRUE(take->IsMuted()) << cancellation;
        scene->AdvanceUiAnimations();
    }
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, MiddlePressOnItemAndHudDoesNotAcquireGlobalUnmute)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    scene->SetSize({ 800, 600 });
    auto take = scene->SnapshotStations().front()->AddTake();
    auto sibling = scene->SnapshotStations().front()->AddTake();
    scene->CommitChanges();
    sibling->SetGroupMutedAudio(true);
    std::vector<unsigned char> itemPath;
    for (auto index : take->GlobalId()) itemPath.push_back(static_cast<unsigned char>(index + 1u));
    scene->SetHover3d(itemPath, base::Action::MODIFIER_NONE);
    auto click = test::MakeSceneTouch(actions::TouchAction::TOUCH_DOWN,
        engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene), 1, 2u);
    scene->OnAction(click);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
    click.State = actions::TouchAction::TOUCH_UP;
    click.MouseButtonsDown = 0u;
    scene->OnAction(click);
    ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
    EXPECT_TRUE(sibling->IsMuted());
    scene->SetHover3d({}, base::Action::MODIFIER_NONE);
    click.Position = { 10, 10 };
    click.State = actions::TouchAction::TOUCH_DOWN;
    click.MouseButtonsDown = 2u;
    scene->OnAction(click);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
    scene->OnInputFocusLost();
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, BackgroundMuteStopsUnownedCameraCoastButPreservesHeldCameraChord)
{
    auto scene = FreshScene({ Station("Local") }, {});
    ASSERT_TRUE(scene);
    scene->SetSize({ 800, 600 });
    auto take = scene->SnapshotStations().front()->AddTake();
    scene->CommitChanges();
    for (const bool mute : { false, true })
    {
        take->SetGroupMutedAudio(!mute);
        scene->SetHover3d({}, base::Action::MODIFIER_NONE);
        actions::TouchAction right;
        right.Touch = actions::TouchAction::TOUCH_MOUSE;
        right.Position = engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene);
        right.Index = 2;
        right.MouseButtonsDown = 4u;
        right.State = actions::TouchAction::TOUCH_DOWN;
        scene->OnAction(right);
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::CameraPointerHeld(*scene));
        actions::TouchMoveAction move;
        move.Touch = actions::TouchAction::TOUCH_MOUSE;
        move.Position = engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene, {50, 20});
        move.MouseButtonsDown = 4u;
        scene->OnAction(move);
        right.Position = move.Position;
        right.MouseButtonsDown = 0u;
        right.Value = 4;
        right.State = actions::TouchAction::TOUCH_UP;
        scene->OnAction(right);
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::CameraBackgroundActive(*scene));
        ASSERT_FALSE(engine::SourceLossIntegrationTestAccess::CameraPointerHeld(*scene));
        auto click = right;
        click.Index = 1;
        click.Modifiers = mute ? base::Action::MODIFIER_ALT : base::Action::MODIFIER_NONE;
        click.MouseButtonsDown = 2u;
        click.State = actions::TouchAction::TOUCH_DOWN;
        scene->OnAction(click);
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
        EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::CameraBackgroundActive(*scene));
        click.MouseButtonsDown = 0u;
        click.State = actions::TouchAction::TOUCH_UP;
        scene->OnAction(click);
        ASSERT_TRUE(engine::SourceLossIntegrationTestAccess::ApplyMuteBoundary(*scene));
        EXPECT_EQ(mute, take->IsMuted());
    }
    actions::TouchAction right;
    right.Touch = actions::TouchAction::TOUCH_MOUSE;
    right.Position = engine::SourceLossIntegrationTestAccess::CanvasPoint(*scene);
    right.Index = 2;
    right.MouseButtonsDown = 4u;
    right.State = actions::TouchAction::TOUCH_DOWN;
    scene->OnAction(right);
    auto chord = right;
    chord.Index = 1;
    chord.MouseButtonsDown = 6u;
    scene->OnAction(chord);
    EXPECT_FALSE(engine::SourceLossIntegrationTestAccess::BackgroundOwned(*scene));
    EXPECT_TRUE(engine::SourceLossIntegrationTestAccess::CameraPointerHeld(*scene));
    chord.State = actions::TouchAction::TOUCH_UP;
    chord.MouseButtonsDown = 4u;
    chord.Value = 2;
    scene->OnAction(chord);
    right.State = actions::TouchAction::TOUCH_UP;
    right.MouseButtonsDown = 0u;
    right.Value = 4;
    scene->OnAction(right);
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, HorizontalDragPublishesBothStationsAndKeepsMovedMaterialSelected)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("A"), Station("B")}, {Trigger("record", "A")});
	ASSERT_TRUE(scene);
	auto excludeJob = Access::ExcludeJob(*scene);
	const auto stations = scene->SnapshotStations();
	scene->SetSize({1200, 800});
	Access::AudioBoundary(*scene);
	auto take = stations[0]->AddTake();
	take->Record({}, stations[0]->Name(), {0u, 1u}, {"keys"});
	take->Play(0u, 10000u, 0u);
	scene->CommitChanges();
	const auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
	trigger->RestoreTakes({{engine::TriggerTake::SOURCE_ADC, "", take->Id(), stations[0]}}, {{nullptr, take}});
	Access::SelectTakeDepth(*scene);
	auto& fx = Access::Program(*scene).Fx;
	fx.Configuration.Controls["child"] = {midi::PerformanceKnobs::Job::FixedSend, 0.f, 1.f, 0u,
		{}, {}, {}, "take", stations[0]->Id(), take->Id()};
	auto& knobs = Access::Performance(*scene);
	knobs.Saved(knobs.Session(), fx.Configuration.Controls);
	take->FxSend.Set(.5f);
	stations[1]->FxSend.Set(.25f);
	Access::DragMaterial(*scene, stations[1], false);
	ASSERT_EQ(0u, stations[1]->NumTakes()); // The two active sends would overlap.
	stations[1]->FxSend.Set(0.f);
	take->DeSelect(); // The sole take can be dragged without a prior selection.
	{
		auto before = Access::MaterialSnapshot(*scene);
		ASSERT_TRUE(before);
		Access::DragMaterial(*scene, stations[1], false);
		auto after = Access::MaterialSnapshot(*scene);
		ASSERT_TRUE(after);
		ASSERT_EQ(1u, before->Materials[0]->OwnedLoopTakes.size());
		EXPECT_TRUE(before->Materials[1]->OwnedLoopTakes.empty());
		EXPECT_TRUE(after->Materials[0]->OwnedLoopTakes.empty());
		ASSERT_EQ(1u, after->Materials[1]->OwnedLoopTakes.size());
		EXPECT_EQ(take, after->Materials[1]->OwnedLoopTakes.front());
		EXPECT_EQ(stations[1], take->Parent());
		ASSERT_EQ(1u, trigger->GetTakes().size());
		EXPECT_EQ(stations[1], trigger->GetTakes().front().Receiver);
		EXPECT_EQ(stations[0], scene->AcceptedRigSnapshot()->Triggers.front().BoundReceiver);
		EXPECT_TRUE(take->IsSelected());
		EXPECT_FALSE(take->IsCaptureCancelled());
	}

	Access::SetDepth(*scene, engine::Scene::VIEW_LOOP);
	auto stream = take->GetMidiLoops().back();
	take->GetMidiLoops().front()->Model()->DeSelect();
	stream->Model()->Select();
	// Apply the rig first so its revision matches the pending group command.
	ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
	ASSERT_TRUE(Access::GlobalMuteCommand(*scene, true));
	ASSERT_FALSE(take->IsUserOrSourceMuted());
	Access::DragMaterial(*scene, stations[0], true);
	ASSERT_EQ(1u, stations[0]->NumTakes());
	ASSERT_EQ(1u, stations[1]->NumTakes());
	auto split = stations[0]->GetLoopTakes().front();
	EXPECT_EQ(split, stream->Model()->Parent());
	EXPECT_EQ(stations[1]->Id(), fx.Configuration.Controls.at("child").StationId);
	knobs.RestoreJobs();
	EXPECT_EQ(stations[1]->Id(), fx.Configuration.Controls.at("child").StationId);
	EXPECT_EQ(take->Id(), fx.Configuration.Controls.at("child").TakeId);
	EXPECT_FLOAT_EQ(take->FxSend.Value(), .5f);
	EXPECT_FLOAT_EQ(split->FxSend.Value(), 0.f);
	EXPECT_TRUE(stream->Model()->IsSelected());
	EXPECT_TRUE(split->IsSelected());
	EXPECT_TRUE(take->IsUserOrSourceMuted());
	EXPECT_TRUE(split->IsUserOrSourceMuted());
	EXPECT_FALSE(take->IsSelected());
	EXPECT_EQ(stations[1], trigger->GetTakes().front().Receiver);
	excludeJob.unlock();
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, TakeBinPublishesAllStationsTogetherOnlyAfterCompleteConsent)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("A"), Station("B")}, {});
	ASSERT_TRUE(scene);
	auto excludeJob = Access::ExcludeJob(*scene);
	auto stations = scene->SnapshotStations();
	auto a = stations[0], b = stations[1];
	auto recording = a->AddTake(), second = a->AddTake(), untouched = a->AddTake(), third = b->AddTake();
	recording->Record({0u}, a->Name(), {}, {});
	second->AddLoop(0, a->Id());
	untouched->AddLoop(0, a->Id());
	third->AddLoop(0, b->Id());
	scene->CommitChanges();
	{
		Access::SelectTakeDepth(*scene);
		for (const auto& take : {recording, second, third}) take->Select();
		Access::RequestTakeDitch(*scene, a, second);
		ASSERT_TRUE(Access::ConfirmationOpen(*scene));
		Access::AnswerDitch(*scene, false);
		ASSERT_EQ(3u, a->NumTakes());
		Access::RequestTakeDitch(*scene, a, second);
		third->AddLoop(1, b->Id()); // Only the final member goes stale.
		Access::AnswerDitch(*scene, true);
		EXPECT_FALSE(recording->IsCaptureCancelled());
		ASSERT_EQ(3u, a->NumTakes());
		ASSERT_EQ(1u, b->NumTakes());
		auto cancelled = b->AddTake();
		b->CommitChanges();
		cancelled->CancelCapture();

		auto before = Access::MaterialSnapshot(*scene);
		ASSERT_TRUE(before);
		recording->DeSelect(); // A different recording must never lose input to a batch.
		Access::RequestTakeDitch(*scene, b, third);
		ASSERT_TRUE(Access::ConfirmationOpen(*scene));
		Access::AnswerDitch(*scene, true);
		EXPECT_TRUE(recording->IsArmed());
		ASSERT_EQ(3u, a->NumTakes());
		ASSERT_EQ(2u, b->NumTakes());
		recording->Select();
		ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
		{
			auto reader = Access::HoldAudioReader(*scene);
			ASSERT_TRUE(reader);
			Access::RequestTakeDitch(*scene, b, third);
			Access::AnswerDitch(*scene, true);
			EXPECT_FALSE(recording->IsCaptureCancelled());
			EXPECT_EQ(3u, a->NumTakes());
			EXPECT_EQ(2u, b->NumTakes());
		}
		Access::RequestTakeDitch(*scene, b, third);
		ASSERT_TRUE(Access::ConfirmationOpen(*scene));
		second->DeSelect();
		untouched->Select(); // Changing selection cannot redirect consent.
		ASSERT_TRUE(Access::GlobalMuteCommand(*scene, true));
		EXPECT_FALSE(untouched->IsMuted());
		Access::AnswerDitch(*scene, true);
		EXPECT_TRUE(untouched->IsMuted()); // Already effective for the first new block.
		auto after = Access::MaterialSnapshot(*scene);
		ASSERT_TRUE(after);
		for (const auto& station : stations)
		{
			station->AcknowledgeAudioBoundary();
			station->ReleaseRetiredAudioStates();
		}
		auto oldA = before->Materials.at(0), oldB = before->Materials.at(1);
		auto newA = after->Materials.at(0), newB = after->Materials.at(1);
		EXPECT_NE(before->Inventory, after->Inventory);
		EXPECT_EQ(engine::Station::OrderLocalRecordedMasterCandidates(stations), after->Inventory->RecordedMasterCandidates);
		ASSERT_TRUE(newA && newB);
		EXPECT_TRUE(recording->IsCaptureCancelled());
		ASSERT_EQ(1u, newA->OwnedLoopTakes.size());
		EXPECT_EQ(untouched, newA->OwnedLoopTakes.front());
		EXPECT_TRUE(newB->OwnedLoopTakes.empty());
		ASSERT_EQ(1u, b->NumTakes());
		EXPECT_EQ(cancelled, b->GetLoopTakes().front());
		EXPECT_EQ(3u, oldA->OwnedLoopTakes.size());
		ASSERT_FALSE(oldB->OwnedLoopTakes.empty());
		EXPECT_EQ(2u, oldB->TakeRenders.at(0)->Audio->Loops.size());
		EXPECT_EQ(2u, scene->SnapshotStations().size());
	}
	excludeJob.unlock();
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SelectedLoopBinExhaustsOnlyTheFullySelectedTake)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("A"), Station("B")}, {});
	ASSERT_TRUE(scene);
	auto excludeJob = Access::ExcludeJob(*scene);
	scene->SetSize({1200u, 900u}); // Keep the supplied pick point clear of the trigger rail.
	auto stations = scene->SnapshotStations();
	auto a = stations[0]->AddTake(), b = stations[1]->AddTake();
	auto left = a->AddLoop(0, stations[0]->Id());
	auto right = a->AddLoop(1, stations[0]->Id());
	auto audio = b->AddLoop(0, stations[1]->Id());
	engine::LoopTake::MidiExportState midiState;
	midiState.LoopLengthSamps = 128;
	auto& stream = midiState.Streams.emplace_back();
	stream.Device = "keys";
	stream.Loop.LoopLengthSamps = 128;
	stream.Loop.EventCount = 1;
	stream.Loop.Events[0] = midi::MidiEvent::MakeNoteOn(1, 0, 64, 100);
	stream.Id = "keep";
	midiState.Streams.push_back(stream);
	midiState.Streams.back().Id = "remove";
	ASSERT_TRUE(b->RestoreMidiFromExport(midiState));
	scene->CommitChanges();
	{
		Access::SetDepth(*scene, engine::Scene::VIEW_LOOP);
		auto midi = b->GetMidiLoops().front();
		left->Select();
		right->Select();
		audio->Select();
		Access::RequestLoop(*scene, stations[0], a, left);
		ASSERT_TRUE(Access::ConfirmationOpen(*scene));
		Access::AnswerDitch(*scene, false);
		EXPECT_EQ(2u, a->GetLoops().size());
		Access::RequestLoop(*scene, stations[0], a, right);
		auto staged = b->AddLoop(1, stations[1]->Id());
		Access::AnswerDitch(*scene, true);
		EXPECT_FALSE(a->IsCaptureCancelled());
		EXPECT_EQ(1u, stations[0]->NumTakes());
		stations[1]->CommitChanges();
		auto restore = b->PrepareChildRemoval({staged}, {});
		ASSERT_TRUE(restore && stations[1]->RemoveChildren(b, *restore));
		auto removedStream = b->GetMidiLoops().back();
		removedStream->Model()->Select();
		std::vector<unsigned char> path;
		for (auto index : left->GlobalId()) path.push_back(static_cast<unsigned char>(index + 1u));
		scene->SetHover3d(path, base::Action::MODIFIER_NONE, Access::CanvasPoint(*scene));
		ASSERT_FALSE(Access::CurrentHover(*scene).empty());
		Access::RequestStream(*scene, stations[1], b, removedStream);
		ASSERT_TRUE(Access::ConfirmationOpen(*scene));
		left->DeSelect();
		ASSERT_TRUE(Access::ConfirmAtNextBlock(*scene));
		EXPECT_TRUE(Access::CurrentHover(*scene).empty());
		EXPECT_EQ(0u, stations[0]->NumTakes());
		EXPECT_EQ(1u, stations[1]->NumTakes());
		EXPECT_TRUE(b->GetLoops().empty());
		ASSERT_EQ(1u, b->GetMidiLoops().size());
		EXPECT_EQ(midi, b->GetMidiLoops().front());
		EXPECT_EQ(2u, scene->SnapshotStations().size());
	}
	excludeJob.unlock();
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, LoopBinPinsSiblingsAndRequiresConsentForLastChild)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("A") }, {});
	ASSERT_TRUE(scene);
	auto excludeJob = Access::ExcludeJob(*scene);
	auto station = scene->SnapshotStations().front();
	auto take = station->AddTake();
	auto first = take->AddLoop(0u, station->Id());
	auto second = take->AddLoop(1u, station->Id());
	scene->CommitChanges();
	{
		Access::RequestLoop(*scene, station, take, first);
		ASSERT_TRUE(Access::ConfirmationOpen(*scene));
		Access::AnswerDitch(*scene, false);
		ASSERT_EQ(2u, take->GetLoops().size());
		Access::RequestLoop(*scene, station, take, first);
		auto edit = take->PrepareChildRemoval({second}, {});
		ASSERT_TRUE(edit);
		ASSERT_TRUE(station->RemoveChildren(take, *edit));
		Access::AnswerDitch(*scene, true);
		ASSERT_EQ(1u, station->NumTakes());
		ASSERT_EQ(1u, take->GetLoops().size());
		EXPECT_EQ(first, take->GetLoops().front());
		Access::RequestLoop(*scene, station, take, first);
		auto staged = take->AddLoop(1u, station->Id());
		Access::AnswerDitch(*scene, true);
		ASSERT_EQ(1u, station->NumTakes());
		station->CommitChanges();
		auto restore = take->PrepareChildRemoval({staged}, {});
		ASSERT_TRUE(restore);
		ASSERT_TRUE(station->RemoveChildren(take, *restore));
		Access::RequestLoop(*scene, station, take, first);
		Access::AnswerDitch(*scene, true);
		EXPECT_EQ(0u, station->NumTakes());
		EXPECT_EQ(1u, scene->SnapshotStations().size());
	}
	excludeJob.unlock();
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, MembershipConfirmationRejectsChangedAcceptedRevision)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	for (const bool ditchTake : { false, true })
	{
		auto scene = FreshScene({ Station("A"), Station("B") }, {});
		ASSERT_TRUE(scene);
		auto station = scene->SnapshotStations().front();
		auto take = station->AddTake();
		take->AddLoop(0u, station->Id());
		scene->CommitChanges();
		{
			auto excludeJob = Access::ExcludeJob(*scene);
			if (ditchTake) Access::RequestTakeDitch(*scene, station, take);
			else Access::Manage(*scene, false, station);
			ASSERT_TRUE(Access::ConfirmationOpen(*scene));
			Access::AdvanceAcceptedRevision(*scene);
			if (ditchTake)
			{
				actions::GuiAction confirm;
				confirm.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
				confirm.Index = gui::GuiStationControls::ConfirmTakeDitchControlIndex;
				scene->OnAction(confirm);
			}
			else Access::ConfirmRemoval(*scene);
			EXPECT_EQ(2u, scene->SnapshotStations().size());
			EXPECT_EQ(1u, station->NumTakes());
			EXPECT_EQ(take, station->GetLoopTakeSnapshot().front());
			EXPECT_FALSE(Access::Busy(*scene));
			EXPECT_FALSE(station->MembershipRemoving());
		}
		scene->Shutdown();
	}
}

TEST_F(SceneRoutingIntegrationTest, StartupKeepsDacCablesUntilDeviceWidthIsKnown)
{
	auto saved = Station("Saved");
	saved.HasAudioRoutes = true;
	saved.AudioRoutes = {{0u}, {1u}, {}, {0u}};
	auto scene = FreshScene({Station("Fresh"), saved}, {});
	ASSERT_TRUE(scene);
	// This test negotiates DAC width directly while the scene's job thread is live.
	auto excludeJob = engine::SourceLossIntegrationTestAccess::ExcludeJob(*scene);
	const auto stations = scene->SnapshotStations();
	ASSERT_EQ(stations.size(), 2u);
	for (auto& station : stations)
	{
		station->SetNumDacChannels(2u);
		station->CommitChanges();
	}
	const auto defaults = stations.front()->SnapshotAudioRoutesForExport();
	ASSERT_GE(defaults.size(), 2u);
	for (unsigned bus = 0; bus < defaults.size(); ++bus)
		EXPECT_EQ(defaults[bus], std::vector<unsigned long>{bus % 2u});
	const auto restored = stations.back()->SnapshotAudioRoutesForExport();
	ASSERT_GE(restored.size(), saved.AudioRoutes.size());
	for (unsigned bus = 0; bus < saved.AudioRoutes.size(); ++bus)
		EXPECT_EQ(restored[bus], saved.AudioRoutes[bus]);
	excludeJob.unlock();
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, StoppedStreamInteractionUsesConfiguredSampleRate)
{
	io::JamFile jam{};
	jam.Stations = { Station("Local") };
	auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)).value();
	rig.Triggers.clear();
	rig.Name = "Stopped stream";
	rig.User.Audio.SampleRate = 48000u;
	engine::SceneParams params({ "" }, {}, { 640u, 480u });
	auto created = engine::Scene::FromFile(params, jam, rig, L"");
	ASSERT_TRUE(created.has_value());
	auto scene = *created;
	EXPECT_EQ(0u, scene->GetAudioStreamParams().SampleRate);
	EXPECT_EQ(48000u, engine::SourceLossIntegrationTestAccess::InteractionSampleRate(*scene));
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ResizingRehitsStationaryPointer)
{
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	scene->SetSize({ 800u, 600u });
	const auto handle = engine::SourceLossIntegrationTestAccess::SelectionHandle(*scene);
	ASSERT_TRUE(handle);
	const auto size = handle->GetSize();
	const auto point = handle->GlobalPosition() + utils::Position2d{ static_cast<int>(size.Width / 2u), static_cast<int>(size.Height / 2u) };
	scene->SetSize({ 800u, 900u });
	actions::TouchMoveAction move;
	move.Touch = actions::TouchAction::TOUCH_MOUSE;
	move.Position = point;
	move.MouseButtonsDown = 0u;
	scene->OnAction(move);
	scene->ApplyDeferredHoverUpdates();
	ASSERT_FALSE(handle->RouteHitTest(handle->GlobalToLocal(point)));
	EXPECT_EQ(base::GuiElement::STATE_NORMAL, handle->GetState());
	scene->SetSize({ 800u, 600u });
	ASSERT_TRUE(handle->RouteHitTest(handle->GlobalToLocal(point)));
	scene->ApplyDeferredHoverUpdates(); // No further pointer event: resize must refresh the target.
	EXPECT_EQ(base::GuiElement::STATE_OVER, handle->GetState());
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, AudioRefreshCoalescesNotificationsAndDefersWhileBusy)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		scene->Controls().RequestAudioRefresh();
		scene->Controls().RequestAudioRefresh();
		EXPECT_FALSE(Access::ScheduleAudioRefresh(*scene, {}, true));
		EXPECT_TRUE(Access::AudioRefreshPending(*scene));
		EXPECT_FALSE(Access::ScheduleAudioRefresh(*scene, {true, false, false}));
		EXPECT_TRUE(Access::AudioRefreshPending(*scene));
		EXPECT_TRUE(Access::ScheduleAudioRefresh(*scene));
		EXPECT_TRUE(Access::AudioRefreshOperation(*scene));
		EXPECT_FALSE(Access::AudioRefreshPending(*scene));
		Access::FinishTestAudioRefresh(*scene);
		EXPECT_FALSE(Access::ScheduleAudioRefresh(*scene));
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, AudioRefreshRetriesConfiguredDeviceWithoutApplyingDraftOrPolling)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		const auto configured = Access::SubmittedAudio(*scene);
		auto draft = configured;
		draft.Name = "Uncommitted different hardware";
		Access::SetUnsubmittedAudioDraft(*scene, draft);
		scene->Controls().RequestAudioRefresh();
		// Empty startup inventory must not reject recovery before fresh discovery.
		EXPECT_TRUE(Access::ScheduleAudioRefresh(*scene));
		EXPECT_EQ(configured, Access::FailAudioRefreshWithoutHardware(*scene));
		EXPECT_EQ(draft, Access::SubmittedAudio(*scene));
		Access::FinishTestAudioRefresh(*scene);
		EXPECT_FALSE(Access::ScheduleAudioRefresh(*scene));
		// A late-ready driver or failed open receives one new attempt on rescan.
		actions::GuiAction rescan;
		rescan.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
		rescan.Index = 7207u;
		scene->OnAction(rescan);
		EXPECT_TRUE(Access::ScheduleAudioRefresh(*scene));
		EXPECT_EQ(configured, Access::FailAudioRefreshWithoutHardware(*scene));
		Access::FinishTestAudioRefresh(*scene);
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, OpenBackupStreamRequiresManualRescanAndKeepsItsActualGeometry)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		const auto configured = Access::ConfiguredAudio(*scene);
		auto draft = configured;
		draft.Name = "Unsaved different card";
		Access::SetUnsubmittedAudioDraft(*scene, draft);
		scene->Controls().RequestAudioRefresh();
		// Explicit lifecycle observation represents a real open backup stream;
		// no physical ASIO device is constructed by this policy test.
		EXPECT_FALSE(Access::ScheduleRefreshWithOpenStream(*scene));
		EXPECT_TRUE(Access::ControlIdle(*scene));
		EXPECT_FALSE(Access::AudioRefreshPending(*scene));
		EXPECT_NE(std::string::npos, Access::DevicePresentation(*scene).DeviceStatus.find("Rescan audio devices"));
		EXPECT_FALSE(Access::ScheduleAudioRefresh(*scene)); // No periodic retry.

		Access::RequestManualAudioRescan(*scene);
		EXPECT_TRUE(Access::ScheduleRefreshWithOpenStream(*scene));
		EXPECT_TRUE(Access::ManualAudioRescanOperation(*scene)); // Manual intent survives admission.
		const audio::AudioStreamParams backup{"Current backup", 48000u, 3u, 256u, 11u, 22u, 1u, 2u};
		const auto requested = Access::FailAudioRefreshWithoutHardware(*scene, backup);
		EXPECT_EQ(backup.Name, requested.Name);
		EXPECT_EQ(backup.SampleRate, requested.SampleRate);
		EXPECT_EQ(backup.BufSize, requested.BufSize);
		EXPECT_EQ(backup.NumBuffers, requested.NumBuffers);
		EXPECT_EQ(backup.NumInputChannels, requested.NumChannelsIn);
		EXPECT_EQ(backup.NumOutputChannels, requested.NumChannelsOut);
		EXPECT_EQ(configured, Access::ConfiguredAudio(*scene));
		EXPECT_EQ(configured, scene->AcceptedRigSnapshot()->Rig.User.Audio);
		EXPECT_EQ(draft, Access::SubmittedAudio(*scene));
		Access::FinishTestAudioRefresh(*scene);
		EXPECT_FALSE(Access::ScheduleAudioRefresh(*scene));
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SuccessfulRescanDisplaysRestoredFallbackWithoutChangingSavedPreference)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		const auto configured = Access::ConfiguredAudio(*scene);
		audio::AsioInventory inventory;
		inventory.Devices = {{0u, "Primary ASIO device", true, "", 18u, 20u, {44100u}, 44100u},
			{1u, "Fallback ASIO device", true, "", 8u, 4u, {44100u}, 44100u}};
		Access::StartedAudioSelection(*scene, inventory, {"Primary ASIO device", 44100u, 2u, 64u, 0u, 0u, 8u, 4u});
		auto restored = configured;
		restored.Name = "Fallback ASIO device";
		restored.SampleRate = 44100u;
		restored.BufSize = 1024u;
		restored.NumChannelsIn = 8u;
		restored.NumChannelsOut = 4u;
		Access::AcceptRescannedAudioDraft(*scene, restored);
		EXPECT_EQ(restored, Access::SubmittedAudio(*scene));
		EXPECT_EQ(restored, Access::AudioDraft(*scene));
		EXPECT_EQ("Fallback ASIO device", Access::AudioDraft(*scene).Name);
		EXPECT_EQ(configured, Access::ConfiguredAudio(*scene));
		EXPECT_EQ(configured, scene->AcceptedRigSnapshot()->Rig.User.Audio);
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, FailedAudioRequestStillPublishesHostInventoryForDevicePage)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		audio::AsioInventory inventory;
		inventory.Devices = {{0u, "Newly powered preferred", true, "", 8u, 8u, {44100u}, 44100u}};
		// Inject the host's discovery result to exercise the completion/publication
		// path independently of physical ASIO discovery and open failure.
		Access::SetHostInventory(*scene, inventory);
		Access::RequestManualAudioRescan(*scene);
		ASSERT_TRUE(Access::ScheduleRefreshWithOpenStream(*scene));
		Access::FailAudioRefreshWithoutHardware(*scene, {"Current backup", 44100u, 2u, 128u, 0u, 0u, 2u, 2u});
		const auto presentation = Access::DevicePresentation(*scene);
		ASSERT_TRUE(presentation.PagesChanged);
		ASSERT_EQ(1u, presentation.Inventory.Devices.size());
		EXPECT_EQ("Newly powered preferred", presentation.Inventory.Devices.front().Name);
		EXPECT_TRUE(presentation.Inventory.Devices.front().Probed);
		EXPECT_NE(std::string::npos, presentation.DeviceStatus.find("Backend teardown"));
		Access::FinishTestAudioRefresh(*scene);
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, UnavailableDropdownSelectionCanReachFreshDiscoveryWithValidGeometry)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		audio::AsioInventory inventory;
		inventory.Devices = {{0u, "Current backup", true, "", 2u, 2u, {44100u}, 44100u},
			{1u, "Preferred", false, "Powered off at startup"}};
		Access::StartedAudioSelection(*scene, inventory, {"Current backup", 44100u, 2u, 128u, 0u, 0u, 2u, 2u});
		const auto beforeSelection = Access::SubmittedAudio(*scene);
		Access::ChooseAudio(*scene, 1);
		EXPECT_EQ("Preferred", Access::AudioDraft(*scene).Name);
		EXPECT_EQ(beforeSelection, Access::SubmittedAudio(*scene));
		Access::ApplyAudio(*scene);
		EXPECT_EQ("Preferred", Access::SubmittedAudio(*scene).Name);
		std::string error;
		EXPECT_TRUE(Access::ValidateAudioDraft(*scene, false, error));
		auto draft = Access::SubmittedAudio(*scene);
		draft.Name = "Not in stale inventory";
		Access::SetUnsubmittedAudioDraft(*scene, draft);
		EXPECT_TRUE(Access::ValidateAudioDraft(*scene, false, error));
		draft.NumChannelsIn = draft.NumChannelsOut = 0u;
		Access::SetUnsubmittedAudioDraft(*scene, draft);
		EXPECT_FALSE(Access::ValidateAudioDraft(*scene, false, error));
		draft.NumChannelsOut = 2u;
		draft.BufSize = 0u;
		Access::SetUnsubmittedAudioDraft(*scene, draft);
		EXPECT_FALSE(Access::ValidateAudioDraft(*scene, false, error));
		draft.BufSize = 128u;
		draft.SampleRate = Access::ConfiguredAudio(*scene).SampleRate == 48000u ? 44100u : 48000u;
		Access::SetUnsubmittedAudioDraft(*scene, draft);
		EXPECT_FALSE(Access::ValidateAudioDraft(*scene, true, error));
		EXPECT_EQ("Sample rate cannot change while any takes exist", error);
		draft.Name = "Current backup";
		draft.SampleRate = 44100u;
		draft.NumChannelsOut = 3u;
		Access::SetUnsubmittedAudioDraft(*scene, draft);
		EXPECT_FALSE(Access::ValidateAudioDraft(*scene, false, error));
		draft.NumChannelsOut = 2u;
		draft.SampleRate = 48000u;
		Access::SetUnsubmittedAudioDraft(*scene, draft);
		EXPECT_FALSE(Access::ValidateAudioDraft(*scene, false, error));
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, DeviceCompletionPreservesNewerDraftAndRejectsIndependentStaleIdentities)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene); // No physical MIDI enumeration/reconciliation in this test.
		Access::PrepareMidiDraft(*scene);
		Access::ToggleMidi(*scene, false);
		scene->PumpDeviceAndFileControls();
		const auto admitted = Access::TakeMidiRequest(*scene);
		ASSERT_FALSE(admitted.Desired.at(0u).Enabled);
		Access::ToggleMidi(*scene, true); // A newer real widget edit while the first request is in flight.
		for (unsigned int mismatch : {1u, 2u, 3u})
		{
			Access::CompleteMidi(*scene, admitted, mismatch);
			scene->PumpDeviceAndFileControls();
			EXPECT_TRUE(Access::MidiOperation(*scene));
			EXPECT_TRUE(Access::MidiEnabled(*scene));
		}
		Access::CompleteMidi(*scene, admitted);
		scene->PumpDeviceAndFileControls();
		EXPECT_FALSE(Access::MidiOperation(*scene));
		EXPECT_TRUE(Access::MidiEnabled(*scene));
		scene->PumpDeviceAndFileControls();
		const auto latest = Access::TakeMidiRequest(*scene);
		EXPECT_GT(latest.OperationId, admitted.OperationId);
		EXPECT_GT(latest.Revision, admitted.Revision);
		EXPECT_TRUE(latest.Desired.at(0u).Enabled);
		Access::CompleteMidi(*scene, latest);
		scene->PumpDeviceAndFileControls();
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, DevicePageCompletionCommitsPendingTextBeforeCheckingDraftRevision)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, {});
	ASSERT_TRUE(scene);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		audio::AsioInventory inventory;
		inventory.Devices = {{0u, "Device A", true, "", 18u, 20u, {44100u, 48000u}, 44100u}};
		const audio::AudioStreamParams actual{"Device A", 44100u, 2u, 128u, 0u, 0u, 2u, 2u};
		Access::StartedAudioSelection(*scene, inventory, actual);
		const auto revision = Access::AudioRevision(*scene);
		auto accepted = Access::AudioDraft(*scene);
		accepted.NumChannelsOut = 1u; accepted.SampleRate = 48000u;
		Access::FocusAudioText(*scene, "7"); // Still uncommitted: acceptance initially has the same revision.
		Access::ApplyPresentation(*scene, Access::AudioCompletion(*scene, accepted, revision));
		const auto draft = Access::AudioDraft(*scene);
		EXPECT_GT(Access::AudioRevision(*scene), revision);
		EXPECT_EQ(7u, draft.NumChannelsIn);
		EXPECT_EQ(2u, draft.NumChannelsOut);
		EXPECT_EQ(44100u, draft.SampleRate);
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ReplacedSceneRejectsOwnedControlPresentation)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto original = FreshScene({ Station("Original") }, {});
	ASSERT_TRUE(original);
	auto staleSettings = Access::AudioDraft(*original);
	staleSettings.Name = "Outgoing device";
	auto completion = Access::AudioCompletion(*original, staleSettings, Access::AudioRevision(*original));
	original->Shutdown(); original.reset();
	auto replacement = FreshScene({ Station("Replacement") }, {});
	ASSERT_TRUE(replacement);
	const auto before = Access::AudioDraft(*replacement);
	ASSERT_NE(replacement->Identity(), completion.SceneId);
	Access::ApplyPresentation(*replacement, std::move(completion));
	EXPECT_EQ(before, Access::AudioDraft(*replacement));
	replacement->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, QueuedOwnedRigSaveDrainsExactlyOnceAfterImmediateShutdown)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson)).value();
	rig.Triggers.clear(); rig.User.Midi.Devices.clear();
	io::JamFile jam{}; jam.Stations = { Station("Final save") };
	std::atomic<bool> releaseStartup{false}, sawQuit{false};
	engine::SceneParams params({ "" }, {}, {640u, 480u});
	params.OnJobThreadStart = [&] {
		const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (!releaseStartup.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
	};
	auto created = engine::Scene::FromFile(params, jam, rig, L"");
	ASSERT_TRUE(created);
	auto scene = *created;
	const auto capture = scene->BeginExplicitRigSave();
	ASSERT_TRUE(capture);
	std::atomic<unsigned int> saves{0u};
	std::uint64_t savedScene = 0u, savedRevision = 0u;
	std::string savedName;
	scene->QueueExplicitRigSave([owned = *capture, &saves, &savedScene, &savedRevision, &savedName] {
		savedScene = owned.SceneId; savedRevision = owned.Revision; savedName = owned.Rig.Name;
		saves.fetch_add(1u, std::memory_order_release);
	});
	std::thread releaseAfterQuit([&] {
		const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (!Access::Quitting(*scene) && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
		sawQuit.store(Access::Quitting(*scene), std::memory_order_release);
		releaseStartup.store(true, std::memory_order_release);
	});
	scene->Shutdown();
	releaseAfterQuit.join();
	EXPECT_TRUE(sawQuit.load(std::memory_order_acquire));
	EXPECT_EQ(1u, saves.load(std::memory_order_acquire));
	EXPECT_EQ(capture->SceneId, savedScene); EXPECT_EQ(capture->Revision, savedRevision); EXPECT_EQ(capture->Rig.Name, savedName);
	scene->Shutdown();
	EXPECT_EQ(1u, saves.load(std::memory_order_acquire));
}

TEST_F(SceneRoutingIntegrationTest, CaptureBecomingBusyBeforeAdmissionRejectsSessionLoadAndRestoresInput)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({ Station("Local") }, { Trigger("Record", "Local") });
	ASSERT_TRUE(scene);
	const auto station = scene->SnapshotStations().front();
	const auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
	ASSERT_TRUE(trigger);
	{
		auto excludeJob = Access::ExcludeJob(*scene);
		ASSERT_TRUE(Access::InputGateOpen(*scene));
		scene->Controls().RequestSessionLoad(L"test-owned-unopened-path.jam");
		const auto path = scene->Controls().TakeSessionLoadPreflightPath();
		ASSERT_FALSE(path.empty());
		scene->PumpDeviceAndFileControls();
		EXPECT_TRUE(Access::InputGateOpen(*scene));
		ASSERT_TRUE(scene->AdmitPreparedSessionLoad(path, scene->AcceptedRigSnapshot()));
		scene->PumpDeviceAndFileControls(); // Request closes producers; admission still awaits job acknowledgement.
		EXPECT_FALSE(Access::InputGateOpen(*scene));
		io::UserConfig config{}; config.Audio.NumChannelsIn = 1u;
		Access::StartRecording(*scene, trigger, config); // An already-admitted capture wins before the writer drains.
		ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
		ASSERT_EQ(1u, station->NumTakes());
		excludeJob.unlock(); // The real producer acknowledges closure; the window may now acquire its writer.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (!Access::ControlIdle(*scene) && std::chrono::steady_clock::now() < deadline)
		{
			scene->PumpDeviceAndFileControls();
			std::this_thread::yield();
		}
		EXPECT_TRUE(scene->Controls().TakeReadySessionLoad().empty());
		EXPECT_TRUE(Access::ControlIdle(*scene));
		EXPECT_TRUE(Access::InputGateOpen(*scene));
		EXPECT_EQ(station, scene->SnapshotStations().front());
		EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
		EXPECT_EQ(1u, station->NumTakes());
	}
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, PreflightLeavesInputOpenAndLateCaptureRejectsPreparedSession)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("Local")}, {Trigger("Record", "Local")});
	ASSERT_TRUE(scene);
	auto excludeJob = Access::ExcludeJob(*scene);
	const auto accepted = scene->AcceptedRigSnapshot();
	ASSERT_TRUE(accepted);
	scene->Controls().RequestSessionLoad(L"test-owned-preflight.jam");
	const auto path = scene->Controls().TakeSessionLoadPreflightPath();
	ASSERT_FALSE(path.empty());
	scene->PumpDeviceAndFileControls();
	ASSERT_TRUE(Access::InputGateOpen(*scene));
	io::UserConfig config{};
	config.Audio.NumChannelsIn = 1u;
	const auto trigger = accepted->Triggers.front().Instance;
	Access::StartRecording(*scene, trigger, config);
	ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
	EXPECT_FALSE(scene->AdmitPreparedSessionLoad(path, accepted));
	EXPECT_TRUE(Access::InputGateOpen(*scene));
	EXPECT_TRUE(Access::ControlIdle(*scene));
	EXPECT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
	excludeJob.unlock();
	scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, PreparedReplacementStaysDetachedUntilOfflineCommit)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto oldScene = FreshScene({Station("Old local")}, {});
	ASSERT_TRUE(oldScene);
	Access::SetOutputGain(*oldScene, 0.f);
	io::JamFile manifest;
	manifest.Name = "prepared";
	manifest.MasterOutputGain = 0.37f;
	manifest.Stations.push_back(Station("Loaded local"));
	manifest.TransportInitialised = false;
	const engine::SceneParams params({""}, {}, {640u, 480u});
	auto media = io::IoSessionLoader::PrepareMedia(manifest, L"");
	const auto candidate = engine::Scene::FromFile(params, manifest, oldScene->AcceptedRigSnapshot()->Rig,
		L"", {}, &media);
	ASSERT_TRUE(candidate);
	EXPECT_FLOAT_EQ(Access::OutputGain(**candidate), 0.37f);
	EXPECT_TRUE(Access::InputGateOpen(*oldScene));
	EXPECT_FALSE(Access::InputGateOpen(**candidate));
	EXPECT_FALSE(Access::JobStarted(**candidate));
	EXPECT_TRUE(Access::AudioQuiescent(**candidate));
	oldScene->Shutdown(candidate->get());
	EXPECT_FLOAT_EQ(Access::OutputGain(**candidate), 0.37f);
	ASSERT_TRUE((*candidate)->ActivatePreparedSession(audio::AudioHost::InitialPlayback::Offline, {},
		oldScene->AudioTeardownConfirmed(), false));
	EXPECT_TRUE(Access::InputGateOpen(**candidate));
	EXPECT_TRUE(Access::JobStarted(**candidate));
	EXPECT_EQ(0u, (*candidate)->GetAudioStreamParams().SampleRate);
	EXPECT_TRUE(Access::AudioQuiescent(**candidate));
	EXPECT_FALSE((*candidate)->RequestedPlaybackForSessionLoad());
	(*candidate)->Controls().RequestAudioRefresh();
	(*candidate)->PumpDeviceAndFileControls();
	EXPECT_TRUE(Access::ControlIdle(**candidate)); // A device notification cannot recover audio implicitly.
	(*candidate)->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SaveControlsRemainEnabledWhileLoadKeepsItsBusyGate)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Empty")}, {}); ASSERT_TRUE(scene);
    auto exclusion = Access::ExcludeJob(*scene);
    Access::SetFileControls(*scene, false);
    EXPECT_TRUE(Access::SessionButton(*scene, 7210u)->IsEnabled());
    EXPECT_TRUE(Access::SessionButton(*scene, 7213u)->IsEnabled());
    EXPECT_FALSE(Access::SessionButton(*scene, 7211u)->IsEnabled());
    EXPECT_TRUE(Access::OrdinaryRigSave(*scene)->IsEnabled());
    EXPECT_TRUE(Access::RigSaveChoice(*scene, 1u)->IsEnabled());
    EXPECT_FALSE(Access::RigSaveChoice(*scene, 0u)->IsEnabled());
    actions::GuiAction command; command.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
    command.Index = gui::GuiMainPanel::SaveRigControlIndex; scene->OnAction(command);
    EXPECT_TRUE(scene->ConsumeRigSaveRequest());
    EXPECT_EQ(engine::Scene::RigSaveMode::Save, scene->Controls().RequestedRigSaveMode());
    exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, DelayedSaveAllowsPauseButRejectsResetUntilFailureIsReported)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Empty")}, {});
    ASSERT_TRUE(scene);
    std::promise<void> finish;
    ASSERT_TRUE(Access::StartDelayedSave(*scene, finish.get_future().share()));
    ASSERT_TRUE(Access::PlaybackRequested(*scene));

    actions::GuiAction command;
    command.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
    bool picked = false;
    Access::PickDirectory(*scene, [&](const auto&) { picked = true; return std::wstring{}; });
    command.Index = 7216u; // Export to REAPER
    scene->OnAction(command);
    EXPECT_FALSE(picked);
    EXPECT_FALSE(Access::ControlIdle(*scene));

    command.Index = 7013u; // Pause
    scene->OnAction(command);
    EXPECT_FALSE(Access::PlaybackRequested(*scene));

    command.Index = 7214u; // Reset session
    scene->OnAction(command);
    EXPECT_FALSE(Access::ResetDecision(*scene));
    EXPECT_FALSE(Access::ControlIdle(*scene));

    finish.set_value();
    ASSERT_TRUE(Access::WaitForSave(*scene));
    scene->PumpDeviceAndFileControls();
    EXPECT_TRUE(Access::ControlIdle(*scene));
    EXPECT_EQ("Injected publication failure", Access::FileStatus(*scene));
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, EmptyJamSaveDestinationFallbackCancellationFailureAndRepeatedAdmission)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Empty")}, {}); ASSERT_TRUE(scene);
    auto exclusion = Access::ExcludeJob(*scene);
    unsigned int picks = 0u; std::wstring chosen;
    Access::PickDirectory(*scene, [&](const auto&) { ++picks; return chosen; });
    Access::Save(*scene); EXPECT_EQ(1u, picks); EXPECT_TRUE(Access::ControlIdle(*scene));
    EXPECT_TRUE(scene->Controls().CurrentJamPath().empty());
    chosen = L"first-folder"; Access::Save(*scene); EXPECT_EQ(2u, picks);
    EXPECT_EQ(chosen, Access::PendingFolder(*scene));
    Access::Save(*scene); EXPECT_EQ(2u, picks); EXPECT_NE(std::string::npos, Access::FileStatus(*scene).find("busy"));
    Access::FinishPickedSave(*scene, true, chosen, L"first-folder/001.jam");
    Access::Save(*scene); EXPECT_EQ(2u, picks); EXPECT_EQ(chosen, Access::PendingFolder(*scene));
    Access::FinishPickedSave(*scene, false, L"failed-folder", L"failed.jam");
    EXPECT_EQ(L"first-folder/001.jam", scene->Controls().CurrentJamPath());
    EXPECT_EQ(chosen, Access::SaveFolder(*scene));
    chosen.clear(); Access::Save(*scene, true); EXPECT_EQ(3u, picks); EXPECT_TRUE(Access::ControlIdle(*scene));
    EXPECT_EQ(L"first-folder/001.jam", scene->Controls().CurrentJamPath());
    scene->Controls().SetCurrentJamPath(L"loaded/005.jam"); scene->Controls().SetSessionSaveFolder(L"loaded");
    Access::Save(*scene); EXPECT_EQ(3u, picks); EXPECT_EQ(L"loaded", Access::PendingFolder(*scene));
    Access::FinishPickedSave(*scene, true, L"loaded", L"loaded/006.jam");
    chosen = L"explicit"; Access::Save(*scene, true); EXPECT_EQ(4u, picks); EXPECT_EQ(chosen, Access::PendingFolder(*scene));
    Access::FinishPickedSave(*scene, true, chosen, L"explicit/001.jam");
    exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SaveFirstFolderCancellationEndsLoadDecision)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Empty")}, {});
    ASSERT_TRUE(scene);
    unsigned int picks = 0;
    Access::PickDirectory(*scene, [&](const auto&) { ++picks; return std::wstring{}; });
    ASSERT_TRUE(scene->Controls().BeginLoadDecision());
    scene->Controls().FinishLoadDecision(engine::SessionControls::LoadDecision::Cancel);
    EXPECT_EQ(0u, picks);
    ASSERT_TRUE(scene->Controls().BeginLoadDecision());
    scene->Controls().FinishLoadDecision(engine::SessionControls::LoadDecision::SaveFirst);
    EXPECT_EQ(1u, picks);
    EXPECT_FALSE(scene->Controls().ConsumeSavedLoadContinuation());
    EXPECT_TRUE(Access::ControlIdle(*scene));
    EXPECT_TRUE(Access::InputGateOpen(*scene));
    scene->Shutdown();
}

class ResetPreservationPlugin final : public test::InertVstPlugin
{
public:
    float Parameter = 0.73f;
    vst::RenderRole RenderRole = vst::RenderRole::Effect;
    unsigned int Unloads = 0u;
    void Unload() override { ++Unloads; }
    void SetParameter(unsigned int, float value) noexcept override { Parameter = value; }
    float GetParameter(unsigned int) const noexcept override { return Parameter; }
    vst::RenderRole Role() const noexcept override { return RenderRole; }
    vst::MidiInputCapabilities MidiInput() const noexcept override { return {true, true, true}; }
    std::vector<std::uint8_t> GetState() const override { return {7u, 3u}; }
    void SetState(const std::vector<std::uint8_t>&) override {}
};

TEST_F(SceneRoutingIntegrationTest, TemplateCableCapturesTheWindowPointerInStationTakeAndLoopViews)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	using Endpoint = gui::CableInteraction::EndpointKind;
	auto scene = FreshScene({Station("Keys"), Station("Bass")}, {Trigger("source", "Keys")});
	ASSERT_TRUE(scene);
	resources::ResourceLib resources;
	engine::PressPickWindow window(*scene, resources);
	window.Resize({1400u, 1000u});
	Settle(scene);
	LayoutHud(Access::PrepareHud(*scene));
	const auto station = scene->SnapshotStations().front();
	auto take = station->AddTake();
	take->AddLoop(0u, station->Id());
	scene->CommitChanges();

	auto plugin = std::make_shared<ResetPreservationPlugin>();
	plugin->RenderRole = vst::RenderRole::Instrument;
	io::JamFile::VstEntry entry;
	entry.Path = "window-template.vst3";
	ASSERT_TRUE(station->LiveRacks().EditActiveRackTemplate({entry}));
	auto jobs = station->LiveRacks().TakeRackGroupJobs();
	ASSERT_EQ(1u, jobs.size());
	jobs.front().VstRackLoad->Processors = {plugin};
	ASSERT_TRUE(jobs.front().VstRackLoad->PrepareOnUiThread());
	station->OnAction(jobs.front());
	auto occupied = std::make_shared<ResetPreservationPlugin>();
	actions::JobAction load;
	load.JobActionType = actions::JobAction::JOB_LOADVST;
	load.VstPath = L"window-occupied.vst3";
	load.PreInitPlugin = occupied;
	ASSERT_TRUE(station->StageVstJob(load));
	station->OnAction(load);
	station->CommitChanges();
	auto routes = station->MidiChannelRoutes();
	routes[10].PluginIds = {occupied->StateId()};
	ASSERT_TRUE(station->SetMidiChannelRoutes(routes, station->RackRevision()));

	auto& workspace = Access::Workspace(*scene);
	scene->AdvanceUiAnimations();
	const auto live = workspace.Racks().LiveView(station);
	ASSERT_TRUE(live && live->Parent());
	const auto panel = live->Parent();
	const auto collapser = panel->TryGetChild(1u);
	const auto templateView = panel->TryGetChild(4u);
	const auto channelLabel = panel->TryGetChild(5u);
	const auto channelSocket = panel->TryGetChild(6u);
	const auto mirroredGrid = std::dynamic_pointer_cast<gui::GuiVstRack>(panel->TryGetChild(7u));
	const auto ordinary = station->GetGuiRack()->VstRack();
	ASSERT_TRUE(collapser && templateView && channelLabel && channelSocket && mirroredGrid && ordinary);
	EXPECT_EQ((utils::Size2d{64u, 32u}), collapser->GetSize());

	actions::TouchAction touch;
	touch.Index = 0;
	touch.Touch = actions::TouchAction::TOUCH_MOUSE;
	touch.Position = collapser->GlobalPosition() + utils::Position2d{16, 10};
	touch.State = actions::TouchAction::TOUCH_DOWN;
	ASSERT_EQ(collapser, window.OnAction(touch).ActiveElement.lock());
	touch.State = actions::TouchAction::TOUCH_UP;
	window.OnAction(touch);
	workspace.Racks().Pump();
	scene->AdvanceUiAnimations();

	auto requested = 5u;
	for (const auto depth : {engine::Scene::VIEW_STATION, engine::Scene::VIEW_LOOPTAKE, engine::Scene::VIEW_LOOP})
	{
		SCOPED_TRACE(depth);
		if (depth != engine::Scene::VIEW_STATION) Access::SetDepth(*scene, depth);
		scene->AdvanceUiAnimations();
		const bool mirror = depth != engine::Scene::VIEW_STATION;
		ASSERT_EQ(mirror, mirroredGrid->IsVisible());
		const auto rack = mirror ? mirroredGrid : ordinary;
		EXPECT_EQ(channelLabel->GlobalPosition().X,
			channelSocket->GlobalPosition().X + static_cast<int>(channelSocket->GetSize().Width / 2u));
		EXPECT_EQ(templateView->GetSize().Width,
			channelLabel->GetSize().Width + 2u * static_cast<unsigned int>(channelLabel->Position().X));
		if (mirror)
		{
			const auto grid = mirroredGrid->ChannelsPanel();
			const auto expander = mirroredGrid->ChannelsExpander();
			EXPECT_LT(grid->GlobalPosition().X + static_cast<int>(grid->GetSize().Width), expander->GlobalPosition().X);
			EXPECT_LT(expander->GlobalPosition().X + static_cast<int>(expander->GetSize().Width), channelLabel->GlobalPosition().X);
			for (const bool collapse : {true, false})
			{
				touch.Position = expander->GlobalPosition() + utils::Position2d{16, 32};
				touch.State = actions::TouchAction::TOUCH_DOWN;
				ASSERT_EQ(expander, window.OnAction(touch).ActiveElement.lock());
				touch.State = actions::TouchAction::TOUCH_UP;
				window.OnAction(touch);
				scene->AdvanceUiAnimations();
				EXPECT_EQ(collapse, rack->ChannelsCollapsed());
				EXPECT_EQ(!collapse, grid->IsVisible());
				EXPECT_TRUE(expander->IsVisible());
			}
		}
		ASSERT_FALSE(rack->ChannelsCollapsed());
		const auto drag = [&](unsigned int channel) {
			std::vector<gui::CableInteraction::Endpoint> endpoints;
			std::vector<gui::CableInteraction::Cable> cables;
			rack->BuildInteractionGeometry(endpoints, cables);
			const auto source = std::ranges::find(endpoints, Endpoint::RackTemplate, &gui::CableInteraction::Endpoint::Kind);
			const auto target = std::ranges::find_if(endpoints,
				[&](const auto& endpoint) { return endpoint.MidiChannel == channel - 1u; });
			ASSERT_NE(endpoints.end(), source);
			ASSERT_NE(endpoints.end(), target);
			ASSERT_FALSE(source->Continuation);
			ASSERT_FALSE(target->Continuation);
			touch.Position = source->Position + rack->GlobalPosition();
			touch.State = actions::TouchAction::TOUCH_DOWN;
			touch.MouseButtonsDown = 1u;
			ASSERT_EQ(rack, window.OnAction(touch).ActiveElement.lock());
			EXPECT_TRUE(gui::WorkspaceTestAccess::HasCapture(workspace));
			actions::TouchMoveAction move;
			move.Index = 0;
			move.Touch = touch.Touch;
			move.Position = target->Position + rack->GlobalPosition();
			move.MouseButtonsDown = 1u;
			window.OnAction(move);
			touch.Position = move.Position;
			touch.State = actions::TouchAction::TOUCH_UP;
			touch.MouseButtonsDown = 0u;
			window.OnAction(touch);
			workspace.Racks().Pump();
			scene->AdvanceUiAnimations();
			EXPECT_FALSE(gui::WorkspaceTestAccess::HasCapture(workspace));
		};
		drag(requested);
		EXPECT_EQ(requested, station->LiveRacks().ActiveRackTemplate()->Configuration.Channel);
		drag(11u);
		EXPECT_EQ(requested, station->LiveRacks().ActiveRackTemplate()->Configuration.Channel);
		EXPECT_NE(std::string::npos, station->LiveRacks().RackTemplateDiagnostic().find("MIDI ch 11"));
		if (!mirror)
		{
			// Returning from another station must not steal focus by reopening this grid.
			rack->SetChannelsCollapsed(true);
			scene->AdvanceUiAnimations();
			const auto other = scene->SnapshotStations().back()->GetGuiRack();
			other->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
			scene->AdvanceUiAnimations();
			EXPECT_FALSE(panel->IsVisible());
			other->SetRackState(gui::GuiRackParams::RACK_MASTER, true);
			scene->AdvanceUiAnimations();
			EXPECT_TRUE(panel->IsVisible());
			EXPECT_TRUE(rack->ChannelsCollapsed());
		}
		++requested;
	}
	const auto assignedChannel = station->LiveRacks().ActiveRackTemplate()->Configuration.Channel;
	for (const auto index : {gui::GuiRack::MidiDeselectAllIndex, gui::GuiRack::MidiSelectAllIndex})
	{
		const bool selectAll = index == gui::GuiRack::MidiSelectAllIndex;
		const auto grid = mirroredGrid->ChannelsPanel();
		const auto button = std::dynamic_pointer_cast<gui::GuiButton>(grid->TryGetChild(static_cast<unsigned char>(index)));
		ASSERT_TRUE(button);
		EXPECT_EQ(selectAll ? "All" : "None", button->Text());
		EXPECT_LT(button->GlobalPosition().Y + static_cast<int>(button->GetSize().Height), grid->GlobalPosition().Y);
		touch.Position = button->GlobalPosition() + utils::Position2d{10, 10};
		touch.State = actions::TouchAction::TOUCH_DOWN;
		ASSERT_EQ(button, window.OnAction(touch).ActiveElement.lock());
		touch.State = actions::TouchAction::TOUCH_UP;
		window.OnAction(touch);
		workspace.Racks().Pump();
		scene->AdvanceUiAnimations();
		EXPECT_EQ(selectAll ? 16u : 0u, station->AllowedMidiChannels().size());
		for (auto channel = 0u; channel < 16u; ++channel)
			EXPECT_EQ(selectAll, mirroredGrid->ChannelShownActive(channel));
		EXPECT_EQ(assignedChannel, station->LiveRacks().ActiveRackTemplate()->Configuration.Channel);
	}
	scene->Shutdown();
}

class ResetPinnedTakeUndo final : public base::ActionUndo
{
public:
    ResetPinnedTakeUndo(std::shared_ptr<engine::LoopTake> take,std::shared_ptr<unsigned int> calls):ActionUndo(std::weak_ptr<base::ActionSender>{}),_take(std::move(take)),_calls(std::move(calls)) {}
    bool Undo() override { ++*_calls; return true; }
    bool Redo() override { ++*_calls; return true; }
private:
    std::shared_ptr<engine::LoopTake> _take;
    std::shared_ptr<unsigned int> _calls;
};

TEST_F(SceneRoutingIntegrationTest, ResetAllConfirmationCancellationAndSerializedRetirementPreserveRigAndRouting)
{
    for(const bool removeVsts:{false,true})
    {
    SCOPED_TRACE(removeVsts);
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Keys"), Station("Drums")}, {Trigger("Keys trigger", "Keys")}); ASSERT_TRUE(scene);
    auto exclusion = Access::ExcludeJob(*scene);
    auto stations = scene->SnapshotStations(); auto station = stations.front();
    auto take = station->AddTake(); auto other = stations.back()->AddTake();
    take->Record({},station->Name(),{0u},{""}); take->Play(0u,128u,0u); take->BeginCaptureAudioBoundary(0u,0u,0u);
    scene->CommitChanges();
    station->SetAllowedMidiChannels({2,5,11});
    ASSERT_TRUE(station->RestoreMixerLevels(0.25, std::vector<double>(station->NumBusChannels(), 0.5)));
    auto plugin = std::make_shared<ResetPreservationPlugin>();
    actions::JobAction load; load.JobActionType = actions::JobAction::JOB_LOADVST;
    load.VstPath = L"test-owned-reset.vst3"; load.PreInitPlugin = plugin;
    if(!load.VstManaged) EXPECT_TRUE(station->StageVstJob(load)); station->OnAction(load); station->CommitChanges(); ASSERT_EQ(plugin, station->GetVstPlugin(0u));
    auto routed = station->MidiChannelRoutes(); routed[1].PluginIds = {plugin->StateId()};
    ASSERT_TRUE(station->SetMidiChannelRoutes(routed, station->RackRevision()));
    auto pendingPlugin=std::make_shared<ResetPreservationPlugin>();
    actions::JobAction pendingJob; pendingJob.JobActionType=actions::JobAction::JOB_LOADVST; pendingJob.VstPath=L"pending-reset.vst3"; pendingJob.PreInitPlugin=pendingPlugin;
    ASSERT_TRUE(station->StageVstJob(pendingJob)); const auto pendingIdentity=pendingJob.VstRequestId;
    auto undoCalls=std::make_shared<unsigned int>(0u);
    auto firstUndo=std::make_shared<ResetPinnedTakeUndo>(take,undoCalls),secondUndo=std::make_shared<ResetPinnedTakeUndo>(take,undoCalls);
    std::weak_ptr<ResetPinnedTakeUndo> weakFirst=firstUndo,weakSecond=secondUndo;
    auto& history=Access::Workspace(*scene).Undo(); history.Add(firstUndo); history.Add(secondUndo); firstUndo.reset(); secondUndo.reset(); ASSERT_TRUE(history.Undo()); ASSERT_EQ(1u,*undoCalls);
    const auto routes = station->MidiChannelRoutes(); const auto rack = station->GetGuiRack();
    rack->AddRoute(0u, 0u); const auto cables = rack->Routes();
    const auto engineRoutes = station->SnapshotAudioRoutesForExport();
    const auto revision = scene->AcceptedRigSnapshot()->Revision;
    Access::SetClock(*scene);
    Access::SetResetQuantisationState(*scene);
    const auto phaseSlider = Access::PhaseSetting(*scene); phaseSlider->SetValue(0.375, false);
    Access::SetDepth(*scene, engine::Scene::VIEW_LOOPTAKE);
    std::vector<unsigned char> selectedTakePath;
    for (const auto index : take->GlobalId()) selectedTakePath.push_back(static_cast<unsigned char>(index + 1u));
    scene->SetHover3d(selectedTakePath, base::Action::MODIFIER_NONE);
    actions::TouchAction selectTake; selectTake.Position = Access::CanvasPoint(*scene);
    selectTake.State = actions::TouchAction::TOUCH_DOWN; scene->OnAction(selectTake);
    selectTake.State = actions::TouchAction::TOUCH_UP; scene->OnAction(selectTake);
    ASSERT_TRUE(take->IsSelected()); ASSERT_GT(Access::EditorSelectionHistory(*scene), 0u);
    auto& editor=Access::Workspace(*scene).Editor();
    ASSERT_TRUE(editor.Open(take,{},take->GetMidiLoops().front()));
    ASSERT_GT(midi::LoopGridEditorTestAccess::RevisionCursorCount(editor),0u);
    editor.Close(); Access::AdvanceEditor(*scene);
    ASSERT_FALSE(editor.IsEngaged()); // Reset must clear cached cursors even after ordinary close.
    station->SetRetainedMuted(true);
    station->SetStationPhaseOffsetSamps(-123);
    stations.back()->SetStationPhaseOffsetSamps(456);
    scene->Controls().SetCurrentJamPath(L"previous/001.jam"); scene->Controls().SetSessionSaveFolder(L"previous");
    actions::GuiAction reset; reset.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON; reset.Index = removeVsts ? 7215u : 7214u;
    scene->OnAction(reset); const auto decision = Access::ResetDecision(*scene); ASSERT_TRUE(decision);
    auto otherMode=reset; otherMode.Index=removeVsts ? 7214u : 7215u;
    scene->OnAction(otherMode); EXPECT_EQ(decision, Access::ResetDecision(*scene));
    Access::ResolveReset(*scene, false);
    EXPECT_EQ(1u, station->GetLoopTakeSnapshot().size()); EXPECT_DOUBLE_EQ(0.25, station->MasterLevelForExport());
    EXPECT_EQ(96000ul, Access::ClockLength(*scene)); EXPECT_EQ(L"previous/001.jam", scene->Controls().CurrentJamPath());
    EXPECT_EQ(321, Access::GlobalPhase(*scene));
    EXPECT_DOUBLE_EQ(0.375, phaseSlider->Value());
    EXPECT_GT(Access::EditorSelectionHistory(*scene), 0u);
    EXPECT_EQ(-123, station->StationPhaseOffsetSamps());
    EXPECT_EQ(456, stations.back()->StationPhaseOffsetSamps());
    for (const auto& retained : stations) EXPECT_EQ(321, retained->GlobalPhaseOffsetSamps());

    auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
    io::UserConfig captureConfig{}; captureConfig.Audio.NumChannelsIn = 1u;
    Access::StartRecording(*scene, trigger, captureConfig);
    ASSERT_EQ(engine::TRIGSTATE_RECORDING, trigger->GetState());
    // Leave a real Scene/Workspace phase capture active across accepted reset.
    const auto phasePoint = Access::PhasePoint(*scene);
    actions::TouchAction phasePress; phasePress.State = actions::TouchAction::TOUCH_DOWN; phasePress.Position = phasePoint;
    const auto phaseCapture = scene->OnAction(phasePress);
    ASSERT_EQ(phaseSlider, phaseCapture.ActiveElement.lock());
    actions::TouchMoveAction phaseMove; phaseMove.MouseButtonsDown = 1u;
    phaseMove.Position = phasePoint + utils::Position2d{20, 0}; scene->OnAction(phaseMove);
    ASSERT_GT(phaseSlider->Value(), 0.375);
    EXPECT_DOUBLE_EQ(phaseSlider->Value(), station->TransportOffsetLoopFrac());
    const auto beforeResetCount = station->NumTakes();
    scene->OnAction(reset); Access::ResolveReset(*scene, true);
    scene->PumpDeviceAndFileControls(); // Closes input; it cannot mutate before job acknowledgement.
    EXPECT_EQ(beforeResetCount, station->NumTakes());
    exclusion.unlock();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!Access::ControlIdle(*scene) && std::chrono::steady_clock::now() < deadline)
    { scene->PumpDeviceAndFileControls(); std::this_thread::yield(); }
    ASSERT_TRUE(Access::ControlIdle(*scene));
    EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
    EXPECT_DOUBLE_EQ(0.0, phaseSlider->Value());
    EXPECT_EQ(0u, Access::EditorSelectionHistory(*scene));
    EXPECT_EQ(0u,midi::LoopGridEditorTestAccess::RevisionCursorCount(editor));
    EXPECT_EQ(nullptr,editor.Take()); EXPECT_EQ(nullptr,editor.AudioLoop());
    EXPECT_FALSE(station->RetainedMuted());
    EXPECT_TRUE(weakFirst.expired()); EXPECT_TRUE(weakSecond.expired());
    EXPECT_FALSE(history.Undo()); EXPECT_FALSE(history.Redo()); EXPECT_EQ(1u,*undoCalls);
    EXPECT_DOUBLE_EQ(0.0, station->TransportOffsetLoopFrac());
    phasePress.State = actions::TouchAction::TOUCH_UP; phasePress.Position = phaseMove.Position;
    scene->OnAction(phasePress); // Old captured release cannot restore the pre-reset target.
    EXPECT_DOUBLE_EQ(0.0, phaseSlider->Value());
    for (const auto& retained : stations) EXPECT_DOUBLE_EQ(0.0, retained->TransportOffsetLoopFrac());
    EXPECT_TRUE(stations.back()->GetLoopTakeSnapshot().empty());
    EXPECT_EQ(stations, scene->SnapshotStations()); EXPECT_EQ(revision, scene->AcceptedRigSnapshot()->Revision);
    EXPECT_EQ((std::vector<int>{2,5,11}), station->AllowedMidiChannels());
    if(removeVsts) for(const auto& route:station->MidiChannelRoutes()) EXPECT_TRUE(route.PluginIds.empty());
    else EXPECT_EQ(routes,station->MidiChannelRoutes());
    EXPECT_EQ(rack,station->GetGuiRack());
    EXPECT_EQ(cables, rack->Routes()); EXPECT_EQ(engineRoutes, station->SnapshotAudioRoutesForExport());
    if(removeVsts) { EXPECT_EQ(0u,station->RackSlotCount()); EXPECT_EQ(nullptr,station->GetVstPlugin(0u)); }
    else EXPECT_EQ(plugin,station->GetVstPlugin(0u));
    EXPECT_FLOAT_EQ(0.73f,plugin->GetParameter(0u));
    EXPECT_EQ((std::vector<std::uint8_t>{7u,3u}), plugin->GetState()); EXPECT_EQ(0u, plugin->Unloads);
    EXPECT_DOUBLE_EQ(1.0, station->MasterLevelForExport());
    for (auto level : station->BusLevelsForExport()) EXPECT_DOUBLE_EQ(1.0, level);
    EXPECT_EQ(0ul, Access::ClockLength(*scene)); EXPECT_TRUE(scene->Controls().CurrentJamPath().empty());
    EXPECT_TRUE(Access::SaveFolder(*scene).empty()); EXPECT_TRUE(take->IsTriggerCaptureInactive());
    EXPECT_EQ(engine::TRIGSTATE_DEFAULT, trigger->GetState()); EXPECT_TRUE(trigger->GetTakes().empty());
    {
        auto job=Access::ExcludeJob(*scene);
        EXPECT_EQ(pendingIdentity,pendingJob.VstRequestId);
        EXPECT_EQ(!removeVsts,station->OnAction(pendingJob).IsEaten); station->CommitChanges();
        EXPECT_EQ(removeVsts ? 0u : 2u,station->RackSlotCount());
        if(!removeVsts) EXPECT_EQ(pendingPlugin,station->GetVstPlugin(1u));
    }
    scene->CommitChanges(); // The running job thread owns its input-gate producer.
    EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
    unsigned int picks = 0u;
    { auto job = Access::ExcludeJob(*scene); Access::PickDirectory(*scene, [&](const auto&) { ++picks; return std::wstring{}; }); Access::Save(*scene); }
    EXPECT_EQ(1u, picks);
    {
        auto job = Access::ExcludeJob(*scene);
        EXPECT_EQ(0, Access::GlobalPhase(*scene));
        EXPECT_EQ(midi::MidiQuantisationFraction::Sixth, Access::DefaultFraction(*scene));
        EXPECT_EQ(io::JamFile::GlobalMidiQuantState::All, Access::GlobalQuantisationState(*scene));
        for (const auto& retained : stations)
        {
            EXPECT_EQ(0, retained->GlobalPhaseOffsetSamps());
            EXPECT_EQ(0, retained->StationPhaseOffsetSamps());
            const auto freshTake = retained->AddTake();
            EXPECT_FALSE(freshTake->IsMuted());
            EXPECT_EQ(0, freshTake->ResolvedMidiQuantisation().PhaseOffsetSamps);
            EXPECT_EQ(midi::MidiQuantisationFraction::Sixth, freshTake->MidiQuantisation().Fraction);
        }
    }
    scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, ReclockButtonArmsOnceAndFormerKeyboardChordDoesNotArm)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Local")}, {}); ASSERT_TRUE(scene);
    auto exclusion = Access::ExcludeJob(*scene);
    actions::KeyAction key; key.KeyChar = 82u; key.KeyActionType = actions::KeyAction::KEY_UP;
    key.Modifiers = static_cast<base::Action::Modifiers>(base::Action::MODIFIER_CTRL | base::Action::MODIFIER_SHIFT);
    scene->OnAction(key); EXPECT_FALSE(Access::ReclockArmed(*scene));
    actions::GuiAction button; button.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON; button.Index = 7006u;
    Access::RemoteGrid(*scene, {88200u, 4u, 0u, 120.0f, 1u}, 1234);
    scene->OnAction(button); EXPECT_TRUE(Access::ReclockArmed(*scene));
    const auto generation = Access::ReclockGeneration(*scene);
    scene->OnAction(button); EXPECT_TRUE(Access::ReclockArmed(*scene));
    EXPECT_EQ(generation, Access::ReclockGeneration(*scene));
    exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SaveBusyFeedbackDoesNotOpenDialogsOrReplaceDestinations)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Capture")}, {Trigger("Record", "Capture")}); ASSERT_TRUE(scene);
    auto exclusion = Access::ExcludeJob(*scene);
    unsigned int picks = 0u;
    Access::PickDirectory(*scene, [&](const auto&) { ++picks; return std::wstring{}; });
    scene->Controls().SetCurrentJamPath(L"prior/001.jam"); scene->Controls().SetSessionSaveFolder(L"prior");
    auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
    io::UserConfig config{}; config.Audio.NumChannelsIn = 1u;
    Access::StartRecording(*scene, trigger, config);
    Access::Save(*scene, true); EXPECT_EQ(0u, picks);
    EXPECT_NE(std::string::npos, Access::FileStatus(*scene).find("capture"));
    actions::GuiAction rig; rig.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON; rig.Index = gui::GuiMainPanel::SaveRigControlIndex;
    scene->OnAction(rig); EXPECT_FALSE(scene->ConsumeRigSaveRequest());
    EXPECT_NE(std::string::npos, Access::FileStatus(*scene).find("busy"));
    EXPECT_FALSE(scene->BeginExplicitRigSave());
    EXPECT_EQ(L"prior/001.jam", scene->Controls().CurrentJamPath());
    exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SeamPolicyRigChangePreservesStationPlaybackFormat)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("Local"), Station("Other")}, {});
	ASSERT_TRUE(scene);
	Access::PrepareHud(*scene);
	auto station = scene->SnapshotStations().front();
	std::shared_ptr<engine::LoopTake> take;
	Access::WhileSceneLocked(*scene, [&] {
		// A policy edit must retain each station's format, even when it differs
		// from the scene device rate (as a newly joined remote station can).
		station->SetSampleRate(32000.0f);
		take = station->AddTake();
		take->Record({}, "Local", {0u});
		ASSERT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(0u, 0u, 60u, 100u), 0u));
		take->Play(0u, 10000u, 0u);
	});
	EXPECT_NE(32000u, Access::InteractionSampleRate(*scene));
	auto candidate = scene->AcceptedRigSnapshot()->Rig;
	candidate.User.Loop.MidiSeamMergeWindowMs = 500u;
	auto result = scene->RequestRigEdit(candidate);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	while (result == engine::RigCoordinator::EditResult::EditsDisabled
		&& std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
		result = scene->RequestRigEdit(candidate);
	}
	ASSERT_EQ(engine::RigCoordinator::EditResult::Pending, result);
	Settle(scene);
	EXPECT_EQ(500u, scene->AcceptedRigSnapshot()->Rig.User.Loop.MidiSeamMergeWindowMs);
	Access::WhileSceneLocked(*scene, [&] {
		EXPECT_EQ(32000.0f, station->GetSampleRate());
		EXPECT_EQ(32000.0f, take->GetSampleRate());
		midi::MidiLoop::EditState edit;
		ASSERT_TRUE(take->GetMidiLoops().front()->SnapshotForEdit(edit));
		EXPECT_EQ(16000u, edit.SeamMergeWindowSamps);
	});
	scene->Shutdown();
}

static std::shared_ptr<engine::LoopTake> AddCompletedSourceChoiceTake(const std::shared_ptr<engine::Station>& station, bool includeMidi = false, bool includeAudio = true, bool siblingMidi = false)
{
	auto take = station->AddTake();
	take->Record(includeAudio ? std::vector<unsigned int>{0u} : std::vector<unsigned int>{}, station->Name(), includeMidi ? (siblingMidi ? std::vector<unsigned int>{0u,1u} : std::vector<unsigned int>{0u}) : std::vector<unsigned int>{},
		includeMidi ? std::vector<std::string>{"Keys"} : std::vector<std::string>{});
	take->CommitChanges();
	std::vector<float> data(constants::MaxLoopFadeSamps + 128u, 0.25f);
	base::AudioWriteRequest request; request.samples = data.data(); request.numSamps = static_cast<unsigned int>(data.size()); request.fadeNew = 1.0f;
	if (includeAudio) { take->GetLoops().front()->OnBlockWrite(request, 0); take->GetLoops().front()->EndWrite(request.numSamps, true); }
	if (includeMidi)
	{
		take->EndMultiWrite(128u, true, base::Audible::AUDIOSOURCE_ADC);
		EXPECT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(10u, 0u, 60u, 100u), "Keys", 128u));
		EXPECT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(90u, 0u, 60u), "Keys", 128u));
        if (siblingMidi)
        {
            EXPECT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOn(20u,1u,67u,100u),"Keys",128u));
            EXPECT_TRUE(take->RecordMidiEvent(midi::MidiEvent::MakeNoteOff(80u,1u,67u),"Keys",128u));
        }
	}
	take->Play(includeAudio ? constants::MaxLoopFadeSamps : 0u, 128u, 0u);
	take->BeginCaptureAudioBoundary(0u, 0u, 0u);
	station->CommitChanges();
	return take;
}

class RoutingStereoEffect final : public test::InertVstPlugin
{
public:
	vst::RenderRole Role() const noexcept override { return vst::RenderRole::Effect; }
	unsigned int HostedChannelCount() const noexcept override { return 2; }
};

TEST_F(SceneRoutingIntegrationTest, OrderedStationAndSelectionSendsAdmitOneHierarchyPath)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	using Job = midi::PerformanceKnobs::Job;
	for (const bool leaf : {false, true})
	for (const bool stationFirst : {false, true})
	for (const bool insert : {false, true})
	{
		SCOPED_TRACE(leaf);
		SCOPED_TRACE(stationFirst);
		SCOPED_TRACE(insert);
		auto scene = FreshScene({Station("Sends")}, {});
		ASSERT_TRUE(scene);
		Settle(scene);
		auto job = Access::ExcludeJob(*scene);
		const auto station = scene->SnapshotStations().front();
		station->SetNumBusChannels(2u);
		station->SetNumDacChannels(2u);
		station->SetupBuffers(128u);
		const auto take = AddCompletedSourceChoiceTake(station, true);
		scene->CommitChanges();
		ASSERT_TRUE(station->ConfigureRecordedPlaybackCompensation(0u));
		ASSERT_EQ(take->GetLoops().size(), 1u);
		ASSERT_EQ(take->GetMidiLoops().size(), 1u);
		const auto& loop = take->GetLoops().front();
		const auto depth = leaf ? base::DEPTH_LOOP : base::DEPTH_LOOPTAKE;
		auto& childGain = leaf ? loop->FxSend : take->FxSend;
		if (leaf) loop->Select();
		else take->Select();
		auto& fx = Access::Program(*scene).Fx;
		auto chain = std::make_shared<vst::VstChain>();
		chain->AddSlot(std::make_shared<RoutingStereoEffect>());
		ASSERT_TRUE(fx.Publish(chain, 48000u, 128u));
		fx.Configuration.FollowDepth = true;
		fx.Configuration.Controls["parent"] = {Job::FixedSend, 0.f, 1.f, 0u, {}, {}, {}, "station", station->Id()};
		fx.Configuration.Controls["selection"] = {Job::Send};
		const midi::KnobProfile profile{{"keys", 3u, 21u, {}, false, 1.f, "parent"},
			{"keys", 3u, 22u, {}, false, 1.f, "selection"}};
		auto& knobs = Access::Performance(*scene);
		knobs.RestoreProfile(profile);
		knobs.Depth = depth;
		Access::InstallControlPort(*scene);
		Access::PumpControls(*scene);
		const auto refresh = [&] {
			const auto selection = engine::SendSelection::Resolve({station}, depth, true);
			EXPECT_EQ(selection.Sources.size(), 1u) << selection.Reason;
			knobs.SelectSources(selection.Sources, !selection.Incomplete);
		};
		refresh();
		ASSERT_TRUE(Access::RouteControl(*scene, 21u, 0u));
		ASSERT_TRUE(Access::RouteControl(*scene, 22u, 0u));
		Access::PumpControls(*scene); // Both absolute controls pick up at zero.
		if (insert) knobs.Insert(true);
		const auto winner = static_cast<std::uint8_t>(stationFirst ? 21u : 22u);
		const auto excluded = static_cast<std::uint8_t>(stationFirst ? 22u : 21u);
		ASSERT_TRUE(Access::RouteControl(*scene, winner, 127u, insert));
		ASSERT_TRUE(Access::RouteControl(*scene, excluded, 127u, insert));
		Access::PumpControls(*scene); // One ordered pump, with no view refresh between movements.
		auto& winnerGain = stationFirst ? station->FxSend : childGain;
		auto& excludedGain = stationFirst ? childGain : station->FxSend;
		ASSERT_FLOAT_EQ(winnerGain.Value(), 1.f) << knobs.Status;
		EXPECT_FLOAT_EQ(excludedGain.Value(), 0.f);
		EXPECT_FALSE(excludedGain.Pending());
		{
			midi::ControlBlock block(fx.Automation.Receipts, 0u, 128u);
			std::array<float, 128u> envelope{};
			winnerGain.Render(envelope.data(), 128u, 4u, 0u);
			excludedGain.Render(envelope.data(), 128u, 4u, 0u);
		}
		EXPECT_EQ(fx.Automation.Receipts.Size(), insert ? 1u : 0u);
		knobs.Insert(false);
		const auto& lane = take->GetMidiLoops().front()->GetLane(0u);
		EXPECT_EQ(lane.Mapping.IsActive(), insert);
		if (insert) EXPECT_EQ(lane.Mapping.SavedTarget.PluginId,
			stationFirst ? station->Id() : leaf ? loop->Id() : take->Id());
		refresh();
		ASSERT_TRUE(Access::RouteControl(*scene, winner, 0u));
		Access::PumpControls(*scene);
		EXPECT_FLOAT_EQ(winnerGain.Value(), 0.f);
		if (!insert)
		{
			if (leaf)
			{
				const auto midi = take->GetMidiLoops().front()->Model();
				ASSERT_TRUE(midi);
				midi->Select();
				refresh();
				knobs.Move(1u, 1.f, false, 0u, false);
				EXPECT_FLOAT_EQ(childGain.Value(), 0.f);
				midi->DeSelect();
				refresh();
			}
			// An already conflicting hierarchy must accept an explicit zero on either control.
			station->FxSend.Set(1.f);
			childGain.Set(1.f);
			refresh();
			knobs.Move(1u, 0.f, false, 0u, false);
			EXPECT_FLOAT_EQ(childGain.Value(), 0.f);
			childGain.Set(1.f);
			knobs.Move(0u, 0.f, false, 0u, false);
			EXPECT_FLOAT_EQ(station->FxSend.Value(), 0.f);
			knobs.Move(1u, 0.f, false, 0u, false);
		}
		EXPECT_FLOAT_EQ(station->FxSend.Value(), 0.f);
		EXPECT_FLOAT_EQ(childGain.Value(), 0.f);
		ASSERT_TRUE(fx.Publish(std::make_shared<vst::VstChain>(), 48000u, 128u));
		Access::SetSaveTiming(*scene);
		const ScopedMuteDirectory directory("jamma-ordered-sends-");
		const auto saved = Access::SaveOffline(*scene, directory.Path.wstring(), job);
		ASSERT_TRUE(saved.Success) << saved.Error;
		std::ifstream file(std::filesystem::path(saved.Path));
		std::stringstream bytes;
		bytes << file.rdbuf();
		const auto jam = io::JamFile::FromStream(std::move(bytes));
		ASSERT_TRUE(jam);
		const auto& savedStation = jam->Stations.at(0u);
		const auto& savedTake = savedStation.LoopTakes.at(0u);
		EXPECT_FLOAT_EQ(savedStation.FxSend, 0.f);
		EXPECT_FLOAT_EQ(savedTake.FxSend, 0.f);
		EXPECT_FLOAT_EQ(savedTake.Loops.at(0u).FxSend, 0.f);
		job.unlock();
		scene->Shutdown();
	}
}

TEST_F(SceneRoutingIntegrationTest, ReaperCommandGuardsPickerAndKeepsJamDestinations)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Export")}, {});
    ASSERT_TRUE(scene);
    Settle(scene);
    auto job = Access::ExcludeJob(*scene);
    unsigned picks = 0;
    actions::GuiAction command;
    command.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
    command.Index = 7216u;
    scene->Controls().SetCurrentJamPath(L"prior/001.jam");
    scene->Controls().SetSessionSaveFolder(L"prior");
    Access::PickDirectory(*scene, [&](const auto&) {
        ++picks;
        EXPECT_FALSE(Access::ControlIdle(*scene));
        if (picks == 1) scene->OnAction(command);
        return std::wstring{};
    });
    scene->OnAction(command);
    EXPECT_EQ(0u, picks);
    AddCompletedSourceChoiceTake(scene->SnapshotStations().front());
    scene->CommitChanges();
    scene->OnAction(command);
    EXPECT_EQ(1u, picks) << Access::FileStatus(*scene);
    EXPECT_TRUE(Access::ControlIdle(*scene));
    Access::FailProjectCapture(*scene);
    EXPECT_TRUE(Access::ControlIdle(*scene));
    EXPECT_NE(std::string::npos, Access::FileStatus(*scene).find("fixture capture failure"));
    scene->OnAction(command);
    EXPECT_EQ(2u, picks);
    EXPECT_TRUE(Access::ControlIdle(*scene));
    EXPECT_EQ(L"prior/001.jam", scene->Controls().CurrentJamPath());
    EXPECT_EQ(L"prior", Access::SaveFolder(*scene));
    job.unlock();
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ReaperWarningWaitsForGuiDecisionWithPlaybackReleased)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    ScopedMuteDirectory destination("reaper-warning-");
    auto scene = FreshScene({Station("Export")}, {});
    ASSERT_TRUE(scene);
    Settle(scene);
    auto job = Access::ExcludeJob(*scene);
    auto take = AddCompletedSourceChoiceTake(scene->SnapshotStations().front());
    take->RestoreRecordingPlaybackRate(1);
    take->CommitChanges();
    scene->CommitChanges();
    Access::SetProjectGrid(*scene);
    auto& audio = Access::Program(*scene);
    auto master = std::make_shared<vst::VstChain>();
    master->AddSlot(std::make_shared<RoutingStereoEffect>());
    ASSERT_TRUE(audio.Master.Publish(master, 48000u, 128u));
    scene->Controls().SetCurrentJamPath(L"prior/keys.jam");
    unsigned picks = 0;
    Access::PickDirectory(*scene, [&](const auto&) { ++picks; return destination.Path.wstring(); });
    job.unlock();
    actions::GuiAction command;
    command.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
    command.Index = 7216u;
    for (unsigned choice : {0u, 1u})
    {
        scene->OnAction(command);
        gui::RuntimeDialogChoice pending;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!pending && !Access::ControlIdle(*scene) && std::chrono::steady_clock::now() < until)
        {
            pending = Access::PumpReaperWarning(*scene);
            std::this_thread::yield();
        }
        ASSERT_TRUE(pending) << Access::FileStatus(*scene);
        EXPECT_FALSE(pending->has_value());
        scene->OnAction(command);
        scene->PumpDeviceAndFileControls();
        EXPECT_EQ(choice + 1u, picks);
        EXPECT_TRUE(std::filesystem::is_empty(destination.Path));
        *pending = choice;
        scene->PumpDeviceAndFileControls();
        EXPECT_TRUE(Access::ControlIdle(*scene));
        EXPECT_EQ(choice == 0u, std::filesystem::is_empty(destination.Path));
    }
    EXPECT_TRUE(std::filesystem::is_regular_file(destination.Path / "keys 1/keys.rpp"));
    EXPECT_TRUE(std::filesystem::is_regular_file(destination.Path / "keys 1/Media/Loop-1.wav"));
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ReaperCommandPublishesAfterJobAdmissionWithoutRedirectingSave)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    ScopedMuteDirectory destination("reaper-");
    auto scene = FreshScene({Station("Export")}, {});
    ASSERT_TRUE(scene);
    Settle(scene);
    auto job = Access::ExcludeJob(*scene);
    auto take = AddCompletedSourceChoiceTake(scene->SnapshotStations().front());
    take->RestoreRecordingPlaybackRate(1);
    take->CommitChanges();
    scene->CommitChanges();
    Access::SetProjectGrid(*scene);
    scene->Controls().SetCurrentJamPath(L"prior/001.jam");
    scene->Controls().SetSessionSaveFolder(L"prior");
    Access::PickDirectory(*scene, [&](const auto&) { return destination.Path.wstring(); });
    actions::GuiAction command;
    command.ElementType = actions::GuiAction::ACTIONELEMENT_BUTTON;
    command.Index = 7216u;
    scene->OnAction(command);
    scene->PumpDeviceAndFileControls();
    EXPECT_TRUE(std::filesystem::is_empty(destination.Path));
    job.unlock();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!Access::ControlIdle(*scene) && std::chrono::steady_clock::now() < until)
    {
        scene->PumpDeviceAndFileControls();
        std::this_thread::yield();
    }
    EXPECT_TRUE(Access::ControlIdle(*scene));
    EXPECT_TRUE(std::filesystem::is_regular_file(destination.Path / "001 1/001.rpp")) << Access::FileStatus(*scene);
    EXPECT_TRUE(std::filesystem::is_regular_file(destination.Path / "001 1/Media/Loop-1.wav"));
    EXPECT_EQ(L"prior/001.jam", scene->Controls().CurrentJamPath());
    EXPECT_EQ(L"prior", Access::SaveFolder(*scene));
    scene->Shutdown();
}

static std::vector<unsigned char> SourceChoicePickPath(const std::shared_ptr<engine::LoopTake>& take)
{
	std::vector<unsigned char> path;
	const auto id = take->GetLoops().empty() ? take->GetMidiLoops().front()->Model()->GlobalId() : take->GetLoops().front()->GlobalId();
	for (const auto index : id) path.push_back(static_cast<unsigned char>(index + 1u));
	return path;
}

static std::optional<utils::Position2d> SourceChoiceOutputPoint(const std::shared_ptr<gui::GuiHud>& hud)
{
	std::vector<gui::CableInteraction::Endpoint> endpoints; std::vector<gui::CableInteraction::Cable> cables;
	gui::GuiHudTestAccess::ReadCableGeometry(*hud, endpoints, cables);
	for (const auto& endpoint : endpoints)
		if (endpoint.Kind == gui::CableInteraction::EndpointKind::TriggerOutput && endpoint.TriggerIndex == 0u)
			return endpoint.Position + hud->GlobalPosition();
	return std::nullopt;
}

TEST_F(SceneRoutingIntegrationTest, ShiftOutputDragUsesFreshReleasePickAndDimsOnlyOtherAudioMidiWithoutDomainEdits)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("Keys"), Station("Other")}, {Trigger("source", "Keys")}); ASSERT_TRUE(scene);
	resources::ResourceLib resources; engine::PressPickWindow window(*scene, resources); window.Resize({1280u, 900u});
	Settle(scene); auto exclusion = Access::ExcludeJob(*scene);
	const auto stations = scene->SnapshotStations();
	auto a = AddCompletedSourceChoiceTake(stations[0]); auto b = AddCompletedSourceChoiceTake(stations[0], true, false);
	auto other = AddCompletedSourceChoiceTake(stations[1]); b->Mute(); scene->CommitChanges();
	auto hud = Access::PrepareHud(*scene); LayoutHud(hud);
	const auto output = SourceChoiceOutputPoint(hud); ASSERT_TRUE(output);
	auto& workspace = Access::Workspace(*scene);
	const auto rig = scene->AcceptedRigSnapshot(); const auto trigger = rig->Triggers.front().Instance;
	const auto master = Access::ClockLength(*scene); const auto aId = a->GetLoops().front()->Model()->GlobalId();
	const auto midiId = b->GetMidiLoops().front()->Model()->GlobalId();
	actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 0;
	touch.State = actions::TouchAction::TOUCH_DOWN; touch.Position = *output; touch.Modifiers = base::Action::MODIFIER_SHIFT;
	const auto down = window.OnAction(touch); EXPECT_EQ(hud, down.ActiveElement.lock()); ASSERT_TRUE(workspace.OverdubSourceDragActive());
	EXPECT_TRUE(gui::WorkspaceTestAccess::HasCapture(workspace)); EXPECT_FALSE(hud->HasCableDrag());
    const auto dragFeedback=hud->OverdubSourceFeedback(); ASSERT_FALSE(dragFeedback.empty());
    hud->ApplyExclusiveHoverPoint(hud->GlobalToLocal(*output)); EXPECT_EQ(dragFeedback,hud->OverdubSourceFeedback());
	const auto point = Access::CanvasPoint(*scene);
	actions::TouchMoveAction move; move.Touch = actions::TouchAction::TOUCH_MOUSE; move.Position = point; move.MouseButtonsDown = 1u;
	EXPECT_TRUE(window.OnAction(move).IsEaten);
	scene->SetHover3d(SourceChoicePickPath(b), base::Action::MODIFIER_SHIFT, point);
	EXPECT_EQ(b, gui::WorkspaceTestAccess::OverdubHover(workspace));
	const auto preview = gui::WorkspaceTestAccess::OverdubPreview(workspace, stations);
	ASSERT_TRUE(preview.contains(aId)); ASSERT_TRUE(preview.contains(midiId));
	EXPECT_FALSE(preview.at(aId)); EXPECT_TRUE(preview.at(midiId));
	EXPECT_EQ(midiId, b->GetMidiLoops().front()->Model()->GlobalId()); EXPECT_TRUE(b->IsMuted()); EXPECT_FALSE(a->IsMuted());
	// Deliberately stale asynchronous hover A: matching UP must pick B now.
	scene->SetHover3d(SourceChoicePickPath(a), base::Action::MODIFIER_NONE, point);
	window.PressPath = SourceChoicePickPath(b);
	actions::KeyAction shiftUp; shiftUp.KeyChar = VK_SHIFT; shiftUp.KeyActionType = actions::KeyAction::KEY_UP;
	scene->OnAction(shiftUp); EXPECT_TRUE(workspace.OverdubSourceDragActive());
	touch.State = actions::TouchAction::TOUCH_UP; touch.Position = point; touch.Modifiers = base::Action::MODIFIER_NONE;
	EXPECT_TRUE(window.OnAction(touch).IsEaten); EXPECT_EQ(2u, window.PickCount);
	EXPECT_FALSE(workspace.OverdubSourceDragActive()); EXPECT_FALSE(gui::WorkspaceTestAccess::HasCapture(workspace));
	Access::WhileSceneLocked(*scene, [&] { EXPECT_EQ(b, trigger->NextOverdubSource()); });
	EXPECT_EQ(rig, scene->AcceptedRigSnapshot()); EXPECT_EQ(master, Access::ClockLength(*scene));
	EXPECT_TRUE(trigger->GetTakes().empty()); EXPECT_EQ(0u, trigger->ActivationOutcomeCount());
	EXPECT_FALSE(a->IsSelected()); EXPECT_FALSE(b->IsSelected()); EXPECT_FALSE(other->IsSelected());
	EXPECT_TRUE(gui::WorkspaceTestAccess::OverdubPreview(workspace, stations).empty());
	// A failed release pick must discard stale A rather than change the armed MIDI-only B.
	touch.State = actions::TouchAction::TOUCH_DOWN; touch.Position = *output; touch.Modifiers = base::Action::MODIFIER_SHIFT;
	window.PressPath.clear(); ASSERT_TRUE(window.OnAction(touch).IsEaten); ASSERT_TRUE(workspace.OverdubSourceDragActive());
	scene->SetHover3d(SourceChoicePickPath(a), base::Action::MODIFIER_SHIFT, point); window.FailPick = true;
	touch.State = actions::TouchAction::TOUCH_UP; touch.Position = point; touch.Modifiers = base::Action::MODIFIER_NONE;
	EXPECT_TRUE(window.OnAction(touch).IsEaten);
	Access::WhileSceneLocked(*scene, [&] { EXPECT_EQ(b, trigger->NextOverdubSource()); });
	exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SourceDragCancellationAndForeignReleasesPreserveBindingAndEatOnlyMatchingLateUp)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	for (const auto cancellation : {0u, 1u, 2u, 3u})
	{
		SCOPED_TRACE(cancellation);
		auto scene = FreshScene({Station("Keys"), Station("Other")}, {Trigger("source", "Keys")}); ASSERT_TRUE(scene);
		scene->SetSize({1280u, 900u}); Settle(scene); auto exclusion = Access::ExcludeJob(*scene);
		const auto stations = scene->SnapshotStations(); auto a = AddCompletedSourceChoiceTake(stations[0]);
		auto foreign = AddCompletedSourceChoiceTake(stations[1]); auto recording = stations[0]->AddTake(); recording->Record({0u}, "busy"); scene->CommitChanges();
		auto hud = Access::PrepareHud(*scene); LayoutHud(hud); const auto output = SourceChoiceOutputPoint(hud); ASSERT_TRUE(output);
		auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance; auto& workspace = Access::Workspace(*scene);
		Access::WhileSceneLocked(*scene, [&] { ASSERT_TRUE(trigger->BindNextOverdubSource(stations[0], a)); });
		actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 0; touch.Position = *output;
		touch.State = actions::TouchAction::TOUCH_DOWN; touch.Modifiers = base::Action::MODIFIER_SHIFT;
		ASSERT_TRUE(scene->OnAction(touch).IsEaten); ASSERT_TRUE(workspace.OverdubSourceDragActive());
		const auto point = Access::CanvasPoint(*scene);
		scene->SetHover3d(SourceChoicePickPath(foreign), base::Action::MODIFIER_SHIFT, point);
		EXPECT_EQ(nullptr, gui::WorkspaceTestAccess::OverdubHover(workspace));
		scene->SetHover3d(SourceChoicePickPath(recording), base::Action::MODIFIER_SHIFT, point);
		EXPECT_EQ(nullptr, gui::WorkspaceTestAccess::OverdubHover(workspace));
		auto foreignUp = touch; foreignUp.Index = 2; foreignUp.State = actions::TouchAction::TOUCH_UP;
		EXPECT_TRUE(scene->OnAction(foreignUp).IsEaten); EXPECT_TRUE(workspace.OverdubSourceDragActive());
		if (cancellation == 0u) scene->OnInputFocusLost();
		else if (cancellation == 1u)
		{ actions::KeyAction escape; escape.KeyChar = VK_ESCAPE; escape.KeyActionType = actions::KeyAction::KEY_DOWN; EXPECT_TRUE(scene->OnAction(escape).IsEaten); }
		else if (cancellation == 2u)
		{ actions::TouchMoveAction lost; lost.Touch = actions::TouchAction::TOUCH_MOUSE; lost.Position = point; lost.MouseButtonsDown = 0u; EXPECT_TRUE(scene->OnAction(lost).IsEaten); }
		else Access::OpenKeyboardModal(*scene);
		EXPECT_FALSE(workspace.OverdubSourceDragActive());
		foreignUp.Index = 4; scene->OnAction(foreignUp); // Wheel cannot consume the primary tombstone.
		touch.State = actions::TouchAction::TOUCH_UP; touch.Position = point; touch.Modifiers = base::Action::MODIFIER_NONE;
		EXPECT_TRUE(scene->OnAction(touch).IsEaten); EXPECT_FALSE(gui::WorkspaceTestAccess::HasCapture(workspace));
		Access::WhileSceneLocked(*scene, [&] { EXPECT_EQ(a, trigger->NextOverdubSource()); });
		EXPECT_FALSE(hud->HasCableDrag()); EXPECT_TRUE(trigger->GetTakes().empty());
		exclusion.unlock(); scene->Shutdown();
	}
}

TEST_F(SceneRoutingIntegrationTest, ShiftRightOutputClearsInvalidUnwiredChoiceOnlyOnMatchedRelease)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("Keys"), Station("Other")}, {Trigger("source", "Keys")}); ASSERT_TRUE(scene);
	scene->SetSize({1280u, 900u}); Settle(scene); auto exclusion = Access::ExcludeJob(*scene);
	const auto stations = scene->SnapshotStations(); auto a = AddCompletedSourceChoiceTake(stations[0]); scene->CommitChanges();
	auto hud = Access::PrepareHud(*scene); LayoutHud(hud); const auto output = SourceChoiceOutputPoint(hud); ASSERT_TRUE(output);
	auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance;
	Access::WhileSceneLocked(*scene, [&] { ASSERT_TRUE(trigger->BindNextOverdubSource(stations[0], a)); });
	// Simulate the existing accepted route boundary, not a UI rig candidate.
	std::shared_ptr<base::ActionReceiver> route; std::vector<unsigned int> channels; std::vector<std::string> devices;
	std::shared_ptr<audio::AudioMixer> mixer; std::shared_ptr<base::BounceWriter> writer;
	trigger->ApplyCaptureRouting(route, channels, devices, mixer, writer);
	Access::WhileSceneLocked(*scene, [&] { ASSERT_TRUE(trigger->NextOverdubSourceInvalid()); });
	actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 2;
	touch.State = actions::TouchAction::TOUCH_DOWN; touch.Position = *output; touch.Modifiers = base::Action::MODIFIER_SHIFT;
	EXPECT_TRUE(scene->OnAction(touch).IsEaten); EXPECT_TRUE(trigger->HasExplicitNextOverdubSource());
	scene->OnInputFocusLost(); touch.State = actions::TouchAction::TOUCH_UP; touch.Modifiers = base::Action::MODIFIER_NONE;
	EXPECT_TRUE(scene->OnAction(touch).IsEaten); EXPECT_TRUE(trigger->HasExplicitNextOverdubSource());
	touch.State = actions::TouchAction::TOUCH_DOWN; touch.Modifiers = base::Action::MODIFIER_SHIFT;
	EXPECT_TRUE(scene->OnAction(touch).IsEaten); EXPECT_TRUE(trigger->HasExplicitNextOverdubSource());
	touch.State = actions::TouchAction::TOUCH_UP; touch.Modifiers = base::Action::MODIFIER_NONE;
	EXPECT_TRUE(scene->OnAction(touch).IsEaten); EXPECT_FALSE(trigger->HasExplicitNextOverdubSource());
	EXPECT_FALSE(hud->HasCableDrag()); EXPECT_EQ(0u, trigger->ActivationOutcomeCount());
	exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SourceChoiceAndClearRemainAvailableDuringAcceptedCaptureWithoutRetargetingItsPins)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("Keys"), Station("Other")}, {Trigger("source", "Keys")}); ASSERT_TRUE(scene);
	scene->SetSize({1280u, 900u}); Settle(scene); auto exclusion = Access::ExcludeJob(*scene);
	const auto stations = scene->SnapshotStations(); auto a = AddCompletedSourceChoiceTake(stations[0]); auto b = AddCompletedSourceChoiceTake(stations[0]); scene->CommitChanges();
	auto hud = Access::PrepareHud(*scene); LayoutHud(hud); const auto output = SourceChoiceOutputPoint(hud); ASSERT_TRUE(output);
	auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance; auto& workspace = Access::Workspace(*scene);
	Access::WhileSceneLocked(*scene, [&] { ASSERT_TRUE(trigger->BindNextOverdubSource(stations[0], a)); });
	base::Action input; io::UserConfig cfg;
	auto control = [&](bool activate, bool down)
	{
		ASSERT_TRUE(trigger->QueueExternalControlAction(activate, down, input).IsEaten);
		trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt);
		Access::WhileSceneLocked(*scene, [&] { trigger->ProcessStructuralActionsOnJob(cfg, std::nullopt); });
		trigger->OnTick(utils::Timer::GetTime(), 0u, cfg, std::nullopt);
	};
	control(false, true); control(true, true);
	ASSERT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState()); ASSERT_FALSE(trigger->CanEditRouting());
	ASSERT_FALSE(trigger->GetTakes().empty()); EXPECT_EQ(a->Id(), trigger->GetTakes().back().SourceTakeId);
	actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 0; touch.Position = *output;
	touch.State = actions::TouchAction::TOUCH_DOWN; touch.Modifiers = base::Action::MODIFIER_SHIFT;
	ASSERT_TRUE(scene->OnAction(touch).IsEaten); ASSERT_TRUE(workspace.OverdubSourceDragActive()); EXPECT_FALSE(hud->HasCableDrag());
	const auto point = Access::CanvasPoint(*scene); scene->SetHover3d(SourceChoicePickPath(b), base::Action::MODIFIER_SHIFT, point);
	ASSERT_EQ(b, gui::WorkspaceTestAccess::OverdubHover(workspace));
	touch.State = actions::TouchAction::TOUCH_UP; touch.Position = point; touch.Modifiers = base::Action::MODIFIER_NONE;
	EXPECT_TRUE(scene->OnAction(touch).IsEaten);
	Access::WhileSceneLocked(*scene, [&] { EXPECT_EQ(b, trigger->NextOverdubSource()); });
	EXPECT_EQ(a->Id(), trigger->GetTakes().back().SourceTakeId); EXPECT_EQ(engine::TRIGSTATE_OVERDUBBING, trigger->GetState());
	touch.Index = 2; touch.Position = *output; touch.State = actions::TouchAction::TOUCH_DOWN; touch.Modifiers = base::Action::MODIFIER_SHIFT;
	ASSERT_TRUE(scene->OnAction(touch).IsEaten); EXPECT_TRUE(trigger->HasExplicitNextOverdubSource());
	touch.State = actions::TouchAction::TOUCH_UP; touch.Modifiers = base::Action::MODIFIER_NONE;
	EXPECT_TRUE(scene->OnAction(touch).IsEaten); EXPECT_FALSE(trigger->HasExplicitNextOverdubSource());
	EXPECT_EQ(a->Id(), trigger->GetTakes().back().SourceTakeId); EXPECT_EQ(1u, trigger->ActivationOutcomeCount());
	touch.Index = 0; touch.State = actions::TouchAction::TOUCH_DOWN; touch.Modifiers = base::Action::MODIFIER_NONE;
	scene->OnAction(touch); EXPECT_FALSE(hud->HasCableDrag()); EXPECT_FALSE(workspace.OverdubSourceDragActive());
	touch.State = actions::TouchAction::TOUCH_UP; scene->OnAction(touch);
	EXPECT_EQ(1u, trigger->ActivationOutcomeCount()); EXPECT_EQ(a->Id(), trigger->GetTakes().back().SourceTakeId);
	exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, SourceDragRejectsForeignDropAndChangedRigWhileCtrlAltKeepExistingInputPath)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	auto scene = FreshScene({Station("Keys"), Station("Other")}, {Trigger("source", "Keys")}); ASSERT_TRUE(scene);
	scene->SetSize({1280u, 900u}); Settle(scene); auto exclusion = Access::ExcludeJob(*scene);
	const auto stations = scene->SnapshotStations(); auto a = AddCompletedSourceChoiceTake(stations[0]); auto foreign = AddCompletedSourceChoiceTake(stations[1]); scene->CommitChanges();
	auto hud = Access::PrepareHud(*scene); LayoutHud(hud); const auto output = SourceChoiceOutputPoint(hud); ASSERT_TRUE(output);
	auto trigger = scene->AcceptedRigSnapshot()->Triggers.front().Instance; auto& workspace = Access::Workspace(*scene);
	Access::WhileSceneLocked(*scene, [&] { ASSERT_TRUE(trigger->BindNextOverdubSource(stations[0], a)); });
	actions::TouchAction touch; touch.Touch = actions::TouchAction::TOUCH_MOUSE; touch.Index = 0; touch.Position = *output;
	for (const auto modifiers : {base::Action::MODIFIER_SHIFT | base::Action::MODIFIER_CTRL, base::Action::MODIFIER_SHIFT | base::Action::MODIFIER_ALT})
	{
		touch.State = actions::TouchAction::TOUCH_DOWN; touch.Modifiers = static_cast<base::Action::Modifiers>(modifiers);
		scene->OnAction(touch); EXPECT_FALSE(workspace.OverdubSourceDragActive());
		scene->OnInputFocusLost(); touch.State = actions::TouchAction::TOUCH_UP; scene->OnAction(touch);
	}
	touch.State = actions::TouchAction::TOUCH_DOWN; touch.Modifiers = base::Action::MODIFIER_SHIFT; ASSERT_TRUE(scene->OnAction(touch).IsEaten);
	const auto point = Access::CanvasPoint(*scene); scene->SetHover3d(SourceChoicePickPath(foreign), base::Action::MODIFIER_SHIFT, point);
	EXPECT_EQ(nullptr, gui::WorkspaceTestAccess::OverdubHover(workspace));
	touch.State = actions::TouchAction::TOUCH_UP; touch.Position = point; EXPECT_TRUE(scene->OnAction(touch).IsEaten);
	Access::WhileSceneLocked(*scene, [&] { EXPECT_EQ(a, trigger->NextOverdubSource()); });
	touch.State = actions::TouchAction::TOUCH_DOWN; touch.Position = *output; ASSERT_TRUE(scene->OnAction(touch).IsEaten);
	ASSERT_TRUE(workspace.OverdubSourceDragActive());
	auto replacement = *scene->AcceptedRigSnapshot(); replacement.Revision += 1u;
	hud->SetRoutingConfig(2u, {}, replacement); LayoutHud(hud);
	actions::TouchMoveAction move; move.Touch = actions::TouchAction::TOUCH_MOUSE; move.MouseButtonsDown = 1u; move.Position = point;
	EXPECT_TRUE(scene->OnAction(move).IsEaten); EXPECT_FALSE(workspace.OverdubSourceDragActive());
	touch.State = actions::TouchAction::TOUCH_UP; touch.Position = point; EXPECT_TRUE(scene->OnAction(touch).IsEaten);
	Access::WhileSceneLocked(*scene, [&] { EXPECT_EQ(a, trigger->NextOverdubSource()); });
	EXPECT_FALSE(hud->HasCableDrag()); EXPECT_TRUE(trigger->GetTakes().empty());
	exclusion.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, MarqueeRectanglesUseNeighbourColumnsAndShortTakeBandsAtBothChildDepths)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Left"),Station("Middle"),Station("Right")},{}); ASSERT_TRUE(scene);
    scene->SetSize({1280u,900u}); Settle(scene); auto job=Access::ExcludeJob(*scene);
    const auto stations=scene->SnapshotStations();
    auto low=AddCompletedSourceChoiceTake(stations[1],true,true,true), high=AddCompletedSourceChoiceTake(stations[1]);
    scene->CommitChanges();
    for (std::size_t i=0u;i<stations.size();++i) stations[i]->SetModelPosition({(static_cast<float>(i)-1.0f)*600.0f,0,0});
    low->SetModelPosition({0,-100,0}); high->SetModelPosition({0,100,0});
    low->SetSize({160u,80u}); high->SetSize({160u,80u});
    Access::MarqueeCamera(*scene,false);
    const auto middle=engine::GroupTargetId{engine::GroupTargetKind::Station,stations[1]->Id(),{},{}};
    EXPECT_EQ((std::vector<engine::GroupTargetId>{middle}),Access::MarqueeAt(*scene,{639,449,641,451},base::DEPTH_STATION));
    EXPECT_TRUE(Access::MarqueeAt(*scene,{446,449,450,451},base::DEPTH_STATION).empty()); // Small neighbour gap.
    const auto left=Access::MarqueeAt(*scene,{100,449,101,451},base::DEPTH_STATION);
    ASSERT_EQ(1u,left.size()); EXPECT_EQ(stations[0]->Id(),left[0].StationId); // Outer column mirrors its only neighbour.
    const std::vector<engine::GroupTargetId> expected{{engine::GroupTargetKind::Take,stations[1]->Id(),low->Id(),{}}};
    for (const auto depth : {base::DEPTH_LOOPTAKE,base::DEPTH_LOOP})
    {
        EXPECT_EQ(expected,Access::MarqueeAt(*scene,{639,404,641,406},depth));
        EXPECT_TRUE(Access::MarqueeAt(*scene,{639,449,641,451},depth).empty()); // Between the two short take bands.
    }
    job.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, MarqueeCameraFacingBandsRemainTallInTopViewAndSingleStation)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Top")},{}); ASSERT_TRUE(scene);
    scene->SetSize({1280u,900u}); Settle(scene); auto job=Access::ExcludeJob(*scene);
    const auto station=scene->SnapshotStations().front(); const auto take=AddCompletedSourceChoiceTake(station);
    scene->CommitChanges(); station->SetModelPosition({0,0,0}); take->SetModelPosition({0,0,0}); take->SetSize({160u,80u});
    for (const bool top : {false,true})
    {
        Access::MarqueeCamera(*scene,top);
        EXPECT_EQ(1u,Access::MarqueeAt(*scene,{639,529,641,531},base::DEPTH_STATION).size());
        EXPECT_EQ(1u,Access::MarqueeAt(*scene,{639,459,641,461},base::DEPTH_LOOPTAKE).size());
        EXPECT_TRUE(Access::MarqueeAt(*scene,{639,479,641,481},base::DEPTH_LOOP).empty());
    }
    job.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, MiddleMarqueeRectanglesRestoreOnShrinkAndConsumeCanceledRelease)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Marquee")},{}); ASSERT_TRUE(scene);
    resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
    auto job=Access::ExcludeJob(*scene);
    auto station=scene->SnapshotStations().front(); auto take=AddCompletedSourceChoiceTake(station);
    scene->CommitChanges(); Access::SetDepth(*scene,engine::Scene::VIEW_STATION);
    scene->AdvanceUiAnimations();
    scene->SetHover3d({},base::Action::MODIFIER_NONE);
    actions::TouchAction press; press.Touch=actions::TouchAction::TOUCH_MOUSE; press.Index=1;
    press.Position={1050,40}; press.State=actions::TouchAction::TOUCH_DOWN; press.MouseButtonsDown=2u;
    Access::ExpectUncoveredRackPoint(*scene,press.Position);
    ASSERT_TRUE(Access::MarqueeAt(*scene,{1050,40,1051,41},base::DEPTH_STATION).empty());
    scene->OnAction(press);
    ASSERT_TRUE(Access::BackgroundOwned(*scene)); EXPECT_FALSE(station->RetainedMuted());
    actions::TouchMoveAction move; move.Touch=actions::TouchAction::TOUCH_MOUSE; move.MouseButtonsDown=2u; move.Position={400,800};
    for (unsigned int i=0u;i<1000u;++i) {
        move.Position=(i%2u) ? utils::Position2d{400,800} : press.Position+utils::Position2d{1,1};
        scene->OnAction(move);
    }
    EXPECT_FALSE(Access::DesiredMute(*scene,{engine::GroupTargetKind::Station,station->Id(),{},{}}));
    scene->AdvanceUiAnimations(); ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
    EXPECT_TRUE(station->RetainedMuted()); EXPECT_TRUE(take->IsMuted());
    move.Position=press.Position+utils::Position2d{1,1}; scene->OnAction(move); scene->AdvanceUiAnimations(); ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
    EXPECT_FALSE(station->RetainedMuted()); EXPECT_FALSE(take->IsMuted());
    move.Position={400,800}; scene->OnAction(move); scene->AdvanceUiAnimations(); ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
    ASSERT_TRUE(station->RetainedMuted());

    actions::KeyAction escape;
    escape.KeyChar = VK_ESCAPE;
    escape.KeyActionType = actions::KeyAction::KEY_DOWN;
    EXPECT_TRUE(scene->OnAction(escape).IsEaten);
    EXPECT_FALSE(Access::BackgroundOwned(*scene));
    ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
    EXPECT_FALSE(station->RetainedMuted());
    EXPECT_FALSE(take->IsMuted());

    auto release = press;
    release.State = actions::TouchAction::TOUCH_UP;
    release.MouseButtonsDown = 0u;
    release.Position = move.Position;
    EXPECT_TRUE(scene->OnAction(release).IsEaten); // No frame or movement between Esc and release.
    ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
    EXPECT_FALSE(station->RetainedMuted());
    EXPECT_FALSE(take->IsMuted());

    scene->OnAction(press);
    ASSERT_TRUE(Access::BackgroundOwned(*scene));
    scene->OnAction(move); scene->AdvanceUiAnimations(); ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
    ASSERT_TRUE(station->RetainedMuted());
    Access::MoveCameraAway(*scene); scene->AdvanceUiAnimations();
    ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_FALSE(station->RetainedMuted());
    scene->OnInputFocusLost();
    ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_FALSE(station->RetainedMuted());
    // A delayed middle release must not become global unmute after cancellation.
    take->SetGroupMutedAudio(true); press.State=actions::TouchAction::TOUCH_UP; press.MouseButtonsDown=0u;
    press.Position=move.Position; scene->OnAction(press); ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_TRUE(take->IsMuted());
    job.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, OutputHintLeavesWithNormalHudHoverAndFocus)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Keys"),Station("Other")},{Trigger("source","Keys")}); ASSERT_TRUE(scene);
    resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
    auto job=Access::ExcludeJob(*scene); scene->AdvanceUiAnimations();
    auto hud=Access::PrepareHud(*scene); Access::PrepareHudPresentation(*scene); const auto output=SourceChoiceOutputPoint(hud); ASSERT_TRUE(output);
    ASSERT_TRUE(hud->OverdubOutputAt(hud->GlobalToLocal(*output)));
    actions::TouchMoveAction move; move.Touch=actions::TouchAction::TOUCH_MOUSE; move.Position=*output;
    scene->OnAction(move); EXPECT_FALSE(hud->OverdubSourceFeedback().empty());
    const auto shownHint=hud->OverdubSourceFeedback();
    hud->ApplyExclusiveHoverPoint(hud->GlobalToLocal(*output)); EXPECT_EQ(shownHint,hud->OverdubSourceFeedback());
    move.Position=Access::CanvasPoint(*scene); scene->OnAction(move); EXPECT_TRUE(hud->OverdubSourceFeedback().empty());
    move.Position=*output; scene->OnAction(move); EXPECT_FALSE(hud->OverdubSourceFeedback().empty());
    scene->OnInputFocusLost(); EXPECT_TRUE(hud->OverdubSourceFeedback().empty()); job.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, RestoreWiringUsesCapturedMapOnlyAfterSuccessfulPublication)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    using Job = io::JamFile::KnobJob::Kind;
    auto scene = FreshScene({Station("Wiring")}, {});
    ASSERT_TRUE(scene);
    Settle(scene);
    auto job = Access::ExcludeJob(*scene);
    Access::SetSaveTiming(*scene);
    const ScopedMuteDirectory directory("jamma-wiring-save-");
    auto& bindings = Access::Wiring(*scene);
    bindings["offline"] = {Job::Trim};
    const auto captured = bindings;
    const auto saved = Access::SaveOffline(*scene, directory.Path.wstring(), job, [&] {
        bindings["offline"] = {Job::Send};
    });
    ASSERT_TRUE(saved.Success) << saved.Error;
    EXPECT_EQ(saved.Controls, captured);
    EXPECT_EQ(bindings.at("offline").Type, Job::Send);
    Access::RestoreWiring(*scene);
    EXPECT_EQ(bindings, captured);
    bindings.clear();
    job.unlock();
    std::promise<void> finish;
    ASSERT_TRUE(Access::StartDelayedSave(*scene, finish.get_future().share()));
    finish.set_value();
    ASSERT_TRUE(Access::WaitForSave(*scene));
    scene->PumpDeviceAndFileControls();
    Access::RestoreWiring(*scene);
    EXPECT_EQ(bindings, captured);
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ImmediateOfflineSaveAdoptsPendingManualIntentBeforeJamCapture)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Save mute")},{}); ASSERT_TRUE(scene);
    resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
    auto job=Access::ExcludeJob(*scene); Access::SetSaveTiming(*scene);
    auto station=scene->SnapshotStations().front(); auto take=AddCompletedSourceChoiceTake(station); scene->CommitChanges();
    Access::SetDepth(*scene,engine::Scene::VIEW_LOOPTAKE);
    const auto point=Access::CanvasPoint(*scene);
    scene->SetHover3d(SourceChoicePickPath(take),base::Action::MODIFIER_NONE,point);
    actions::TouchAction press; press.Touch=actions::TouchAction::TOUCH_MOUSE; press.Index=1;
    press.Position=point; press.State=actions::TouchAction::TOUCH_DOWN; press.MouseButtonsDown=2u;
    scene->OnAction(press); press.State=actions::TouchAction::TOUCH_UP; press.MouseButtonsDown=0u; scene->OnAction(press);
    ASSERT_TRUE(Access::DesiredMute(*scene,{engine::GroupTargetKind::Take,station->Id(),take->Id(),{}}));
    auto admitted=Access::BorrowMute(*scene); ASSERT_TRUE(admitted); ASSERT_EQ(1u,admitted->Takes.size()); EXPECT_EQ(take,admitted->Takes[0].Take); EXPECT_TRUE(admitted->Takes[0].Muted); admitted.reset();
    EXPECT_FALSE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED); // No callback has consumed the admitted intent.
    const ScopedMuteDirectory ownedDirectory("jamma-pending-mute-save-"); const auto& directory=ownedDirectory.Path;
    const auto saved=Access::SaveOffline(*scene,directory.wstring(),job); ASSERT_TRUE(saved.Success) << saved.Error;
    std::ifstream file(std::filesystem::path(saved.Path)); std::stringstream json; json<<file.rdbuf();
    auto jam=io::JamFile::FromStream(std::move(json)); ASSERT_TRUE(jam); ASSERT_EQ(1u,jam->Stations.size());
    ASSERT_EQ(1u,jam->Stations[0].LoopTakes.size());
    ASSERT_EQ(1u,jam->Stations[0].LoopTakes[0].Loops.size()); EXPECT_TRUE(jam->Stations[0].LoopTakes[0].Loops[0].Muted);
    job.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ManualUiSupersedesAlreadyBorrowedMuteAtActualHostAdoption)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Borrowed mute")},{}); ASSERT_TRUE(scene);
    resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
    auto job=Access::ExcludeJob(*scene); auto station=scene->SnapshotStations().front();
    auto take=AddCompletedSourceChoiceTake(station); scene->CommitChanges(); Access::SetDepth(*scene,engine::Scene::VIEW_LOOPTAKE);
    ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
    const auto point=Access::CanvasPoint(*scene);
    const auto click=[&] {
        scene->SetHover3d(SourceChoicePickPath(take),base::Action::MODIFIER_NONE,point);
        actions::TouchAction action; action.Touch=actions::TouchAction::TOUCH_MOUSE; action.Index=1;
        action.Position=point; action.State=actions::TouchAction::TOUCH_DOWN; action.MouseButtonsDown=2u; scene->OnAction(action);
        action.State=actions::TouchAction::TOUCH_UP; action.MouseButtonsDown=0u; scene->OnAction(action);
    };
    click(); auto borrowed=Access::BorrowMute(*scene); ASSERT_TRUE(borrowed);
    EXPECT_FALSE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
    click(); // Latest desired true toggles false even though raw is still false.
    auto newest=Access::BorrowMute(*scene); ASSERT_TRUE(newest); ASSERT_GT(newest->Version,borrowed->Version);
    EXPECT_FALSE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
    Access::AdoptBorrowedMute(*scene,borrowed.get()); EXPECT_TRUE(take->IsMuted());
    EXPECT_EQ(borrowed->Version,Access::MuteReceipt(*scene));
    ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_FALSE(take->IsMuted());
    EXPECT_EQ(newest->Version,Access::MuteReceipt(*scene));
    Access::AdoptBorrowedMute(*scene,borrowed.get()); EXPECT_FALSE(take->IsMuted());
    EXPECT_EQ(newest->Version,Access::MuteReceipt(*scene));
    borrowed.reset(); newest.reset(); job.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, MarqueeAllDepthsNormalizesMidiSiblingsAndPreservesRawBaseline)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    for (const auto depth : {engine::Scene::VIEW_STATION,engine::Scene::VIEW_LOOPTAKE,engine::Scene::VIEW_LOOP})
    {
        SCOPED_TRACE(depth);
        auto scene=FreshScene({Station("Depth marquee")},{}); ASSERT_TRUE(scene);
        resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
        auto job=Access::ExcludeJob(*scene); auto station=scene->SnapshotStations().front();
        auto take=AddCompletedSourceChoiceTake(station,true,true,true); scene->CommitChanges();
        ASSERT_EQ(2u,take->GetMidiLoops().size()); Access::SetDepth(*scene,depth); scene->AdvanceUiAnimations();
        scene->SetHover3d({},base::Action::MODIFIER_NONE);
        actions::TouchAction press; press.Touch=actions::TouchAction::TOUCH_MOUSE; press.Index=1; press.Position={1050,40};
        press.State=actions::TouchAction::TOUCH_DOWN; press.MouseButtonsDown=2u; scene->OnAction(press); ASSERT_TRUE(Access::BackgroundOwned(*scene));
        actions::TouchMoveAction move; move.Touch=actions::TouchAction::TOUCH_MOUSE; move.Position={400,800}; move.MouseButtonsDown=2u; scene->OnAction(move); scene->AdvanceUiAnimations();
        ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
        EXPECT_TRUE(take->IsMuted());
        if(depth==engine::Scene::VIEW_STATION) EXPECT_TRUE(station->RetainedMuted());
        else EXPECT_FALSE(station->RetainedMuted());
        // Take and loop depths share one band and mute every child in the owning take.
        EXPECT_TRUE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
        scene->OnInputFocusLost(); ASSERT_TRUE(Access::ApplyMuteBoundary(*scene));
        EXPECT_FALSE(take->IsMuted()); EXPECT_FALSE(station->RetainedMuted());
        job.unlock(); scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, OfflineSaveCommitsReleasedMarqueeButCancelsActivePreview)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    for(const bool commit : {false,true})
    {
        SCOPED_TRACE(commit);
        auto scene=FreshScene({Station("Marquee save")},{}); ASSERT_TRUE(scene);
        resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
        auto job=Access::ExcludeJob(*scene); Access::SetSaveTiming(*scene);
        auto station=scene->SnapshotStations().front(); auto take=AddCompletedSourceChoiceTake(station); scene->CommitChanges();
        Access::SetDepth(*scene,engine::Scene::VIEW_STATION); scene->AdvanceUiAnimations(); scene->SetHover3d({},base::Action::MODIFIER_NONE);
        actions::TouchAction press; press.Touch=actions::TouchAction::TOUCH_MOUSE; press.Index=1; press.Position={1050,40};
        press.State=actions::TouchAction::TOUCH_DOWN; press.MouseButtonsDown=2u; scene->OnAction(press); ASSERT_TRUE(Access::BackgroundOwned(*scene));
        actions::TouchMoveAction move; move.Touch=actions::TouchAction::TOUCH_MOUSE; move.Position={400,800}; move.MouseButtonsDown=2u; scene->OnAction(move); if (!commit) scene->AdvanceUiAnimations();
        if (!commit) ASSERT_TRUE(Access::DesiredMute(*scene,{engine::GroupTargetKind::Station,station->Id(),{},{}}));
        if(commit) { press.State=actions::TouchAction::TOUCH_UP; press.Position=move.Position; press.MouseButtonsDown=0u; scene->OnAction(press); }
        else { ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); ASSERT_TRUE(station->RetainedMuted()); }
        const ScopedMuteDirectory ownedDirectory("jamma-marquee-save-"); const auto& directory=ownedDirectory.Path;
        const auto saved=Access::SaveOffline(*scene,directory.wstring(),job); ASSERT_TRUE(saved.Success) << saved.Error;
        std::ifstream file(std::filesystem::path(saved.Path)); std::stringstream json; json<<file.rdbuf();
        auto jam=io::JamFile::FromStream(std::move(json)); ASSERT_TRUE(jam); ASSERT_EQ(1u,jam->Stations.size());
        EXPECT_EQ(commit,jam->Stations[0].Muted); EXPECT_EQ(commit,station->RetainedMuted());
        ASSERT_EQ(1u,jam->Stations[0].LoopTakes.size()); ASSERT_EQ(1u,jam->Stations[0].LoopTakes[0].Loops.size());
        EXPECT_EQ(commit,jam->Stations[0].LoopTakes[0].Loops[0].Muted);
        file.close(); job.unlock(); scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, MarqueeIncludesDisplayedRemoteAndEmptyStationWithoutSelectionMutation)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Empty marquee")},{}); ASSERT_TRUE(scene);
    resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
    auto job=Access::ExcludeJob(*scene); auto empty=scene->SnapshotStations().front(); ASSERT_TRUE(empty->GetLoopTakeSnapshot().empty());
    engine::StationParams params; params.Id="remote-marquee"; params.Size={160u,320u};
    auto remote=std::make_shared<engine::RemoteSelectionStation>(params,engine::Station::GetMixerParams(params.Size,audio::MergeMixBehaviourParams{}));
    auto remoteTake=AddCompletedSourceChoiceTake(remote); Access::AddStation(*scene,remote); scene->CommitChanges();
    Access::SetDepth(*scene,engine::Scene::VIEW_STATION); scene->AdvanceUiAnimations(); scene->SetHover3d({},base::Action::MODIFIER_NONE);
    actions::TouchAction press; press.Touch=actions::TouchAction::TOUCH_MOUSE; press.Index=1; press.Position={1050,40};
    press.State=actions::TouchAction::TOUCH_DOWN; press.MouseButtonsDown=2u; scene->OnAction(press); ASSERT_TRUE(Access::BackgroundOwned(*scene));
    actions::TouchMoveAction move; move.Touch=actions::TouchAction::TOUCH_MOUSE; move.Position={400,800}; move.MouseButtonsDown=2u; scene->OnAction(move); scene->AdvanceUiAnimations();
    ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_TRUE(empty->RetainedMuted()); EXPECT_TRUE(remote->RetainedMuted()); EXPECT_TRUE(remoteTake->IsMuted());
    EXPECT_FALSE(empty->IsSelected()); EXPECT_FALSE(remote->IsSelected()); EXPECT_FALSE(remoteTake->IsSelected());
    scene->OnInputFocusLost(); ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_FALSE(empty->RetainedMuted()); EXPECT_FALSE(remote->RetainedMuted());
    job.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, StationaryMarqueeLateReleaseCannotOverwriteCompetingMuteBeforePresentation)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Competing mute")},{}); ASSERT_TRUE(scene);
    resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
    auto job=Access::ExcludeJob(*scene); auto station=scene->SnapshotStations().front(); auto take=AddCompletedSourceChoiceTake(station); scene->CommitChanges();
    Access::SetDepth(*scene,engine::Scene::VIEW_STATION); scene->AdvanceUiAnimations();
    const utils::Position2d point{1050,40}; Access::ExpectUncoveredRackPoint(*scene,point);
    ASSERT_TRUE(Access::MarqueeAt(*scene,{1050,40,1051,41},base::DEPTH_STATION).empty()); scene->SetHover3d({},base::Action::MODIFIER_NONE);
    actions::TouchAction press; press.Touch=actions::TouchAction::TOUCH_MOUSE; press.Index=1; press.Position=point;
    press.State=actions::TouchAction::TOUCH_DOWN; press.MouseButtonsDown=2u; scene->OnAction(press); ASSERT_TRUE(Access::BackgroundOwned(*scene));
    ASSERT_TRUE(Access::GlobalMuteCommand(*scene,true)); auto newer=Access::BorrowMute(*scene); ASSERT_TRUE(newer);
    ASSERT_TRUE(Access::DesiredMute(*scene,{engine::GroupTargetKind::Take,station->Id(),take->Id(),{}}));
    EXPECT_FALSE(take->GetTweakState() & base::Tweakable::TWEAKSTATE_MUTED);
    // No presentation frame and no audio adoption occur between newer command and the old matching release.
    press.State=actions::TouchAction::TOUCH_UP; press.MouseButtonsDown=0u; EXPECT_TRUE(scene->OnAction(press).IsEaten);
    auto afterRelease=Access::BorrowMute(*scene); ASSERT_TRUE(afterRelease); EXPECT_EQ(newer->Version,afterRelease->Version);
    ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_TRUE(take->IsMuted()); EXPECT_EQ(newer->Version,Access::MuteReceipt(*scene));
    EXPECT_FALSE(Access::BackgroundOwned(*scene)); newer.reset(); afterRelease.reset(); job.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, UseMasterButtonAndShiftClickShareActualAdmissionAndApplyingIdentity)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto scene=FreshScene({Station("Master command")},{}); ASSERT_TRUE(scene);
    resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
    auto job=Access::ExcludeJob(*scene); auto station=scene->SnapshotStations().front();
    auto take=station->AddTake(); take->Record({0u},station->Name()); take->CommitChanges();
    const auto loop=take->GetLoops().front(); std::vector<float> samples(constants::MaxLoopFadeSamps+48000u,0.25f);
    base::AudioWriteRequest write; write.samples=samples.data(); write.numSamps=static_cast<unsigned int>(samples.size()); write.fadeNew=1.0f;
    loop->OnBlockWrite(write,0u); loop->EndWrite(write.numSamps,true); take->Play(constants::MaxLoopFadeSamps,48000u,0u); take->BeginCaptureAudioBoundary(0u,0u,0u);
    station->CommitChanges(); scene->CommitChanges(); ASSERT_TRUE(loop->CanEditAudioSource());
    Access::SetDepth(*scene,engine::Scene::VIEW_LOOPTAKE); const auto canvas=Access::CanvasPoint(*scene);
    scene->SetHover3d(SourceChoicePickPath(take),base::Action::MODIFIER_NONE,canvas);
    actions::TouchAction touch; touch.Touch=actions::TouchAction::TOUCH_MOUSE; touch.Index=0; touch.Position=canvas;
    touch.State=actions::TouchAction::TOUCH_DOWN; touch.MouseButtonsDown=1u; scene->OnAction(touch);
    touch.State=actions::TouchAction::TOUCH_UP; touch.MouseButtonsDown=0u; scene->OnAction(touch); ASSERT_TRUE(take->IsSelected());
    const auto button=Access::MasterButtonPoint(*scene);
    actions::TouchMoveAction move; move.Touch=actions::TouchAction::TOUCH_MOUSE; move.Position=button; scene->OnAction(move);
    touch.Position=button; touch.State=actions::TouchAction::TOUCH_DOWN; touch.MouseButtonsDown=1u; scene->OnAction(touch);
    touch.State=actions::TouchAction::TOUCH_UP; touch.MouseButtonsDown=0u; scene->OnAction(touch);
    ASSERT_TRUE(Access::MasterPending(*scene)); const auto version=Access::MasterVersion(*scene); ASSERT_GT(version,0u);
    unsigned int savePickers=0u; Access::PickDirectory(*scene,[&](const auto&) { ++savePickers; return std::wstring{}; });
    Access::Save(*scene); EXPECT_EQ(0u,savePickers); EXPECT_TRUE(Access::MasterPending(*scene));
    EXPECT_NE(std::string::npos,Access::MasterStatus(*scene).find("Applying"));
    // Same pending source through retained Shift-click does not publish another request.
    touch.Position=canvas; touch.Modifiers=base::Action::MODIFIER_SHIFT; touch.State=actions::TouchAction::TOUCH_DOWN; touch.MouseButtonsDown=1u;
    scene->SetHover3d(SourceChoicePickPath(take),base::Action::MODIFIER_SHIFT,canvas); EXPECT_TRUE(scene->OnAction(touch).IsEaten);
    EXPECT_EQ(version,Access::MasterVersion(*scene));
    touch.State=actions::TouchAction::TOUCH_UP; touch.MouseButtonsDown=0u; scene->OnAction(touch);
    Access::ActivateMaster(*scene); EXPECT_FALSE(Access::MasterPending(*scene));
    EXPECT_NE(std::string::npos,Access::MasterStatus(*scene).find("Current master"));
    touch.State=actions::TouchAction::TOUCH_DOWN; touch.MouseButtonsDown=1u; scene->OnAction(touch);
    EXPECT_EQ(version,Access::MasterVersion(*scene)); EXPECT_NE(std::string::npos,Access::MasterStatus(*scene).find("Already master"));
    touch.State=actions::TouchAction::TOUCH_UP; touch.MouseButtonsDown=0u; scene->OnAction(touch);
    // A failed new choice with an already accepted master must roll back before
    // generic activated-master discovery can send that old tempo as the new request.
    Access::ConnectMasterTiming(*scene); const auto sends=Access::MasterTempoSends(*scene);
    auto other=station->AddTake(); other->Record({},station->Name(),{0u},{""}); other->Play(0u,48000u,0u); other->BeginCaptureAudioBoundary(0u,0u,0u);
    station->CommitChanges(); scene->CommitChanges();
    scene->SetHover3d(SourceChoicePickPath(other),base::Action::MODIFIER_SHIFT,canvas);
    touch.State=actions::TouchAction::TOUCH_DOWN; touch.MouseButtonsDown=1u; ASSERT_TRUE(scene->OnAction(touch).IsEaten);
    ASSERT_TRUE(Access::MasterPending(*scene));
    touch.State=actions::TouchAction::TOUCH_UP; touch.MouseButtonsDown=0u; scene->OnAction(touch);
    other->CancelCapture();
    job.unlock(); Access::PumpMasterJob(*scene);
    EXPECT_FALSE(Access::MasterPending(*scene)); EXPECT_EQ(sends,Access::MasterTempoSends(*scene));
    EXPECT_EQ(ninjam::NinjamLocalTempoState::Following,Access::MasterFollowState(*scene));
    auto finalJob=Access::ExcludeJob(*scene);
    Access::SetDepth(*scene,engine::Scene::VIEW_LOOP);
    scene->SetHover3d(SourceChoicePickPath(take),base::Action::MODIFIER_SHIFT,canvas);
    touch.State=actions::TouchAction::TOUCH_DOWN; touch.MouseButtonsDown=1u; scene->OnAction(touch);
    ASSERT_TRUE(Access::MasterPending(*scene)); EXPECT_TRUE(Access::RequestResetDuringMaster(*scene));
    finalJob.unlock(); scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, ReopenedStationPrintUsesFinalMidiGridBeforeFirstEdit)
{
	using Access = engine::SourceLossIntegrationTestAccess;
	using Mode = io::JamFile::GlobalMidiQuantState;
	using Freeze = engine::FreezeOperation;
	using namespace test::station_midi;
	constexpr auto frames = 64u;
	constexpr auto period = 256u;
	for (const auto mode : {Mode::Off, Mode::Mixed, Mode::All})
	{
		SCOPED_TRACE(static_cast<int>(mode));
		ScopedMuteDirectory directory("frozen-midi-");
		auto bus = MakeStation("Keys");
		auto synth = AddPlugin(bus, L"test-only-synth.dll");
		synth->RenderRole = vst::RenderRole::Instrument;
		synth->RenderMidiImpulses = true;
		synth->Patch = 30u;
		for (unsigned int i = 0; i < 2; ++i)
		{
			io::NativeMidiSidecar::Stream notes;
			notes.LogicalLength = period;
			const auto onset = 45u + 128u * i;
			notes.Events = {{onset, 0x90, 60, 100}, {onset + 18u, 0x80, 60, 0}};
			const auto name = std::to_string(i) + ".jammidi";
			std::ofstream output(directory.Path / name, std::ios::binary);
			ASSERT_TRUE(io::NativeMidiSidecar::ToStream(notes, output));
			output.close();
			io::JamFile::LoopTake saved;
			saved.MidiPlayLength = period;
			saved.MidiQuantEnabled = true;
			saved.MidiQuantFraction = midi::MidiQuantisation::FractionIndex(midi::MidiQuantisationFraction::Whole);
			saved.MidiStreams.push_back({name, 0u, "test", period, 0u});
			if (i) saved.MidiStreams.front().MidiQuantEnabled = false;
			engine::LoopTakeParams params;
			params.Id = "keys-" + std::to_string(i);
			params.Size = {100u, 100u};
			const auto take = engine::LoopTake::FromFile(params, saved, directory.Path.wstring());
			ASSERT_TRUE(take);
			bus->AddTake(*take);
		}
		std::vector<std::shared_ptr<engine::Station>> session{bus};
		engine::Quantiser grid;
		grid.SetClock(std::make_shared<utils::Timer>());
		grid.ApplyTiming({frames, period, 4u, 120.f, 4u}, "printed keys");
		grid.SetMidiGrain(frames, "printed keys", session);
		grid.RestoreChosenMasterReference(engine::ChosenMasterReference{bus->Id(), "keys-0"}, "", session, 44100u);
		bus->SetGlobalMidiQuantState(mode);
		for (auto& job : bus->CommitChanges())
			if (auto receiver = job.Receiver.lock()) receiver->OnAction(job);
		Freeze operation;
		ASSERT_TRUE(operation.Start(session, {bus.get()}, Freeze::Action::Freeze));
		unsigned int position = 0u;
		for (; position < period * 12 && operation.Busy(); position += frames)
		{
			operation.Tick(session);
			RenderStationBlock(bus, position, frames);
		}
		ASSERT_TRUE(Freeze::Inspect({bus.get()}).Direct) << operation.Status();
		audio::AudioStreamParams format{};
		format.SampleRate = 44100u;
		format.NumOutputChannels = 2u;
		std::mutex mutex;
		ASSERT_TRUE(io::IoSessionExporter::ExportSessionToDirectory(session, {}, grid, mode, 0.0,
			{}, format, nullptr, mutex, nullptr, directory.Path.wstring()));
		std::ifstream input(directory.Path / "session.jam");
		std::stringstream text;
		text << input.rdbuf();
		const auto jam = io::JamFile::FromStream(std::move(text));
		ASSERT_TRUE(jam && jam->ChosenMaster);
		ASSERT_TRUE(io::FreezeFile::Present(jam->Stations.front().VstChain));
		std::vector<float> reference;
		for (unsigned int i = 0; i < period; i += frames)
		{
			auto block = RenderStationAudioBlock(bus, position + i, frames);
			reference.insert(reference.end(), block.begin(), block.end());
		}
		ASSERT_TRUE(std::ranges::any_of(reference, [](float sample) { return sample > 0.01f; }));

		auto rig = io::RigFile::FromStream(std::stringstream(io::RigFile::DefaultJson));
		ASSERT_TRUE(rig);
		rig->Triggers.clear();
		rig->User.Midi.Devices.clear();
		rig->User.Audio.SampleRate = format.SampleRate;
		auto loaded = engine::Scene::FromFile(engine::SceneParams({""}, {}, {640u, 480u}), *jam,
			*rig, directory.Path.wstring());
		ASSERT_TRUE(loaded);
		auto scene = *loaded;
		auto restored = scene->SnapshotStations().at(0);
		const auto rack = Freeze::StationChain(*restored);
		ASSERT_TRUE(rack && rack->Freeze().Frozen());
		ASSERT_NE(0u, rack->Freeze().Current()->ReopenedInputs.load());
		scene->CommitChanges();
		Access::PumpMasterJob(*scene);
		auto lock = Access::ExcludeJob(*scene);
		ASSERT_TRUE(Access::ChosenMaster(*scene));
		EXPECT_EQ("keys-0", Access::ChosenMaster(*scene)->TakeId);
		EXPECT_EQ(mode, Access::GlobalQuantisationState(*scene));
		EXPECT_EQ(static_cast<unsigned int>(mode), Access::DisplayedQuantisation(*scene));
		restored->SetupBuffers(frames);
		restored->SetNumDacChannels(2u);
		ASSERT_TRUE(restored->ReconfigureVstFormat(44100.f, frames));
		const auto takes = restored->GetLoopTakeSnapshot();
		ASSERT_EQ(2u, takes.size());
		for (unsigned int i = 0; i < takes.size(); ++i)
		{
			const auto& take = takes[i];
			const auto stream = take->GetMidiLoopSnapshot().at(0);
			const bool enabled = mode == Mode::All || (mode == Mode::Mixed && !i);
			EXPECT_EQ(mode != Mode::Off, take->ResolvedMidiQuantisation().Enabled);
			EXPECT_EQ(enabled, take->SnapshotMidiLoopQuantisation(stream).Enabled);
			EXPECT_EQ(frames, take->SnapshotMidiLoopQuantisation(stream).GrainSamps);
			EXPECT_EQ(i ? std::optional<bool>(false) : std::nullopt, stream->GetLoopQuantisationOverride().Enabled);
			test::MidiLoopCapturingOutputSink sink;
			take->ReadMidiBlock(0u, period, sink);
			auto on = std::ranges::find_if(sink.events, [](const auto& note) { return note.event.IsNoteOn(); });
			ASSERT_NE(sink.events.end(), on);
			EXPECT_EQ((enabled ? 64u : 45u) + 128u * i, (on->event.sampleOffset + take->MidiPlayIndex()) % period);
		}
		for (unsigned int start = 0; start < 2u * period; start += frames)
		{
			scene->CommitChanges();
			const auto block = RenderStationAudioBlock(restored, start, frames);
			ASSERT_TRUE(rack->Freeze().Frozen());
			for (unsigned int sample = 0; sample < frames; ++sample)
				EXPECT_NEAR(reference[(start + sample) % period], block[sample], 1e-5f);
		}
		EXPECT_TRUE(Freeze::Inspect({restored.get()}).Direct);
		// Backspace on the selected station acts on the print, not its sources.
		restored->Select();
		engine::PerformanceGroupController controller;
		actions::KeyAction key;
		key.KeyChar = VK_BACK;
		key.Modifiers = base::Action::MODIFIER_NONE;
		const auto toggle = [&] {
			key.KeyActionType = actions::KeyAction::KEY_DOWN;
			ASSERT_TRUE(controller.HandleKey(key, {restored}, engine::GroupTargetKind::Station,
				[](const auto& application) { application->ApplyAudio(); }));
			key.KeyActionType = actions::KeyAction::KEY_UP;
			ASSERT_TRUE(controller.ConsumeRelease(key));
		};
		toggle();
		EXPECT_TRUE(restored->RetainedMuted());
		EXPECT_FALSE(takes.front()->IsUserOrSourceMuted());
		for (const auto sample : RenderStationAudioBlock(restored, 2u * period, frames))
			EXPECT_FLOAT_EQ(0.f, sample);
		Freeze::CheckBeforeSave(*restored);
		ASSERT_TRUE(rack->Freeze().Frozen());
		EXPECT_FALSE(rack->Freeze().Current()->Invalidated.load());
		toggle();
		EXPECT_FALSE(restored->RetainedMuted());
		const auto resumed = RenderStationAudioBlock(restored, 2u * period + frames, frames);
		for (unsigned int sample = 0; sample < frames; ++sample)
			EXPECT_NEAR(reference[frames + sample], resumed[sample], 1e-5f);
		EXPECT_TRUE(rack->Freeze().Frozen());
		restored->DeSelect();
		// A dormant slot supplies routing and a print, but cannot supply an
		// instrument to REAPER. Capture must leave Jamma's playback intact.
		audio::AudioHost exportHost(io::UserConfig{});
		exportHost.InitialisePlaybackRate(1.0);
		const auto project = io::ProjectCapture::Capture({restored}, mutex, grid, exportHost,
			format.SampleRate, [] { return false; });
		ASSERT_EQ(1u, project.Stations.size());
		EXPECT_TRUE(project.Stations.front().Effects.empty());
		ASSERT_EQ(2u, project.Stations.front().Takes.size());
		EXPECT_TRUE(project.Stations.front().Takes.front().Leaves.at(0).Midi);
		EXPECT_TRUE(std::ranges::any_of(project.Omissions, [](const auto& warning) { return warning.contains("Freeze"); }));
		EXPECT_TRUE(std::ranges::any_of(project.Omissions, [](const auto& warning) { return warning.contains("MIDI may be silent"); }));
		const auto hasReturn = [](const auto& snapshot) {
			return std::ranges::any_of(snapshot.Omissions, [](const auto& warning) { return warning.contains("FX A"); });
		};
		EXPECT_FALSE(hasReturn(project));
		auto fx = std::make_shared<vst::VstChain>();
		fx->AddSlot(std::make_shared<RoutingStereoEffect>());
		ASSERT_TRUE(exportHost.Fx.Publish(fx, format.SampleRate, 128u));
		const auto originalSend = restored->FxSend.Value();
		restored->FxSend.Set(0.5f);
		const auto wet = io::ProjectCapture::Capture({restored}, mutex, grid, exportHost,
			format.SampleRate, [] { return false; });
		EXPECT_TRUE(hasReturn(wet));
		exportHost.Fx.Current()->Enabled = false;
		const auto bypassed = io::ProjectCapture::Capture({restored}, mutex, grid, exportHost,
			format.SampleRate, [] { return false; });
		EXPECT_FALSE(hasReturn(bypassed));
		restored->FxSend.Set(originalSend);
		EXPECT_TRUE(rack->Freeze().Frozen());
		ScopedMuteDirectory second("resaved-print-");
		ASSERT_TRUE(Access::Export(*scene, second.Path.wstring()));
		EXPECT_TRUE(std::ranges::any_of(std::filesystem::directory_iterator(second.Path),
			[](const auto& file) { return file.path().extension() == ".jamfreeze"; }));
		ASSERT_TRUE(takes.front()->Mute());
		RenderStationBlock(restored, 2u * period + 2u * frames, frames);
		EXPECT_TRUE(rack->Freeze().Current()->Invalidated.load());
		lock.unlock();
		scene->Shutdown();

		// No UI commit or intervening block may absorb the first genuine edit.
		if (mode == Mode::Mixed)
		{
			// Restoring an active template publishes its reservation before the takes commit.
			auto withTemplate = *jam;
			withTemplate.Stations.front().ActiveRack = io::JamFile::VstRackGroup{
				4u, {{"instrument.dll", false, {}, "active", true, true, "template"}}};
			auto fresh = engine::Scene::FromFile(engine::SceneParams({""}, {}, {640u, 480u}), withTemplate,
				*rig, directory.Path.wstring());
			ASSERT_TRUE(fresh);
			auto exclusive = Access::ExcludeJob(**fresh);
			auto edited = (*fresh)->SnapshotStations().at(0);
			const auto before = Freeze::StationChain(*edited);
			ASSERT_TRUE(before && before->Freeze().Frozen());
			ASSERT_TRUE(edited->LiveRacks().ActiveRackTemplate());
			ASSERT_NE(0u, before->Freeze().Current()->ReopenedInputs.load());
			Freeze::CheckBeforeSave(*edited);
			ASSERT_FALSE(before->Freeze().Current()->Invalidated.load());
			ASSERT_TRUE(edited->GetLoopTakes().front()->Mute());
			Freeze::CheckBeforeSave(*edited);
			EXPECT_TRUE(before->Freeze().Current()->Invalidated.load());
			exclusive.unlock();
			(*fresh)->Shutdown();
		}
	}
}

TEST_F(SceneRoutingIntegrationTest, RestoredChosenMasterAndOtherCompletedSourceRemainEligibleWithoutInferringInvalidReference)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    auto source=FreshScene({Station("Saved masters")},{}); ASSERT_TRUE(source); Settle(source);
    auto sourceJob=Access::ExcludeJob(*source); auto station=source->SnapshotStations().front();
    auto chosen=AddCompletedSourceChoiceTake(station); auto other=AddCompletedSourceChoiceTake(station); source->CommitChanges();
    ASSERT_EQ(engine::Quantiser::MasterOutcome::Applying,Access::AssignMaster(*source,chosen).Outcome); Access::ActivateMaster(*source);
    ASSERT_TRUE(Access::ChosenMaster(*source));
    const ScopedMuteDirectory directory("jamma-chosen-master-scene-");
    const auto saved=Access::SaveOffline(*source,directory.Path.wstring(),sourceJob); ASSERT_TRUE(saved.Success) << saved.Error;
    std::ifstream file(std::filesystem::path(saved.Path)); std::stringstream bytes; bytes<<file.rdbuf();
    const auto jam=io::JamFile::FromStream(std::move(bytes)); ASSERT_TRUE(jam); ASSERT_TRUE(jam->ChosenMaster); file.close();
    const auto rig=source->AcceptedRigSnapshot()->Rig; sourceJob.unlock(); source->Shutdown();
    for(const bool valid:{true,false})
    {
        SCOPED_TRACE(valid);
        auto manifest=*jam; if(!valid) manifest.ChosenMaster->TakeId="removed-take";
        engine::SceneParams params({""},{},{640u,480u});
        auto created=engine::Scene::FromFile(params,manifest,rig,directory.Path.wstring(),[](const io::RigFile&) { return true; }); ASSERT_TRUE(created);
        auto restored=*created;
        // Let the real job owner reconcile imported membership before any UI child commit.
        const auto before=Access::MasterClock(*restored); Access::PumpMasterJob(*restored);
        auto job=Access::ExcludeJob(*restored); const auto stations=restored->SnapshotStations(); ASSERT_EQ(1u,stations.size());
        const auto takes=stations[0]->GetLoopTakeSnapshot(); ASSERT_EQ(2u,takes.size());
        ASSERT_TRUE(takes[0]->GetLoops().empty()); ASSERT_TRUE(takes[0]->TimingMaterialForRestore().first);
        EXPECT_EQ(valid,Access::ChosenMaster(*restored).has_value());
        for(const auto& take:takes) take->CommitChanges();
        stations[0]->CommitChanges(); restored->CommitChanges();
        ASSERT_FALSE(takes[0]->GetLoops().empty());
        ASSERT_EQ(engine::LoopTake::STATE_INACTIVE,takes[0]->TakeState()); ASSERT_TRUE(takes[0]->HasCompletedTimingMaterial());
        EXPECT_EQ(before,Access::MasterClock(*restored));
        EXPECT_EQ(valid,Access::ChosenMaster(*restored).has_value());
        if(valid)
        {
            const auto version=Access::MasterVersion(*restored);
            EXPECT_EQ(engine::Quantiser::MasterOutcome::Unchanged,Access::AssignMaster(*restored,takes[0]).Outcome);
            EXPECT_EQ(version,Access::MasterVersion(*restored)); EXPECT_EQ(before,Access::MasterClock(*restored));
            ASSERT_EQ(engine::Quantiser::MasterOutcome::Applying,Access::AssignMaster(*restored,takes[1]).Outcome);
            Access::ActivateMaster(*restored); EXPECT_FALSE(Access::MasterPending(*restored));
            const auto accepted=Access::ChosenMaster(*restored); ASSERT_TRUE(accepted); EXPECT_EQ(takes[1]->Id(),accepted->TakeId);
        }
        else
        {
            EXPECT_FALSE(Access::ChosenMaster(*restored)); EXPECT_EQ(before,Access::MasterClock(*restored));
            const auto resaved=Access::SaveOffline(*restored,directory.Path.wstring(),job); ASSERT_TRUE(resaved.Success) << resaved.Error;
            std::ifstream again(std::filesystem::path(resaved.Path)); std::stringstream contents; contents<<again.rdbuf();
            const auto unknown=io::JamFile::FromStream(std::move(contents)); ASSERT_TRUE(unknown); EXPECT_FALSE(unknown->ChosenMaster); EXPECT_TRUE(unknown->MasterAudioLoopId.empty());
        }
        job.unlock(); restored->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, ResetRestoresSavedSendsAndOnlyRemovesGlobalRacksWithVsts)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    for (const bool removeVsts : {false, true})
    {
        auto scene = FreshScene({Station("Keys")}, {});
        ASSERT_TRUE(scene);
        Settle(scene);
        auto job = Access::ExcludeJob(*scene);
        const auto station = scene->SnapshotStations().front();
        auto& host = Access::Program(*scene);
        auto& fx = host.Fx;
        auto& controls = Access::Performance(*scene);
        auto& binding = fx.Configuration.Controls["aux"];
        binding.Type = io::JamFile::KnobJob::Kind::Send;
        binding.MonitorFallback = true;
        controls.BeginSession();
        fx.Configuration.Controls.clear();
        station->FxSend.SeedAfterDrain(0.25f);
        fx.MonitorSend.SeedAfterDrain(0.5f);
        station->FxSend.Set(1.f);
        fx.MonitorSend.Set(0.f);
        fx.Configuration.Slots.resize(1);
        host.Master.Configuration.Slots.resize(1);
        AddCompletedSourceChoiceTake(station);
        scene->CommitChanges();
        ExecuteReset(scene, removeVsts, job);
        EXPECT_EQ(station->FxSend.Value(), 0.25f);
        EXPECT_EQ(fx.MonitorSend.Value(), 0.5f);
        EXPECT_TRUE(fx.Configuration.Controls.at("aux").MonitorFallback);
        EXPECT_EQ(fx.Configuration.Slots.empty(), removeVsts);
        EXPECT_EQ(host.Master.Configuration.Slots.empty(), removeVsts);
        job.unlock();
        scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, BothResetModesCancelActualShiftSourceCaptureAndConsumeLateReleaseWithoutRebinding)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    for(const bool removeVsts:{false,true})
    {
        SCOPED_TRACE(removeVsts);
        auto scene=FreshScene({Station("Keys")},{Trigger("source","Keys")}); ASSERT_TRUE(scene);
        resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
        auto job=Access::ExcludeJob(*scene); auto station=scene->SnapshotStations().front();
        auto a=AddCompletedSourceChoiceTake(station),b=AddCompletedSourceChoiceTake(station,true,false); scene->CommitChanges();
        auto trigger=scene->AcceptedRigSnapshot()->Triggers.front().Instance;
        Access::WhileSceneLocked(*scene,[&] { ASSERT_TRUE(trigger->BindNextOverdubSource(station,a)); });
        auto hud=Access::PrepareHud(*scene); LayoutHud(hud); const auto output=SourceChoiceOutputPoint(hud); ASSERT_TRUE(output);
        auto& workspace=Access::Workspace(*scene);
        actions::TouchAction touch; touch.Touch=actions::TouchAction::TOUCH_MOUSE; touch.Index=0; touch.Position=*output;
        touch.Modifiers=base::Action::MODIFIER_SHIFT; touch.MouseButtonsDown=1u; touch.State=actions::TouchAction::TOUCH_DOWN;
        ASSERT_TRUE(window.OnAction(touch).IsEaten); ASSERT_TRUE(workspace.OverdubSourceDragActive());
        const auto point=Access::CanvasPoint(*scene); scene->SetHover3d(SourceChoicePickPath(b),base::Action::MODIFIER_SHIFT,point);
        ASSERT_EQ(b,gui::WorkspaceTestAccess::OverdubHover(workspace)); ASSERT_FALSE(gui::WorkspaceTestAccess::OverdubPreview(workspace,{station}).empty());
        ExecuteReset(scene,removeVsts,job); ASSERT_TRUE(Access::ControlIdle(*scene));
        EXPECT_FALSE(workspace.OverdubSourceDragActive()); EXPECT_FALSE(hud->HasCableDrag()); EXPECT_FALSE(gui::WorkspaceTestAccess::HasCapture(workspace));
        EXPECT_TRUE(gui::WorkspaceTestAccess::OverdubPreview(workspace,{station}).empty()); EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
        Access::WhileSceneLocked(*scene,[&] { EXPECT_FALSE(trigger->HasExplicitNextOverdubSource()); EXPECT_EQ(nullptr,trigger->NextOverdubSource()); });
        auto fresh=AddCompletedSourceChoiceTake(station,true,false); scene->CommitChanges();
        touch.Position=point; touch.Modifiers=base::Action::MODIFIER_NONE; touch.MouseButtonsDown=0u; touch.State=actions::TouchAction::TOUCH_UP;
        window.PressPath=SourceChoicePickPath(fresh); EXPECT_TRUE(window.OnAction(touch).IsEaten);
        EXPECT_FALSE(trigger->HasExplicitNextOverdubSource()); EXPECT_TRUE(trigger->GetTakes().empty()); EXPECT_EQ(0ul,Access::ClockLength(*scene));
        scene->AdvanceUiAnimations(); // Normal frame consumes the reset input-reset request before a fresh gesture.
        touch.Position=*output; touch.Modifiers=base::Action::MODIFIER_SHIFT; touch.MouseButtonsDown=1u; touch.State=actions::TouchAction::TOUCH_DOWN;
        ASSERT_TRUE(window.OnAction(touch).IsEaten); ASSERT_TRUE(workspace.OverdubSourceDragActive()); scene->OnInputFocusLost();
        job.unlock(); scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, BothResetModesAbandonAppliedMarqueeAndQueuedRestoreWithoutConsumingFutureMute)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    for(const bool removeVsts:{false,true})
    {
        SCOPED_TRACE(removeVsts);
        auto scene=FreshScene({Station("Marquee reset")},{}); ASSERT_TRUE(scene);
        resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
        auto job=Access::ExcludeJob(*scene); auto station=scene->SnapshotStations().front(); auto discarded=AddCompletedSourceChoiceTake(station); scene->CommitChanges();
        Access::SetDepth(*scene,engine::Scene::VIEW_STATION); scene->AdvanceUiAnimations(); scene->SetHover3d({},base::Action::MODIFIER_NONE);
        actions::TouchAction press; press.Touch=actions::TouchAction::TOUCH_MOUSE; press.Index=1; press.Position={1050,40}; press.MouseButtonsDown=2u; press.State=actions::TouchAction::TOUCH_DOWN;
        Access::ExpectUncoveredRackPoint(*scene,press.Position); ASSERT_TRUE(Access::MarqueeAt(*scene,{1050,40,1051,41},base::DEPTH_STATION).empty());
        scene->OnAction(press); ASSERT_TRUE(Access::BackgroundOwned(*scene));
        actions::TouchMoveAction move; move.Touch=actions::TouchAction::TOUCH_MOUSE; move.MouseButtonsDown=2u; move.Position={400,800}; scene->OnAction(move); scene->AdvanceUiAnimations();
        ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); ASSERT_TRUE(station->RetainedMuted()); auto applied=Access::BorrowMute(*scene); ASSERT_TRUE(applied);
        move.Position=press.Position+utils::Position2d{1,1}; scene->OnAction(move); scene->AdvanceUiAnimations(); auto queuedRestore=Access::BorrowMute(*scene); ASSERT_TRUE(queuedRestore); ASSERT_GT(queuedRestore->Version,applied->Version);
        ASSERT_TRUE(Access::MarqueeActive(*scene)); ASSERT_TRUE(station->RetainedMuted()); // Restore is queued, not yet audible.
        ExecuteReset(scene,removeVsts,job); EXPECT_FALSE(Access::MarqueeActive(*scene)); EXPECT_FALSE(Access::BackgroundOwned(*scene));
        EXPECT_FALSE(station->RetainedMuted()); EXPECT_FALSE(Access::BorrowMute(*scene)); EXPECT_TRUE(station->GetLoopTakeSnapshot().empty());
        auto fresh=AddCompletedSourceChoiceTake(station); scene->CommitChanges(); ASSERT_TRUE(Access::GlobalMuteCommand(*scene,true));
        auto newer=Access::BorrowMute(*scene); ASSERT_TRUE(newer); ASSERT_GT(newer->Version,queuedRestore->Version);
        press.State=actions::TouchAction::TOUCH_UP; press.MouseButtonsDown=0u; EXPECT_TRUE(scene->OnAction(press).IsEaten);
        ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_TRUE(fresh->IsMuted()); EXPECT_EQ(newer->Version,Access::MuteReceipt(*scene)); EXPECT_FALSE(station->RetainedMuted());
        scene->OnInputFocusLost(); EXPECT_FALSE(Access::MarqueeActive(*scene)); EXPECT_TRUE(fresh->IsMuted());
        applied.reset(); queuedRestore.reset(); newer.reset();
        scene->AdvanceUiAnimations(); // After old-UP checks, resume fresh input through normal reset presentation.
        press.State=actions::TouchAction::TOUCH_DOWN; press.MouseButtonsDown=2u; scene->SetHover3d({},base::Action::MODIFIER_NONE); scene->OnAction(press);
        ASSERT_TRUE(Access::BackgroundOwned(*scene)); ASSERT_TRUE(Access::MarqueeActive(*scene));
        press.State=actions::TouchAction::TOUCH_UP; press.MouseButtonsDown=0u; scene->OnAction(press);
        ASSERT_TRUE(Access::ApplyMuteBoundary(*scene)); EXPECT_FALSE(fresh->IsMuted());
        job.unlock(); scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, BothResetModesInvalidatePreparedAndActivatedBeforeReceiptMasterWithArmedSource)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    for(const bool removeVsts:{false,true}) for(const bool activated:{false,true})
    {
        SCOPED_TRACE(removeVsts);
        SCOPED_TRACE(activated);
        auto scene=FreshScene({Station("Master reset")},{Trigger("source","Master reset")}); ASSERT_TRUE(scene);
        resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
        auto job=Access::ExcludeJob(*scene); auto station=scene->SnapshotStations().front(); auto target=AddCompletedSourceChoiceTake(station,true,false); scene->CommitChanges();
        auto trigger=scene->AcceptedRigSnapshot()->Triggers.front().Instance;
        Access::WhileSceneLocked(*scene,[&] { ASSERT_TRUE(trigger->BindNextOverdubSource(station,target)); });
        Access::SetDepth(*scene,engine::Scene::VIEW_LOOPTAKE); const auto point=Access::CanvasPoint(*scene);
        scene->SetHover3d(SourceChoicePickPath(target),base::Action::MODIFIER_SHIFT,point);
        actions::TouchAction touch; touch.Touch=actions::TouchAction::TOUCH_MOUSE; touch.Index=0; touch.Position=point;
        touch.Modifiers=base::Action::MODIFIER_SHIFT; touch.MouseButtonsDown=1u; touch.State=actions::TouchAction::TOUCH_DOWN;
        ASSERT_TRUE(scene->OnAction(touch).IsEaten); ASSERT_TRUE(Access::MasterPending(*scene));
        const auto version=Access::MasterVersion(*scene); ASSERT_GT(version,0u); Access::PrepareMasterOnly(*scene);
        if(activated) { Access::ActivateMasterAudioOnly(*scene); ASSERT_EQ(version,Access::ActivatedMasterVersion(*scene)); }
        else ASSERT_LT(Access::ActivatedMasterVersion(*scene),version);
        ASSERT_TRUE(Access::MasterPending(*scene)); // Owner receipt has not run, even when audio activation won.
        ExecuteReset(scene,removeVsts,job); ASSERT_TRUE(Access::ControlIdle(*scene));
        EXPECT_FALSE(Access::MasterPending(*scene)); EXPECT_FALSE(Access::ChosenMaster(*scene)); EXPECT_EQ(0ul,Access::ClockLength(*scene));
        EXPECT_TRUE(station->GetLoopTakeSnapshot().empty()); EXPECT_FALSE(trigger->HasExplicitNextOverdubSource()); EXPECT_TRUE(trigger->GetTakes().empty());
        Access::ActivateMasterAudioOnly(*scene); // Actual next boundary cannot adopt the old prepared target after drain.
        EXPECT_EQ(0ul,Access::ClockLength(*scene)); EXPECT_FALSE(Access::ChosenMaster(*scene));
        touch.State=actions::TouchAction::TOUCH_UP; touch.MouseButtonsDown=0u; touch.Modifiers=base::Action::MODIFIER_NONE; scene->OnAction(touch);
        EXPECT_EQ(0ul,Access::ClockLength(*scene));
        EXPECT_EQ(engine::Quantiser::MasterOutcome::Rejected,Access::AssignMaster(*scene,target).Outcome); // Externally pinned discarded source is no member.
        auto fresh=AddCompletedSourceChoiceTake(station,true,false); scene->CommitChanges();
        ASSERT_EQ(engine::Quantiser::MasterOutcome::Applying,Access::AssignMaster(*scene,fresh).Outcome); EXPECT_GT(Access::MasterVersion(*scene),version);
        Access::ActivateMaster(*scene); ASSERT_TRUE(Access::ChosenMaster(*scene)); EXPECT_EQ(fresh->Id(),Access::ChosenMaster(*scene)->TakeId);
        job.unlock(); scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, BothResetModesCancelActualAltEdgePreviewAndDropUndoPinsBeforeLateInput)
{
    using Access=engine::SourceLossIntegrationTestAccess;
    for(const bool removeVsts:{false,true})
    {
        SCOPED_TRACE(removeVsts);
        auto scene=FreshScene({Station("Edge reset")},{}); ASSERT_TRUE(scene);
        resources::ResourceLib resources; engine::PressPickWindow window(*scene,resources); window.Resize({1280u,900u}); Settle(scene);
        auto job=Access::ExcludeJob(*scene); auto station=scene->SnapshotStations().front(); station->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed);
        auto take=station->AddTake(); take->SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState::Mixed); take->Record({},station->Name(),{0u},{"source"}); take->Play(0u,100u,0u);
        auto grid=take->ResolvedMidiQuantisation(); grid.Enabled=true; grid.GrainSamps=10u; grid.Fraction=midi::MidiQuantisationFraction::Whole; take->SetMidiQuantisation(grid);
        auto loop=take->GetMidiLoops().front(); const std::array events{midi::MidiEvent::MakeNoteOn(40u,0u,60u,80u),midi::MidiEvent::MakeNoteOff(60u,0u,60u)};
        loop->ReplaceRecordedEvents(events.data(),events.size(),100u); ASSERT_TRUE(loop->SetQuantisation(take->ResolvedMidiQuantisation(),take->MidiQuantisationTransportStartSamps()));
        scene->CommitChanges(); ASSERT_TRUE(loop->UpdateModelFromEvents(100u,true)); take->Select();
        auto& editor=Access::Editor(*scene); ASSERT_TRUE(editor.Open(take,nullptr,loop)); Access::AdvanceEditor(*scene); ASSERT_TRUE(editor.IsReady()); loop->Model()->SetEditorPitchRange(48,24);
        const auto edge=midi::LoopGridEditorTestAccess::MidiPoint(editor,0.60,60),drag=midi::LoopGridEditorTestAccess::MidiPoint(editor,0.67,60); ASSERT_TRUE(edge); ASSERT_TRUE(drag);
        ASSERT_TRUE(midi::LoopGridEditorTestAccess::HasMidiEdgeAt(editor,*edge)); Access::ExpectUncoveredRackPoint(*scene,*edge);
        auto calls=std::make_shared<unsigned int>(0u); auto undo=std::make_shared<ResetPinnedTakeUndo>(take,calls); std::weak_ptr<ResetPinnedTakeUndo> weakUndo=undo;
        Access::Workspace(*scene).Undo().Add(undo); undo.reset(); const auto revision=loop->Revision();
        actions::KeyAction alt; alt.KeyChar=VK_MENU; alt.KeyActionType=actions::KeyAction::KEY_DOWN; alt.Modifiers=base::Action::MODIFIER_ALT; scene->OnAction(alt);
        actions::TouchAction touch; touch.Touch=actions::TouchAction::TOUCH_MOUSE; touch.Index=0; touch.Position=*edge; touch.Modifiers=base::Action::MODIFIER_ALT;
        touch.MouseButtonsDown=1u; touch.State=actions::TouchAction::TOUCH_DOWN; ASSERT_TRUE(scene->OnAction(touch).IsEaten); ASSERT_TRUE(editor.OwnsPointer());
        actions::TouchMoveAction move; move.Touch=actions::TouchAction::TOUCH_MOUSE; move.MouseButtonsDown=1u; move.Modifiers=base::Action::MODIFIER_ALT; move.Position=*drag; scene->OnAction(move); editor.Tick(0.05f);
        ASSERT_TRUE(editor.OwnsPointer()); EXPECT_EQ(revision,loop->Revision());
        ExecuteReset(scene,removeVsts,job); ASSERT_TRUE(Access::ControlIdle(*scene));
        EXPECT_FALSE(editor.IsEngaged()); EXPECT_FALSE(editor.OwnsPointer()); EXPECT_EQ(0u,midi::LoopGridEditorTestAccess::RevisionCursorCount(editor)); EXPECT_TRUE(weakUndo.expired());
        EXPECT_TRUE(station->GetLoopTakeSnapshot().empty()); EXPECT_FALSE(Access::Workspace(*scene).Undo().Undo()); EXPECT_FALSE(Access::Workspace(*scene).Undo().Redo()); EXPECT_EQ(0u,*calls);
        touch.Position=*drag; touch.State=actions::TouchAction::TOUCH_UP; touch.MouseButtonsDown=0u; scene->OnAction(touch);
        alt.KeyActionType=actions::KeyAction::KEY_UP; alt.Modifiers=base::Action::MODIFIER_NONE; scene->OnAction(alt);
        EXPECT_EQ(revision,loop->Revision()); midi::MidiLoop::EditState accepted; ASSERT_TRUE(loop->SnapshotForEdit(accepted));
        ASSERT_EQ(2u,accepted.EventCount); EXPECT_EQ(40u,accepted.Events[0].sampleOffset); EXPECT_EQ(60u,accepted.Events[1].sampleOffset);
        auto fresh=AddCompletedSourceChoiceTake(station,true,false); fresh->Select(); scene->CommitChanges();
        ASSERT_TRUE(editor.Open(fresh,nullptr,fresh->GetMidiLoops().front())); EXPECT_EQ(1u,midi::LoopGridEditorTestAccess::RevisionCursorCount(editor));
        editor.Close(); job.unlock(); scene->Shutdown();
    }
}

TEST_F(SceneRoutingIntegrationTest, ChildRackEscapeCancelsSlotMoveThroughSceneKeyboardDispatch)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("Child racks")}, {});
    ASSERT_TRUE(scene);
    Settle(scene);
    auto job = Access::ExcludeJob(*scene);
    const auto station = scene->SnapshotStations().front();
    const auto take = AddCompletedSourceChoiceTake(station);
    scene->CommitChanges();
    const auto rack = take->GetGuiRack();
    const auto view = rack->VstRack();
    ASSERT_TRUE(view);
    // Keep the real hierarchy-owned view in a deterministic visible viewport.
    rack->SetPosition(rack->Position() + utils::Position2d{300,700} - rack->GlobalPosition());
    rack->SetVisible(true);
    view->SetVisible(true);
    view->SetViewport({1200u,1000u});
    for (const auto scope : {vst::RackMove::Scope::Take, vst::RackMove::Scope::Loop})
    {
        SCOPED_TRACE(static_cast<int>(scope));
        gui::GuiVstRack::Model model;
        model.OwnerScope = scope;
        model.OwnerId = scope == vst::RackMove::Scope::Take ? take->Id() : take->GetLoops().front()->Id();
        model.Revision = 1u;
        model.Editable = true;
        model.TotalSlots = 2u;
        for (const auto* identity : {"first", "second"})
        {
            gui::GuiVstRack::Slot slot;
            slot.Value.Identity = identity;
            model.Slots.push_back(std::move(slot));
        }
        std::vector<gui::GuiVstRack::Command> commands;
        view->Update(model, [&](auto command) { commands.push_back(std::move(command)); });
        view->Layout(100u,0,{0,0},{20u,20u});
        const auto point = [&](std::size_t index) {
            return view->SlotButton(index)->GlobalPosition() - view->GlobalPosition() + utils::Position2d{40,18};
        };
        actions::TouchAction touch;
        touch.Touch = actions::TouchAction::TOUCH_MOUSE;
        touch.Index = 0;
        actions::TouchMoveAction motion;
        motion.Touch = touch.Touch;
        motion.Index = touch.Index;
        motion.MouseButtonsDown = 1u;
        const auto begin = [&] {
            touch.State = actions::TouchAction::TOUCH_DOWN;
            touch.Position = point(0u);
            EXPECT_TRUE(view->OnAction(touch).IsEaten);
            EXPECT_TRUE(view->HasSlotMove());
            motion.Position = point(1u);
            view->OnAction(motion);
        };
        begin();
        actions::KeyAction escape;
        escape.KeyChar = VK_ESCAPE;
        escape.KeyActionType = actions::KeyAction::KEY_DOWN;
        EXPECT_TRUE(scene->OnAction(escape).IsEaten);
        EXPECT_FALSE(view->HasSlotMove());
        escape.KeyActionType = actions::KeyAction::KEY_UP;
        EXPECT_TRUE(scene->OnAction(escape).IsEaten);
        touch.State = actions::TouchAction::TOUCH_UP;
        touch.Position = point(1u);
        view->OnAction(touch);
        EXPECT_TRUE(commands.empty());
        // Cancellation consumes only the old release; the next gesture remains usable.
        begin();
        touch.State = actions::TouchAction::TOUCH_UP;
        touch.Position = point(1u);
        view->OnAction(touch);
        ASSERT_EQ(1u, commands.size());
        EXPECT_EQ(gui::GuiVstRack::Command::Kind::Move, commands.front().Operation);
        EXPECT_EQ(scope, commands.front().Move.OwnerScope);
        EXPECT_EQ(0u, commands.front().Move.Source);
        EXPECT_EQ(1u, commands.front().Move.Target);
    }
    job.unlock();
    scene->Shutdown();
}

TEST_F(SceneRoutingIntegrationTest, RemoteMidiGridUsesAcceptedGeometryWhileNewerAuthorityWaits)
{
    using Access = engine::SourceLossIntegrationTestAccess;
    auto scene = FreshScene({Station("grid-admission")}, {});
    ASSERT_TRUE(scene);
    const auto station = scene->SnapshotStations().front();
    const auto take = station->AddTake(); station->CommitChanges();
    const auto commitGrid = [&](unsigned long interval, std::int64_t origin) {
        // Accepted geometry is consumed by the UI commit, not the job idle pump.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        do
        {
            scene->CommitChanges();
            const auto grid = take->ResolvedMidiQuantisation();
            if (grid.RemoteIntervalSamps == interval && grid.RemoteOriginSamps == origin) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (std::chrono::steady_clock::now() < deadline);
    };
    Access::RemoteGrid(*scene, {96000u, 4u, 0u, 120.0f, 1u}, 1234);
    ninjam::NinjamTimingUpdate update;
    ninjam::NinjamDesiredTransportState desired;
    desired.Version = 100u; desired.Generation = 100u; desired.SessionEpoch = 10u; desired.FollowRevision = 100u;
    desired.Intent = ninjam::NinjamDesiredTimingIntent::Replacement;
    desired.LocalFollowPolicy = ninjam::NinjamLocalFollowPolicy::ContinuousSync;
    desired.SourceMasterIntervalLengthSamps = 384000u;
    desired.RemoteMasterIntervalLengthSamps = 384000u;
    desired.RemoteGridStepSamps = 24000u;
    desired.BeatsPerInterval = 16u; desired.TempoBpm = 120.0f; desired.HasRemoteTiming = true;
    desired.GridOriginSamps = 5678;
    desired.HasRemotePhaseDeviceSample = true;
    update.DesiredTransport = desired;
    update.RemoteGrid = ninjam::NinjamRemoteGridPublication{{384000u, 16u, 0u, 120.0f, 10u}, 5678, false};
    auto unaccepted = update;
    unaccepted.DesiredTransport->Version = 98u; unaccepted.DesiredTransport->Generation = 98u;
    unaccepted.DesiredTransport->FollowRevision = 98u;
    Access::StageRemoteGrid(*scene, unaccepted);
    commitGrid(96000u, 1234);
    EXPECT_EQ(96000u, take->ResolvedMidiQuantisation().RemoteIntervalSamps);
    EXPECT_EQ(1234, take->ResolvedMidiQuantisation().RemoteOriginSamps);

    // An intermediate accepted version publishes its own grid, never the newer desired geometry.
    auto stale = desired; stale.Version = 99u; stale.Generation = 99u; stale.FollowRevision = 99u;
    stale.SourceMasterIntervalLengthSamps = 192000u; stale.RemoteMasterIntervalLengthSamps = 192000u;
    stale.BeatsPerInterval = 8u; stale.GridOriginSamps = 2345;
    ASSERT_TRUE(Access::AcceptRemoteGrid(*scene, stale));
    Access::StageRemoteGrid(*scene, update);
    commitGrid(192000u, 2345);
    EXPECT_EQ(192000u, take->ResolvedMidiQuantisation().RemoteIntervalSamps);
    EXPECT_EQ(2345, take->ResolvedMidiQuantisation().RemoteOriginSamps);
    ASSERT_TRUE(Access::AcceptRemoteGrid(*scene, desired));
    // A phase-only successor waiting for admission cannot fence out accepted geometry.
    auto phase = desired; phase.Version = 101u; phase.Generation = 101u;
    phase.Intent = ninjam::NinjamDesiredTimingIntent::PhaseDiscipline;
    ninjam::NinjamTimingUpdate phaseUpdate; phaseUpdate.DesiredTransport = phase;
    Access::StageRemoteGrid(*scene, phaseUpdate);
    Access::DeferRemoteGridBoundary(*scene);
    commitGrid(384000u, 5678);
    EXPECT_EQ(384000u, take->ResolvedMidiQuantisation().RemoteIntervalSamps);
    EXPECT_EQ(5678, take->ResolvedMidiQuantisation().RemoteOriginSamps);

    ninjam::NinjamTimingUpdate detach;
    desired.Version = 102u; desired.Generation = 102u; desired.FollowRevision = 102u;
    desired.Intent = ninjam::NinjamDesiredTimingIntent::NoSync;
    desired.LocalFollowPolicy = ninjam::NinjamLocalFollowPolicy::NoSync;
    desired.HasRemoteTiming = false; detach.DesiredTransport = desired;
    Access::StageRemoteGrid(*scene, detach);
    commitGrid(384000u, 5678);
    EXPECT_TRUE(take->ResolvedMidiQuantisation().HasRemoteGrid());
    ASSERT_TRUE(Access::AcceptRemoteGrid(*scene, desired));
    commitGrid(0u, 0);
    EXPECT_FALSE(take->ResolvedMidiQuantisation().HasRemoteGrid());
}
