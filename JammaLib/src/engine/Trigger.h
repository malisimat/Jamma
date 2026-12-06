#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include <optional>
#include "ActionSender.h"
#include "Tickable.h"
#include "../utils/Timer.h"
#include "../midi/MidiEvent.h"
#include "../midi/MidiQueue.h"
#include "../actions/KeyAction.h"
#include "../actions/TriggerAction.h"
#include "../actions/ActionResult.h"
#include "../actions/DelayedAction.h"
#include "../audio/AudioMixer.h"
#include "../base/BounceWriter.h"
#include "../base/TriggerPunchTarget.h"
#include "../io/RigFile.h"

namespace engine
{
	class Station;
	class LoopTake;
	struct TriggerTake
	{
		enum SourceType
		{
			SOURCE_ADC,
			SOURCE_LOOPTAKE,
			SOURCE_STATION
		};
		SourceType SourceType;
		std::string SourceTakeId;
		std::string TargetTakeId;
		std::shared_ptr<base::ActionReceiver> Receiver;
	};

	enum TriggerSource
	{
		TRIGGER_NOTSET,
		TRIGGER_KEY,
		TRIGGER_MIDI,
		TRIGGER_SERIAL
	};

	enum TriggerInputDomain : std::uint8_t { TRIGGER_INPUT_UI, TRIGGER_INPUT_JOB };
	enum TriggerControl : std::uint8_t { TRIGGER_CONTROL_ACTIVATE, TRIGGER_CONTROL_DITCH };
	enum TriggerEdge : std::uint8_t { TRIGGER_EDGE_DOWN, TRIGGER_EDGE_UP, TRIGGER_EDGE_CANCEL };

	// Prepared by the input owner. Audio alone writes gesture state until it
	// publishes completion; a control fence can retire the remaining records.
	struct ManualTriggerGesture
	{
		std::uint64_t Id = 0u;
		std::uint64_t DitchEpoch = 0u;
		std::uint64_t DitchToken = 0u;
		std::int64_t PressTimeUsec = 0;
		std::optional<std::int64_t> PreviousReleaseUsec;
		std::uint64_t InputGeneration = 0u;
		bool IsHeld = false;
		std::atomic<bool> Finished{false};
	};

	struct TriggerInputEdge
	{
		std::uint64_t RigRevision = 0u;
		std::uint16_t BindingIndex = 0u;
		TriggerControl Control = TRIGGER_CONTROL_ACTIVATE;
		TriggerEdge Edge = TRIGGER_EDGE_UP;
		std::int64_t EventTimeUsec = 0;
		std::optional<std::uint32_t> MidiSample;
		std::uint64_t InputGeneration = 0u;
		std::optional<actions::TriggerAction::MidiCaptureSource> CaptureMidiSource;
		std::uint64_t ManualSequence = 0u;
		std::uint64_t ManualGeneration = 0u;
		ManualTriggerGesture* Gesture = nullptr;
		const std::atomic<std::uint64_t>* CommittedSequence = nullptr;
	};

	class TriggerBinding
	{
	public:
		TriggerBinding() :
			TriggerSource(TRIGGER_NOTSET),
			Value(0),
			State(0),
			Device()
		{
		}

		TriggerBinding(TriggerSource source,
			unsigned int value,
			unsigned int state,
			std::string device = "") :
			TriggerSource(source),
			Value(value),
			State(state),
			Device(std::move(device))
		{
		}

	public:
		bool Test(TriggerSource source,
			unsigned int value,
			unsigned int state,
			const std::string& device = "") const
		{
			if ((TRIGGER_NOTSET != TriggerSource) &&
				(source == TriggerSource) &&
				(value == Value) &&
				(state == State) &&
				(Device.empty() || (Device == device)))
				return true;

			return false;
		}

		bool operator==(const TriggerBinding& other) const {
			if (TriggerSource != other.TriggerSource)
				return false;

			if (Value != other.Value)
				return false;

			if (State != other.State)
				return false;

			return Device == other.Device;
		}

	public:
		TriggerSource TriggerSource;
		unsigned int Value;
		unsigned int State;
		std::string Device;
	};

	class DualBinding
	{
	public:
		enum TestResult
		{
			MATCH_NONE,
			MATCH_DOWN,
			MATCH_RELEASE
		};

	public:
		DualBinding() :
			_isDown(false)
		{
		};
		DualBinding(TriggerBinding downBinding,
			TriggerBinding releaseBinding) :
			_isDown(false)
		{
			SetDown(downBinding, false);
			SetRelease(releaseBinding, false);
		};

