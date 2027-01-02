#pragma once

#include <memory>
#include <mutex>
#include <atomic>
#include <functional>
#include <windows.h>
#include "../io/UserConfig.h"
#include "../io/SerialDevice.h"
#include "../midi/MidiRouter.h"
#include "../midi/MidiClockAnchor.h"
#include "../engine/Station.h"
#include "../engine/RigSnapshot.h"

namespace io
{
	class IoInputSubsystem
	{
	public:
		auto TeachingInputs() const { return _midiRouter.TeachingInputs(); }
		bool ArpGateOpen(std::uint64_t revision) const { return _midiRouter.ArpGateOpen(revision); }
		bool ArpBlocked() const { return _midiRouter.ArpBlocked(); }
		midi::PerformanceKnobs& Knobs() noexcept { return _midiRouter.Knobs; }
		void WiringShortcut(bool restore, const vst::IVstPlugin* editor = nullptr) { _midiRouter.WiringShortcut(restore, editor); }
		void RequestTriggerLearn(TriggerBindingLearn::Request request) { _midiRouter.RequestTriggerLearn(request); }
		void EndTriggerLearn() { _midiRouter.EndTriggerLearn(); }
		std::shared_ptr<const TriggerBindingLearn::Observation> TriggerLearnObservation() const { return _midiRouter.TriggerLearnObservation(); }
		void ObserveTriggerLearnKey(unsigned int key) { _midiRouter.ObserveTriggerLearnKey(key); }
		void RestoreKnobs(const midi::KnobProfile& profile, std::uint64_t rigRevision = 0) { _midiRouter.RestoreKnobs(profile, rigRevision); }
		IoInputSubsystem(io::UserConfig userConfig, io::LoggingConfig loggingConfig);
		~IoInputSubsystem();
		midi::MidiInputInventory InventoryMidiInputs();

		midi::MidiConnectionResult Init(midi::MidiClockAnchor& midiClockAnchor,
			unsigned int actualSampleRate, const midi::MidiInputInventory* inventory = nullptr,
			bool generatedRig = false);
		midi::MidiConnectionResult RefreshMidi(midi::MidiClockAnchor& midiClockAnchor,
			unsigned int actualSampleRate, const midi::MidiInputInventory& inventory, bool forceRetry = false);
		midi::MidiConnectionResult ReconcileMidi(const std::vector<UserConfig::MidiSettings>& desired,
			midi::MidiClockAnchor& midiClockAnchor, unsigned int actualSampleRate,
			const midi::MidiInputInventory& inventory);
		void SuspendMidiDispatch();
		void ResumeMidiDispatch();
		void SetLogging(io::LoggingConfig loggingConfig) noexcept;
		void Close();
		void CloseMidi();
		// Off-callback; use under the same Scene lifecycle serialization as Init/Close.
		std::vector<std::string> ConnectedSerialDeviceIds() const;
		void SetManualTriggerRouting(engine::ManualTriggerRouting& routing) noexcept { _midiRouter.SetManualTriggerRouting(routing); }
		void PublishRigInputDispatch(std::shared_ptr<const engine::RigSnapshot> snapshot);
		void PublishEmptyRigInputDispatch();
		bool OpenRigTriggerInput(std::uint64_t revision) noexcept;
		bool RequestCloseRigTriggerInputFromUi(std::uint64_t revision) noexcept;
		std::uint64_t AcknowledgeRigTriggerInputCloseFromJob() noexcept;
		bool RigTriggerInputReadyForAudioBoundary(std::uint64_t revision) const noexcept;
		bool TryAcceptUiRigTriggerInput(std::uint64_t revision) const noexcept;
		void CloseRigTriggerInputForever() noexcept;
		bool RigTriggerInputReadyForShutdown() const noexcept;
		float ConsumeMidiInputPeak(const std::string& deviceName) noexcept;
		bool InitGlobalKeyCapture();
		bool HasGlobalKeyCapture() const noexcept { return _ownsGlobalKeyHook; }
		void CloseGlobalKeyCapture();
		void ObserveAuditionKey(const actions::KeyAction& action) noexcept;
		bool PumpGlobalKeyCapture(actions::KeyAction& action) noexcept;

		void PumpMidi(const std::vector<std::shared_ptr<engine::Station>>& stations,
			std::uint64_t audioSampleCounter,
			const audio::AudioStreamParams& streamParams,
			std::mutex& audioMutex);

		void PumpSerial(const audio::AudioStreamParams& streamParams, std::mutex& audioMutex);

		actions::ActionResult HandleAutomationKey(const actions::KeyAction& action,
			const std::vector<std::shared_ptr<engine::Station>>& stations,
			const std::vector<unsigned char>& hoverPath,
			const std::shared_ptr<engine::LoopTake>& hoveredTake);
		actions::ActionResult HandleChannelOverrideKey(const actions::KeyAction& action,
			const std::vector<std::shared_ptr<engine::Station>>& stations);
		void SetForcedChannelOverride(std::uint8_t forcedChannelOverride,
			const std::vector<std::shared_ptr<engine::Station>>& stations) noexcept;
		std::uint8_t ForcedChannelOverride() const noexcept;
		std::optional<std::uint8_t> ForcedLiveCaptureChannel() const noexcept;

	private:
		friend class engine::SourceLossIntegrationTestAccess;
		static LRESULT CALLBACK _LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) noexcept;
		static HHOOK _globalKeyHook;
		bool _ownsGlobalKeyHook = false;
		static constexpr unsigned GlobalKeys[] = { VK_INSERT, VK_PRIOR, VK_NEXT, VK_F11, VK_F12 };
		inline static std::atomic<bool> _globalDown[std::size(GlobalKeys)]{};
		bool _lastDispatchedDown[std::size(GlobalKeys)]{};

		io::UserConfig _userConfig;
		io::LoggingConfig _loggingConfig;
		midi::MidiRouter _midiRouter;
		midi::MidiInputEnumerator _midiEnumerator;
	};
}
