#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <windows.h>
#include "../actions/ActionResult.h"
#include "../actions/KeyAction.h"
#include "../audio/AudioStreamParams.h"
#include "../base/LoggingConfig.h"
#include "../io/SerialDevice.h"
#include "../engine/RigTriggerInputGate.h"
#include "../midi/MidiDevice.h"
#include "../midi/MidiClockAnchor.h"
#include "../midi/MidiEvent.h"
#include "../midi/MidiQueue.h"
#include "ArpInput.h"
#include "PerformanceKnobs.h"
#include "../midi/MidiTimestampMapper.h"
#include "../io/TriggerBindingLearn.h"
#include <map>

namespace io
{
	struct UserConfig;
}

namespace vst
{
	class IVstPlugin;
}

namespace engine
{
	class LoopTake;
	class Station;
	class Trigger;
	class ManualTriggerRouting;
	struct RigSnapshot;
}

namespace midi
{
	class MidiLoop;


	class MidiRouter
	{
	public:
		// UI/job callers serialize these with Scene's existing mutex. No audio reader.
		PerformanceKnobs Knobs;
		void WiringShortcut(bool restore, const vst::IVstPlugin* editor = nullptr);
		void RequestTriggerLearn(io::TriggerBindingLearn::Request request);
		void EndTriggerLearn();
		std::shared_ptr<const io::TriggerBindingLearn::Observation> TriggerLearnObservation() const;
		void ObserveTriggerLearnKey(unsigned int key);
		void RestoreKnobs(const KnobProfile& profile, std::uint64_t rigRevision = 0) { Knobs.RestoreProfile(profile, rigRevision); _PublishKnobLookup(); }
	private:
		void _ArmTriggerLearn();
		void _PublishKnobLookup();
		bool _capturingControl = false;
		void _PumpKnobs();
		std::atomic<std::shared_ptr<const KnobProfile>> _reserved;
		std::uint64_t _knobLifecycle = 0, _lastMovement = 0;
		void _ObserveTriggerLearn(io::RigFile::Binding binding, std::optional<unsigned int> physical = {});
		bool _TriggerLearnArmed() const;
		std::optional<io::TriggerBindingLearn::Request> _triggerLearnRequest;
		mutable std::shared_ptr<const io::TriggerBindingLearn::Observation> _triggerLearnObservation;
		std::int64_t _triggerLearnStartMicros = 0;
		std::uint64_t _serialEnqueueSequence = 0u, _triggerLearnSerialWatermark = 0u;
		std::map<std::pair<std::string, unsigned int>, bool> _serialLearnStates;
		std::atomic<std::uint64_t> _triggerLearnLifecycle{0u}; // Lifecycle writer; UI/job compare only.
		std::uint64_t _triggerLearnGeneration = 0u;
		std::uint64_t _serialLearnStateGeneration = 0u;
	public:
		struct LiveMidiIngressEvent
		{
			MidiEvent Event;
			std::uint64_t RigRevision = 0u;
			std::uint32_t RoutingGeneration = 0u;
			std::uint32_t Sequence = 0u;
			std::uint64_t Drops = 0;
		};

		struct LiveMidiRecipient
		{
			std::shared_ptr<engine::Station> Station;
		};

		struct LiveMidiRoutingSnapshot
		{
			std::uint32_t Generation = 0u;
			std::vector<std::vector<LiveMidiRecipient>> RecipientsByDeviceSlot;
		};

		using ArpPorts = std::vector<std::pair<std::string, std::shared_ptr<ArpInput>>>;
		ArpPorts TeachingInputs() const;
		// Presentation may observe admission without becoming the job producer.
		// Physical dispatch still calls TryAcceptJob for each batch.
		bool ArpGateOpen(std::uint64_t revision) const noexcept
		{
			return revision != engine::RigTriggerInputGate::NoRevision &&
				_rigTriggerInputGate.OpenRevision() == revision && !_rigTriggerInputGate.IsClosedForever();
		}
		bool ArpBlocked() const { return Knobs.Wiring() || IsAutomationRecordHeld() || _TriggerLearnArmed(); }
		MidiRouter() = default;
		~MidiRouter() { CloseMidi(); CloseSerial(); }

		MidiRouter(const MidiRouter&) = delete;
		MidiRouter& operator=(const MidiRouter&) = delete;