	public:
		void SetDown(TriggerBinding binding,
			bool inferRelease)
		{
			_triggerDown = binding;

			if (inferRelease)
			{
				_triggerRelease = TriggerBinding(_triggerDown.TriggerSource,
					_triggerDown.Value,
					_triggerDown.State > 0 ? 0 : 1,
					_triggerDown.Device);
			}
		}

		void SetRelease(TriggerBinding binding,
			bool inferDown)
		{
			_triggerRelease = binding;

			if (inferDown && _triggerRelease.has_value())
			{
				auto trigRelease = _triggerRelease.value();
				_triggerDown = TriggerBinding(trigRelease.TriggerSource,
					trigRelease.Value,
					trigRelease.State > 0 ? 0 : 1,
					trigRelease.Device);
			}
		}

		TestResult OnTrigger(TriggerSource source,
			unsigned int value,
			unsigned int state,
			const std::string& device = "")
		{
			if (!_isDown)
			{
				if (_triggerDown.Test(source, value, state, device))
				{
					if (_triggerRelease.has_value())
						_isDown = true;

					return MATCH_DOWN;
				}
			}
			else
			{
				if (_triggerRelease.has_value())
				{
					auto trigRelease = _triggerRelease.value();
					if (trigRelease.Test(source, value, state, device))
					{
						_isDown = false;
						return MATCH_RELEASE;
					}
				}
			}

			return MATCH_NONE;
		}

		TestResult Match(TriggerSource source,
			unsigned int value,
			unsigned int state,
			const std::string& device = "") const
		{
			if (_triggerDown.Test(source, value, state, device))
				return MATCH_DOWN;
			if (_triggerRelease.has_value() && _triggerRelease->Test(source, value, state, device))
				return MATCH_RELEASE;
			return MATCH_NONE;
		}

		TestResult ApplyResolved(TestResult edge)
		{
			if (edge == MATCH_DOWN && !_isDown)
			{
				if (_triggerRelease.has_value()) _isDown = true;
				return MATCH_DOWN;
			}
			if (edge == MATCH_RELEASE && _isDown)
			{
				_isDown = false;
				return MATCH_RELEASE;
			}
			return MATCH_NONE;
		}

		const TriggerBinding& Down() const noexcept { return _triggerDown; }
		const std::optional<TriggerBinding>& Release() const noexcept { return _triggerRelease; }
		void Reset() { _isDown = false;	}

		bool operator==(const DualBinding& other) const {
			if (!(_triggerDown == other._triggerDown))
				return false;

			if (_triggerRelease.has_value() != other._triggerRelease.has_value())
				return false;

			if (!_triggerRelease.has_value())
				return true;

			return _triggerRelease.value() == other._triggerRelease.value();
		}

	private:
		TriggerBinding _triggerDown;
		std::optional<TriggerBinding> _triggerRelease;
		bool _isDown;
	};

	// UI-only admission evidence; descriptors are immutable, never callback hold state.
	struct KeyboardTriggerReceipt
	{
		TriggerControl Control = TRIGGER_CONTROL_ACTIVATE;
		std::uint16_t BindingIndex = 0u; // Revalidated lookup hint, never identity.
		TriggerBinding Down;
		std::optional<TriggerBinding> Release;
	};

	struct TriggerParams
	{
		unsigned int Index = 0u;
		std::string Name;
		std::vector<DualBinding> Activate;
		std::vector<DualBinding> Ditch;
		std::vector<unsigned int> InputChannels;
		std::vector<std::string> MidiInputDevices;
		unsigned int DebounceMs = 0u;
		double PreDelayMs = 0.0;
	};

	enum TriggerState
	{
		TRIGSTATE_DEFAULT,
		TRIGSTATE_RECORDING,
		TRIGSTATE_OVERDUBBING,
		TRIGSTATE_PUNCHEDIN
	};

