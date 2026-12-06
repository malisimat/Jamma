#include "Trigger.h"
#include "Station.h"

#include <cassert>
#include <cstdint>
#include <stdexcept>

using namespace base;
using namespace engine;
using namespace utils;
using actions::ActionResult;
using actions::KeyAction;
using actions::TriggerAction;
using audio::AudioMixer;

namespace engine
{
	class PreparedTriggerBounceWriter final : public base::BounceWriter
	{
	public:
		explicit PreparedTriggerBounceWriter(std::shared_ptr<AudioMixer> mixer) :
			_mixer(std::move(mixer))
		{
		}

		void WriteBlock(const std::shared_ptr<base::MultiAudioSink> dest,
			const float* srcBuf,
			unsigned int numSamps,
			unsigned int destChannel) override
		{
			Write(_mixer, dest, srcBuf, numSamps, destChannel);
		}

		void EndCaptureBlock(unsigned int numSamps) noexcept override
		{
			_mixer->Offset(numSamps);
		}

		static void Write(const std::shared_ptr<AudioMixer>& mixer,
			const std::shared_ptr<base::MultiAudioSink>& dest,
			const float* srcBuf,
			unsigned int numSamps,
			unsigned int destChannel)
		{
			if (!dest || !srcBuf || !mixer)
				return;
			base::AudioWriteRequest request;
			request.samples = srcBuf;
			request.numSamps = numSamps;
			request.stride = 1;
			request.fadeCurrent = 1.0f - static_cast<float>(mixer->Level());
			request.fadeNew = static_cast<float>(mixer->Level());
			request.source = base::Audible::AUDIOSOURCE_BOUNCE;
			dest->OnBlockWriteChannel(destChannel, request, 0);
		}

	private:
		std::shared_ptr<AudioMixer> _mixer;
	};
}

unsigned int Trigger::EncodeMidiBindingValue(io::RigFile::MidiTriggerEvent kind,
	unsigned int channel,
	unsigned int id)
{
	return (static_cast<unsigned int>(kind) << MidiBindingKindShift) |
		((channel & 0x0Fu) << MidiBindingChannelShift) |
			(id & 0x7Fu);
}

std::optional<std::vector<DualBinding>> Trigger::CompileControlBindings(
	const std::vector<io::RigFile::Binding>& bindings)
{
	std::vector<DualBinding> compiled;
	for (const auto& binding : bindings)
	{
		TriggerSource source;
		switch (binding.Source)
		{
		case io::RigFile::BindingSource::Keyboard: source = TRIGGER_KEY; break;
		case io::RigFile::BindingSource::Serial: source = TRIGGER_SERIAL; break;
		case io::RigFile::BindingSource::Midi: source = TRIGGER_MIDI; break;
		default: return std::nullopt;
		}
		if (binding.Press.State > 1u || binding.Release.State > 1u)
			return std::nullopt;
		const bool midi = source == TRIGGER_MIDI;
		if (midi && (binding.Press.Code > 127u || binding.Release.Code > 127u ||
			(binding.Press.Kind != io::RigFile::NOTE && binding.Press.Kind != io::RigFile::CC) ||
			(binding.Release.Kind != io::RigFile::NOTE && binding.Release.Kind != io::RigFile::CC) ||
			binding.Press.Channel != binding.Release.Channel ||
			(binding.Press.Channel && *binding.Press.Channel > 15u)))
			return std::nullopt;
		const auto count = midi && !binding.Press.Channel ? 16u : 1u;
		if (compiled.size() + count > MaxBindingCount)
			return std::nullopt;
		for (unsigned int index = 0u; index < count; ++index)
		{
			const auto channel = binding.Press.Channel.value_or(index);
			const auto device = source == TRIGGER_KEY ? std::string() : binding.Device;
			const auto press = midi ? EncodeMidiBindingValue(binding.Press.Kind, channel, binding.Press.Code) : binding.Press.Code;
			const auto release = midi ? EncodeMidiBindingValue(binding.Release.Kind, channel, binding.Release.Code) : binding.Release.Code;
			compiled.emplace_back(TriggerBinding(source, press, binding.Press.State, device),
				TriggerBinding(source, release, binding.Release.State, device));
		}
	}
	return compiled;
}

Trigger::Trigger(TriggerParams trigParams) :
	_name(std::make_shared<const std::string>(trigParams.Name)),
	_activateBindings(trigParams.Activate),
	_ditchBindings(trigParams.Ditch),
	_inputChannels(trigParams.InputChannels),
	_midiInputDevices(trigParams.MidiInputDevices),
	_state(TRIGSTATE_DEFAULT),
	_debounceTimeMs(trigParams.DebounceMs),
	_preDelayMs(trigParams.PreDelayMs),
	_lastActivateTime(),
	_lastDitchTime(),
	_isDitchDown(false),
	_isLastActivateDown(false),
	_isLastDitchDown(false),
	_isLastActivateDownRaw(false),
	_isLastDitchDownRaw(false),
	_recordSampCount(0),
	_overdubMixer(std::shared_ptr<audio::AudioMixer>())
{
	// Binding indices are part of the fixed-size audio ingress protocol. Keep
	// every accepted binding representable by its dedicated overflow mailbox.
	if (_activateBindings.size() > _InputFallbackBindingCapacity ||
		_ditchBindings.size() > _InputFallbackBindingCapacity)
		throw std::invalid_argument("Trigger binding count exceeds fixed ingress capacity");
	_overdubMixer = std::make_shared<AudioMixer>(
		GetOverdubMixerParams(trigParams.InputChannels));
	_overdubWriter = CreateBounceWriter(_overdubMixer);
	_publishedTakeHistory.store(std::make_shared<const std::vector<TriggerTake>>(),
		std::memory_order_release);
}

Trigger::~Trigger()
{
}

std::optional<std::shared_ptr<Trigger>> Trigger::FromFile(TriggerParams trigParams,
	io::RigFile::Trigger definition)
{
	// The coordinator supplies the shared-validator's normalized definition.
	// Build both control lists before constructing any callback-visible state.
	auto activate = CompileControlBindings(definition.ControlBindings.Activate);
	auto ditch = CompileControlBindings(definition.ControlBindings.Ditch);
	if (!activate || !ditch ||
		trigParams.Activate.size() + activate->size() > MaxBindingCount ||
		trigParams.Ditch.size() + ditch->size() > MaxBindingCount)
		return std::nullopt;
	trigParams.Activate.insert(trigParams.Activate.end(), activate->begin(), activate->end());
	trigParams.Ditch.insert(trigParams.Ditch.end(), ditch->begin(), ditch->end());
	trigParams.Name = definition.Name;
	trigParams.InputChannels = definition.CaptureInputs.Audio;
	trigParams.MidiInputDevices = definition.CaptureInputs.Midi;
	trigParams.PreDelayMs = definition.PreDelayMs;
	return std::make_shared<Trigger>(std::move(trigParams));
}

audio::BounceMixBehaviourParams Trigger::GetOverdubBehaviourParams(
	std::vector<unsigned int> channels)
{
	return audio::BounceMixBehaviourParams{ audio::WireMixBehaviourParams(channels) };
}

audio::AudioMixerParams Trigger::GetOverdubMixerParams(std::vector<unsigned int> channels)
{
	audio::AudioMixerParams mixerParams;
	mixerParams.Size = { 1, 1 };
	mixerParams.Position = { 0, 0 };
	mixerParams.Behaviour = GetOverdubBehaviourParams(channels);

	return mixerParams;
}

ActionResult Trigger::OnAction(KeyAction action)
{
	auto keyState = KeyAction::KEY_DOWN == action.KeyActionType ? 1u : 0u;
	return OnEvent(TriggerSource::TRIGGER_KEY, action.KeyChar, keyState, action);
}

bool Trigger::TryEncodeMidiEvent(const midi::MidiEvent& event,
	unsigned int& outValue,
	unsigned int& outState)
{
	if (event.IsNoteOn() || event.IsNoteOff())
	{
		outValue = EncodeMidiBindingValue(io::RigFile::MidiTriggerEvent::NOTE,
			event.Channel(),
			event.data1);
		outState = event.IsNoteOn() ? 1u : 0u;
		return true;
	}
	if (event.MessageType() == MidiCcStatus)
	{
		outValue = EncodeMidiBindingValue(io::RigFile::MidiTriggerEvent::CC,
			event.Channel(),
			event.data1);
		outState = event.data2 > 0u ? 1u : 0u;
		return true;
	}
	return false;
}

ActionResult Trigger::OnEvent(const midi::MidiEvent& event,
	const base::Action& action)
{
	unsigned int value = 0u, state = 0u;
	if (!TryEncodeMidiEvent(event, value, state))
		return ActionResult::NoAction();

	_currentInputMidiSample = event.sampleOffset;
	const auto result = OnEvent(TriggerSource::TRIGGER_MIDI, value, state, action);
	_currentInputMidiSample.reset();
	return result;
}

ActionResult Trigger::OnEvent(TriggerSource source,
	unsigned int value,
	unsigned int state,
	const base::Action& action,
	const std::string& device)
{
	ActionResult res;
	res.IsEaten = false;
	res.ResultType = actions::ACTIONRESULT_DEFAULT;

	for (auto& b : _activateBindings)
	{
		if (TryChangeState(b, true, source, value, state, action, device))
		{
			ProcessStructuralActionsOnJob(action.GetUserConfig(), action.GetAudioParams());
			_ProcessStructuralResults();
			res.IsEaten = true;
			res.ResultType = actions::ACTIONRESULT_ACTIVATE;
			return res;
		}
	}
	for (auto& b : _ditchBindings)
	{
		if (TryChangeState(b, false, source, value, state, action, device))
		{
			ProcessStructuralActionsOnJob(action.GetUserConfig(), action.GetAudioParams());
			_ProcessStructuralResults();
			res.IsEaten = true;
			res.ResultType = (TRIGSTATE_DEFAULT == GetState()) ?
				actions::ACTIONRESULT_DITCH :
				actions::ACTIONRESULT_DEFAULT;
			return res;
		}
	}

	return res;
}

ActionResult Trigger::QueueExternalControlAction(bool isActivate,
	bool isDown,
	const base::Action& action,
	std::uint64_t rigRevision)
{
	const auto eventTimeUsec = std::chrono::duration_cast<std::chrono::microseconds>(
		action.GetActionTime().time_since_epoch()).count();
	TriggerInputEdge edge{ rigRevision, _DirectBindingIndex,
		isActivate ? TRIGGER_CONTROL_ACTIVATE : TRIGGER_CONTROL_DITCH,
		isDown ? TRIGGER_EDGE_DOWN : TRIGGER_EDGE_UP, eventTimeUsec };
	edge.InputGeneration = _inputLossGeneration.load(std::memory_order_acquire);
	if (!_uiInputQueue.Push(edge))
		_PublishInputFallback(TRIGGER_INPUT_UI, edge);

	return {
		true,
		"",
		"",
		actions::ACTIONRESULT_DEFAULT,
		nullptr,
		std::weak_ptr<base::GuiElement>()
	};
}

ActionResult Trigger::QueueInputEvent(TriggerInputDomain domain,
	std::uint64_t rigRevision,
	TriggerSource source,
	unsigned int value,
	unsigned int state,
	const base::Action& action,
	const std::string& device,
	std::optional<std::int64_t> eventTimeUsec,
	std::optional<std::uint32_t> midiSample,
	std::optional<KeyboardTriggerReceipt>* admittedDown,
	std::optional<KeyboardTriggerReceipt>* matchedRelease,
	std::optional<TriggerAction::MidiCaptureSource> captureMidiSource, bool pressOnly)
{
	if (admittedDown) admittedDown->reset();
	if (matchedRelease) matchedRelease->reset();
	const auto inputGeneration = _inputLossGeneration.load(std::memory_order_acquire);
	auto enqueue = [&](TriggerControl control, std::uint16_t bindingIndex,
		DualBinding::TestResult match)
	{
		const auto edgeTimeUsec = eventTimeUsec ? *eventTimeUsec
			: std::chrono::duration_cast<std::chrono::microseconds>(
				action.GetActionTime().time_since_epoch()).count();
		TriggerInputEdge edge{ rigRevision, bindingIndex, control,
			match == DualBinding::MATCH_DOWN ? TRIGGER_EDGE_DOWN : TRIGGER_EDGE_UP,
			edgeTimeUsec, midiSample, inputGeneration, captureMidiSource };
		auto& queue = domain == TRIGGER_INPUT_UI ? _uiInputQueue : _jobInputQueue;
		if (!queue.Push(edge))
			_PublishInputFallback(domain, edge);
		if (admittedDown || matchedRelease)
		{
			const auto& binding = (control == TRIGGER_CONTROL_ACTIVATE ? _activateBindings : _ditchBindings)[bindingIndex];
			auto* output = match == DualBinding::MATCH_DOWN ? admittedDown : matchedRelease;
			if (output) *output = KeyboardTriggerReceipt{ control, bindingIndex, binding.Down(), binding.Release() };
		}
		if (source == TRIGGER_MIDI)
		{
			const char* stateLabel = "idle";
			switch (GetState())
			{
			case TRIGSTATE_RECORDING: stateLabel = "recording"; break;
			case TRIGSTATE_OVERDUBBING: stateLabel = "overdubbing"; break;
			case TRIGSTATE_PUNCHEDIN: stateLabel = "punch-in"; break;
			default: break;
			}
			std::cout << "[MIDI Trigger] trigger=\"" << Name()
				<< "\" control=" << (control == TRIGGER_CONTROL_ACTIVATE ? "activate" : "ditch")
				<< " edge=" << (edge.Edge == TRIGGER_EDGE_DOWN ? "down" : "up")
				<< " stateAtQueue=" << stateLabel << '\n';
		}
		return ActionResult{ true, "", "",
			actions::ACTIONRESULT_DEFAULT,
			nullptr, std::weak_ptr<base::GuiElement>() };
	};

	for (std::size_t i = 0u; i < _activateBindings.size() && i < _DirectBindingIndex; ++i)
	{
		const auto match = _activateBindings[i].Match(source, value, state, device);
		if (match == DualBinding::MATCH_DOWN || (!pressOnly && match == DualBinding::MATCH_RELEASE))
			return enqueue(TRIGGER_CONTROL_ACTIVATE, static_cast<std::uint16_t>(i), match);
	}
	for (std::size_t i = 0u; i < _ditchBindings.size() && i < _DirectBindingIndex; ++i)
	{
		const auto match = _ditchBindings[i].Match(source, value, state, device);
		if (match == DualBinding::MATCH_DOWN || (!pressOnly && match == DualBinding::MATCH_RELEASE))
			return enqueue(TRIGGER_CONTROL_DITCH, static_cast<std::uint16_t>(i), match);
	}
	return ActionResult::NoAction();
}