		MidiConnectionResult InitMidi(const io::UserConfig& cfg,
			const base::LoggingConfig& loggingConfig,
			midi::MidiClockAnchor& midiClockAnchor,
			unsigned int actualSampleRate,
			const MidiInputInventory* inventory = nullptr,
			bool generatedRig = false, bool forceReconcile = false);
		void CloseMidi();
		// Off callback, caller excludes Scene job/UI writers before suspension.
		void SuspendMidiDispatch();
		void ResumeMidiDispatch();
		void SetManualTriggerRouting(engine::ManualTriggerRouting& routing) noexcept { _manualRouting = &routing; }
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
		void InitSerial(const io::UserConfig& cfg);
		void CloseSerial();
		// Off-callback lifecycle read: callers serialize against Init/CloseSerial
		// through Scene lifecycle ownership. CloseSerial joins readers and clears devices.
		std::vector<std::string> ConnectedSerialDeviceIds() const;

		void PumpMidi(const std::vector<std::shared_ptr<engine::Station>>& stations,
			std::uint64_t globalSampleNow,
			const io::UserConfig& userConfig,
			const audio::AudioStreamParams& audioParams) noexcept;

		void PumpSerial(const io::UserConfig& userConfig,
			const audio::AudioStreamParams& audioParams) noexcept;

		actions::ActionResult HandleAutomationKey(const actions::KeyAction& action,
			const std::vector<std::shared_ptr<engine::Station>>& stations,
			const std::vector<unsigned char>& hoverPath,
			const std::shared_ptr<engine::LoopTake>& hoveredTake);
		actions::ActionResult HandleChannelOverrideKey(const actions::KeyAction& action,
			const std::vector<std::shared_ptr<engine::Station>>& stations);

		void StepChannelOverrideUp() noexcept;
		void StepChannelOverrideDown() noexcept;
		void ResetChannelOverride() noexcept;
		void SetForcedChannelOverride(std::uint8_t forcedChannelOverride,
			const std::vector<std::shared_ptr<engine::Station>>& stations) noexcept;
		std::uint8_t ForcedChannelOverride() const noexcept;
		std::optional<std::uint8_t> ForcedLiveCaptureChannel() const noexcept;
		static std::uint8_t RewriteIncomingChannel(std::uint8_t status, std::uint8_t forcedChannelOverride) noexcept;

		// Keep the raw ingress event available for trigger matching while deriving
		// the separately routed station/live event.
		static midi::MidiEvent DeriveStationEvent(const midi::MidiEvent& rawEvent,
			std::uint8_t forcedChannelOverride) noexcept;
		static bool IsCurrentRigIngressRevision(std::uint64_t eventRevision,
			std::uint64_t publishedRevision) noexcept
		{
			return eventRevision != 0u && eventRevision == publishedRevision;
		}

		static bool IsAutomationRecordHeld() noexcept;

		// --- Editor-driven automation feedback suppression ---
		// Per (plugin, parameter) cool-down published by the non-RT MIDI pump and
		// read by the audio-thread automation player. While suppressed, recorded
		// automation playback skips that one parameter so a live editor drag is not
		// fought by its own freshly recorded curve. Deadlines live in the audio
		// sample domain so the audio thread never reads a wall clock.

		// Cool-down window after the last editor-origin change, in milliseconds.
		static constexpr double AutomationSuppressionCooldownMs = 800.0;

		// Audio thread: true while (plugin, paramIdx) is within its cool-down at
		// blockStartSample. Real-time safe: bounded flat scan, no locks/allocation,
		// no wall-clock read.
		static bool IsParameterSuppressed(const vst::IVstPlugin* plugin,
			unsigned int paramIdx,
			std::uint32_t blockStartSample) noexcept;

		// Non-RT: refresh (or claim) the suppression entry for (plugin, paramIdx)
		// with an absolute sample-domain expiry. nowSample lets stale entries be
		// reclaimed.
		static void RefreshAutomationSuppression(const vst::IVstPlugin* plugin,
			unsigned int paramIdx,
			std::uint32_t nowSample,
			std::uint32_t expirySample) noexcept;

	private:
        friend class MidiRouterCaptureTestAccess;
		friend class engine::SourceLossIntegrationTestAccess;
		static constexpr std::uint8_t UnresolvedMidiDeviceSlot = 0xffu;
		static constexpr std::size_t MaxLiveMidiEventsPerDispatchPass = 1024u;
		static constexpr std::uint64_t LiveInputConfigChannelMask = 0xffu;
		static constexpr std::uint64_t LiveInputConfigAffectsLiveBit = 1ull << 8u;
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
			"Live MIDI ingress configuration must remain lock-free");