	class Trigger :
		public base::Tickable,
		public base::ActionSender,
		public base::BounceWriter
	{
		friend class TriggerSourceLossTestAccess;
	public:
		static constexpr std::size_t MaxBindingCount = io::RigFile::MaxControlBindings;
		Trigger(TriggerParams trigParams);
		~Trigger();

	public:
		static std::optional<std::shared_ptr<Trigger>> FromFile(TriggerParams trigParams,
			io::RigFile::Trigger trigStruct);
		static audio::BounceMixBehaviourParams GetOverdubBehaviourParams(std::vector<unsigned int> channels);
		static audio::AudioMixerParams GetOverdubMixerParams(std::vector<unsigned int> channels);
		static std::shared_ptr<base::BounceWriter> CreateBounceWriter(
			const std::shared_ptr<audio::AudioMixer>& mixer);

		actions::ActionResult OnAction(actions::KeyAction action);
		actions::ActionResult OnEvent(const midi::MidiEvent& event,
			const base::Action& action);
		actions::ActionResult OnEvent(TriggerSource source,
			unsigned int value,
			unsigned int state,
			const base::Action& action,
			const std::string& device = "");
		actions::ActionResult QueueExternalControlAction(bool isActivate,
			bool isDown,
			const base::Action& action,
			std::uint64_t rigRevision = 0u);
		actions::ActionResult QueueInputEvent(TriggerInputDomain domain,
			std::uint64_t rigRevision,
			TriggerSource source,
			unsigned int value,
			unsigned int state,
			const base::Action& action,
			const std::string& device = "",
			std::optional<std::int64_t> eventTimeUsec = std::nullopt,
			std::optional<std::uint32_t> midiSample = std::nullopt,
			std::optional<KeyboardTriggerReceipt>* admittedDown = nullptr,
			std::optional<KeyboardTriggerReceipt>* matchedRelease = nullptr,
			std::optional<actions::TriggerAction::MidiCaptureSource> captureMidiSource = std::nullopt,
			bool pressOnly = false);
		bool QueueAdmittedKeyboardRelease(const KeyboardTriggerReceipt& receipt,
			std::uint64_t rigRevision, const base::Action& action);
		actions::ActionResult QueueMidiInputEvent(TriggerInputDomain domain,
			std::uint64_t rigRevision,
			const midi::MidiEvent& event,
			const base::Action& action,
			std::int64_t eventTimeUsec,
			const std::string& device = "",
			std::optional<actions::TriggerAction::MidiCaptureSource> captureMidiSource = std::nullopt,
			std::optional<KeyboardTriggerReceipt>* admittedDown = nullptr,
			bool pressOnly = false);
		void QueueAdmittedControlEnd(const KeyboardTriggerReceipt& receipt, TriggerInputDomain domain,
			std::uint64_t rigRevision, TriggerEdge kind, std::int64_t timeUsec,
			std::optional<std::uint32_t> midiSample = {});
		virtual void OnTick(Time curTime,
			unsigned int samps,
			const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params) override;
		void OnTick(Time curTime,
			unsigned int samps,
			const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params,
			std::uint64_t rigRevision,
			std::optional<std::uint32_t> blockStartSample = std::nullopt);
		const std::vector<DualBinding>& ControlBindings(TriggerControl control) const noexcept
		{
			return control == TRIGGER_CONTROL_ACTIVATE ? _activateBindings : _ditchBindings;
		}
		static bool TryEncodeMidiEvent(const midi::MidiEvent& event, unsigned int& value, unsigned int& state);
		static unsigned int MidiValueOnChannel(unsigned int value, unsigned int channel) noexcept
		{
			return (value & ~(0x0fu << MidiBindingChannelShift)) | (channel << MidiBindingChannelShift);
		}
		bool CanQueueManualEdge(TriggerInputDomain domain) const noexcept;
		void QueueManualEdge(TriggerInputDomain domain, TriggerInputEdge edge) noexcept;
		void RequestControlFence(std::uint64_t generation) noexcept
		{
			_requestedControlFence.store(generation, std::memory_order_release);
		}
		bool ControlFenceAcknowledged(std::uint64_t generation) const noexcept
		{
			return _acknowledgedControlFence.load(std::memory_order_acquire) >= generation;
		}
		// A cancelled binding or a mode fence may need a boundary after audio stops.
		void RequestControlDrain() noexcept { _controlDrainRequested.exchange(true, std::memory_order_acq_rel); }
		bool HasPendingControlBoundary() const noexcept
		{
			return _controlDrainRequested.load(std::memory_order_acquire) ||
				!ControlFenceAcknowledged(_requestedControlFence.load(std::memory_order_acquire));
		}
		std::uint64_t UiInputDropCount() const noexcept { return _uiInputQueue.DroppedCount(); }
		std::uint64_t JobInputDropCount() const noexcept { return _jobInputQueue.DroppedCount(); }
		std::uint64_t StructuralCommandDropCount() const noexcept { return _structuralCommandDropCount.load(std::memory_order_acquire); }
		std::uint64_t ActivationOutcomeCount() const noexcept { return _activationOutcomeCount.load(std::memory_order_acquire); }
		std::uint64_t DitchOutcomeCount() const noexcept { return _ditchOutcomeCount.load(std::memory_order_acquire); }
		// Initial wiring and the following pending-source API are Scene-serialized, nonaudio only.
		void SetReceiver(std::shared_ptr<base::ActionReceiver> receiver);
		bool RoutesToStation(const std::shared_ptr<Station>& station) const noexcept;
		bool BindNextOverdubSource(const std::shared_ptr<Station>& station, const std::shared_ptr<LoopTake>& source);
		void ClearNextOverdubSource();
		std::shared_ptr<LoopTake> NextOverdubSource();
		bool HasExplicitNextOverdubSource() const noexcept { return _nextSourceVersion != 0u; }
		bool NextOverdubSourceInvalid() { _RefreshNextOverdubSource(); return _nextSourceInvalid; }
		const std::string& NextOverdubSourceStatus() { _RefreshNextOverdubSource(); return _nextSourceStatus; }
		// Hold the Scene mutex while processing commands so they cannot race Station edits.
		void ProcessStructuralActionsOnJob(
			const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params,
			std::optional<std::uint8_t> forcedLiveCaptureChannel = {});
		// Serialized structural owner only; failed discovery is not availability.
		void ConfirmMidiAvailabilityOnJob(const std::vector<std::string>& availableNames,
			const std::vector<std::string>& lostNames, bool activationEndpointLost = false,
			bool configuredCaptureSourceLost = false);
		void ConfirmAudioAvailabilityOnJob(std::uint64_t streamEpoch,
			const std::string& deviceName, unsigned int availableChannels);
		bool HasPendingSourceLoss() const noexcept;

		bool AddBinding(DualBinding activate, DualBinding ditch);
		void RemoveBinding(DualBinding activate, DualBinding ditch);
		void ClearBindings();
		void AddInputChannel(unsigned int chan);
		void RemoveInputChannel(unsigned int chan);
		void ClearInputChannels();
		void AddMidiInputDevice(std::string device);
		// Swap prepared containers at the boundary so routing changes never allocate in the callback.
		void ApplyCaptureRouting(std::shared_ptr<base::ActionReceiver>& receiver,
			std::vector<unsigned int>& inputChannels,
			std::vector<std::string>& midiInputDevices,
			std::shared_ptr<audio::AudioMixer>& overdubMixer,
			std::shared_ptr<base::BounceWriter>& overdubWriter) noexcept;
		const std::vector<std::string>& MidiInputDevices() const noexcept { return _midiInputDevices; }
		TriggerState GetState() const;
		bool IsActivateInputDown() const;
		bool IsDitchInputDown() const;
		bool IsDitchDown() const;
		// Audio-boundary predicate used before replacing a trigger.
		bool CanEditRouting() const noexcept;
		// Route updates retain this Trigger and its history, so only input/state must be idle.
		bool CanApplyCaptureRouting(bool receiverChanged = true) const noexcept;
		void Reset();
		// Job owner requests removal after input producers acknowledge closure.
		// Target stays pinned by the membership candidate until audio/job receipts.
		void RequestReceiverRemoval(base::ActionReceiver* receiver) noexcept;
		bool ReceiverRemovalPending() const noexcept { return _removingReceiver.load(std::memory_order_acquire) != nullptr; }
		bool ReceiverRemovalReady() const noexcept { return _receiverRemovalReady.load(std::memory_order_acquire); }
		void CompleteReceiverRemovalOnJob();

		std::string Name() const;
		void SetName(std::string name);
		// Prepared job/UI presentation publication; no callback readers.
		void SetName(std::shared_ptr<const std::string> name) noexcept;
		std::vector<TriggerTake> GetTakes() const;
		// Restore only while constructing a scene, before this trigger can tick.
		// Called before publication; pins correspond to the supplied history entries.
		void RestoreTakes(std::vector<TriggerTake> takes,
			std::vector<std::pair<std::shared_ptr<base::TriggerPunchTarget>,
				std::shared_ptr<base::TriggerPunchTarget>>> pins = {});
		void WriteBlock(const std::shared_ptr<base::MultiAudioSink> dest,
			const float* srcBuf,
			unsigned int numSamps,
			unsigned int destChannel) override;

	protected:
		void _UpdateBehaviour();

	private:
		static constexpr std::uint8_t MidiCcStatus = 0xB0u;
		static constexpr unsigned int MidiBindingKindShift = 12u;
		static constexpr unsigned int MidiBindingChannelShift = 8u;
		static unsigned int EncodeMidiBindingValue(io::RigFile::MidiTriggerEvent kind,
			unsigned int channel,
			unsigned int id);
		static std::optional<std::vector<DualBinding>> CompileControlBindings(
			const std::vector<io::RigFile::Binding>& bindings);
		bool IgnoreRepeats(bool isActivate,
			DualBinding::TestResult trigResult);
		bool Debounce(bool isActivate,
			DualBinding::TestResult trigResult,
			Time acionTime);
		bool TryChangeState(DualBinding& binding,
			bool isActivate,
			TriggerSource source,
			unsigned int value,
			unsigned int state,
			const base::Action& action,
			const std::string& device);
		bool StateMachine(bool isDown,
			bool isActivate,
			const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params);
		void _ProcessQueuedInputActions(std::uint64_t rigRevision,
			const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params) noexcept;
		bool _ApplyControlFence(const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params) noexcept;
		void _ApplyManualEdge(const TriggerInputEdge& edge,
			const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params) noexcept;
		struct RuntimeTriggerTake;
		const RuntimeTriggerTake* _EligibleDitchTake() const noexcept;
		void _RetireManualDitchHolds() noexcept;
		bool _ApplyInputEdge(const TriggerInputEdge& edge,
			const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params) noexcept;
		bool _CanEditRoutingAtAudioBoundary() const noexcept;
		bool _CanApplyCaptureRoutingAtAudioBoundary() const noexcept;
		void _PublishTriggerStateSnapshot() noexcept;

		// Only call from state machine
		void StartRecording(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		void EndRecording(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		void SetDitchDown(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		void SetDitchUp(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		void Ditch(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		void StartOverdub(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		void EndOverdub(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		void DitchOverdub(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		bool StartPunchIn(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		bool EndPunchIn(const std::optional<io::UserConfig>& cfg, const std::optional<audio::AudioStreamParams>& params);
		unsigned int CalcInputAlignedDelaySamps(const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params) const;
		unsigned int CalcPunchStateDelaySamps(const std::optional<io::UserConfig>& cfg) const;
		enum StructuralCompletion : std::uint8_t
		{
			STRUCTURAL_NONE,
			STRUCTURAL_START_RECORDING,
			STRUCTURAL_END_RECORDING,
			STRUCTURAL_DITCH,
			STRUCTURAL_START_OVERDUB,
			STRUCTURAL_END_OVERDUB,
			STRUCTURAL_DITCH_OVERDUB
		};
		struct StructuralCommand
		{
			std::uint64_t Sequence = 0u;
			actions::TriggerAction::TriggerActionType ActionType = actions::TriggerAction::TRIGGER_REC_START;
			StructuralCompletion Completion = STRUCTURAL_NONE;
			std::uint64_t HistoryToken = 0u;
			unsigned long SampleCount = 0u;
			std::optional<std::uint32_t> MidiSample;
			std::optional<actions::TriggerAction::MidiCaptureSource> CaptureMidiSource;
			double PreDelayMs = 0.0;
			bool ApplyToTargetTake = true;
			bool ApplyToSourceTake = true;
			bool ApplyToTargetAudio = true;
			bool ApplyToTargetMidi = true;
			bool IsSourceLossCancellation = false;
			std::uint64_t InputGeneration = 0u;
			std::uint64_t NextSourceVersion = 0u;
		};
		struct CaptureSession
		{
			std::uint64_t Token = 0u;
			std::atomic<bool> RetiredByAudio{ false };
			std::atomic<bool> CancellationRequested{ false };
			std::atomic<bool> PublishedToAudio{ false };
			std::vector<unsigned int> AudioChannels;
			std::vector<std::string> MidiDeviceNames;
			bool HasAudioCapture = false;
			std::uint64_t AudioStreamEpoch = 0u;
			std::string AudioDeviceName;
			bool SourceMuteClaimHeld = false; // Callback owned.
			std::shared_ptr<base::ActionReceiver> Receiver;
			std::shared_ptr<base::TriggerPunchTarget> SourceTake;
			std::shared_ptr<base::TriggerPunchTarget> TargetTake;
			std::shared_ptr<audio::AudioMixer> Mixer;
			std::shared_ptr<base::BounceWriter> Writer;
		};
		struct StructuralResult
		{
			std::uint64_t Sequence = 0u;
			StructuralCompletion Completion = STRUCTURAL_NONE;
			bool IsEaten = false;
			actions::DitchDisposition DitchResult = actions::DitchDisposition::NotApplicable;
			std::uint64_t HistoryToken = 0u;
			CaptureSession* Session = nullptr;
			base::TriggerPunchTarget* SourceTake = nullptr;
			base::TriggerPunchTarget* TargetTake = nullptr;
		};
		struct RuntimeTriggerTake
		{
			base::ActionReceiver* Receiver = nullptr; // Frozen identity; job history/session retains lifetime.
			decltype(TriggerTake{}.SourceType) SourceType = TriggerTake::SOURCE_ADC;
			std::uint64_t Token = 0u;
			CaptureSession* Session = nullptr;
			base::TriggerPunchTarget* SourceTake = nullptr;
			base::TriggerPunchTarget* TargetTake = nullptr;
			std::optional<std::uint32_t> StartSample;
		};
		struct DelayedMixerAction
		{
			unsigned int SampsLeft = 0u;
			double Target = 0.0;
			std::uint64_t Token = 0u;
			audio::AudioMixer* Mixer = nullptr;
		};
		struct DelayedPunchAction
		{
			base::TriggerPunchTarget* TargetTake = nullptr;
			unsigned int SampsLeft = 0u;
			bool IsPunchIn = false;
			std::uint64_t Token = 0u;
		};
		bool _QueueStructuralCommand(actions::TriggerAction::TriggerActionType actionType,
			StructuralCompletion completion,
			std::uint64_t historyToken,
			unsigned long sampleCount,
			bool applyToTargetTake = true,
			bool applyToSourceTake = true,
			bool applyToTargetAudio = true,
			bool applyToTargetMidi = true,
			bool sourceLossCancellation = false) noexcept;
		void _SuspendSessionActions(std::uint64_t token) noexcept;
		void _FlushDelayedPunchActions(unsigned int samps) noexcept;
		void _ProcessStructuralResults() noexcept;
		void _ApplyStructuralResult(const StructuralResult& result) noexcept;
		void _EraseHistory(std::size_t index) noexcept;
		void _ResetInputAfterSourceLoss() noexcept;
		bool _ProcessSourceLoss(const std::optional<io::UserConfig>& cfg,
			const std::optional<audio::AudioStreamParams>& params) noexcept;
		static void _ReleaseSourceMuteClaim(CaptureSession* session) noexcept;
		std::optional<std::size_t> _FindJobHistory(std::uint64_t token) const noexcept;
		void _PublishJobHistory();

	private:
		// Immutable presentation value: serialized job/UI writer; job logging
		// readers only. Audio never loads it. Readers stop before Trigger teardown.
		std::atomic<std::shared_ptr<const std::string>> _name;
		double _debounceTimeMs;
		// Immutable after construction; copied by audio into the bounded job handoff.
		const double _preDelayMs;
		std::vector<DualBinding> _activateBindings;
		std::vector<DualBinding> _ditchBindings;
		static constexpr std::uint16_t _DirectBindingIndex = (std::numeric_limits<std::uint16_t>::max)();
		static constexpr std::size_t _InputQueueCapacity = 64u;
		static constexpr std::size_t _InputFallbackBindingCapacity = MaxBindingCount;
		static constexpr std::size_t _InputFallbackBindingsPerControl = _InputFallbackBindingCapacity + 1u;
		static constexpr std::size_t _InputFallbackCount = _InputFallbackBindingsPerControl * 2u;
		static constexpr std::size_t _HistoryCapacity = 64u;
		static constexpr std::size_t _DelayedActionCapacity = 64u;
		static constexpr std::size_t _StructuralQueueCapacity = 64u;
		struct InputFallback
		{
			void Publish(const TriggerInputEdge& edge) noexcept;
			bool ReadLatest(std::uint64_t consumedSequence,
				TriggerInputEdge& edge,
				std::uint64_t& observedSequence) const noexcept;
			std::atomic<std::uint64_t> Sequence{ 0u };
			std::atomic<std::uint64_t> RigRevision{ 0u };
			std::atomic<std::uint64_t> InputGeneration{ 0u };
			std::atomic<std::uint16_t> BindingIndex{ 0u };
			std::atomic<std::uint8_t> Control{ 0u };
			std::atomic<std::uint8_t> Edge{ 0u };
			std::atomic<std::int64_t> EventTimeUsec{ 0 };
			std::atomic<std::uint32_t> MidiSample{ 0u };
			std::atomic<bool> HasMidiSample{ false };
			std::atomic<std::uint8_t> CaptureMidiChannel{16u};
			std::atomic<std::uint32_t> CaptureMidiDeviceIndex{65536u};
		};
		static std::size_t _InputFallbackIndex(const TriggerInputEdge& edge) noexcept;
		void _PublishInputFallback(TriggerInputDomain domain, const TriggerInputEdge& edge) noexcept;
		bool _InputFallbacksConsumed(const std::array<InputFallback, _InputFallbackCount>& fallbacks,
			const std::array<std::uint64_t, _InputFallbackCount>& consumedSequences) const noexcept;
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free &&
			std::atomic<std::int64_t>::is_always_lock_free &&
			std::atomic<std::uint32_t>::is_always_lock_free &&
			std::atomic<bool>::is_always_lock_free &&
			std::atomic<std::uint16_t>::is_always_lock_free &&
			std::atomic<std::uint8_t>::is_always_lock_free,
			"Trigger ingress fallback must remain lock-free on the audio path");
		midi::MidiQueue<_InputQueueCapacity, TriggerInputEdge> _uiInputQueue;
		midi::MidiQueue<_InputQueueCapacity, TriggerInputEdge> _jobInputQueue;
		std::array<InputFallback, _InputFallbackCount> _uiInputFallbacks{};
		std::array<InputFallback, _InputFallbackCount> _jobInputFallbacks{};
		std::atomic<std::uint64_t> _uiFallbackPublicationCount{ 0u };
		std::atomic<std::uint64_t> _jobFallbackPublicationCount{ 0u };
		std::array<std::uint64_t, _InputFallbackCount> _consumedUiFallbackSequences{};
		std::array<std::uint64_t, _InputFallbackCount> _consumedJobFallbackSequences{};
		std::uint64_t _consumedUiFallbackPublicationCount = 0u;
		std::uint64_t _consumedJobFallbackPublicationCount = 0u;
		std::vector<unsigned int> _inputChannels;
		std::vector<std::string> _midiInputDevices;
		TriggerState _state;
		std::atomic<std::uint8_t> _publishedTriggerState{ static_cast<std::uint8_t>(TRIGSTATE_DEFAULT) };
		std::atomic<bool> _publishedActivateInputDown{ false };
		std::atomic<bool> _publishedDitchInputDown{ false };
		std::atomic<bool> _publishedTriggerDitchDown{ false };
		std::atomic<bool> _publishedCanEditRouting{ true };
		std::atomic<bool> _publishedCanApplyCaptureRouting{ true };
		// Job writes target; audio reads it and publishes readiness after draining results.
		// Cleared by job only after readiness, while both input producer gates are closed.
		std::atomic<base::ActionReceiver*> _removingReceiver{ nullptr };
		std::atomic<bool> _receiverRemovalReady{ false };
		void _ApplyReceiverRemovalAtAudioBoundary() noexcept;

		std::atomic<std::uint64_t> _activationOutcomeCount{ 0u };
		std::atomic<std::uint64_t> _ditchOutcomeCount{ 0u };
		// Only the version and accepted route identity cross the audio boundary.
		std::atomic<base::ActionReceiver*> _acceptedRouteIdentity{ nullptr };
		std::atomic<std::uint64_t> _acceptedRouteRevision{ 0u };
		std::atomic<std::uint64_t> _publishedNextSourceVersion{ 0u };
		std::weak_ptr<Station> _nextSourceStation;
		std::weak_ptr<LoopTake> _nextSource;
		std::string _nextSourceId;
		std::string _nextSourceStatus;
		std::uint64_t _nextSourceVersion = 0u;
		std::uint64_t _nextSourceVersionAllocator = 0u;
		std::uint64_t _nextSourceRouteRevision = 0u;
		bool _nextSourceInvalid = false;
		void _RefreshNextOverdubSource();
		// Written by audio thread (OnTick) and read by event-handler threads
		// (key/MIDI/serial pumps) during state transitions. Atomic load/store
		// (relaxed) gives a coherent snapshot without locks on the RT path.
		std::atomic<unsigned long> _recordSampCount;
		std::optional<std::uint32_t> _currentInputMidiSample;
		std::optional<actions::TriggerAction::MidiCaptureSource> _currentInputMidiSource;
		std::atomic<bool> _controlDrainRequested{false};
		std::atomic<std::uint64_t> _requestedControlFence{0u};
		std::atomic<std::uint64_t> _acknowledgedControlFence{0u};
		std::uint64_t _controlGeneration = 0u;
		std::uint64_t _manualPunchOwner = 0u;
		std::optional<std::uint16_t> _legacyPunchBinding;
		std::uint64_t _manualDitchEpoch = 1u;
		std::size_t _manualActivateHolds = 0u;
		std::size_t _manualDitchHolds = 0u;
		bool _retiringManualPunch = false;
		ManualTriggerGesture* _pendingManualActivate = nullptr;
		std::optional<std::uint32_t> _pendingStartSample;
		std::optional<std::uint32_t> _punchStartSample;
		// Untimestamped controls use the audio boundary as their admission sample.
		std::optional<std::uint32_t> _currentAudioBlockStartSample;
		std::optional<std::uint32_t> _debouncedActivateMidiSample;
		std::optional<actions::TriggerAction::MidiCaptureSource> _debouncedActivateMidiSource;
		Time _lastActivateTime;
		Time _lastDitchTime;
		bool _isDitchDown;
		bool _isLastActivateDown;
		bool _isLastDitchDown;
		bool _isLastActivateDownRaw;
		bool _isLastDitchDownRaw;
		std::array<RuntimeTriggerTake, _HistoryCapacity> _loopTakeHistory{};
		std::size_t _loopTakeHistorySize = 0u;
		std::optional<std::size_t> _activeHistoryIndex;
		std::array<DelayedMixerAction, _DelayedActionCapacity> _delayedActions{};
		std::size_t _delayedActionCount = 0u;
		std::array<DelayedPunchAction, _DelayedActionCapacity> _delayedPunchActions{};
		std::size_t _delayedPunchActionCount = 0u;
		std::array<DelayedMixerAction, _DelayedActionCapacity> _pendingDitchDelayedActions{};
		std::size_t _pendingDitchDelayedActionCount = 0u;
		std::array<DelayedPunchAction, _DelayedActionCapacity> _pendingDitchDelayedPunchActions{};
		std::size_t _pendingDitchDelayedPunchActionCount = 0u;
		midi::MidiQueue<_StructuralQueueCapacity, StructuralCommand> _structuralCommands;
		midi::MidiQueue<_StructuralQueueCapacity, StructuralResult> _structuralResults;
		std::atomic<std::uint32_t> _jobStructuralActionsInFlight{ 0u };
		std::atomic<std::uint64_t> _structuralCommandDropCount{ 0u };
		StructuralCompletion _pendingCompletion = STRUCTURAL_NONE;
		std::uint64_t _pendingSequence = 0u;
		std::uint64_t _pendingHistoryToken = 0u;
		TriggerState _pendingPriorState = TRIGSTATE_DEFAULT;
		std::optional<std::size_t> _pendingPriorActiveIndex;
		unsigned long _pendingRecordSamps = 0u;
		std::uint64_t _nextStructuralSequence = 1u;
		std::uint64_t _nextHistoryToken = 1u;
		// Keep variable-size history on the job thread; audio uses stable tokens and borrowed targets.
		std::array<TriggerTake, _HistoryCapacity> _jobTakeHistory{};
		std::array<std::uint64_t, _HistoryCapacity> _jobTakeTokens{};
		std::size_t _jobTakeHistorySize = 0u;
		std::atomic<std::shared_ptr<const std::vector<TriggerTake>>> _publishedTakeHistory;
		// Job-owned pins outlive runtime/delayed borrowers. Reclaim after audio removal
		// acknowledgement and Station snapshot retirement, or stopped-reader Reset.
		std::array<std::unique_ptr<CaptureSession>, _HistoryCapacity> _captureSessions{};
		std::size_t _captureSessionCount = 0u;
		// Job scans its pinned sessions; audio scans its own bounded history only
		// while this consume-before-processing dirty signal announces recovery.
		std::atomic<bool> _sourceLossScanRequested{ false };
		std::atomic<std::uint64_t> _inputLossGeneration{ 0u };
		std::uint64_t _consumedInputLossGeneration = 0u;
		std::atomic<std::uint64_t> _publishedInputLossGeneration{ 0u };
		std::atomic<std::uint64_t> _publishedLiveSessionToken{ 0u };
		std::atomic<bool> _activationReleaseRequested{ false };
		std::atomic<std::uint64_t> _activationReleaseToken{ 0u };
		std::atomic<bool> _publishedCapturePending{ false };
		// Availability payloads remain on the serialized job/UI owner.
		bool _hasConfirmedMidiAvailability = false;
		std::vector<std::string> _confirmedMidiNames;
		std::optional<unsigned int> _confirmedAudioChannels;
		std::uint64_t _confirmedAudioStreamEpoch = 0u;
		std::string _confirmedAudioDeviceName;
		std::shared_ptr<audio::AudioMixer> _overdubMixer;
		std::shared_ptr<base::BounceWriter> _overdubWriter;
	};
}