bool Trigger::QueueAdmittedKeyboardRelease(const KeyboardTriggerReceipt& receipt,
	std::uint64_t rigRevision, const base::Action& action)
{
	if (receipt.Down.TriggerSource != TRIGGER_KEY || !receipt.Release) return false;
	const auto& bindings = receipt.Control == TRIGGER_CONTROL_ACTIVATE ? _activateBindings : _ditchBindings;
	for (std::size_t index = 0u; index < bindings.size(); ++index)
	{
		const auto& binding = bindings[index];
		if (!(binding.Down() == receipt.Down) || binding.Release() != receipt.Release) continue;
		const auto time = std::chrono::duration_cast<std::chrono::microseconds>(
			action.GetActionTime().time_since_epoch()).count();
		TriggerInputEdge edge{ rigRevision, static_cast<std::uint16_t>(index), receipt.Control,
			TRIGGER_EDGE_UP, time };
		edge.InputGeneration = _inputLossGeneration.load(std::memory_order_acquire);
		if (!_uiInputQueue.Push(edge)) _PublishInputFallback(TRIGGER_INPUT_UI, edge);
		return true;
	}
	return false;
}

ActionResult Trigger::QueueMidiInputEvent(TriggerInputDomain domain,
	std::uint64_t rigRevision,
	const midi::MidiEvent& event,
	const base::Action& action,
	std::int64_t eventTimeUsec,
	const std::string& device,
	std::optional<TriggerAction::MidiCaptureSource> captureMidiSource,
	std::optional<KeyboardTriggerReceipt>* admittedDown, bool pressOnly)
{
	unsigned int value = 0u, state = 0u;
	if (!TryEncodeMidiEvent(event, value, state))
		return ActionResult::NoAction();
	return QueueInputEvent(domain, rigRevision, TRIGGER_MIDI, value, state, action,
		device, eventTimeUsec, event.sampleOffset, admittedDown, nullptr, captureMidiSource, pressOnly);
}

void Trigger::QueueAdmittedControlEnd(const KeyboardTriggerReceipt& receipt, TriggerInputDomain domain,
	std::uint64_t rigRevision, TriggerEdge kind, std::int64_t timeUsec, std::optional<std::uint32_t> midiSample)
{
	const auto& bindings = ControlBindings(receipt.Control);
	const auto binding = std::find_if(bindings.begin(), bindings.end(), [&](const auto& candidate)
	{
		return candidate.Down() == receipt.Down && candidate.Release() == receipt.Release;
	});
	if (binding == bindings.end()) return;
	TriggerInputEdge edge{rigRevision, static_cast<std::uint16_t>(binding - bindings.begin()),
		receipt.Control, kind, timeUsec, midiSample};
	edge.InputGeneration = _inputLossGeneration.load(std::memory_order_acquire);
	auto& queue = domain == TRIGGER_INPUT_UI ? _uiInputQueue : _jobInputQueue;
	if (!queue.Push(edge)) _PublishInputFallback(domain, edge);
	if (kind == TRIGGER_EDGE_CANCEL) RequestControlDrain();
}

void Trigger::OnTick(Time curTime,
	unsigned int samps,
	const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	OnTick(curTime, samps, cfg, params, 0u);
}

void Trigger::OnTick(Time curTime,
	unsigned int samps,
	const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params,
	std::uint64_t rigRevision,
	std::optional<std::uint32_t> blockStartSample)
{
	_currentAudioBlockStartSample = blockStartSample;
	// Claim before draining so a later cancellation can leave a fresh request.
	const bool drain = _controlDrainRequested.load(std::memory_order_acquire) &&
		_controlDrainRequested.exchange(false, std::memory_order_acq_rel);
	_ProcessStructuralResults();
	_ApplyReceiverRemovalAtAudioBoundary();
	const bool controlsReady = _ApplyControlFence(cfg, params);
	if (_retiringManualPunch && (_state != TRIGSTATE_PUNCHEDIN || EndPunchIn(cfg, params)))
	{
		_retiringManualPunch = false;
		_manualPunchOwner = 0u;
		_punchStartSample.reset();
	}
	const bool removing = _removingReceiver.load(std::memory_order_acquire) == _receiver.get() && _receiver;
	if (removing)
	{
		if (controlsReady) _ProcessQueuedInputActions(rigRevision, cfg, params);
	}
	else if (!_ProcessSourceLoss(cfg, params) && controlsReady && !_retiringManualPunch)
		_ProcessQueuedInputActions(rigRevision, cfg, params);
	if (drain && (_retiringManualPunch || !_uiInputQueue.Empty() || !_jobInputQueue.Empty() ||
		_uiFallbackPublicationCount.load(std::memory_order_acquire) != _consumedUiFallbackPublicationCount ||
		_jobFallbackPublicationCount.load(std::memory_order_acquire) != _consumedJobFallbackPublicationCount))
		RequestControlDrain();
	if (removing)
	{
		_PublishTriggerStateSnapshot();
		return;
	}

	bool isRecording = (TriggerState::TRIGSTATE_RECORDING == _state) ||
		(TriggerState::TRIGSTATE_OVERDUBBING == _state) ||
		(TriggerState::TRIGSTATE_PUNCHEDIN == _state);
	if (isRecording)
	{
		const bool pendingOwnsLive = _activeHistoryIndex &&
			_loopTakeHistory[*_activeHistoryIndex].Token == _pendingHistoryToken;
		if (pendingOwnsLive && (_pendingCompletion == STRUCTURAL_END_RECORDING ||
			_pendingCompletion == STRUCTURAL_END_OVERDUB ||
			_pendingCompletion == STRUCTURAL_DITCH ||
			_pendingCompletion == STRUCTURAL_DITCH_OVERDUB))
			_pendingRecordSamps += samps;
		else
			_recordSampCount.fetch_add(samps, std::memory_order_relaxed);
	}

	// BounceWriter bypasses Trigger::WriteBlock, so apply fades at the audio tick.
	std::size_t pendingMixerActions = 0u;
	for (std::size_t i = 0u; i < _delayedActionCount; ++i)
	{
		auto action = _delayedActions[i];
		action.SampsLeft = samps >= action.SampsLeft ? 0u : action.SampsLeft - samps;
		if (action.SampsLeft == 0u)
		{
			if (action.Mixer) action.Mixer->SetUnmutedLevel(action.Target);
		}
		else
			_delayedActions[pendingMixerActions++] = action;
	}
	_delayedActionCount = pendingMixerActions;

	_FlushDelayedPunchActions(samps);

	if (controlsReady && 0 != _debounceTimeMs && _pendingCompletion == STRUCTURAL_NONE)
	{
		// Eventually flick to new state (if held long enough).
		auto elapsedMs = Timer::GetElapsedSeconds(_lastActivateTime, curTime) * 1000.0;
		if (_isLastActivateDownRaw != _isLastActivateDown && elapsedMs > _debounceTimeMs)
		{
			_lastActivateTime = Timer::GetZero();
			_isLastActivateDown = _isLastActivateDownRaw;
			_currentInputMidiSample = _debouncedActivateMidiSample;
			_currentInputMidiSource = _debouncedActivateMidiSource;
			StateMachine(_isLastActivateDownRaw, true, cfg, params);
			_currentInputMidiSample.reset();
			_currentInputMidiSource.reset();
			_debouncedActivateMidiSample.reset();
			_debouncedActivateMidiSource.reset();
		}

		elapsedMs = Timer::GetElapsedSeconds(_lastDitchTime, curTime) * 1000.0;
		if (_isLastDitchDownRaw != _isLastDitchDown && elapsedMs > _debounceTimeMs)
		{
			_lastDitchTime = Timer::GetZero();
			_isLastDitchDown = _isLastDitchDownRaw;
			StateMachine(_isLastDitchDownRaw, false, cfg, params);
		}
	}
	_PublishTriggerStateSnapshot();
}

bool Trigger::CanEditRouting() const noexcept
{
	return _publishedCanEditRouting.load(std::memory_order_acquire) &&
		_uiInputQueue.Empty() && _jobInputQueue.Empty();
}

std::shared_ptr<base::BounceWriter> Trigger::CreateBounceWriter(
	const std::shared_ptr<audio::AudioMixer>& mixer)
{
	return std::make_shared<PreparedTriggerBounceWriter>(mixer);
}

bool Trigger::CanApplyCaptureRouting(bool receiverChanged) const noexcept
{
	return _publishedCanApplyCaptureRouting.load(std::memory_order_acquire) &&
		(!receiverChanged || !_publishedCapturePending.load(std::memory_order_acquire)) &&
		!HasPendingSourceLoss() &&
		_uiInputQueue.Empty() && _jobInputQueue.Empty();
}

bool Trigger::_CanEditRoutingAtAudioBoundary() const noexcept
{
	return _state == TRIGSTATE_DEFAULT &&
		!_isLastActivateDownRaw && !_isLastDitchDownRaw && !_isDitchDown &&
		_uiInputQueue.Empty() && _jobInputQueue.Empty() &&
		_uiFallbackPublicationCount.load(std::memory_order_acquire) == _consumedUiFallbackPublicationCount &&
		_jobFallbackPublicationCount.load(std::memory_order_acquire) == _consumedJobFallbackPublicationCount &&
		_delayedActionCount == 0u &&
		_delayedPunchActionCount == 0u &&
		_pendingCompletion == STRUCTURAL_NONE &&
		_structuralCommands.Empty() && _structuralResults.Empty() &&
		_jobStructuralActionsInFlight.load(std::memory_order_acquire) == 0u &&
		_loopTakeHistorySize == 0u;
}

bool Trigger::_CanApplyCaptureRoutingAtAudioBoundary() const noexcept
{
	return _state == TRIGSTATE_DEFAULT &&
		!HasPendingSourceLoss() &&
		!_isLastActivateDownRaw && !_isLastDitchDownRaw && !_isDitchDown &&
		_uiInputQueue.Empty() && _jobInputQueue.Empty() &&
		_uiFallbackPublicationCount.load(std::memory_order_acquire) == _consumedUiFallbackPublicationCount &&
		_jobFallbackPublicationCount.load(std::memory_order_acquire) == _consumedJobFallbackPublicationCount &&
		_delayedActionCount == 0u &&
		_delayedPunchActionCount == 0u &&
		_pendingCompletion == STRUCTURAL_NONE &&
		_structuralCommands.Empty() && _structuralResults.Empty() &&
		_jobStructuralActionsInFlight.load(std::memory_order_acquire) == 0u;
}

bool Trigger::CanQueueManualEdge(TriggerInputDomain domain) const noexcept
{
	return (domain == TRIGGER_INPUT_UI ? _uiInputQueue : _jobInputQueue).CanPush();
}

void Trigger::QueueManualEdge(TriggerInputDomain domain, TriggerInputEdge edge) noexcept
{
	edge.InputGeneration = _inputLossGeneration.load(std::memory_order_acquire);
	const auto stored = (domain == TRIGGER_INPUT_UI ? _uiInputQueue : _jobInputQueue).Push(edge);
	assert(stored);
	(void)stored;
}

void Trigger::_RetireManualDitchHolds() noexcept
{
	++_manualDitchEpoch;
	_manualDitchHolds = 0u;
	_isDitchDown = _isLastDitchDown = _isLastDitchDownRaw = false;
}

bool Trigger::_ApplyControlFence(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params) noexcept
{
	const auto requested = _requestedControlFence.load(std::memory_order_acquire);
	if (requested == _controlGeneration) return true;

	// Admission is closed until this receipt. Each lane is single-reader and
	// bounded, and the fence also accounts for the legacy overflow mailboxes.
	TriggerInputEdge discarded;
	for (std::size_t i = 0; i < _InputQueueCapacity && _uiInputQueue.Pop(discarded); ++i) {}
	for (std::size_t i = 0; i < _InputQueueCapacity && _jobInputQueue.Pop(discarded); ++i) {}
	for (std::size_t i = 0; i < _InputFallbackCount; ++i)
	{
		_consumedUiFallbackSequences[i] = _uiInputFallbacks[i].Sequence.load(std::memory_order_acquire);
		_consumedJobFallbackSequences[i] = _jobInputFallbacks[i].Sequence.load(std::memory_order_acquire);
	}
	_consumedUiFallbackPublicationCount = _uiFallbackPublicationCount.load(std::memory_order_acquire);
	_consumedJobFallbackPublicationCount = _jobFallbackPublicationCount.load(std::memory_order_acquire);
	for (auto& binding : _activateBindings) binding.Reset();
	for (auto& binding : _ditchBindings) binding.Reset();
	_isLastActivateDown = _isLastActivateDownRaw = false;
	_lastActivateTime = _lastDitchTime = Timer::GetZero();
	_debouncedActivateMidiSample.reset();
	_debouncedActivateMidiSource.reset();
	_manualActivateHolds = 0u;
	_pendingManualActivate = nullptr;
	_RetireManualDitchHolds();
	if (_state == TRIGSTATE_PUNCHEDIN && !EndPunchIn(cfg, params)) return false;
	_manualPunchOwner = 0u;
	_legacyPunchBinding.reset();
	_retiringManualPunch = false;
	_punchStartSample.reset();
	_controlGeneration = requested;
	_PublishTriggerStateSnapshot();
	_acknowledgedControlFence.store(requested, std::memory_order_release);
	return true;
}