		struct MidiInputEndpoint
		{
			std::uint8_t DeviceSlot = 0u;
			// Immutable registry ID assigned before endpoint publication. Init/Close
			// own lifecycle; job/live/UI readers share the published endpoint lifetime.
			std::string ConfiguredName;
			unsigned int SampleRate = 0u;
			std::shared_ptr<ArpInput> Arp = std::make_shared<ArpInput>();
			std::unique_ptr<midi::MidiDevice> Device;
			struct RigMidiIngressEvent
			{
				MidiEvent Event;
				std::uint64_t RigRevision = 0u;
				std::int64_t EventSteadyMicros = 0;
				std::int64_t CallbackArrivalMicros = 0;
				double DriverDeltaSeconds = 0.0;
				MidiTimestampSource TimestampSource = MidiTimestampSource::InitialArrival;
				std::uint32_t RoutingGeneration = 0u;
				std::uint8_t EffectiveStationChannel = 0u;
				bool ReleaseOnly = false;
			};
			KnobPort Controls;
			std::uint64_t LastKnobDrop = 0;
			midi::MidiQueue<1024, RigMidiIngressEvent> Ingress;
			midi::MidiQueue<1024, LiveMidiIngressEvent> LiveIngress;
			MidiClockAnchorSnapshot LastClockAnchor;
			MidiClockAnchor* ClockAnchor = nullptr;
			// Callback owned; lifecycle resets only with backend ingress drained.
			std::int64_t MinimumClockAnchorMicros = 0;
			MidiDriverTimestampMapper TimestampMapper;
			std::uint64_t LastMappedSample = 0u;
			std::uint32_t NextLiveSequence = 0u;
			std::uint64_t LastDroppedCount = 0u;
			std::uint64_t LastLiveDrops = 0u; // Dispatcher only.
			std::atomic<float> PendingActivityPeak{ 0.0f };
		};

		struct LiveMidiDispatchNotification
		{
			std::atomic<std::uint64_t> InputConfig{ 0u };
			std::atomic<std::uint64_t> RigRevision{ 0u };
			// Lifecycle writer increments for device reconciliation or a writer suspension;
			// backend callback stamps and job reader rejects delayed actions.
			std::atomic<std::uint32_t> RigIngressGeneration{ 1u };
			HANDLE WorkEvent = nullptr;
		};

		struct MidiTriggerRoute
		{
			std::string DeviceName;
			std::uint8_t DeviceSlot = UnresolvedMidiDeviceSlot;
			std::shared_ptr<engine::Trigger> Trigger;
			std::optional<std::uint16_t> CaptureDeviceIndex;
		};

		struct PublishedRigInputDispatch
		{
			std::uint64_t Revision = 0u;
			std::uint64_t FirstContinuousMidiRevision = 0u;
			std::shared_ptr<const engine::RigSnapshot> Snapshot;
			std::vector<MidiTriggerRoute> MidiTriggers;
			LiveMidiRoutingSnapshot LiveMidi;

			bool AcceptsPhysicalMidi(std::uint64_t revision) const noexcept
			{
				return revision != 0u && revision >= FirstContinuousMidiRevision && revision <= Revision;
			}
		};

		struct SerialIngressEvent
		{
			io::SerialTriggerEvent Event;
			std::uint64_t RigRevision = 0u;
			std::uint64_t Sequence = 0u;
			std::int64_t EventTimeUsec = 0;
		};

		void _DispatchMidiTriggerEvent(const MidiInputEndpoint& endpoint,
			const midi::MidiEvent& event, unsigned int physicalChannel, std::uint8_t effectiveStationChannel,
			std::int64_t eventSteadyMicros,
			const io::UserConfig& userConfig,
			const audio::AudioStreamParams& audioParams,
			const std::shared_ptr<const PublishedRigInputDispatch>& routes, bool lost, bool releaseOnly);
		std::pair<std::shared_ptr<engine::Station>, std::shared_ptr<midi::MidiLoop>> _ResolveAutomationTarget(
			const std::vector<std::shared_ptr<engine::Station>>& stations,
			const std::vector<unsigned char>& hoverPath,
			const std::shared_ptr<engine::LoopTake>& hoveredTake) const;
		void _StartLiveMidiDispatcher();
		void _StopLiveMidiDispatcher(bool releaseResources = true);
		void _LiveMidiDispatchLoop() noexcept;
		void _DispatchAvailableLiveMidi() noexcept;
		void _ReleaseHeldLiveMidi() noexcept;
		void _CloseMidi();
		void _PublishRigInputDispatch(std::shared_ptr<const engine::RigSnapshot> snapshot,
			bool allowReorderContinuity = false);
		void _PublishEmptyRigInputDispatch();
		void _PublishLiveMidiInputConfig(std::uint32_t generation,
			std::uint8_t forcedChannelOverride,
			bool channelOverrideLive) noexcept;
		static std::uint64_t _PackLiveMidiInputConfig(std::uint32_t generation,
			std::uint8_t forcedChannelOverride,
			bool channelOverrideLive) noexcept;
		static std::uint32_t _LiveMidiConfigGeneration(std::uint64_t config) noexcept;
		static std::uint8_t _LiveMidiConfigForcedChannel(std::uint64_t config) noexcept;
		static bool _LiveMidiConfigAffectsLive(std::uint64_t config) noexcept;