const Trigger::RuntimeTriggerTake* Trigger::_EligibleDitchTake() const noexcept
{
	if (_activeHistoryIndex) return &_loopTakeHistory[*_activeHistoryIndex];
	return _loopTakeHistorySize ? &_loopTakeHistory[_loopTakeHistorySize - 1u] : nullptr;
}

void Trigger::_ApplyManualEdge(const TriggerInputEdge& edge,
	const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params) noexcept
{
	auto& gesture = *edge.Gesture;
	const bool down = edge.Edge == TRIGGER_EDGE_DOWN;
	const bool activate = edge.Control == TRIGGER_CONTROL_ACTIVATE;
	const bool current = edge.ManualGeneration == _controlGeneration &&
		edge.InputGeneration == _consumedInputLossGeneration &&
		edge.InputGeneration == _inputLossGeneration.load(std::memory_order_acquire) &&
		(!_receiver || _removingReceiver.load(std::memory_order_acquire) != _receiver.get());
	const auto sample = edge.MidiSample ? edge.MidiSample : _currentAudioBlockStartSample;
	const auto earlier = [&](std::optional<std::uint32_t> start)
	{
		return start && sample && (*sample - *start) >= 0x80000000u;
	};
	const auto* ditchTake = _EligibleDitchTake();
	const bool staleAnchor = (activate ? _activeHistoryIndex.has_value() : ditchTake != nullptr) &&
		earlier(ditchTake->StartSample);
	const auto debounceUsec = static_cast<std::int64_t>(_debounceTimeMs) * 1000;
	const bool bounced = gesture.PreviousReleaseUsec &&
		edge.EventTimeUsec - *gesture.PreviousReleaseUsec < debounceUsec;
	const auto priorState = _state;
	if (down && current && !gesture.IsHeld && !staleAnchor && !bounced)
	{
		gesture.PressTimeUsec = edge.EventTimeUsec;
		gesture.InputGeneration = edge.InputGeneration;
		_currentInputMidiSample = sample;
		_currentInputMidiSource = edge.CaptureMidiSource;
		if (activate && _state != TRIGSTATE_PUNCHEDIN)
		{
			const bool chord = _manualDitchHolds != 0u;
			StateMachine(true, true, cfg, params);
			if (_pendingCompletion != STRUCTURAL_NONE || _state != priorState)
			{
				gesture.IsHeld = true;
				++_manualActivateHolds;
				if (_pendingCompletion != STRUCTURAL_NONE) _pendingManualActivate = &gesture;
				if (chord) _RetireManualDitchHolds();
				if (_state == TRIGSTATE_PUNCHEDIN)
				{
					_manualPunchOwner = gesture.Id;
					_punchStartSample = sample;
					_activationOutcomeCount.fetch_add(1u, std::memory_order_release);
				}
			}
			else _isDitchDown = _manualDitchHolds != 0u;
		}
		else if (!activate && _state != TRIGSTATE_PUNCHEDIN)
		{
			gesture.IsHeld = true;
			gesture.DitchEpoch = _manualDitchEpoch;
			gesture.DitchToken = ditchTake ? ditchTake->Token : 0u;
			++_manualDitchHolds;
		}
		_currentInputMidiSample.reset();
		_currentInputMidiSource.reset();
	}
	else if (!down)
	{
		if (gesture.IsHeld && gesture.InputGeneration == _consumedInputLossGeneration)
		{
			const bool release = current && edge.Edge == TRIGGER_EDGE_UP &&
				edge.EventTimeUsec >= gesture.PressTimeUsec && !staleAnchor;
			if (activate)
			{
				if (_manualActivateHolds) --_manualActivateHolds;
				if (_manualPunchOwner == gesture.Id && _state == TRIGSTATE_PUNCHEDIN)
				{
					_currentInputMidiSample = release && !earlier(_punchStartSample) ? sample : _currentAudioBlockStartSample;
					if (!EndPunchIn(cfg, params)) _retiringManualPunch = true;
					else
					{
						_manualPunchOwner = 0u;
						_punchStartSample.reset();
						_activationOutcomeCount.fetch_add(1u, std::memory_order_release);
					}
					_currentInputMidiSample.reset();
				}
			}
			else if (gesture.DitchEpoch == _manualDitchEpoch && _manualDitchHolds)
			{
				--_manualDitchHolds;
				if (release && _state != TRIGSTATE_PUNCHEDIN && gesture.DitchToken &&
					ditchTake && gesture.DitchToken == ditchTake->Token)
				{
					_currentInputMidiSample = sample;
					Ditch(cfg, params);
					_currentInputMidiSample.reset();
					if (_pendingCompletion == STRUCTURAL_DITCH) _RetireManualDitchHolds();
				}
			}
		}
		gesture.Finished.store(true, std::memory_order_release);
	}
	_isLastActivateDown = _isLastActivateDownRaw = _manualActivateHolds != 0u;
	_isDitchDown = _isLastDitchDown = _isLastDitchDownRaw = _manualDitchHolds != 0u;
}

bool Trigger::_ApplyInputEdge(const TriggerInputEdge& edge,
	const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params) noexcept
{
	const auto removed = _removingReceiver.load(std::memory_order_acquire);
	if (edge.ManualSequence)
	{
		_ApplyManualEdge(edge, cfg, params);
		return true;
	}
	if (removed && removed == _receiver.get()) return false;
	if (edge.InputGeneration != _inputLossGeneration.load(std::memory_order_acquire)) return false;
	const bool isActivate = edge.Control == TRIGGER_CONTROL_ACTIVATE;
	const bool isDown = edge.Edge == TRIGGER_EDGE_DOWN;
	const auto admittedSample = edge.MidiSample ? edge.MidiSample : _currentAudioBlockStartSample;
	auto applyStateMachine = [&]()
	{
		const auto priorState = _state;
		_currentInputMidiSample = admittedSample;
		_currentInputMidiSource = edge.CaptureMidiSource;
		const auto changed = StateMachine(isDown, isActivate, cfg, params);
		if (priorState != _state)
		{
			if (_state == TRIGSTATE_PUNCHEDIN) _legacyPunchBinding = edge.BindingIndex;
			else _legacyPunchBinding.reset();
		}
		_currentInputMidiSample.reset();
		_currentInputMidiSource.reset();
		if (changed && isActivate && isDown && priorState != _state &&
			_pendingCompletion == STRUCTURAL_NONE)
			_activationOutcomeCount.fetch_add(1u, std::memory_order_release);
		return changed;
	};
	if (edge.BindingIndex == _DirectBindingIndex)
	{
		if (isActivate)
		{
			_isLastActivateDownRaw = isDown;
			_isLastActivateDown = isDown;
		}
		else
		{
			_isLastDitchDownRaw = isDown;
			_isLastDitchDown = isDown;
		}
		return applyStateMachine();
	}

	auto& bindings = isActivate ? _activateBindings : _ditchBindings;
	if (edge.BindingIndex >= bindings.size()) return false;
	if (edge.Edge == TRIGGER_EDGE_CANCEL)
	{
		if (bindings[edge.BindingIndex].ApplyResolved(DualBinding::MATCH_RELEASE) == DualBinding::MATCH_NONE)
			return false;
		if (isActivate)
		{
			_isLastActivateDown = _isLastActivateDownRaw = false;
			_debouncedActivateMidiSample.reset();
			_debouncedActivateMidiSource.reset();
			if (_legacyPunchBinding == edge.BindingIndex && _state == TRIGSTATE_PUNCHEDIN)
			{
				if (!EndPunchIn(cfg, params)) _retiringManualPunch = true;
				_legacyPunchBinding.reset();
			}
		}
		else _isDitchDown = _isLastDitchDown = _isLastDitchDownRaw = false;
		return true;
	}
	const auto match = bindings[edge.BindingIndex].ApplyResolved(
		isDown ? DualBinding::MATCH_DOWN : DualBinding::MATCH_RELEASE);
	if (match == DualBinding::MATCH_NONE || !IgnoreRepeats(isActivate, match)) return false;
	const auto eventDuration = std::chrono::duration_cast<Time::duration>(
		std::chrono::microseconds(edge.EventTimeUsec));
	if (!Debounce(isActivate, match, Time(eventDuration)))
	{
		if (isActivate)
		{
			_debouncedActivateMidiSample = admittedSample;
			_debouncedActivateMidiSource = edge.CaptureMidiSource;
		}
		return false;
	}
	if (isActivate)
	{
		_debouncedActivateMidiSample.reset();
		_debouncedActivateMidiSource.reset();
	}
	return applyStateMachine();
}

void Trigger::_ProcessQueuedInputActions(std::uint64_t rigRevision,
	const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params) noexcept
{
	const auto committed = [](const TriggerInputEdge& edge)
	{
		return !edge.ManualSequence || edge.ManualSequence <=
			edge.CommittedSequence->load(std::memory_order_acquire);
	};
	const auto before = [](const TriggerInputEdge& first, const TriggerInputEdge& second)
	{
		if (first.ManualSequence && second.ManualSequence)
			return first.ManualSequence <= second.ManualSequence;
		return first.EventTimeUsec <= second.EventTimeUsec;
	};
	const auto uiFallbackPublicationCount =
		_uiFallbackPublicationCount.load(std::memory_order_acquire);
	const auto jobFallbackPublicationCount =
		_jobFallbackPublicationCount.load(std::memory_order_acquire);
	if (uiFallbackPublicationCount == _consumedUiFallbackPublicationCount &&
		jobFallbackPublicationCount == _consumedJobFallbackPublicationCount)
	{
		for (std::size_t consumed = 0u; consumed < (_InputQueueCapacity * 2u); ++consumed)
		{
			if (_pendingCompletion != STRUCTURAL_NONE || _retiringManualPunch)
				return;
			TriggerInputEdge uiEdge, jobEdge, edge;
			// Producers publish accepted revisions monotonically. A future queue
			// head remains parked until that committed rig reaches the audio owner.
			const bool hasUi = _uiInputQueue.Peek(uiEdge) && uiEdge.RigRevision <= rigRevision;
			const bool hasJob = _jobInputQueue.Peek(jobEdge) && jobEdge.RigRevision <= rigRevision;
			if (!hasUi && !hasJob)
				return;
			const bool chooseUi = hasUi && (!hasJob || before(uiEdge, jobEdge));
			// Read the commit before refreshing an empty lane. An earlier batch may
			// have reached that lane between its peek and the other lane's peek.
			const auto& candidate = chooseUi ? uiEdge : jobEdge;
			if (!committed(candidate)) return;
			TriggerInputEdge other;
			if (candidate.ManualSequence &&
				(chooseUi ? !hasJob && _jobInputQueue.Peek(other) : !hasUi && _uiInputQueue.Peek(other)) &&
				other.RigRevision <= rigRevision && before(other, candidate))
				continue;
			if (chooseUi)
				_uiInputQueue.Pop(edge);
			else
				_jobInputQueue.Pop(edge);
			if (edge.RigRevision == rigRevision)
				_ApplyInputEdge(edge, cfg, params);
			else if (edge.Gesture && edge.Edge != TRIGGER_EDGE_DOWN)
				edge.Gesture->Finished.store(true, std::memory_order_release);
		}
		return;
	}

	std::array<TriggerInputEdge, _InputFallbackCount> uiFallbackEdges{};
	std::array<TriggerInputEdge, _InputFallbackCount> jobFallbackEdges{};
	std::array<std::uint64_t, _InputFallbackCount> uiFallbackSequences{};
	std::array<std::uint64_t, _InputFallbackCount> jobFallbackSequences{};
	std::array<bool, _InputFallbackCount> hasUiFallback{};
	std::array<bool, _InputFallbackCount> hasJobFallback{};
	for (std::size_t index = 0u; index < _InputFallbackCount; ++index)
	{
		hasUiFallback[index] = _uiInputFallbacks[index].ReadLatest(
			_consumedUiFallbackSequences[index], uiFallbackEdges[index], uiFallbackSequences[index]);
		hasJobFallback[index] = _jobInputFallbacks[index].ReadLatest(
			_consumedJobFallbackSequences[index], jobFallbackEdges[index], jobFallbackSequences[index]);
	}

	constexpr auto maxActions = (_InputQueueCapacity * 2u) + (_InputFallbackCount * 2u);
	for (std::size_t consumed = 0u; consumed < maxActions; ++consumed)
	{
		if (_pendingCompletion != STRUCTURAL_NONE || _retiringManualPunch)
			break;
		TriggerInputEdge uiEdge, jobEdge;
		const bool hasUi = _uiInputQueue.Peek(uiEdge);
		const bool hasJob = _jobInputQueue.Peek(jobEdge);
		int selectedDomain = -1;
		std::size_t selectedFallback = _InputFallbackCount;
		std::int64_t selectedTime = (std::numeric_limits<std::int64_t>::max)();
		auto consider = [&](int domain, std::size_t fallbackIndex, bool available,
			const TriggerInputEdge& candidate)
		{
			// Input dispatch can publish the next rig before its audio boundary.
			// Preserve that revision's release in both queues and fallback mailboxes.
			if (available && committed(candidate) && candidate.RigRevision <= rigRevision && (candidate.EventTimeUsec < selectedTime ||
				(candidate.EventTimeUsec == selectedTime &&
					(selectedDomain < 0 || domain < selectedDomain ||
						(domain == selectedDomain && fallbackIndex < selectedFallback)))))
			{
				selectedDomain = domain;
				selectedFallback = fallbackIndex;
				selectedTime = candidate.EventTimeUsec;
			}
		};
		// Stable equal-time priority: UI queue, UI mailboxes, job queue, job mailboxes.
		consider(0, 0u, hasUi, uiEdge);
		for (std::size_t index = 0u; index < _InputFallbackCount; ++index)
			consider(1, index, hasUiFallback[index], uiFallbackEdges[index]);
		consider(2, 0u, hasJob, jobEdge);
		for (std::size_t index = 0u; index < _InputFallbackCount; ++index)
			consider(3, index, hasJobFallback[index], jobFallbackEdges[index]);
		TriggerInputEdge edge;
		switch (selectedDomain)
		{
		case 0: _uiInputQueue.Pop(edge); break;
		case 1:
			edge = uiFallbackEdges[selectedFallback];
			hasUiFallback[selectedFallback] = false;
			_consumedUiFallbackSequences[selectedFallback] = uiFallbackSequences[selectedFallback];
			break;
		case 2: _jobInputQueue.Pop(edge); break;
		case 3:
			edge = jobFallbackEdges[selectedFallback];
			hasJobFallback[selectedFallback] = false;
			_consumedJobFallbackSequences[selectedFallback] = jobFallbackSequences[selectedFallback];
			break;
		default: goto input_fallbacks_consumed;
		}
		if (edge.RigRevision != rigRevision) continue;
		_ApplyInputEdge(edge, cfg, params);
	}
	input_fallbacks_consumed:
	// Keep the fast path disabled until a paused merge has consumed every observed mailbox value.
	if (_InputFallbacksConsumed(_uiInputFallbacks, _consumedUiFallbackSequences))
		_consumedUiFallbackPublicationCount = uiFallbackPublicationCount;
	if (_InputFallbacksConsumed(_jobInputFallbacks, _consumedJobFallbackSequences))
		_consumedJobFallbackPublicationCount = jobFallbackPublicationCount;
}

std::size_t Trigger::_InputFallbackIndex(const TriggerInputEdge& edge) noexcept
{
	const auto bindingIndex = edge.BindingIndex == _DirectBindingIndex ?
		_InputFallbackBindingCapacity : static_cast<std::size_t>(edge.BindingIndex);
	if (bindingIndex >= _InputFallbackBindingsPerControl)
		return _InputFallbackCount;
	const auto controlOffset = edge.Control == TRIGGER_CONTROL_ACTIVATE ?
		0u : _InputFallbackBindingsPerControl;
	return controlOffset + bindingIndex;
}

void Trigger::_PublishInputFallback(TriggerInputDomain domain,
	const TriggerInputEdge& edge) noexcept
{
	const auto index = _InputFallbackIndex(edge);
	if (index >= _InputFallbackCount)
		return;
	auto& fallbacks = domain == TRIGGER_INPUT_UI ? _uiInputFallbacks : _jobInputFallbacks;
	fallbacks[index].Publish(edge);
	auto& publicationCount = domain == TRIGGER_INPUT_UI ?
		_uiFallbackPublicationCount : _jobFallbackPublicationCount;
	publicationCount.fetch_add(1u, std::memory_order_release);
}

bool Trigger::_InputFallbacksConsumed(
	const std::array<InputFallback, _InputFallbackCount>& fallbacks,
	const std::array<std::uint64_t, _InputFallbackCount>& consumedSequences) const noexcept
{
	for (std::size_t index = 0u; index < _InputFallbackCount; ++index)
	{
		if (fallbacks[index].Sequence.load(std::memory_order_acquire) != consumedSequences[index])
			return false;
	}
	return true;
}

void Trigger::InputFallback::Publish(const TriggerInputEdge& edge) noexcept
{
	Sequence.fetch_add(1u, std::memory_order_acq_rel);
	RigRevision.store(edge.RigRevision, std::memory_order_relaxed);
	InputGeneration.store(edge.InputGeneration, std::memory_order_relaxed);
	BindingIndex.store(edge.BindingIndex, std::memory_order_relaxed);
	Control.store(static_cast<std::uint8_t>(edge.Control), std::memory_order_relaxed);
	Edge.store(static_cast<std::uint8_t>(edge.Edge), std::memory_order_relaxed);
	EventTimeUsec.store(edge.EventTimeUsec, std::memory_order_relaxed);
	MidiSample.store(edge.MidiSample.value_or(0u), std::memory_order_relaxed);
	HasMidiSample.store(edge.MidiSample.has_value(), std::memory_order_relaxed);
	CaptureMidiChannel.store(edge.CaptureMidiSource ? edge.CaptureMidiSource->EffectiveChannel : 16u, std::memory_order_relaxed);
	const auto device = edge.CaptureMidiSource ? edge.CaptureMidiSource->DeviceIndex : std::nullopt;
	CaptureMidiDeviceIndex.store(device ? *device : 65536u, std::memory_order_relaxed);
	Sequence.fetch_add(1u, std::memory_order_release);
}

bool Trigger::InputFallback::ReadLatest(std::uint64_t consumedSequence,
	TriggerInputEdge& edge,
	std::uint64_t& observedSequence) const noexcept
{
	const auto before = Sequence.load(std::memory_order_acquire);
	if (before == 0u || before == consumedSequence || (before & 1u) != 0u)
		return false;
	edge.RigRevision = RigRevision.load(std::memory_order_relaxed);
	edge.InputGeneration = InputGeneration.load(std::memory_order_relaxed);
	edge.BindingIndex = BindingIndex.load(std::memory_order_relaxed);
	edge.Control = static_cast<TriggerControl>(Control.load(std::memory_order_relaxed));
	edge.Edge = static_cast<TriggerEdge>(Edge.load(std::memory_order_relaxed));
	edge.EventTimeUsec = EventTimeUsec.load(std::memory_order_relaxed);
	edge.MidiSample = HasMidiSample.load(std::memory_order_relaxed)
		? std::optional<std::uint32_t>(MidiSample.load(std::memory_order_relaxed))
		: std::nullopt;
	const auto captureChannel = CaptureMidiChannel.load(std::memory_order_relaxed);
	edge.CaptureMidiSource.reset();
	if (captureChannel < 16u)
	{
		const auto device = CaptureMidiDeviceIndex.load(std::memory_order_relaxed);
		edge.CaptureMidiSource = TriggerAction::MidiCaptureSource{captureChannel,
			device < 65536u ? std::optional(static_cast<std::uint16_t>(device)) : std::nullopt};
	}
	const auto after = Sequence.load(std::memory_order_acquire);
	if (before != after || (after & 1u) != 0u)
		return false;
	observedSequence = after;
	return true;
}

void Trigger::_PublishTriggerStateSnapshot() noexcept
{
	_publishedLiveSessionToken.store(_activeHistoryIndex ?
		_loopTakeHistory[*_activeHistoryIndex].Token : 0u, std::memory_order_release);
	_publishedActivateInputDown.store(_isLastActivateDownRaw, std::memory_order_release);
	_publishedDitchInputDown.store(_isLastDitchDownRaw, std::memory_order_release);
	_publishedTriggerDitchDown.store(_isDitchDown, std::memory_order_release);
	_publishedTriggerState.store(static_cast<std::uint8_t>(_state), std::memory_order_release);
	_publishedCanEditRouting.store(_CanEditRoutingAtAudioBoundary(), std::memory_order_release);
	_publishedCanApplyCaptureRouting.store(_CanApplyCaptureRoutingAtAudioBoundary(), std::memory_order_release);
}

bool Trigger::AddBinding(DualBinding activate, DualBinding ditch)
{
	if (_activateBindings.size() >= _InputFallbackBindingCapacity ||
		_ditchBindings.size() >= _InputFallbackBindingCapacity)
		return false;
	_activateBindings.push_back(activate);
	_ditchBindings.push_back(ditch);
	return true;
}

void Trigger::RemoveBinding(DualBinding activate, DualBinding ditch)
{
	auto foundBinding = std::find(_activateBindings.begin(), _activateBindings.end(), activate);
	if (foundBinding != _activateBindings.end())
		_activateBindings.erase(foundBinding);

	foundBinding = std::find(_ditchBindings.begin(), _ditchBindings.end(), ditch);
	if (foundBinding != _ditchBindings.end())
		_ditchBindings.erase(foundBinding);
}

void Trigger::ClearBindings()
{
	_activateBindings.clear();
	_ditchBindings.clear();
}

void Trigger::AddInputChannel(unsigned int chan)
{
	_inputChannels.push_back(chan);

	_UpdateBehaviour();
}

void Trigger::RemoveInputChannel(unsigned int chan)
{
	auto inChan = std::find(_inputChannels.begin(), _inputChannels.end(), chan);
	if (inChan != _inputChannels.end())
		_inputChannels.erase(inChan);

	_UpdateBehaviour();
}

void Trigger::ClearInputChannels()
{
	_inputChannels.clear();

	_UpdateBehaviour();
}

void Trigger::AddMidiInputDevice(std::string device)
{
	if (device.empty())
		return;

	if (_midiInputDevices.end() == std::find(_midiInputDevices.begin(), _midiInputDevices.end(), device))
		_midiInputDevices.push_back(std::move(device));
}

void Trigger::SetReceiver(std::shared_ptr<base::ActionReceiver> receiver)
{
	const bool changed = _acceptedRouteIdentity.load(std::memory_order_acquire) != receiver.get();
	if (changed) _acceptedRouteRevision.fetch_add(1u, std::memory_order_acq_rel);
	ActionSender::SetReceiver(std::move(receiver));
	_acceptedRouteIdentity.store(_receiver.get(), std::memory_order_release);
	if (changed) _acceptedRouteRevision.fetch_add(1u, std::memory_order_release);
	_RefreshNextOverdubSource();
}

bool Trigger::RoutesToStation(const std::shared_ptr<Station>& station) const noexcept
{
	const auto before = _acceptedRouteRevision.load(std::memory_order_acquire);
	return !(before & 1u) && station && station.get() == _acceptedRouteIdentity.load(std::memory_order_acquire)
		&& before == _acceptedRouteRevision.load(std::memory_order_acquire);
}

bool Trigger::BindNextOverdubSource(const std::shared_ptr<Station>& station, const std::shared_ptr<LoopTake>& source)
{
	// Do not touch ActionSender::_receiver: routing swaps that shared_ptr on audio.
	const auto revision = _acceptedRouteRevision.load(std::memory_order_acquire);
	if ((revision & 1u) || !station || station.get() != _acceptedRouteIdentity.load(std::memory_order_acquire) ||
		revision != _acceptedRouteRevision.load(std::memory_order_acquire))
	{
		_nextSourceStatus = "Overdub source is not on the current trigger route";
		return false;
	}
	const auto rejection = station->OverdubSourceRejection(source);
	if (!rejection.empty()) { _nextSourceStatus = rejection; return false; }
	if (_nextSourceVersionAllocator == std::numeric_limits<std::uint64_t>::max())
	{
		_nextSourceStatus = "Restart Jamma to arm another overdub source";
		return false;
	}
	_nextSourceStation = station;
	_nextSource = source;
	_nextSourceId = source->Id();
	_nextSourceRouteRevision = revision;
	_nextSourceInvalid = false;
	_nextSourceVersion = ++_nextSourceVersionAllocator;
	_nextSourceStatus = "Next overdub source armed";
	_publishedNextSourceVersion.store(_nextSourceVersion, std::memory_order_release);
	return true;
}

void Trigger::ClearNextOverdubSource()
{
	_publishedNextSourceVersion.store(0u, std::memory_order_release);
	_nextSourceVersion = 0u;
	_nextSourceStation.reset();
	_nextSource.reset();
	_nextSourceId.clear();
	_nextSourceInvalid = false;
	_nextSourceStatus.clear();
}

void Trigger::_RefreshNextOverdubSource()
{
	if (!_nextSourceVersion || _nextSourceInvalid) return;
	const auto revision = _acceptedRouteRevision.load(std::memory_order_acquire);
	if (revision & 1u) return; // A routing boundary is in progress; admission will retry/reject.
	const auto station = _nextSourceStation.lock();
	const auto source = _nextSource.lock();
	if (!station || revision != _nextSourceRouteRevision ||
		station.get() != _acceptedRouteIdentity.load(std::memory_order_acquire) ||
		_removingReceiver.load(std::memory_order_acquire) == station.get() ||
		!station->ContainsOverdubSource(source))
	{
		_nextSourceInvalid = true;
		_nextSourceStatus = "Next overdub source is no longer available; clear or rebind it";
	}
}

std::shared_ptr<LoopTake> Trigger::NextOverdubSource()
{
	_RefreshNextOverdubSource();
	return _nextSourceInvalid ? nullptr : _nextSource.lock();
}

void Trigger::ApplyCaptureRouting(std::shared_ptr<base::ActionReceiver>& receiver,
	std::vector<unsigned int>& inputChannels,
	std::vector<std::string>& midiInputDevices,
	std::shared_ptr<audio::AudioMixer>& overdubMixer,
	std::shared_ptr<base::BounceWriter>& overdubWriter) noexcept
{
	// Odd/even guards the raw identity observation. Strings/weak ownership stay
	// on the Scene owner; a later boundary makes an armed route conservatively stale.
	const bool changed = _receiver.get() != receiver.get();
	if (changed) _acceptedRouteRevision.fetch_add(1u, std::memory_order_acq_rel);
	_receiver.swap(receiver);
	_acceptedRouteIdentity.store(_receiver.get(), std::memory_order_release);
	if (changed) _acceptedRouteRevision.fetch_add(1u, std::memory_order_release);
	_inputChannels.swap(inputChannels);
	_midiInputDevices.swap(midiInputDevices);
	_overdubMixer.swap(overdubMixer);
	_overdubWriter.swap(overdubWriter);
}

TriggerState Trigger::GetState() const
{
	return static_cast<TriggerState>(_publishedTriggerState.load(std::memory_order_acquire));
}

bool Trigger::IsActivateInputDown() const
{
	return _publishedActivateInputDown.load(std::memory_order_acquire);
}

bool Trigger::IsDitchInputDown() const
{
	return _publishedDitchInputDown.load(std::memory_order_acquire);
}

bool Trigger::IsDitchDown() const
{
	return _publishedTriggerDitchDown.load(std::memory_order_acquire);
}

void Trigger::RequestReceiverRemoval(base::ActionReceiver* receiver) noexcept
{
	_receiverRemovalReady.store(false, std::memory_order_relaxed);
	if (_receiver.get() == receiver) _inputLossGeneration.fetch_add(1u, std::memory_order_release);
	_removingReceiver.store(receiver, std::memory_order_release);
}