		// Non-RT: poll vst::_lastTouchedParam for a fresh editor-origin parameter
		// change and, while automation record is held, record it into the owning
		// station's last recorded MIDI loop (auto-creating/reusing a lane) and
		// refresh that parameter's playback suppression. Called once per pump.
		void _ConsumeEditorAutomation(const std::vector<std::shared_ptr<engine::Station>>& stations,
			std::uint64_t globalSampleNow,
			const audio::AudioStreamParams& audioParams) noexcept;
		void _ResetEditorTouchStates() noexcept;

		std::atomic<std::shared_ptr<const std::vector<std::shared_ptr<MidiInputEndpoint>>>> _midiInputs;
		// Publish empty before worker teardown, then retire snapshots on the coordinator side.
		engine::ManualTriggerRouting* _manualRouting = nullptr;
		std::vector<std::string> _serialActiveEndpoints;
		std::vector<std::string> _serialDroppedEndpoints;
		std::atomic<std::shared_ptr<const PublishedRigInputDispatch>> _rigInputDispatch;
		// UI device lifecycle and job rig publication share this off-callback lock.
		std::mutex _rigInputPublicationMutex;
		std::shared_ptr<const engine::RigSnapshot> _retainedRigInputSnapshot;
		engine::RigTriggerInputGate _rigTriggerInputGate;
		std::shared_ptr<LiveMidiDispatchNotification> _liveMidiDispatchNotification;
		std::thread _liveMidiDispatchThread;
		HANDLE _liveMidiStopEvent = nullptr;
		std::uint32_t _nextLiveMidiRoutingGeneration = 0u;
		// Lifecycle/UI and reconciliation job access only under publication mutex.
		// The worker is joined before endpoint slots or route topology are changed.
		bool _midiDispatchSuspended = false;
		MidiConnectionResult _lastMidiConnectionResult;
		std::vector<io::UserConfig::MidiSettings> _lastMidiDesired;
		unsigned int _lastMidiSampleRate = 0u;
		bool _loggingVerbose = false;
		std::vector<std::unique_ptr<io::SerialDevice>> _serialDevices;
		midi::MidiQueue<256, SerialIngressEvent> _serialIngress;
		std::mutex _serialIngressMutex;
		std::uint64_t _lastSerialDropCount = 0u;
		std::atomic<std::uint8_t> _selectedLaneIndex{ 0u };
		std::atomic<std::uint8_t> _forcedInputChannelOverride{ 0u };
		std::atomic<bool> _channelOverrideTriggers{ false };
		std::atomic<bool> _channelOverrideLive{ true };
		bool _automationRecordKeyHeld = false;
		bool _channelOverridePageUpHeld = false;
		bool _channelOverridePageDownHeld = false;
		static std::atomic<bool> _automationRecordHeld;

		// Highest editor-origin sequence already consumed by _ConsumeEditorAutomation.
		// Touched only on the (single) MIDI pump thread.
		std::uint64_t _lastEditorAutomationSeq = 0u;

		// Per-(plugin, param) state for active editor-touch cooldown windows. Each
		// real VST editor change writes one bounded overwrite window and refreshes
		// suppression once; idle pump ticks only age out stale sessions.
		//
		// Lifecycle:
		//  • _ResetEditorTouchStates() clears all states (called on Insert press).
		//  • First VST touch after reset: freshDrag → state activated and a hold window written.
		//  • Subsequent touches in the same record session: state stays active and writes a fresh window.
		//  • No new touch for > cooldown samples: state expires.
		//  • Next VST touch after expiry: freshDrag again → new cooldown session.
		struct EditorTouchState
		{
			bool Active = false;
			const vst::IVstPlugin* Plugin = nullptr;
			unsigned int ParamIndex = 0u;
			std::uint32_t LastTouchSample = 0u;
			std::weak_ptr<midi::MidiLoop> Loop;
		};
		static constexpr std::size_t MaxEditorTouchStates = 16u;
		std::array<EditorTouchState, MaxEditorTouchStates> _editorTouchStates{};

		// Fixed-capacity per-parameter suppression table. Written on the non-RT MIDI
		// pump thread, read on the audio thread; each field is independently atomic
		// and a momentarily stale read is harmless (best-effort cool-down).
		struct AutomationSuppressionSlot
		{
			std::atomic<const vst::IVstPlugin*> Plugin{ nullptr };
			std::atomic<unsigned int>           ParamIndex{ 0u };
			std::atomic<std::uint32_t>          ExpirySample{ 0u };
		};
		static constexpr std::size_t MaxAutomationSuppressions = 64u;
		static std::array<AutomationSuppressionSlot, MaxAutomationSuppressions> _automationSuppressions;
		static std::atomic<std::uint8_t> _automationSuppressionCount;
	};
}