void Trigger::_ApplyReceiverRemovalAtAudioBoundary() noexcept
{
	const auto removed = _removingReceiver.load(std::memory_order_acquire);
	if (!removed || _receiverRemovalReady.load(std::memory_order_acquire)) return;
	const bool removingBinding = _receiver.get() == removed;
	const bool removingActive = _activeHistoryIndex && _loopTakeHistory[*_activeHistoryIndex].Session &&
		_loopTakeHistory[*_activeHistoryIndex].Session->Receiver.get() == removed;
	if (removingBinding || removingActive)
	{
		// Generation invalidates queued activations; a held release cannot hit a new binding.
		_ResetInputAfterSourceLoss();
		_delayedActionCount = _delayedPunchActionCount = 0u;
		_pendingDitchDelayedActionCount = _pendingDitchDelayedPunchActionCount = 0u;
		_state = TRIGSTATE_DEFAULT;
	}
	if (_pendingCompletion != STRUCTURAL_NONE || !_structuralCommands.Empty() ||
		!_structuralResults.Empty() || _jobStructuralActionsInFlight.load(std::memory_order_acquire) != 0u) return;
	for (size_t i = _loopTakeHistorySize; i > 0; --i)
	{
		const auto session = _loopTakeHistory[i - 1u].Session;
		if (_loopTakeHistory[i - 1u].Receiver == removed)
		{
			// A trigger may have been rebound while older history still owns
			// latency-delayed mixer/punch borrowers. Retire those by token even
			// when its current binding and active capture belong to a survivor.
			const auto token = _loopTakeHistory[i - 1u].Token;
			const auto discard = [token](auto& actions, auto& count) noexcept {
				size_t kept = 0u;
				for (size_t j = 0u; j < count; ++j)
					if (actions[j].Token != token) actions[kept++] = actions[j];
				count = kept;
			};
			discard(_delayedActions, _delayedActionCount);
			discard(_delayedPunchActions, _delayedPunchActionCount);
			discard(_pendingDitchDelayedActions, _pendingDitchDelayedActionCount);
			discard(_pendingDitchDelayedPunchActions, _pendingDitchDelayedPunchActionCount);
			_ReleaseSourceMuteClaim(session);
			if (session) session->RetiredByAudio.store(true, std::memory_order_release);
			_EraseHistory(i - 1u);
		}
	}
	if (removingBinding || removingActive)
	{
		_sourceLossScanRequested.store(false, std::memory_order_release);
		_activationReleaseRequested.store(false, std::memory_order_release);
		_publishedCapturePending.store(false, std::memory_order_release);
	}
	_receiverRemovalReady.store(true, std::memory_order_release);
}

void Trigger::CompleteReceiverRemovalOnJob()
{
	if (!ReceiverRemovalReady()) return;
	const auto removed = _removingReceiver.load(std::memory_order_acquire);
	size_t kept = 0u;
	for (size_t i = 0u; i < _jobTakeHistorySize; ++i)
		if (_jobTakeHistory[i].Receiver.get() != removed)
		{
			_jobTakeHistory[kept] = _jobTakeHistory[i];
			_jobTakeTokens[kept++] = _jobTakeTokens[i];
		}
	for (size_t i = kept; i < _jobTakeHistorySize; ++i) { _jobTakeHistory[i] = {}; _jobTakeTokens[i] = 0u; }
	_jobTakeHistorySize = kept;
	_PublishJobHistory();
	for (auto& session : _captureSessions)
		if (session && session->Receiver.get() == removed && session->RetiredByAudio.load(std::memory_order_acquire))
		{ session.reset(); --_captureSessionCount; }
	// Audio removed every borrower before publishing readiness.
	_removingReceiver.store(nullptr, std::memory_order_release);
	_receiverRemovalReady.store(false, std::memory_order_release);
}

void Trigger::Reset()
{
	ClearNextOverdubSource();
	for (auto& session : _captureSessions) _ReleaseSourceMuteClaim(session.get());
	_sourceLossScanRequested.store(false, std::memory_order_release);
	_activationReleaseRequested.store(false, std::memory_order_release);
	_publishedCapturePending.store(false, std::memory_order_release);
	_consumedInputLossGeneration = _inputLossGeneration.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	_publishedInputLossGeneration.store(_consumedInputLossGeneration, std::memory_order_release);
	_state = TRIGSTATE_DEFAULT;
	_manualActivateHolds = 0u;
	_pendingManualActivate = nullptr;
	_manualPunchOwner = 0u;
	_legacyPunchBinding.reset();
	_retiringManualPunch = false;
	_RetireManualDitchHolds();
	_pendingStartSample.reset();
	_punchStartSample.reset();
	_isDitchDown = false;
	_isLastActivateDown = false;
	_isLastDitchDown = false;
	_isLastActivateDownRaw = false;
	_isLastDitchDownRaw = false;
	_lastActivateTime = Timer::GetZero();
	_lastDitchTime = Timer::GetZero();
	
	for (auto& b : _activateBindings)
		b.Reset();

	for (auto& b : _ditchBindings)
		b.Reset();

	_state = TriggerState::TRIGSTATE_DEFAULT;
	_PublishTriggerStateSnapshot();
	_recordSampCount = 0;
	_currentInputMidiSample.reset();
	_currentInputMidiSource.reset();
	_debouncedActivateMidiSample.reset();
	_debouncedActivateMidiSource.reset();
	_loopTakeHistorySize = 0u;
	_activeHistoryIndex.reset();
	_delayedActionCount = 0u;
	_delayedPunchActionCount = 0u;
	_pendingCompletion = STRUCTURAL_NONE;
	_pendingSequence = 0u;
	_pendingHistoryToken = 0u;
	_pendingDitchDelayedActionCount = 0u;
	_pendingDitchDelayedPunchActionCount = 0u;
	_structuralCommands.Clear();
	_structuralResults.Clear();
	// Reset is a stopped-reader operation: erase borrowers before releasing job pins.
	_loopTakeHistory.fill(RuntimeTriggerTake{});
	for (auto& session : _captureSessions) session.reset();
	_captureSessionCount = 0u;
	for (std::size_t i = 0u; i < _jobTakeHistorySize; ++i)
	{
		_jobTakeHistory[i] = TriggerTake{};
		_jobTakeTokens[i] = 0u;
	}
	_jobTakeHistorySize = 0u;
	_PublishJobHistory();
	_uiInputQueue.Clear();
	_jobInputQueue.Clear();
	for (auto& fallback : _uiInputFallbacks)
		fallback.Sequence.store(0u, std::memory_order_release);
	for (auto& fallback : _jobInputFallbacks)
		fallback.Sequence.store(0u, std::memory_order_release);
	_uiFallbackPublicationCount.store(0u, std::memory_order_release);
	_jobFallbackPublicationCount.store(0u, std::memory_order_release);
	_consumedUiFallbackSequences.fill(0u);
	_consumedJobFallbackSequences.fill(0u);
	_consumedUiFallbackPublicationCount = 0u;
	_consumedJobFallbackPublicationCount = 0u;
}

std::string Trigger::Name() const
{
	const auto name = _name.load(std::memory_order_acquire);
	return name ? *name : std::string();
}

void Trigger::SetName(std::string name)
{
	SetName(std::make_shared<const std::string>(std::move(name)));
}

void Trigger::SetName(std::shared_ptr<const std::string> name) noexcept
{
	_name.store(std::move(name), std::memory_order_release);
}

std::vector<TriggerTake> Trigger::GetTakes() const
{
	const auto history = _publishedTakeHistory.load(std::memory_order_acquire);
	return history ? *history : std::vector<TriggerTake>();
}

void Trigger::RestoreTakes(std::vector<TriggerTake> takes,
	std::vector<std::pair<std::shared_ptr<base::TriggerPunchTarget>,
		std::shared_ptr<base::TriggerPunchTarget>>> pins)
{
	// Restore the most recent entries into both bounded ledgers before audio starts.
	const auto first = takes.size() > _HistoryCapacity ? takes.size() - _HistoryCapacity : 0u;
	for (auto index = first; index < takes.size(); ++index)
	{
		const auto slot = _loopTakeHistorySize++;
		const auto token = _nextHistoryToken++;
		_loopTakeHistory[slot].SourceType = takes[index].SourceType;
		_loopTakeHistory[slot].Token = token;
		// Historical ownership is explicit; the current rig target may differ.
		// Leave absent owners unresolved rather than ditching an unrelated station.
		_loopTakeHistory[slot].Receiver = takes[index].Receiver.get();
		if (index < pins.size())
		{
			auto session = std::make_unique<CaptureSession>();
			session->Token = token;
			session->Receiver = takes[index].Receiver;
			session->SourceTake = std::move(pins[index].first);
			session->TargetTake = std::move(pins[index].second);
			session->PublishedToAudio.store(true, std::memory_order_relaxed);
			if (!session->TargetTake)
			{
				session->CancellationRequested.store(true, std::memory_order_relaxed);
				_sourceLossScanRequested.store(true, std::memory_order_release);
			}
			_loopTakeHistory[slot].Session = session.get();
			_loopTakeHistory[slot].SourceTake = session->SourceTake.get();
			_loopTakeHistory[slot].TargetTake = session->TargetTake.get();
			for (auto& entry : _captureSessions)
				if (!entry) { entry = std::move(session); ++_captureSessionCount; break; }
		}
		_jobTakeHistory[slot] = std::move(takes[index]);
		_jobTakeTokens[slot] = token;
		++_jobTakeHistorySize;
	}
	_PublishJobHistory();
}

void Trigger::WriteBlock(const std::shared_ptr<MultiAudioSink> dest,
	const float* srcBuf,
	unsigned int numSamps,
	unsigned int destChannel)
{
	PreparedTriggerBounceWriter::Write(_overdubMixer, dest, srcBuf, numSamps, destChannel);
	// Preserve the legacy direct writer contract; prepared captures advance per block.
	if (dest && srcBuf && _overdubMixer)
		_overdubMixer->Offset(numSamps);
}

std::optional<std::size_t> Trigger::_FindJobHistory(std::uint64_t token) const noexcept
{
	for (std::size_t i = 0u; i < _jobTakeHistorySize; ++i)
		if (_jobTakeTokens[i] == token) return i;
	return std::nullopt;
}

void Trigger::_PublishJobHistory()
{
	auto history = std::make_shared<const std::vector<TriggerTake>>(
		_jobTakeHistory.begin(), _jobTakeHistory.begin() + _jobTakeHistorySize);
	_publishedTakeHistory.store(std::move(history), std::memory_order_release);
}

bool Trigger::_QueueStructuralCommand(TriggerAction::TriggerActionType actionType,
	StructuralCompletion completion,
	std::uint64_t historyToken,
	unsigned long sampleCount,
	bool applyToTargetTake,
	bool applyToSourceTake,
	bool applyToTargetAudio,
	bool applyToTargetMidi,
	bool sourceLossCancellation) noexcept
{
	StructuralCommand command;
	command.Sequence = _nextStructuralSequence++;
	command.ActionType = actionType;
	command.Completion = completion;
	command.HistoryToken = historyToken;
	command.SampleCount = sampleCount;
	command.MidiSample = _currentInputMidiSample;
	command.CaptureMidiSource = _currentInputMidiSource;
	command.PreDelayMs = _preDelayMs;
	command.ApplyToTargetTake = applyToTargetTake;
	command.ApplyToSourceTake = applyToSourceTake;
	command.ApplyToTargetAudio = applyToTargetAudio;
	command.ApplyToTargetMidi = applyToTargetMidi;
	command.IsSourceLossCancellation = sourceLossCancellation;
	// Loss arriving after edge validation cannot bless that edge with a newer epoch.
	command.InputGeneration = _consumedInputLossGeneration;
	if (actionType == TriggerAction::TRIGGER_OVERDUB_START)
		command.NextSourceVersion = _publishedNextSourceVersion.load(std::memory_order_acquire);
	if (!_structuralCommands.Push(command))
	{
		_structuralCommandDropCount.fetch_add(1u, std::memory_order_relaxed);
		return false;
	}
	if (completion != STRUCTURAL_NONE)
	{
		_pendingPriorState = _state;
		_pendingPriorActiveIndex = _activeHistoryIndex;
		_pendingCompletion = completion;
		_pendingSequence = command.Sequence;
		_pendingHistoryToken = historyToken;
		_pendingStartSample = _currentInputMidiSample;
		_pendingRecordSamps = 0u;
		_pendingDitchDelayedActionCount = 0u;
		_pendingDitchDelayedPunchActionCount = 0u;
	}
	return true;
}

void Trigger::_SuspendSessionActions(std::uint64_t token) noexcept
{
	std::size_t kept = 0u;
	for (std::size_t i = 0u; i < _delayedActionCount; ++i)
		if (_delayedActions[i].Token == token)
			_pendingDitchDelayedActions[_pendingDitchDelayedActionCount++] = _delayedActions[i];
		else _delayedActions[kept++] = _delayedActions[i];
	_delayedActionCount = kept;
	kept = 0u;
	for (std::size_t i = 0u; i < _delayedPunchActionCount; ++i)
		if (_delayedPunchActions[i].Token == token)
			_pendingDitchDelayedPunchActions[_pendingDitchDelayedPunchActionCount++] = _delayedPunchActions[i];
		else _delayedPunchActions[kept++] = _delayedPunchActions[i];
	_delayedPunchActionCount = kept;
}

void Trigger::_FlushDelayedPunchActions(unsigned int samps) noexcept
{
	std::size_t write = 0u;
	for (std::size_t i = 0u; i < _delayedPunchActionCount; ++i)
	{
		auto delayed = _delayedPunchActions[i];
		delayed.SampsLeft = samps >= delayed.SampsLeft ? 0u : delayed.SampsLeft - samps;
		if (delayed.SampsLeft == 0u)
		{
			if (delayed.TargetTake)
			{
				if (delayed.IsPunchIn) delayed.TargetTake->TriggerPunchInAudio();
				else delayed.TargetTake->TriggerPunchOutAudio();
			}
		}
		else
			_delayedPunchActions[write++] = delayed;
	}
	_delayedPunchActionCount = write;
}

bool Trigger::HasPendingSourceLoss() const noexcept
{
	return _sourceLossScanRequested.load(std::memory_order_acquire) ||
		_activationReleaseRequested.load(std::memory_order_acquire) ||
		_inputLossGeneration.load(std::memory_order_acquire) !=
		_publishedInputLossGeneration.load(std::memory_order_acquire);
}

void Trigger::ConfirmMidiAvailabilityOnJob(const std::vector<std::string>& availableNames,
	const std::vector<std::string>& lostNames, bool activationEndpointLost,
	bool configuredCaptureSourceLost)
{
	_confirmedMidiNames = availableNames;
	_hasConfirmedMidiAvailability = true;
	bool affected = activationEndpointLost || configuredCaptureSourceLost;
	const auto liveToken = _publishedLiveSessionToken.load(std::memory_order_acquire);
	for (const auto& session : _captureSessions)
		if (session && !session->RetiredByAudio.load(std::memory_order_acquire) &&
			(!session->TargetTake || session->TargetTake->HasPendingTriggerCapture()))
		{
			const bool published = session->PublishedToAudio.load(std::memory_order_acquire);
			if (activationEndpointLost && (!published ||
				session->Token == _publishedLiveSessionToken.load(std::memory_order_acquire)))
			{
				session->CancellationRequested.store(true, std::memory_order_release);
				_sourceLossScanRequested.store(true, std::memory_order_release);
			}
			for (const auto& name : session->MidiDeviceNames)
				if (std::find(lostNames.begin(), lostNames.end(), name) != lostNames.end())
				{
					session->CancellationRequested.store(true, std::memory_order_release);
					_sourceLossScanRequested.store(true, std::memory_order_release);
					affected |= session->Token == liveToken;
					break;
				}
		}
	if (activationEndpointLost)
	{
		_activationReleaseToken.store(_publishedLiveSessionToken.load(std::memory_order_acquire),
			std::memory_order_relaxed);
		_activationReleaseRequested.store(true, std::memory_order_release);
	}
	if (affected) _inputLossGeneration.fetch_add(1u, std::memory_order_release);
}

void Trigger::ConfirmAudioAvailabilityOnJob(std::uint64_t streamEpoch,
	const std::string& deviceName, unsigned int availableChannels)
{
	const bool replaced = streamEpoch != _confirmedAudioStreamEpoch || deviceName != _confirmedAudioDeviceName;
	_confirmedAudioStreamEpoch = streamEpoch;
	_confirmedAudioDeviceName = deviceName;
	_confirmedAudioChannels = availableChannels;
	bool affected = replaced;
	bool cancellation = false;
	for (const auto& session : _captureSessions)
		if (session && !session->RetiredByAudio.load(std::memory_order_acquire) &&
			session->TargetTake && session->TargetTake->HasPendingTriggerCapture() &&
			(session->AudioStreamEpoch != streamEpoch || session->AudioDeviceName != deviceName ||
			(session->HasAudioCapture && std::any_of(session->AudioChannels.begin(), session->AudioChannels.end(),
				[availableChannels](unsigned int channel) { return channel >= availableChannels; }))))
		{
			session->CancellationRequested.store(true, std::memory_order_release);
			cancellation = true;
			affected |= session->Token == _publishedLiveSessionToken.load(std::memory_order_acquire);
		}
	if (affected) _inputLossGeneration.fetch_add(1u, std::memory_order_release);
	if (cancellation) _sourceLossScanRequested.store(true, std::memory_order_release);
}

void Trigger::_ResetInputAfterSourceLoss() noexcept
{
	const auto generation = _inputLossGeneration.load(std::memory_order_acquire);
	if (generation == _consumedInputLossGeneration) return;
	_pendingManualActivate = nullptr;
	_manualActivateHolds = 0u;
	_manualPunchOwner = 0u;
	_punchStartSample.reset();
	_RetireManualDitchHolds();
	for (auto& binding : _activateBindings) binding.Reset();
	for (auto& binding : _ditchBindings) binding.Reset();
	_isLastActivateDownRaw = _isLastActivateDown = false;
	_isLastDitchDownRaw = _isLastDitchDown = _isDitchDown = false;
	_lastActivateTime = _lastDitchTime = Timer::GetZero();
	_currentInputMidiSample.reset();
	_currentInputMidiSource.reset();
	_debouncedActivateMidiSample.reset();
	_debouncedActivateMidiSource.reset();
	_consumedInputLossGeneration = generation;
	_publishedInputLossGeneration.store(generation, std::memory_order_release);
}

void Trigger::_ReleaseSourceMuteClaim(CaptureSession* session) noexcept
{
	if (session && session->SourceMuteClaimHeld)
	{
		session->SourceMuteClaimHeld = false;
		if (session->SourceTake) session->SourceTake->ReleaseTriggerSourceMuteAudio();
	}
}

bool Trigger::_ProcessSourceLoss(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params) noexcept
{
	if (_activeHistoryIndex)
	{
		auto& live = _loopTakeHistory[*_activeHistoryIndex];
		if (live.Session && ((live.TargetTake && live.TargetTake->IsTriggerCaptureInactive()) ||
			(live.SourceTake && live.SourceTake->IsTriggerCaptureInactive())))
		{
			if (!live.Session->CancellationRequested.exchange(true, std::memory_order_acq_rel))
				_inputLossGeneration.fetch_add(1u, std::memory_order_release);
			_sourceLossScanRequested.store(true, std::memory_order_release);
		}
	}
	_ResetInputAfterSourceLoss();
	if (_activationReleaseRequested.load(std::memory_order_acquire) && _pendingCompletion == STRUCTURAL_NONE)
	{
		const auto token = _activeHistoryIndex ? _loopTakeHistory[*_activeHistoryIndex].Token : 0u;
		const bool cancellingLive = _activeHistoryIndex && _loopTakeHistory[*_activeHistoryIndex].Session &&
			_loopTakeHistory[*_activeHistoryIndex].Session->CancellationRequested.load(std::memory_order_acquire);
		if (cancellingLive || _state != TRIGSTATE_PUNCHEDIN || token != _activationReleaseToken.load(std::memory_order_relaxed) ||
			EndPunchIn(cfg, params))
			_activationReleaseRequested.store(false, std::memory_order_release);
		else return true;
	}
	if (!_sourceLossScanRequested.exchange(false, std::memory_order_acq_rel))
		return _activationReleaseRequested.load(std::memory_order_acquire);
	// Consume before scanning: a concurrent job publication cannot be erased by
	// an acknowledgement after this scan. Pending structural work stays sticky.
	if (_pendingCompletion != STRUCTURAL_NONE)
	{
		_sourceLossScanRequested.store(true, std::memory_order_release);
		return true;
	}
	for (std::size_t index = 0u; index < _loopTakeHistorySize; ++index)
	{
		auto& take = _loopTakeHistory[index];
		if (!take.Session || !take.Session->CancellationRequested.load(std::memory_order_acquire)) continue;
		// Publishers only mark captures that are pending at confirmed loss.
		// A later END/completion cannot revoke that accepted token-specific request.
		_sourceLossScanRequested.store(true, std::memory_order_release);
		if (_QueueStructuralCommand(TriggerAction::TRIGGER_DITCH, STRUCTURAL_DITCH,
			take.Token, _recordSampCount, true, false, true, true, true))
		{
			_SuspendSessionActions(take.Token);
		}
		return true;
	}
	return false;
}

void Trigger::ProcessStructuralActionsOnJob(
	const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params,
	std::optional<std::uint8_t> forcedLiveCaptureChannel)
{
	// A removed target can be reclaimed only after its result was consumed and
	// every Station snapshot released its strong pin. The callback never releases owners.
	bool capturePending = false;
	for (auto& session : _captureSessions)
	{
		if (session && !session->RetiredByAudio.load(std::memory_order_acquire))
		{
			if (session->TargetTake) capturePending |= session->TargetTake->HasPendingTriggerCapture();
			if (_FindJobHistory(session->Token) && session->TargetTake &&
				(session->TargetTake->IsTriggerCaptureInactive() ||
				 (session->TargetTake->HasPendingTriggerCapture() && session->SourceTake &&
				  session->SourceTake->IsTriggerCaptureInactive())))
			{
				if (!session->CancellationRequested.exchange(true, std::memory_order_acq_rel) &&
					session->Token == _publishedLiveSessionToken.load(std::memory_order_acquire))
					_inputLossGeneration.fetch_add(1u, std::memory_order_release);
				_sourceLossScanRequested.store(true, std::memory_order_release);
			}
		}
		if (session && session->RetiredByAudio.load(std::memory_order_acquire) &&
			(!session->TargetTake || session->TargetTake.use_count() == 1))
		{
			session.reset();
			--_captureSessionCount;
		}
	}
	_publishedCapturePending.store(capturePending, std::memory_order_release);
	_RefreshNextOverdubSource();
	StructuralCommand command;
	if (!_structuralCommands.Peek(command))
		return;
	// Keep the queue non-empty through Pop so audio-boundary checks cannot see the Peek/Pop gap.
	_jobStructuralActionsInFlight.fetch_add(1u, std::memory_order_acq_rel);
	for (std::size_t consumed = 0u;
		consumed < _StructuralQueueCapacity && _structuralCommands.Pop(command);
		++consumed)
	{
		std::shared_ptr<base::ActionReceiver> receiver;
		const TriggerTake* take = nullptr;
		CaptureSession* session = nullptr;
		std::optional<std::size_t> jobHistoryIndex;
		const bool isStart = command.ActionType == TriggerAction::TRIGGER_REC_START ||
			command.ActionType == TriggerAction::TRIGGER_OVERDUB_START;
		const bool startAvailable = !isStart ||
			(_removingReceiver.load(std::memory_order_acquire) != _receiver.get() &&
			(command.InputGeneration == _inputLossGeneration.load(std::memory_order_acquire) &&
			 (!_confirmedAudioChannels || std::all_of(_inputChannels.begin(), _inputChannels.end(),
				[this](unsigned int channel) { return channel < *_confirmedAudioChannels; }))));
		// Configured MIDI sources define editable lanes even while disconnected.
		// A source lost after activation still cancels through InputGeneration.
		if (isStart && startAvailable)
			receiver = _receiver;
		else if ((jobHistoryIndex = _FindJobHistory(command.HistoryToken)))
		{
			take = &_jobTakeHistory[*jobHistoryIndex];
			receiver = take->Receiver;
		}

		std::shared_ptr<LoopTake> explicitSource;
		if (command.NextSourceVersion)
		{
			if (command.NextSourceVersion != _nextSourceVersion)
			{
				_nextSourceStatus = "Overdub source changed before start; retry the current choice";
				receiver.reset();
			}
			else if (_nextSourceInvalid)
				receiver.reset();
			else
			{
				const auto station = _nextSourceStation.lock();
				explicitSource = _nextSource.lock();
				const auto rejection = station ? station->OverdubSourceRejection(explicitSource) :
					std::string("Overdub source station is no longer available");
				if (!receiver || receiver.get() != station.get() || !rejection.empty())
				{
					_nextSourceStatus = rejection.empty() ? "Overdub start is temporarily unavailable" : rejection;
					receiver.reset();
				}
			}
		}
		ActionResult actionResult = ActionResult::NoAction();
		// An unbound restored entry with no pinned owners is terminal. Settle it
		// through the result handshake; audio must retire its borrower before reclaim.
		if (!receiver && take && command.ActionType == TriggerAction::TRIGGER_DITCH &&
			command.IsSourceLossCancellation &&
			std::any_of(_captureSessions.begin(), _captureSessions.end(),
				[&command](const auto& owned) { return owned && owned->Token == command.HistoryToken &&
					!owned->Receiver && !owned->TargetTake && !owned->SourceTake; }))
		{
			actionResult.IsEaten = true;
			actionResult.DitchResult = actions::DitchDisposition::AlreadyAbsent;
		}
		if (command.NextSourceVersion && receiver &&
			(_jobTakeHistorySize >= _HistoryCapacity || _captureSessionCount >= _HistoryCapacity))
			_nextSourceStatus = "Overdub history capacity unavailable; source remains armed";
		if (receiver && (!isStart || (_jobTakeHistorySize < _HistoryCapacity &&
			_captureSessionCount < _HistoryCapacity)))
		{
			TriggerAction action;
			action.ActionType = command.ActionType;
			action.SampleCount = command.SampleCount;
			action.MidiSample = command.MidiSample;
			action.CaptureMidiSource = command.CaptureMidiSource;
			if (isStart && !action.CaptureMidiSource && forcedLiveCaptureChannel)
				action.CaptureMidiSource = TriggerAction::MidiCaptureSource{*forcedLiveCaptureChannel, std::nullopt};
			action.CaptureToken = command.HistoryToken;
			action.PreDelayMs = command.PreDelayMs;
			action.ApplyToTargetTake = command.ApplyToTargetTake;
			action.ApplyToSourceTake = command.ApplyToSourceTake;
			action.ApplyToTargetAudio = command.ApplyToTargetAudio;
			action.ApplyToTargetMidi = command.ApplyToTargetMidi;
			action.IsSourceLossCancellation = command.IsSourceLossCancellation;
			if (take)
			{
				action.SourceId = take->SourceTakeId;
				action.TargetId = take->TargetTakeId;
			}
			if (command.NextSourceVersion) action.SourceId = _nextSourceId;
			if (isStart)
			{
				auto prepared = std::make_unique<CaptureSession>();
				prepared->Token = command.HistoryToken;
				prepared->AudioStreamEpoch = _confirmedAudioStreamEpoch;
				prepared->AudioDeviceName = _confirmedAudioDeviceName;
				prepared->Receiver = receiver;
				prepared->AudioChannels = _inputChannels;
				prepared->MidiDeviceNames = _midiInputDevices;
				prepared->HasAudioCapture = !_inputChannels.empty() || !cfg || cfg->Audio.NumChannelsIn > 0u;
				prepared->Mixer = std::make_shared<AudioMixer>(GetOverdubMixerParams(prepared->AudioChannels));
				prepared->Mixer->SetUnmutedLevel(1.0);
				prepared->Writer = CreateBounceWriter(prepared->Mixer);
				session = prepared.get();
				for (auto& slot : _captureSessions)
					if (!slot) { slot = std::move(prepared); ++_captureSessionCount; break; }
				action.InputChannels = session->AudioChannels;
				action.MidiInputDevices = session->MidiDeviceNames;
				if (command.ActionType == TriggerAction::TRIGGER_OVERDUB_START)
					action.OverdubWriter = session->Writer;
			}
			if (cfg) action.SetUserConfig(*cfg);
			if (params) action.SetAudioParams(*params);
			actionResult = receiver->OnAction(action);
			if (session)
			{
				session->SourceTake = actionResult.TriggerSourceTake.lock();
				session->TargetTake = actionResult.TriggerTargetTake.lock();
				if (session->TargetTake) session->HasAudioCapture = session->TargetTake->HasTriggerAudioCapture();
				if (actionResult.IsEaten && session->TargetTake && session->TargetTake->HasPendingTriggerCapture())
					_publishedCapturePending.store(true, std::memory_order_release);
			}
			if (command.NextSourceVersion && actionResult.IsEaten &&
				(!session || !session->TargetTake || session->SourceTake.get() != explicitSource.get() ||
				 actionResult.ResultType != actions::ActionResultType::ACTIONRESULT_ACTIVATE))
				actionResult = ActionResult::NoAction();
			if (command.NextSourceVersion && !actionResult.IsEaten)
				_nextSourceStatus = "Overdub start rejected; source remains armed";
			if (isStart && !actionResult.IsEaten && session)
				session->RetiredByAudio.store(true, std::memory_order_release);
			if (isStart && actionResult.IsEaten)
			{
				if (_jobTakeHistorySize < _HistoryCapacity)
				{
					_jobTakeTokens[_jobTakeHistorySize] = command.HistoryToken;
					_jobTakeHistory[_jobTakeHistorySize++] = {
						TriggerTake::SOURCE_ADC, actionResult.SourceId,
						actionResult.TargetId, receiver };
					_PublishJobHistory();
					if (command.NextSourceVersion) ClearNextOverdubSource();
				}
				else
					actionResult.IsEaten = false;
			}

			if (command.ActionType == TriggerAction::TRIGGER_DITCH &&
				(actionResult.DitchResult == actions::DitchDisposition::Removed ||
				 actionResult.DitchResult == actions::DitchDisposition::AlreadyAbsent) && take &&
				!std::any_of(_captureSessions.begin(), _captureSessions.end(),
					[&command](const auto& owned) { return owned && owned->Token == command.HistoryToken && owned->SourceTake; }))
			{
				TriggerAction unmute;
				unmute.ActionType = TriggerAction::TRIGGER_DITCH_UNMUTE;
				unmute.TargetId = take->SourceTakeId;
				unmute.SampleCount = command.SampleCount;
				if (cfg) unmute.SetUserConfig(*cfg);
				if (params) unmute.SetAudioParams(*params);
				receiver->OnAction(unmute);
			}
		}
		const bool discardedEnd = command.Completion == STRUCTURAL_END_RECORDING ||
			command.Completion == STRUCTURAL_END_OVERDUB;
		if ((command.ActionType == TriggerAction::TRIGGER_DITCH ||
			command.ActionType == TriggerAction::TRIGGER_OVERDUB_DITCH || discardedEnd) &&
			(actionResult.DitchResult == actions::DitchDisposition::Removed ||
			 actionResult.DitchResult == actions::DitchDisposition::AlreadyAbsent) &&
			jobHistoryIndex)
		{
			for (auto i = *jobHistoryIndex + 1u; i < _jobTakeHistorySize; ++i)
			{
				_jobTakeHistory[i - 1u] = std::move(_jobTakeHistory[i]);
				_jobTakeTokens[i - 1u] = _jobTakeTokens[i];
			}
			--_jobTakeHistorySize;
			_jobTakeHistory[_jobTakeHistorySize] = TriggerTake{};
			_jobTakeTokens[_jobTakeHistorySize] = 0u;
			_PublishJobHistory();
		}

		if (command.Completion != STRUCTURAL_NONE)
		{
			StructuralResult result;
			result.Sequence = command.Sequence;
			result.Completion = command.Completion;
			result.IsEaten = actionResult.IsEaten;
			result.DitchResult = actionResult.DitchResult;
			result.HistoryToken = command.HistoryToken;
			result.Session = session;
			if (const auto sourceTake = actionResult.TriggerSourceTake.lock())
				result.SourceTake = sourceTake.get();
			if (const auto targetTake = actionResult.TriggerTargetTake.lock())
				result.TargetTake = targetTake.get();
			const auto pushed = _structuralResults.Push(result);
			assert(pushed && "one pending structural transition must always have result capacity");
			(void)pushed;
		}
	}
	capturePending = std::any_of(_captureSessions.begin(), _captureSessions.end(),
		[](const auto& owned) { return owned && !owned->RetiredByAudio.load(std::memory_order_acquire) &&
			owned->TargetTake && owned->TargetTake->HasPendingTriggerCapture(); });
	_publishedCapturePending.store(capturePending, std::memory_order_release);
	_jobStructuralActionsInFlight.fetch_sub(1u, std::memory_order_release);
}

void Trigger::_EraseHistory(std::size_t index) noexcept
{
	if (index >= _loopTakeHistorySize)
		return;
	if (_activeHistoryIndex)
	{
		if (*_activeHistoryIndex == index) _activeHistoryIndex.reset();
		else if (*_activeHistoryIndex > index) --*_activeHistoryIndex;
	}
	for (auto i = index + 1u; i < _loopTakeHistorySize; ++i)
		_loopTakeHistory[i - 1u] = std::move(_loopTakeHistory[i]);
	--_loopTakeHistorySize;
	_loopTakeHistory[_loopTakeHistorySize] = RuntimeTriggerTake{};
}

void Trigger::_ApplyStructuralResult(const StructuralResult& result) noexcept
{
	if (result.Completion == STRUCTURAL_NONE ||
		result.Sequence != _pendingSequence || result.Completion != _pendingCompletion)
		return;

	if (_pendingManualActivate)
	{
		if (!result.IsEaten)
		{
			_pendingManualActivate->IsHeld = false;
			if (_manualActivateHolds) --_manualActivateHolds;
			_isLastActivateDownRaw = _isLastActivateDown = _manualActivateHolds != 0u;
		}
		_pendingManualActivate = nullptr;
	}
	switch (result.Completion)
	{
	case STRUCTURAL_START_RECORDING:
	case STRUCTURAL_START_OVERDUB:
		if (result.IsEaten && _loopTakeHistorySize < _HistoryCapacity)
		{
			auto& take = _loopTakeHistory[_loopTakeHistorySize];
			take.SourceType = TriggerTake::SOURCE_ADC;
			take.Token = result.HistoryToken;
			take.Session = result.Session;
			take.Receiver = result.Session ? result.Session->Receiver.get() : nullptr;
			take.SourceTake = result.SourceTake;
			take.TargetTake = result.TargetTake;
			_activeHistoryIndex = _loopTakeHistorySize++;
			take.StartSample = _pendingStartSample;
			_publishedLiveSessionToken.store(take.Token, std::memory_order_release);
			if (take.Session) take.Session->PublishedToAudio.store(true, std::memory_order_release);
			_state = result.Completion == STRUCTURAL_START_RECORDING ?
				TRIGSTATE_RECORDING : TRIGSTATE_OVERDUBBING;
			_activationOutcomeCount.fetch_add(1u, std::memory_order_release);
		}
		else
		{
			_state = TRIGSTATE_DEFAULT;
			_activeHistoryIndex.reset();
		}
		break;
	case STRUCTURAL_END_RECORDING:
	case STRUCTURAL_END_OVERDUB:
		if (result.IsEaten)
		{
			if (result.DitchResult == actions::DitchDisposition::Removed ||
				result.DitchResult == actions::DitchDisposition::AlreadyAbsent)
			{
				for (std::size_t i = 0u; i < _loopTakeHistorySize; ++i)
					if (_loopTakeHistory[i].Token == result.HistoryToken)
					{
						// A zero-length end discarded this capture. Remove all of its
						// delayed borrowers before acknowledging session retirement.
						_SuspendSessionActions(result.HistoryToken);
						_pendingDitchDelayedActionCount = 0u;
						_pendingDitchDelayedPunchActionCount = 0u;
						auto* session = _loopTakeHistory[i].Session;
						_ReleaseSourceMuteClaim(session);
						if (session) session->CancellationRequested.store(false, std::memory_order_release);
						_EraseHistory(i);
						if (session) session->RetiredByAudio.store(true, std::memory_order_release);
						break;
					}
			}
			_state = TRIGSTATE_DEFAULT;
			_activeHistoryIndex.reset();
			_activationOutcomeCount.fetch_add(1u, std::memory_order_release);
		}
		else
		{
			_state = _pendingPriorState;
			_activeHistoryIndex = _pendingPriorActiveIndex;
			_recordSampCount.fetch_add(_pendingRecordSamps, std::memory_order_relaxed);
		}
		break;
	case STRUCTURAL_DITCH:
	case STRUCTURAL_DITCH_OVERDUB:
		if (result.DitchResult == actions::DitchDisposition::Removed ||
			result.DitchResult == actions::DitchDisposition::AlreadyAbsent)
		{
			_pendingDitchDelayedActionCount = 0u;
			_pendingDitchDelayedPunchActionCount = 0u;
			std::size_t historyIndex = _HistoryCapacity;
			for (std::size_t i = 0u; i < _loopTakeHistorySize; ++i)
				if (_loopTakeHistory[i].Token == _pendingHistoryToken) { historyIndex = i; break; }
			if (historyIndex < _loopTakeHistorySize)
			{
				auto* session = _loopTakeHistory[historyIndex].Session;
				_ReleaseSourceMuteClaim(session);
				if (session) session->CancellationRequested.store(false, std::memory_order_release);
				_EraseHistory(historyIndex);
				if (session) session->RetiredByAudio.store(true, std::memory_order_release);
			}
			_ditchOutcomeCount.fetch_add(1u, std::memory_order_release);
		}
		if (result.DitchResult == actions::DitchDisposition::Removed ||
			result.DitchResult == actions::DitchDisposition::AlreadyAbsent)
		{
			if (!_activeHistoryIndex) _state = TRIGSTATE_DEFAULT;
			_pendingDitchDelayedActionCount = 0u;
			_pendingDitchDelayedPunchActionCount = 0u;
		}
		else
		{
			_state = _pendingPriorState;
			_activeHistoryIndex = _pendingPriorActiveIndex;
			_recordSampCount.fetch_add(_pendingRecordSamps, std::memory_order_relaxed);
			const auto mixerBase = _delayedActionCount;
			_delayedActionCount += _pendingDitchDelayedActionCount;
			for (std::size_t i = 0u; i < _pendingDitchDelayedActionCount; ++i)
			{
				_delayedActions[mixerBase + i] = _pendingDitchDelayedActions[i];
				_delayedActions[mixerBase + i].SampsLeft = _pendingRecordSamps >= _delayedActions[mixerBase + i].SampsLeft ?
					0u : _delayedActions[mixerBase + i].SampsLeft - static_cast<unsigned int>(_pendingRecordSamps);
			}
			const auto punchBase = _delayedPunchActionCount;
			_delayedPunchActionCount += _pendingDitchDelayedPunchActionCount;
			for (std::size_t i = 0u; i < _pendingDitchDelayedPunchActionCount; ++i)
			{
				_delayedPunchActions[punchBase + i] = _pendingDitchDelayedPunchActions[i];
				_delayedPunchActions[punchBase + i].SampsLeft = _pendingRecordSamps >= _delayedPunchActions[punchBase + i].SampsLeft ?
					0u : _delayedPunchActions[punchBase + i].SampsLeft - static_cast<unsigned int>(_pendingRecordSamps);
			}
		}
		break;
	default:
		break;
	}
	_pendingCompletion = STRUCTURAL_NONE;
	_pendingSequence = 0u;
	_pendingHistoryToken = 0u;
	_pendingRecordSamps = 0u;
	// Restored commands are live again; their backup must not reserve capacity twice.
	_pendingDitchDelayedActionCount = 0u;
	_pendingDitchDelayedPunchActionCount = 0u;
}

void Trigger::_ProcessStructuralResults() noexcept
{
	StructuralResult result;
	while (_structuralResults.Pop(result))
		_ApplyStructuralResult(result);
}

bool Trigger::IgnoreRepeats(bool isActivate, DualBinding::TestResult trigResult)
{
	bool allowedThrough = true;

	if (isActivate)
	{
		if ((DualBinding::MATCH_DOWN == trigResult) && _isLastActivateDownRaw)
			allowedThrough = false;
		else if ((DualBinding::MATCH_RELEASE == trigResult) && !_isLastActivateDownRaw)
			allowedThrough = false;
	}
	else
	{
		if ((DualBinding::MATCH_DOWN == trigResult) && _isLastDitchDownRaw)
			allowedThrough = false;
		else if ((DualBinding::MATCH_RELEASE == trigResult) && !_isLastDitchDownRaw)
			allowedThrough = false;
	}

	return allowedThrough;
}

bool Trigger::Debounce(bool isActivate,
	DualBinding::TestResult trigResult,
	Time actionTime)
{
	auto allowedThrough = false;

	if (isActivate)
	{
		auto isDebounceBypassed = Timer::IsZero(_lastActivateTime) || (0 == _debounceTimeMs);
		auto elapsedMs = Timer::GetElapsedSeconds(_lastActivateTime, actionTime) * 1000.0;

		if ((DualBinding::MATCH_DOWN == trigResult) && !_isLastActivateDownRaw)
		{
			_lastActivateTime = actionTime;
			_isLastActivateDownRaw = true;

			if (isDebounceBypassed || (elapsedMs > _debounceTimeMs))
			{
				allowedThrough = true;
				_isLastActivateDown = true;
			}
		}
		else if ((DualBinding::MATCH_RELEASE == trigResult) && _isLastActivateDownRaw)
		{
			_lastActivateTime = actionTime;
			_isLastActivateDownRaw = false;

			if (isDebounceBypassed || (elapsedMs > _debounceTimeMs))
			{
				allowedThrough = true;
				_isLastActivateDown = false;
			}
		}
	}
	else
	{
		auto isDebounceBypassed = Timer::IsZero(_lastDitchTime) || (0 == _debounceTimeMs);
		auto elapsedMs = Timer::GetElapsedSeconds(_lastDitchTime, actionTime) * 1000.0;

		if ((DualBinding::MATCH_DOWN == trigResult) && !_isLastDitchDownRaw)
		{
			_lastDitchTime = actionTime;
			_isLastDitchDownRaw = true;

			if (isDebounceBypassed || (elapsedMs > _debounceTimeMs))
			{
				allowedThrough = true;
				_isLastDitchDown = true;
			}
		}
		else if ((DualBinding::MATCH_RELEASE == trigResult) && _isLastDitchDownRaw)
		{
			_lastDitchTime = actionTime;
			_isLastDitchDownRaw = false;

			if (isDebounceBypassed || (elapsedMs > _debounceTimeMs))
			{
				allowedThrough = true;
				_isLastDitchDown = false;
			}
		}
	}

	return allowedThrough;
}

bool Trigger::TryChangeState(DualBinding& binding,
	bool isActivate,
	TriggerSource source,
	unsigned int value,
	unsigned int state,
	const base::Action& action,
	const std::string& device)
{
	auto trigResult = binding.OnTrigger(
		source,
		value,
		state,
		device);

	bool allowedThrough = IgnoreRepeats(isActivate, trigResult);
	if (!allowedThrough)
	{
		return false;
	}

	allowedThrough = Debounce(isActivate,
		trigResult,
		action.GetActionTime());

	if (!allowedThrough)
	{
		if (isActivate)
		{
			_debouncedActivateMidiSample = _currentInputMidiSample;
			_debouncedActivateMidiSource = _currentInputMidiSource;
		}
		return false;
	}
	if (isActivate)
	{
		_debouncedActivateMidiSample.reset();
		_debouncedActivateMidiSource.reset();
	}

	switch (trigResult)
	{
	case DualBinding::MATCH_DOWN:
		StateMachine(true, isActivate, action.GetUserConfig(), action.GetAudioParams());
		return true;
	case DualBinding::MATCH_RELEASE:
		StateMachine(false, isActivate, action.GetUserConfig(), action.GetAudioParams());
		return true;
	}

	return false;
}

bool Trigger::StateMachine(bool isDown,
	bool isActivate,
	const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	bool changedState = false;

	switch (_state)
	{
	case TRIGSTATE_DEFAULT:
		if (isActivate)
		{
			if (isDown)
			{
				if (_isDitchDown)
				{
					StartOverdub(cfg, params);
					_isDitchDown = false; // Prevent next release ditching the playing loop
					_isLastDitchDownRaw = false;
					_isLastDitchDown = false;
					for (auto& binding : _ditchBindings)
						binding.Reset();
				}
				else
					StartRecording(cfg, params);
			}

			changedState = true;
		}
		else
		{
			if (isDown)
				_isDitchDown = true;
			else if (_isDitchDown)
			{
				Ditch(cfg, params);
				_isDitchDown = false;
				changedState = true;
			}
		}
		break;
	case TRIGSTATE_RECORDING:
		if (isActivate)
		{
			if (isDown)
			{
				EndRecording(cfg, params);
				_isDitchDown = false; // Prevent next release ditching the playing loop
				_isLastDitchDownRaw = false;
				_isLastDitchDown = false;
				for (auto& binding : _ditchBindings)
					binding.Reset();
				changedState = true;
			}
		}
		else
		{
			if (isDown)
				_isDitchDown = true;
			else if (_isDitchDown)
			{
				Ditch(cfg, params);
				_isDitchDown = false;
				changedState = true;
			}
		}
		break;
	case TRIGSTATE_OVERDUBBING:
		if (isActivate)
		{
			if (isDown)
			{
				if (_isDitchDown)
				{
					EndOverdub(cfg, params);
					_isDitchDown = false; // Prevent next release ditching the playing loop
					_isLastDitchDownRaw = false;
					_isLastDitchDown = false;
					for (auto& binding : _ditchBindings)
						binding.Reset();
					changedState = true;
				}
				else
				{
					changedState = StartPunchIn(cfg, params);
				}
			}
		}
		else
		{
			if (isDown)
			{
				_isDitchDown = true;
			}
			else if (_isDitchDown)
			{
				Ditch(cfg, params);
				_isDitchDown = false;
				changedState = true;
			}
		}
		break;
	case TRIGSTATE_PUNCHEDIN:
		if (isActivate)
		{
			if (!isDown)
			{
				// End punch-in but maintain overdub mode (release)
				changedState = EndPunchIn(cfg, params);
			}
		}
		else
		{
			if (isDown)
				_isDitchDown = true;
			else
				_isDitchDown = false;
		}

		break;
	}

	_PublishTriggerStateSnapshot();
	return changedState;
}

void Trigger::StartRecording(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	(void)cfg;
	(void)params;
	_recordSampCount = 0;
	_activeHistoryIndex.reset();

	if (_receiver && _loopTakeHistorySize < _HistoryCapacity)
	{
		auto historyToken = _nextHistoryToken++;
		if (historyToken == 0u) historyToken = _nextHistoryToken++;
		_QueueStructuralCommand(TriggerAction::TRIGGER_REC_START,
			STRUCTURAL_START_RECORDING, historyToken, 0u);
	}
}

void Trigger::EndRecording(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	(void)cfg;
	(void)params;
	if (_activeHistoryIndex && *_activeHistoryIndex < _loopTakeHistorySize)
		_QueueStructuralCommand(TriggerAction::TRIGGER_REC_END,
			STRUCTURAL_END_RECORDING,
			_loopTakeHistory[*_activeHistoryIndex].Token, _recordSampCount);
}

void Trigger::Ditch(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	(void)cfg;
	(void)params;
	const auto historyIndex = _activeHistoryIndex ? _activeHistoryIndex :
		(_loopTakeHistorySize == 0u ? std::optional<std::size_t>() :
			std::optional<std::size_t>(_loopTakeHistorySize - 1u));

	if (historyIndex && *historyIndex < _loopTakeHistorySize &&
		_QueueStructuralCommand(TriggerAction::TRIGGER_DITCH,
			STRUCTURAL_DITCH,
			_loopTakeHistory[*historyIndex].Token, _recordSampCount))
	{
		_SuspendSessionActions(_loopTakeHistory[*historyIndex].Token);
	}
}

void Trigger::StartOverdub(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	(void)cfg;
	(void)params;
	_recordSampCount = 0;
	_activeHistoryIndex.reset();

	if (_receiver && _loopTakeHistorySize < _HistoryCapacity)
	{
		auto historyToken = _nextHistoryToken++;
		if (historyToken == 0u) historyToken = _nextHistoryToken++;
		_QueueStructuralCommand(TriggerAction::TRIGGER_OVERDUB_START,
			STRUCTURAL_START_OVERDUB, historyToken, 0u);
	}
}

void Trigger::EndOverdub(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	(void)cfg;
	(void)params;
	if (_activeHistoryIndex && *_activeHistoryIndex < _loopTakeHistorySize)
		_QueueStructuralCommand(TriggerAction::TRIGGER_OVERDUB_END,
			STRUCTURAL_END_OVERDUB,
			_loopTakeHistory[*_activeHistoryIndex].Token, _recordSampCount);
}

void Trigger::DitchOverdub(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	(void)cfg;
	(void)params;
	const auto historyIndex = _activeHistoryIndex;

	if (historyIndex && *historyIndex < _loopTakeHistorySize &&
		_QueueStructuralCommand(TriggerAction::TRIGGER_OVERDUB_DITCH,
			STRUCTURAL_DITCH_OVERDUB,
			_loopTakeHistory[*historyIndex].Token, _recordSampCount))
	{
		_SuspendSessionActions(_loopTakeHistory[*historyIndex].Token);
	}
}

bool Trigger::StartPunchIn(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	if (!_activeHistoryIndex || *_activeHistoryIndex >= _loopTakeHistorySize)
		return false;
	const auto& history = _loopTakeHistory[*_activeHistoryIndex];
	if (!history.Session) return false;
	const auto hasTargetAudio = history.Session->HasAudioCapture;
	const auto hasTargetMidi = !history.Session->MidiDeviceNames.empty();
	const auto sampsDelay = CalcInputAlignedDelaySamps(cfg, params);
	const auto targetDelay = CalcPunchStateDelaySamps(cfg);
	if ((sampsDelay && _delayedActionCount + _pendingDitchDelayedActionCount + 2u > _DelayedActionCapacity) ||
		(targetDelay && hasTargetAudio && history.TargetTake &&
		 _delayedPunchActionCount + _pendingDitchDelayedPunchActionCount + 2u > _DelayedActionCapacity))
		return false;
	// Reserve the matching release in every bounded queue before admitting punch in.
	if (_structuralCommands.Size() + 2u >= _StructuralQueueCapacity) return false;
	if (!_QueueStructuralCommand(TriggerAction::TRIGGER_PUNCHIN_START,
		STRUCTURAL_NONE, history.Token, _recordSampCount,
		hasTargetMidi, false, false, hasTargetMidi))
		return false;

	_state = TRIGSTATE_PUNCHEDIN;
	// Mute overdub input immediately; latency compensation applies only to mixer fade
	if (sampsDelay == 0u)
		history.Session->Mixer->SetUnmutedLevel(0.0);
	else if (_delayedActionCount < _DelayedActionCapacity)
		_delayedActions[_delayedActionCount++] = { sampsDelay, 0.0, history.Token, history.Session->Mixer.get() };

	if (history.SourceTake && !history.Session->SourceMuteClaimHeld)
	{
		history.SourceTake->AcquireTriggerSourceMuteAudio();
		history.Session->SourceMuteClaimHeld = true;
	}

	if (hasTargetAudio && history.TargetTake)
	{
		if (0u == targetDelay)
			history.TargetTake->TriggerPunchInAudio();
		else if (_delayedPunchActionCount < _DelayedActionCapacity)
			_delayedPunchActions[_delayedPunchActionCount++] = {
				history.TargetTake, targetDelay, true, history.Token };
	}
	return true;
}

bool Trigger::EndPunchIn(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
	if (!_activeHistoryIndex || *_activeHistoryIndex >= _loopTakeHistorySize)
		return false;
	const auto& history = _loopTakeHistory[*_activeHistoryIndex];
	if (!history.Session) return false;
	const auto hasTargetAudio = history.Session->HasAudioCapture;
	const auto hasTargetMidi = !history.Session->MidiDeviceNames.empty();
	const auto sampsDelay = CalcInputAlignedDelaySamps(cfg, params);
	const auto targetDelay = CalcPunchStateDelaySamps(cfg);
	if ((sampsDelay && _delayedActionCount + _pendingDitchDelayedActionCount >= _DelayedActionCapacity) ||
		(targetDelay && hasTargetAudio && history.TargetTake &&
		 _delayedPunchActionCount + _pendingDitchDelayedPunchActionCount >= _DelayedActionCapacity))
		return false;
	if (!_QueueStructuralCommand(TriggerAction::TRIGGER_PUNCHIN_END,
		STRUCTURAL_NONE, history.Token, _recordSampCount,
		hasTargetMidi, false, false, hasTargetMidi))
		return false;

	_state = TRIGSTATE_OVERDUBBING;
	// Unmute overdub input immediately; latency compensation applies only to mixer fade
	if (sampsDelay == 0u)
		history.Session->Mixer->SetUnmutedLevel(1.0);
	else if (_delayedActionCount < _DelayedActionCapacity)
		_delayedActions[_delayedActionCount++] = { sampsDelay, 1.0, history.Token, history.Session->Mixer.get() };

	_ReleaseSourceMuteClaim(history.Session);

	if (hasTargetAudio && history.TargetTake)
	{
		if (0u == targetDelay)
			history.TargetTake->TriggerPunchOutAudio();
		else if (_delayedPunchActionCount < _DelayedActionCapacity)
			_delayedPunchActions[_delayedPunchActionCount++] = {
				history.TargetTake, targetDelay, false, history.Token };
	}
	return true;
}

unsigned int Trigger::CalcInputAlignedDelaySamps(const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params) const
{
	if (!cfg.has_value())
		return 0u;

	// Resolve latency from runtime stream params first; fallback to configured
	// input latency if stream params are unavailable or report 0.
	auto inputLatency = params.has_value() ?
		params.value().InputLatency :
		0u;

	if (0u == inputLatency)
		inputLatency = cfg.value().Audio.LatencyIn;

	// Audio written this callback corresponds to older captured ADC samples:
	// hardware input latency + additional ring-buffer read delay.
	auto readDelay = cfg.value().AdcBufferDelay(inputLatency, params.has_value() ? params->SampleRate : 0u);
	return inputLatency + readDelay;
}

unsigned int Trigger::CalcPunchStateDelaySamps(const std::optional<io::UserConfig>& cfg) const
{
	if (_activeHistoryIndex && *_activeHistoryIndex < _loopTakeHistorySize)
	{
		const auto& take = _loopTakeHistory[*_activeHistoryIndex].TargetTake;
		if (take && take->FrozenAudioSourceAgeSamps() != 0u) return take->FrozenAudioSourceAgeSamps();
	}
	if (!cfg.has_value())
		return 0u;

	return cfg.value().TriggerLoopAlignmentSamps();
}

void Trigger::_UpdateBehaviour()
{
	_overdubMixer->SetBehaviour(
		std::move(std::make_unique<audio::BounceMixBehaviour>(
			GetOverdubBehaviourParams(_inputChannels))));
}
