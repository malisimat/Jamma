#include "../engine/ManualTriggerRouting.h"
#include "MidiRouter.h"

#include <chrono>
#include <cmath>
#include <iostream>
#include "../base/Action.h"
#include "../engine/LoopTake.h"
#include "../engine/HierarchySelection.h"
#include "../graphics/MidiModel.h"
#include "../engine/Station.h"
#include "../engine/Trigger.h"
#include "../engine/RigSnapshot.h"
#include "../io/UserConfig.h"
#include "../vst/IVstPlugin.h"
#include "MidiTimestampMapper.h"
#include "MidiBlockTiming.h"
#include "MidiLoop.h"
#include "AutomationPlayback.h"
using namespace midi;

void MidiRouter::RequestTriggerLearn(io::TriggerBindingLearn::Request request)
{
	Knobs.TriggerLearning = true;
	_triggerLearnRequest = request.Attempt ? std::optional(request) : std::nullopt;
	if (!_triggerLearnObservation || _triggerLearnObservation->Identity.Session != request.Session)
		_triggerLearnGeneration = _triggerLearnLifecycle.load(std::memory_order_acquire);
	_triggerLearnObservation = std::make_shared<const io::TriggerBindingLearn::Observation>(
		io::TriggerBindingLearn::Observation{request});
}
void MidiRouter::EndTriggerLearn()
{
	Knobs.TriggerLearning = false;
	_triggerLearnRequest.reset(); _triggerLearnObservation.reset();
}
std::shared_ptr<const io::TriggerBindingLearn::Observation> MidiRouter::TriggerLearnObservation() const
{
	if (_triggerLearnObservation && _triggerLearnObservation->Error.empty() && _triggerLearnGeneration != _triggerLearnLifecycle.load(std::memory_order_acquire))
	{
		auto invalid = *_triggerLearnObservation; invalid.Armed = false; invalid.Binding.reset();
		invalid.Error = "Input devices changed; cancel and reopen learning";
		_triggerLearnObservation = std::make_shared<const io::TriggerBindingLearn::Observation>(std::move(invalid));
	}
	return _triggerLearnObservation;
}
void MidiRouter::_ArmTriggerLearn()
{
	if (!_triggerLearnRequest) return;
	const auto request = *_triggerLearnRequest; _triggerLearnRequest.reset();
	io::TriggerBindingLearn::Observation result{request};
	const auto dispatch = _rigInputDispatch.load(std::memory_order_acquire);
	if (_triggerLearnGeneration != _triggerLearnLifecycle.load(std::memory_order_acquire))
		result.Error = "Input devices changed; cancel and reopen learning";
	else if (Knobs.Wiring()) result.Error = "Finish wiring first before learning a trigger";
	else if (!dispatch || dispatch->Revision != request.Revision) result.Error = "Rig changed; cancel and reopen learning";
	else
	{
		std::scoped_lock lock(_serialIngressMutex);
		_triggerLearnSerialWatermark = _serialEnqueueSequence;
		_triggerLearnStartMicros = std::chrono::duration_cast<std::chrono::microseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		result.Armed = true;
	}
	_triggerLearnObservation = std::make_shared<const io::TriggerBindingLearn::Observation>(std::move(result));
}
void MidiRouter::_ObserveTriggerLearn(io::RigFile::Binding binding, std::optional<unsigned int> physical)
{
	if (!_TriggerLearnArmed()) return;
	const auto& observation = _triggerLearnObservation;
	const auto dispatch = _rigInputDispatch.load(std::memory_order_acquire);
	if (!dispatch || dispatch->Revision != observation->Identity.Revision) return;
	auto captured = *observation; captured.Armed = false; captured.Binding = std::move(binding); captured.PhysicalChannel = physical;
	_triggerLearnObservation = std::make_shared<const io::TriggerBindingLearn::Observation>(std::move(captured));
}
bool MidiRouter::_TriggerLearnArmed() const
{
	return _triggerLearnObservation && _triggerLearnObservation->Armed && !_triggerLearnObservation->Binding &&
		_triggerLearnObservation->Error.empty() && _triggerLearnGeneration == _triggerLearnLifecycle.load(std::memory_order_acquire);
}
void MidiRouter::ObserveTriggerLearnKey(unsigned int key)
{
	if (_TriggerLearnArmed() && io::TriggerBindingLearn::KeyboardAllowed(key)) _ObserveTriggerLearn(io::TriggerBindingLearn::Keyboard(key));
}

namespace midi
{
	std::atomic<bool> MidiRouter::_automationRecordHeld{ false };
	std::array<MidiRouter::AutomationSuppressionSlot, MidiRouter::MaxAutomationSuppressions> MidiRouter::_automationSuppressions{};
	std::atomic<std::uint8_t> MidiRouter::_automationSuppressionCount{ 0u };
}

std::pair<std::shared_ptr<engine::Station>, std::shared_ptr<midi::MidiLoop>> MidiRouter::_ResolveAutomationTarget(
	const std::vector<std::shared_ptr<engine::Station>>& stations,
	const std::vector<unsigned char>& hoverPath,
	const std::shared_ptr<engine::LoopTake>& hoveredTake) const
{
	const auto hovered = engine::HierarchySelection::Resolve(engine::HierarchySelection::BorrowLocked(stations), hoverPath);
	if (!hoverPath.empty() && !hovered && !hoveredTake) return {};
	std::pair<std::shared_ptr<engine::Station>, std::shared_ptr<MidiLoop>> candidate;
	bool ambiguous = false;
	for (const auto& station : stations)
	{
		if (!station || station->IsRemote() || station->MembershipRemoving()) continue;
		for (const auto& take : station->GetLoopTakeSnapshot())
		{
			if (!take) continue;
			for (const auto& loop : take->GetMidiLoopSnapshot())
			{
				if (!loop) continue;
				const auto model = loop->Model();
				if (hovered && model == hovered) return {station, loop};
				const bool selected = Knobs.Depth == base::DEPTH_LOOP ? model && model->IsSelected() :
					Knobs.Depth == base::DEPTH_LOOPTAKE ? take->IsSelected() : station->IsSelected();
				if (hovered || hoveredTake)
				{
					if (hovered != station && hoveredTake != take && hovered != take) continue;
				}
				else if (!selected) continue;
				if (candidate.second) ambiguous = true;
				candidate = {station, loop};
			}
		}
	}
	if (ambiguous) return {};
	return candidate;
}

actions::ActionResult MidiRouter::HandleAutomationKey(const actions::KeyAction& action,
	const std::vector<std::shared_ptr<engine::Station>>& stations,
	const std::vector<unsigned char>& hoverPath,
	const std::shared_ptr<engine::LoopTake>& hoveredTake)
{
	const bool ctrlShift = (base::Action::MODIFIER_CTRL & action.Modifiers)
		&& (base::Action::MODIFIER_SHIFT & action.Modifiers);
	const bool isDown = (actions::KeyAction::KEY_DOWN == action.KeyActionType);
	const bool isUp = (actions::KeyAction::KEY_UP == action.KeyActionType);

	auto eaten = actions::ActionResult::NoAction();
	eaten.IsEaten = true;

	constexpr unsigned int InsertKey = 45u;
	if (InsertKey == action.KeyChar)
	{
		if (isDown && !_automationRecordKeyHeld)
		{
			_lastEditorAutomationSeq = vst::_lastTouchedParam.Sequence.load(std::memory_order_acquire);
			Knobs.Insert(true);
			_automationRecordKeyHeld = true;
			_ResetEditorTouchStates();
			_automationRecordHeld.store(true, std::memory_order_release);
			std::cout << ">> Automation record armed (Insert) <<" << std::endl;
			return eaten;
		}
		if (isUp && _automationRecordKeyHeld)
		{
			_PumpKnobs();
			Knobs.Insert(false);
			_automationRecordKeyHeld = false;
			_automationRecordHeld.store(false, std::memory_order_release);
			for (const auto& station : stations)
			{
				if (station && !station->IsRemote())
					station->RebuildAutomationDispatch();
			}
			std::cout << ">> Automation record released <<" << std::endl;
			return eaten;
		}
		return actions::ActionResult::NoAction();
	}

	if (!isDown || !ctrlShift)
		return actions::ActionResult::NoAction();

	switch (action.KeyChar)
	{
	case 88: // 'X'
	{
		auto [station, loop] = _ResolveAutomationTarget(stations, hoverPath, hoveredTake);
		if (!loop || !station)
			return actions::ActionResult::NoAction();

		const auto laneIdx = _selectedLaneIndex.load(std::memory_order_relaxed);
		if (!Knobs.ClearLane(*loop, laneIdx)) return actions::ActionResult::NoAction();
		station->RebuildAutomationDispatch();
		std::cout << ">> Automation lane " << static_cast<int>(laneIdx) << " cleared <<" << std::endl;
		return eaten;
	}
	case VK_OEM_4: // '[' virtual key from Window, not the ASCII character value.
	{
		auto laneIdx = _selectedLaneIndex.load(std::memory_order_relaxed);
		laneIdx = (laneIdx == 0u)
			? static_cast<std::uint8_t>(midi::MidiLoop::MaxAutomationLanes - 1u)
			: static_cast<std::uint8_t>(laneIdx - 1u);
		_selectedLaneIndex.store(laneIdx, std::memory_order_relaxed);
		std::cout << ">> Selected automation lane " << static_cast<int>(laneIdx) << " <<" << std::endl;
		return eaten;
	}
	case VK_OEM_6: // ']'
	{
		auto laneIdx = _selectedLaneIndex.load(std::memory_order_relaxed);
		laneIdx = static_cast<std::uint8_t>((laneIdx + 1u) % midi::MidiLoop::MaxAutomationLanes);
		_selectedLaneIndex.store(laneIdx, std::memory_order_relaxed);
		std::cout << ">> Selected automation lane " << static_cast<int>(laneIdx) << " <<" << std::endl;
		return eaten;
	}
	default:
		break;
	}

	return actions::ActionResult::NoAction();
}

actions::ActionResult MidiRouter::HandleChannelOverrideKey(const actions::KeyAction& action,
	const std::vector<std::shared_ptr<engine::Station>>& stations)
{
	constexpr unsigned int PageUpKey = 0x21u;
	constexpr unsigned int PageDownKey = 0x22u;
	const bool isPageUp = (action.KeyChar == PageUpKey);
	const bool isPageDown = (action.KeyChar == PageDownKey);
	if (!isPageUp && !isPageDown)
	{
		return actions::ActionResult::NoAction();
	}

	auto eaten = actions::ActionResult::NoAction();
	eaten.IsEaten = true;

	if (action.KeyActionType == actions::KeyAction::KEY_UP)
	{
		if (isPageUp)
			_channelOverridePageUpHeld = false;
		if (isPageDown)
			_channelOverridePageDownHeld = false;
		return eaten;
	}

	if (action.KeyActionType != actions::KeyAction::KEY_DOWN)
		return eaten;

	const bool wasPageUpHeld = _channelOverridePageUpHeld;
	const bool wasPageDownHeld = _channelOverridePageDownHeld;

	if (isPageUp)
		_channelOverridePageUpHeld = true;
	if (isPageDown)
		_channelOverridePageDownHeld = true;

	if (_channelOverridePageUpHeld && _channelOverridePageDownHeld &&
		!(wasPageUpHeld && wasPageDownHeld))
	{
		ResetChannelOverride();
		return eaten;
	}

	if (isPageUp && !wasPageUpHeld)
	{
		for (const auto& station : stations)
		{
			if (station && !station->IsRemote())
				station->FlushLiveHeldMidiNotes();
		}
		StepChannelOverrideUp();
	}
	else if (isPageDown && !wasPageDownHeld)
	{
		for (const auto& station : stations)
		{
			if (station && !station->IsRemote())
				station->FlushLiveHeldMidiNotes();
		}
		StepChannelOverrideDown();
	}

	return eaten;
}

void MidiRouter::StepChannelOverrideUp() noexcept
{
	const auto current = ForcedChannelOverride();
	if (current < 16u)
	{
		const auto next = static_cast<std::uint8_t>(current + 1u);
		_forcedInputChannelOverride.store(next, std::memory_order_release);
		const auto config = _liveMidiDispatchNotification ? _liveMidiDispatchNotification->InputConfig.load(std::memory_order_acquire) : 0u;
		_PublishLiveMidiInputConfig(_LiveMidiConfigGeneration(config), next,
			_channelOverrideLive.load(std::memory_order_acquire));
	}
}

void MidiRouter::StepChannelOverrideDown() noexcept
{
	const auto current = ForcedChannelOverride();
	if (current > 0u)
	{
		const auto next = static_cast<std::uint8_t>(current - 1u);
		_forcedInputChannelOverride.store(next, std::memory_order_release);
		const auto config = _liveMidiDispatchNotification ? _liveMidiDispatchNotification->InputConfig.load(std::memory_order_acquire) : 0u;
		_PublishLiveMidiInputConfig(_LiveMidiConfigGeneration(config), next,
			_channelOverrideLive.load(std::memory_order_acquire));
	}
}

void MidiRouter::ResetChannelOverride() noexcept
{
	_forcedInputChannelOverride.store(0u, std::memory_order_release);
	const auto config = _liveMidiDispatchNotification ? _liveMidiDispatchNotification->InputConfig.load(std::memory_order_acquire) : 0u;
	_PublishLiveMidiInputConfig(_LiveMidiConfigGeneration(config), 0u,
		_channelOverrideLive.load(std::memory_order_acquire));
}

void MidiRouter::SetForcedChannelOverride(std::uint8_t forcedChannelOverride,
	const std::vector<std::shared_ptr<engine::Station>>& stations) noexcept
{
	const auto clamped = (std::min)(forcedChannelOverride, static_cast<std::uint8_t>(16u));
	const auto current = ForcedChannelOverride();
	if (current == clamped)
		return;

	for (const auto& station : stations)
	{
		if (station && !station->IsRemote())
			station->FlushLiveHeldMidiNotes();
	}

	_forcedInputChannelOverride.store(clamped, std::memory_order_release);
	const auto config = _liveMidiDispatchNotification ? _liveMidiDispatchNotification->InputConfig.load(std::memory_order_acquire) : 0u;
	_PublishLiveMidiInputConfig(_LiveMidiConfigGeneration(config), clamped,
		_channelOverrideLive.load(std::memory_order_acquire));
}

std::uint8_t MidiRouter::ForcedChannelOverride() const noexcept
{
	return _forcedInputChannelOverride.load(std::memory_order_acquire);
}

std::optional<std::uint8_t> MidiRouter::ForcedLiveCaptureChannel() const noexcept
{
	if (!_liveMidiDispatchNotification) return {};
	const auto config = _liveMidiDispatchNotification->InputConfig.load(std::memory_order_acquire);
	const auto channel = _LiveMidiConfigForcedChannel(config);
	if (!_LiveMidiConfigAffectsLive(config) || channel == 0u) return {};
	return static_cast<std::uint8_t>(channel - 1u);
}

std::uint8_t MidiRouter::RewriteIncomingChannel(std::uint8_t status, std::uint8_t forcedChannelOverride) noexcept
{
	if (forcedChannelOverride == 0u)
		return status;

	const auto messageType = static_cast<std::uint8_t>(status & midi::MidiEvent::StatusMask);
	if ((messageType < 0x80u) || (messageType > 0xE0u))
		return status;

	return static_cast<std::uint8_t>(messageType | ((forcedChannelOverride - 1u) & midi::MidiEvent::ChannelMask));
}

midi::MidiEvent MidiRouter::DeriveStationEvent(const midi::MidiEvent& rawEvent,
	std::uint8_t forcedChannelOverride) noexcept
{
	midi::MidiEvent stationEvent = rawEvent;
	stationEvent.status = RewriteIncomingChannel(rawEvent.status, forcedChannelOverride);
	return stationEvent;
}

bool MidiRouter::IsAutomationRecordHeld() noexcept
{
	return _automationRecordHeld.load(std::memory_order_acquire);
}

void MidiRouter::_ResetEditorTouchStates() noexcept
{
	for (auto& state : _editorTouchStates)
		state.Active = false;
}

bool MidiRouter::IsParameterSuppressed(const vst::IVstPlugin* plugin,
	unsigned int paramIdx,
	std::uint32_t blockStartSample) noexcept
{
	if (!plugin)
		return false;

	const auto count = _automationSuppressionCount.load(std::memory_order_acquire);
	for (std::uint8_t i = 0u; i < count; ++i)
	{
		const auto& slot = _automationSuppressions[i];
		if (slot.Plugin.load(std::memory_order_relaxed) != plugin)
			continue;
		if (slot.ParamIndex.load(std::memory_order_relaxed) != paramIdx)
			continue;

		const auto expiry = slot.ExpirySample.load(std::memory_order_relaxed);
		// Signed sample-domain comparison tolerates uint32 wraparound.
		if (static_cast<std::int32_t>(expiry - blockStartSample) > 0)
			return true;
	}
	return false;
}

void MidiRouter::RefreshAutomationSuppression(const vst::IVstPlugin* plugin,
	unsigned int paramIdx,
	std::uint32_t nowSample,
	std::uint32_t expirySample) noexcept
{
	if (!plugin)
		return;

	const auto count = _automationSuppressionCount.load(std::memory_order_relaxed);

	// 1) Refresh an existing entry for this exact (plugin, parameter).
	for (std::uint8_t i = 0u; i < count; ++i)
	{
		auto& slot = _automationSuppressions[i];
		if (slot.Plugin.load(std::memory_order_relaxed) == plugin
			&& slot.ParamIndex.load(std::memory_order_relaxed) == paramIdx)
		{
			slot.ExpirySample.store(expirySample, std::memory_order_release);
			return;
		}
	}

	// 2) Reclaim an already-expired slot.
	for (std::uint8_t i = 0u; i < count; ++i)
	{
		auto& slot = _automationSuppressions[i];
		const auto expiry = slot.ExpirySample.load(std::memory_order_relaxed);
		if (static_cast<std::int32_t>(expiry - nowSample) <= 0)
		{
			slot.Plugin.store(plugin, std::memory_order_relaxed);
			slot.ParamIndex.store(paramIdx, std::memory_order_relaxed);
			slot.ExpirySample.store(expirySample, std::memory_order_release);
			return;
		}
	}

	// 3) Claim a fresh slot, publishing the fields before bumping the count.
	if (count < MaxAutomationSuppressions)
	{
		auto& slot = _automationSuppressions[count];
		slot.Plugin.store(plugin, std::memory_order_relaxed);
		slot.ParamIndex.store(paramIdx, std::memory_order_relaxed);
		slot.ExpirySample.store(expirySample, std::memory_order_release);
		_automationSuppressionCount.store(static_cast<std::uint8_t>(count + 1u), std::memory_order_release);
		return;
	}

	// 4) Table full (16 distinct live parameters): overwrite the first slot.
	auto& slot = _automationSuppressions[0];
	slot.Plugin.store(plugin, std::memory_order_relaxed);
	slot.ParamIndex.store(paramIdx, std::memory_order_relaxed);
	slot.ExpirySample.store(expirySample, std::memory_order_release);
}

MidiConnectionResult MidiRouter::InitMidi(const io::UserConfig& cfg,
	const base::LoggingConfig& loggingConfig,
	midi::MidiClockAnchor& midiClockAnchor,
	unsigned int actualSampleRate,
	const MidiInputInventory* inventory,
	bool generatedRig, bool forceReconcile)
{
	MidiConnectionResult result;
	result.Inventory = inventory ? *inventory : MidiDevice::InventoryInputDevices();
	std::scoped_lock lock(_rigInputPublicationMutex);
	if (!result.Inventory.Error.empty())
	{
		// A failed enumeration is not evidence of endpoint loss. Preserve both
		// working readers and the accepted desired configuration.
		result = _lastMidiConnectionResult;
		result.Inventory.Error = inventory ? inventory->Error : "MIDI inventory failed";
		result.Accepted = false;
		return result;
	}
	auto desired = cfg.Midi.Devices;
	const auto& priorInventory = _lastMidiConnectionResult.Inventory.Devices;
	const bool sameInventory = result.Inventory.Devices.size() == priorInventory.size() &&
		std::equal(result.Inventory.Devices.begin(), result.Inventory.Devices.end(), priorInventory.begin(),
			[](const MidiInputDeviceInfo& a, const MidiInputDeviceInfo& b) {
				return a.DeviceId == b.DeviceId && a.Name == b.Name && a.PortName == b.PortName;
			});
	if (!forceReconcile && !generatedRig && _lastMidiConnectionResult.Accepted && sameInventory &&
		desired == _lastMidiDesired && actualSampleRate == _lastMidiSampleRate &&
		_loggingVerbose == (loggingConfig.Midi == "verbose"))
		return _lastMidiConnectionResult;
	_triggerLearnLifecycle.fetch_add(1u, std::memory_order_acq_rel);
	const auto previousInputs = _midiInputs.load(std::memory_order_acquire);
	const auto previousRoutes = _rigInputDispatch.load(std::memory_order_acquire);
	auto midiInputs = std::make_shared<std::vector<std::shared_ptr<MidiInputEndpoint>>>();
	if (_liveMidiDispatchNotification)
		_liveMidiDispatchNotification->RigIngressGeneration.fetch_add(1u, std::memory_order_acq_rel);
	try
	{
	const auto previousVerbose = _loggingVerbose;
	_StopLiveMidiDispatcher(false);
	_ReleaseHeldLiveMidi();
	_loggingVerbose = loggingConfig.Midi == "verbose";

	const auto initialAnchor = midi::ReadMidiClockAnchor(midiClockAnchor, {});
	if (!_liveMidiDispatchNotification)
	{
		_liveMidiDispatchNotification = std::make_shared<LiveMidiDispatchNotification>();
		_liveMidiDispatchNotification->WorkEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
		_liveMidiStopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	}
	_channelOverrideTriggers.store(cfg.Midi.ChannelOverrideTriggers, std::memory_order_release);
	_channelOverrideLive.store(cfg.Midi.ChannelOverrideLive, std::memory_order_release);
	if (!_liveMidiDispatchNotification->WorkEvent || !_liveMidiStopEvent)
	{
		result.Inventory.Error = "Cannot create MIDI dispatcher events";
		_CloseMidi();
		return result;
	}
	_PublishLiveMidiInputConfig(++_nextLiveMidiRoutingGeneration, ForcedChannelOverride(), cfg.Midi.ChannelOverrideLive);

	const auto sampleRate = actualSampleRate;
	std::uint8_t nextSlot = 0u;
	std::vector<unsigned int> claimedIds;
	// Generated startup already assigned IDs in inventory order. Retain those
	// IDs even when only a subset of physical endpoints opens successfully.
	const auto& requestedDevices = cfg.Midi.Devices;
	midiInputs->reserve((std::min)(requestedDevices.size(), static_cast<std::size_t>(UnresolvedMidiDeviceSlot)));

	for (size_t requestIndex = 0u; requestIndex < requestedDevices.size(); ++requestIndex)
	{
		const auto& midiConfig = requestedDevices[requestIndex];
		MidiConnectionAttempt attempt;
		attempt.RequestedName = midiConfig.Name;
		attempt.RegistryId = midiConfig.Id.empty() && generatedRig
			? "midi-" + std::to_string(requestIndex + 1u) : midiConfig.Id;
		if (!midiConfig.Enabled)
		{
			attempt.Status = MidiConnectionStatus::Disabled;
			result.Attempts.push_back(std::move(attempt));
			continue;
		}

		if (nextSlot == UnresolvedMidiDeviceSlot)
		{
			attempt.Status = MidiConnectionStatus::CapacityExceeded;
			attempt.Error = "Too many active MIDI inputs";
			result.Attempts.push_back(std::move(attempt));
			continue;
		}
		const auto* selected = MidiDevice::SelectStartupInput(result.Inventory.Devices,
			midiConfig.Name, claimedIds, requestIndex, generatedRig, attempt.DuplicateName);
		if (!selected)
		{
			attempt.Status = attempt.DuplicateName ? MidiConnectionStatus::Ambiguous : MidiConnectionStatus::Missing;
			attempt.Error = attempt.DuplicateName ? "Duplicate name has no stable hardware identity" : "No unclaimed exact-name port";
			result.Attempts.push_back(std::move(attempt));
			continue;
		}
		attempt.DeviceId = selected->DeviceId;
		attempt.ConnectedName = selected->Name;
		if (attempt.DuplicateName)
			std::cout << "[MIDI] Ambiguous exact name \"" << midiConfig.Name
				<< "\"; trying port #" << selected->DeviceId
				<< (generatedRig ? " from this inventory" : " in current inventory order") << std::endl;
		// Claim even a failed attempt, so a repeated configured name never retries
		// the same physical port while another matching port is available.
		claimedIds.push_back(selected->DeviceId);

		std::shared_ptr<MidiInputEndpoint> reused;
		if (previousInputs && !attempt.DuplicateName && previousVerbose == _loggingVerbose)
			for (const auto& previous : *previousInputs)
				if (previous && previous->ConfiguredName == attempt.RegistryId &&
					previous->SampleRate == sampleRate && previous->Device && previous->Device->IsOpen() &&
					previous->Device->DeviceName() == selected->Name &&
					previous->Device->DeviceId() == selected->DeviceId)
				{ reused = previous; break; }
		if (reused)
		{
			reused->DeviceSlot = nextSlot++;
			midiInputs->push_back(reused);
			attempt.Status = MidiConnectionStatus::Connected;
			result.Connected.push_back(*selected);
			result.ConnectedRegistryIds.push_back(attempt.RegistryId);
			result.Attempts.push_back(std::move(attempt));
			continue;
		}
		// Close a changed endpoint before opening the same physical port again.
		if (previousInputs)
			for (const auto& previous : *previousInputs)
				if (previous && previous->Device && previous->Device->DeviceId() == selected->DeviceId)
					previous->Device->Close();
		auto endpoint = std::make_shared<MidiInputEndpoint>();
		endpoint->ConfiguredName = attempt.RegistryId;
		// A hot reconnect can start delivering inside OpenPort.
		if (_retainedRigInputSnapshot)
		{
			const auto& binding = _retainedRigInputSnapshot->Rig.User.Midi;
			endpoint->Arp->Bind(_retainedRigInputSnapshot->Revision,
				attempt.RegistryId == binding.ArpDevice ? binding.ArpCC : 128u);
		}
		if (const auto profile = _reserved.load())
			endpoint->Controls.Configure(*profile, endpoint->ConfiguredName);
		endpoint->SampleRate = sampleRate;
		endpoint->Device = std::make_unique<midi::MidiDevice>();
		endpoint->LastClockAnchor = initialAnchor;
		endpoint->ClockAnchor = &midiClockAnchor;

		std::string openError;
		auto opened = endpoint->Device->OpenPort(
			*selected,
			[endpoint, sampleRate, sequence = Knobs.Sequence(), midiClockAnchor = &midiClockAnchor, notification = _liveMidiDispatchNotification](std::uint8_t status, std::uint8_t data1, std::uint8_t data2,
				double deltaSeconds, std::int64_t callbackArrivalMicros)
			{
				const auto activityPeak = std::max(0.15f, static_cast<float>(data2) / 127.0f);
				endpoint->PendingActivityPeak.store(activityPeak, std::memory_order_relaxed);

				midi::MidiEvent ingress{};
				const auto timestamp = endpoint->TimestampMapper.Map(deltaSeconds, callbackArrivalMicros);
				auto anchor = midi::ReadMidiClockAnchor(*midiClockAnchor, endpoint->LastClockAnchor);
				if (anchor.SteadyMicros < endpoint->MinimumClockAnchorMicros)
					anchor = endpoint->LastClockAnchor;
				endpoint->LastClockAnchor = anchor;
				const auto mappedSample = anchor.SteadyMicros > 0
					? midi::MapMidiTimestampToAudioSample(sampleRate,
						anchor.Sample, anchor.SteadyMicros, timestamp.EventMicros)
					: anchor.Sample;
				endpoint->LastMappedSample = std::max(endpoint->LastMappedSample, mappedSample);

				ingress.sampleOffset = static_cast<std::uint32_t>(endpoint->LastMappedSample);
				const auto ingressGeneration = notification->RigIngressGeneration.load(std::memory_order_acquire);
				const auto inputConfig = notification->InputConfig.load(std::memory_order_acquire);
				// Keep trigger matching on the physical channel; derive the station copy below.
				ingress.status = status;
				ingress.data1 = data1;
				ingress.data2 = data2;
				ingress.flags = 0u;
				const auto rigRevision = notification->RigRevision.load(std::memory_order_acquire);
				const bool releaseOnly = endpoint->Arp->Divert(ingress, rigRevision);
				if (!releaseOnly && endpoint->Controls.Route(ingress, *sequence, MidiRouter::IsAutomationRecordHeld())) return;
				const auto liveEvent = DeriveStationEvent(ingress,
					_LiveMidiConfigAffectsLive(inputConfig) ? _LiveMidiConfigForcedChannel(inputConfig) : 0u);
				endpoint->Ingress.Push({ ingress, rigRevision, timestamp.EventMicros,
					callbackArrivalMicros, deltaSeconds, timestamp.Source,
					ingressGeneration, liveEvent.Channel(), releaseOnly });
				if (releaseOnly) return;
				endpoint->LiveIngress.Push({ liveEvent, rigRevision,
					_LiveMidiConfigGeneration(inputConfig), endpoint->NextLiveSequence++, endpoint->LiveIngress.DroppedCount() });
				SetEvent(notification->WorkEvent);
			},
			openError);

		if (!opened)
		{
			attempt.Status = MidiConnectionStatus::Failed;
			attempt.Error = openError;
			std::cout << "[MIDI] Failed input #" << selected->DeviceId << " \""
				<< selected->Name << "\": " << openError << std::endl;
			result.Attempts.push_back(std::move(attempt));
			continue;
		}

		endpoint->DeviceSlot = nextSlot++;
		if (_midiDispatchSuspended) endpoint->Device->SuspendCallbacks();
		midiInputs->push_back(endpoint);
		attempt.Status = attempt.DuplicateName ? MidiConnectionStatus::Ambiguous : MidiConnectionStatus::Connected;
		result.Connected.push_back(*selected);
		result.ConnectedRegistryIds.push_back(attempt.RegistryId);
		result.Attempts.push_back(std::move(attempt));
	}

	// Worker has joined, so only callback ingress can still touch retired
	// endpoints. Close the backend before releasing those callback captures.
	if (previousInputs)
		for (const auto& previous : *previousInputs)
			if (previous && std::find(midiInputs->begin(), midiInputs->end(), previous) == midiInputs->end()
				&& previous->Device)
			{
				if (_manualRouting) _manualRouting->RetireEndpoint(engine::TRIGGER_MIDI,
					previous->ConfiguredName, engine::TRIGGER_INPUT_JOB, true);
				previous->Device->Close();
			}
	_midiInputs.store(midiInputs, std::memory_order_release);
	if (_retainedRigInputSnapshot)
		_PublishRigInputDispatch(_retainedRigInputSnapshot);
	_StartLiveMidiDispatcher();

	const bool changed = !_lastMidiConnectionResult.Accepted ||
		result.Attempts.size() != _lastMidiConnectionResult.Attempts.size() ||
		!std::equal(result.Attempts.begin(), result.Attempts.end(), _lastMidiConnectionResult.Attempts.begin(),
			[](const MidiConnectionAttempt& a, const MidiConnectionAttempt& b) {
				return a.RequestedName == b.RequestedName && a.RegistryId == b.RegistryId && a.Status == b.Status && a.Error == b.Error;
			});
	if (changed)
		std::cout << "[MIDI] Accepted desired inputs: " << result.Attempts.size()
			<< ", connected endpoints: " << result.Connected.size() << std::endl;
	result.Accepted = true;
	_lastMidiConnectionResult = result;
	_lastMidiDesired = std::move(desired);
	_lastMidiSampleRate = actualSampleRate;
	return result;
	}
	catch (const std::exception& error)
	{
		// Backend callbacks capture their endpoint. Explicitly close every new
		// candidate before releasing the candidate vector, including partial opens.
		for (const auto& candidate : *midiInputs)
			if (candidate && candidate->Device && (!previousInputs ||
				std::find(previousInputs->begin(), previousInputs->end(), candidate) == previousInputs->end()))
				candidate->Device->Close();
		_midiInputs.store(previousInputs, std::memory_order_release);
		if (previousInputs)
			for (std::size_t i = 0; i < previousInputs->size(); ++i)
			{
				const auto& input = (*previousInputs)[i];
				if (!input) continue;
				input->DeviceSlot = static_cast<std::uint8_t>(i);
				if (input->Device && !input->Device->IsOpen())
				{ input->Ingress.Clear(); input->LiveIngress.Clear(); }
			}
		_rigInputDispatch.store(previousRoutes, std::memory_order_release);
		if (_liveMidiDispatchNotification && previousRoutes)
		{
			_liveMidiDispatchNotification->RigRevision.store(previousRoutes->Revision, std::memory_order_release);
			_PublishLiveMidiInputConfig(previousRoutes->LiveMidi.Generation, ForcedChannelOverride(),
				_channelOverrideLive.load(std::memory_order_acquire));
		}
		result = _lastMidiConnectionResult;
		result.Accepted = false;
		result.Error = std::string("MIDI reconciliation failed: ") + error.what();
		// Keep hardware descriptors and registry IDs aligned on partial recovery.
		for (auto i = result.Connected.size(); i-- > 0u;)
		{
			const auto& device = result.Connected[i];
			const auto& id = result.ConnectedRegistryIds[i];
			const bool open = previousInputs && std::any_of(previousInputs->begin(), previousInputs->end(),
				[&](const auto& input) { return input && input->Device && input->Device->IsOpen() &&
					input->ConfiguredName == id && input->Device->DeviceId() == device.DeviceId; });
			if (!open)
			{
				result.Connected.erase(result.Connected.begin() + i);
				result.ConnectedRegistryIds.erase(result.ConnectedRegistryIds.begin() + i);
			}
		}
		try { _StartLiveMidiDispatcher(); }
		catch (const std::exception& restartError)
		{ result.Error += std::string("; live MIDI stopped: ") + restartError.what(); }
		_lastMidiConnectionResult = result;
		return result;
	}
}

float MidiRouter::ConsumeMidiInputPeak(const std::string& deviceName) noexcept
{
	const auto midiInputs = _midiInputs.load(std::memory_order_acquire);
	if (!midiInputs)
		return 0.0f;

	float peak = 0.0f;
	for (const auto& input : *midiInputs)
	{
		if (input && input->ConfiguredName == deviceName)
			peak = std::max(peak, input->PendingActivityPeak.exchange(0.0f, std::memory_order_relaxed));
	}

	return peak;
}

void MidiRouter::CloseMidi()
{
	std::scoped_lock lock(_rigInputPublicationMutex);
	_CloseMidi();
}

void MidiRouter::SuspendMidiDispatch()
{
	_triggerLearnLifecycle.fetch_add(1u, std::memory_order_acq_rel);
	std::scoped_lock lock(_rigInputPublicationMutex);
	_midiDispatchSuspended = true;
	if (_manualRouting) _manualRouting->RetireEndpoint(engine::TRIGGER_MIDI,
		std::nullopt, engine::TRIGGER_INPUT_JOB, false);
	if (_liveMidiDispatchNotification)
		_liveMidiDispatchNotification->RigIngressGeneration.fetch_add(1u, std::memory_order_acq_rel);
	// Join the writer before touching held-note state. No application/audio
	// mutex may be held across this wait.
	_StopLiveMidiDispatcher(false);
	const auto inputs = _midiInputs.load(std::memory_order_acquire);
	if (inputs)
		for (const auto& input : *inputs)
			if (input && input->Device)
			{
				input->Device->SuspendCallbacks();
				input->Arp->ResetAfterSuspend();
			}
	_ReleaseHeldLiveMidi();
	_PublishEmptyRigInputDispatch();
}

void MidiRouter::_ReleaseHeldLiveMidi() noexcept
{
	// Job/UI lifecycle owner, after dispatcher join and with job excluded.
	// Events accumulated during the pause are discarded; release already held
	// notes so a discarded note-off cannot leave an instrument sounding forever.
	const auto inputs = _midiInputs.load(std::memory_order_acquire);
	const auto routes = _rigInputDispatch.load(std::memory_order_acquire);
	if (!inputs || !routes) return;
	for (const auto& input : *inputs)
		if (input && input->DeviceSlot < routes->LiveMidi.RecipientsByDeviceSlot.size())
			for (const auto& recipient : routes->LiveMidi.RecipientsByDeviceSlot[input->DeviceSlot])
				if (recipient.Station)
					recipient.Station->FlushLiveHeldMidiNotesForDevice(input->ConfiguredName);
}

void MidiRouter::ResumeMidiDispatch()
{
	std::scoped_lock lock(_rigInputPublicationMutex);
	if (!_midiDispatchSuspended)
		return;
	if (_liveMidiDispatchNotification)
		_liveMidiDispatchNotification->RigIngressGeneration.fetch_add(1u, std::memory_order_acq_rel);
	// New generation rejects every event accumulated while session writers
	// were excluded. Do not replay stale key/note presses after a long save.
	if (_retainedRigInputSnapshot)
		_PublishRigInputDispatch(_retainedRigInputSnapshot);
	const auto inputs = _midiInputs.load(std::memory_order_acquire);
	const auto nowMicros = std::chrono::duration_cast<std::chrono::microseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
	if (inputs)
		for (const auto& input : *inputs)
			if (input && input->Device)
			{
				input->TimestampMapper.Reset();
				if (input->ClockAnchor)
					input->LastClockAnchor = ReadMidiClockAnchor(*input->ClockAnchor, input->LastClockAnchor);
				input->LastMappedSample = input->LastClockAnchor.Sample;
				input->LastClockAnchor.SteadyMicros = nowMicros;
				input->MinimumClockAnchorMicros = nowMicros;
				input->Ingress.Clear();
				input->LiveIngress.Clear();
				input->Device->ResumeCallbacks();
			}
	_midiDispatchSuspended = false;
	try { _StartLiveMidiDispatcher(); }
	catch (...)
	{
		_midiDispatchSuspended = true;
		if (inputs)
			for (const auto& input : *inputs)
				if (input && input->Device) input->Device->SuspendCallbacks();
		throw;
	}
}

void MidiRouter::_CloseMidi()
{
	if (_manualRouting) _manualRouting->RetireEndpoint(engine::TRIGGER_MIDI,
		std::nullopt, engine::TRIGGER_INPUT_JOB, true);
	_triggerLearnLifecycle.fetch_add(1u, std::memory_order_acq_rel);
	_lastMidiConnectionResult = {};
	_lastMidiDesired.clear();
	_lastMidiSampleRate = 0u;
	_PublishLiveMidiInputConfig(++_nextLiveMidiRoutingGeneration, ForcedChannelOverride(),
		_channelOverrideLive.load(std::memory_order_acquire));
	_PublishEmptyRigInputDispatch();

	auto midiInputs = _midiInputs.exchange(std::make_shared<const std::vector<std::shared_ptr<MidiInputEndpoint>>>(), std::memory_order_acq_rel);
	if (midiInputs)
	{
		for (const auto& input : *midiInputs)
		{
			if (input && input->Device)
				input->Device->Close();
		}
	}

	_StopLiveMidiDispatcher();
}

void MidiRouter::PublishRigInputDispatch(std::shared_ptr<const engine::RigSnapshot> snapshot)
{
	std::scoped_lock lock(_rigInputPublicationMutex);
	_PublishRigInputDispatch(std::move(snapshot), !_midiDispatchSuspended);
}

void MidiRouter::_PublishRigInputDispatch(std::shared_ptr<const engine::RigSnapshot> snapshot,
	bool allowReorderContinuity)
{
	if (!snapshot)
	{
		_retainedRigInputSnapshot.reset();
		_PublishEmptyRigInputDispatch();
		return;
	}
	const auto previous = _rigInputDispatch.load(std::memory_order_acquire);
	if (allowReorderContinuity && previous && previous->Snapshot == snapshot)
		return;

	// Only revisions published during this chain of verified reorders can
	// share live routing and feed the same physical capture histories.
	const bool continuesPhysicalMidi = allowReorderContinuity && previous && previous->Snapshot &&
		snapshot->ReorderedFromRevision != 0u && snapshot->ReorderedFromRevision == previous->Revision &&
		snapshot->Revision > previous->Revision;
	_retainedRigInputSnapshot = snapshot;
	auto published = std::make_shared<PublishedRigInputDispatch>();
	published->Revision = snapshot->Revision;
	published->FirstContinuousMidiRevision = continuesPhysicalMidi
		? previous->FirstContinuousMidiRevision : published->Revision;
	published->Snapshot = std::move(snapshot);
	published->LiveMidi.Generation = continuesPhysicalMidi
		? previous->LiveMidi.Generation : ++_nextLiveMidiRoutingGeneration;

	const auto midiInputs = _midiInputs.load(std::memory_order_acquire);
	if (midiInputs)
	{
		published->LiveMidi.RecipientsByDeviceSlot.resize(midiInputs->size());
		for (const auto& route : published->Snapshot->InputDispatch.MidiTriggers)
		{
			MidiTriggerRoute resolved{ route.DeviceName.empty() ? "default" : route.DeviceName,
				UnresolvedMidiDeviceSlot, route.TriggerInstance };
			const auto definition = std::find_if(published->Snapshot->Triggers.begin(), published->Snapshot->Triggers.end(),
				[&](const auto& candidate) { return candidate.Instance == route.TriggerInstance; });
			if (definition != published->Snapshot->Triggers.end() &&
				definition->RigTriggerIndex < published->Snapshot->Rig.Triggers.size())
			{
				const auto& devices = published->Snapshot->Rig.Triggers[definition->RigTriggerIndex].CaptureInputs.Midi;
				const auto device = std::find(devices.begin(), devices.end(), resolved.DeviceName);
				if (device != devices.end() && std::distance(devices.begin(), device) <= (std::numeric_limits<std::uint16_t>::max)())
					resolved.CaptureDeviceIndex = static_cast<std::uint16_t>(std::distance(devices.begin(), device));
			}
			for (const auto& input : *midiInputs)
				if (input && input->ConfiguredName == resolved.DeviceName)
				{
					resolved.DeviceSlot = input->DeviceSlot;
					break;
				}
			published->MidiTriggers.push_back(std::move(resolved));
		}
		for (const auto& input : *midiInputs)
		{
			if (!input || input->DeviceSlot >= published->LiveMidi.RecipientsByDeviceSlot.size())
				continue;

			auto& recipients = published->LiveMidi.RecipientsByDeviceSlot[input->DeviceSlot];
			for (const auto& route : published->Snapshot->InputDispatch.LiveMidi)
			{
				if ((route.DeviceName.empty() ? "default" : route.DeviceName) != input->ConfiguredName)
					continue;
				for (const auto& station : route.Recipients)
				{
					if (!station || station->IsRemote()) continue;
					recipients.push_back({ station });
				}
			}
		}
	}

	const auto& binding = published->Snapshot->Rig.User.Midi;
	if (midiInputs)
		for (const auto& input : *midiInputs)
			if (input) input->Arp->Bind(published->Revision,
				input->ConfiguredName == binding.ArpDevice ? binding.ArpCC : 128u);
	_rigInputDispatch.store(published, std::memory_order_release);
	if (_liveMidiDispatchNotification)
		_liveMidiDispatchNotification->RigRevision.store(published->Revision, std::memory_order_release);
	_PublishLiveMidiInputConfig(published->LiveMidi.Generation, ForcedChannelOverride(),
		_channelOverrideLive.load(std::memory_order_acquire));
	if (_liveMidiDispatchNotification && _liveMidiDispatchNotification->WorkEvent)
		SetEvent(_liveMidiDispatchNotification->WorkEvent);
}

void MidiRouter::PublishEmptyRigInputDispatch()
{
	std::scoped_lock lock(_rigInputPublicationMutex);
	_retainedRigInputSnapshot.reset();
	_PublishEmptyRigInputDispatch();
}

void MidiRouter::_PublishEmptyRigInputDispatch()
{
	auto published = std::make_shared<PublishedRigInputDispatch>();
	published->LiveMidi.Generation = ++_nextLiveMidiRoutingGeneration;
	_rigInputDispatch.store(published, std::memory_order_release);
	if (_liveMidiDispatchNotification)
		_liveMidiDispatchNotification->RigRevision.store(0u, std::memory_order_release);
	_PublishLiveMidiInputConfig(published->LiveMidi.Generation, ForcedChannelOverride(),
		_channelOverrideLive.load(std::memory_order_acquire));
	if (_liveMidiDispatchNotification && _liveMidiDispatchNotification->WorkEvent)
		SetEvent(_liveMidiDispatchNotification->WorkEvent);
}

bool MidiRouter::OpenRigTriggerInput(std::uint64_t revision) noexcept
{
	return _rigTriggerInputGate.Open(revision);
}

bool MidiRouter::RequestCloseRigTriggerInputFromUi(std::uint64_t revision) noexcept
{
	return _rigTriggerInputGate.RequestCloseFromUi(revision);
}

std::uint64_t MidiRouter::AcknowledgeRigTriggerInputCloseFromJob() noexcept
{
	return _rigTriggerInputGate.ObserveAndAcknowledgeClose();
}

bool MidiRouter::RigTriggerInputReadyForAudioBoundary(std::uint64_t revision) const noexcept
{
	return _rigTriggerInputGate.ReadyForAudioBoundary(revision);
}

bool MidiRouter::TryAcceptUiRigTriggerInput(std::uint64_t revision) const noexcept
{
	return _rigTriggerInputGate.TryAcceptUi(revision);
}

void MidiRouter::CloseRigTriggerInputForever() noexcept
{
	_rigTriggerInputGate.CloseForever();
	// Session retirement runs under the Scene writer lock. Only the owner
	// of the key press can disarm the process-wide legacy writer. A rejected
	// load candidate must leave the running session's gesture alone.
	if (_automationRecordKeyHeld)
	{
		_automationRecordKeyHeld = false;
		_automationRecordHeld.store(false, std::memory_order_release);
	}
}

bool MidiRouter::RigTriggerInputReadyForShutdown() const noexcept
{
	return _rigTriggerInputGate.ReadyForShutdown();
}

void MidiRouter::InitSerial(const io::UserConfig& cfg)
{
	CloseSerial();
	{
		std::scoped_lock lock(_serialIngressMutex);
		_serialIngress.Clear();
		_serialDroppedEndpoints.clear();
	}
	_lastSerialDropCount = 0u;

	if (cfg.Serial.Devices.empty())
		return;

	auto availablePorts = io::SerialDevice::EnumeratePorts();
	std::cout << "[Serial] Ports found: " << availablePorts.size() << std::endl;
	for (const auto& port : availablePorts)
		std::cout << "[Serial]   " << port << std::endl;

	unsigned int activeConnections = 0u;
	unsigned int desiredConnections = 0u;
	for (const auto& serialConfig : cfg.Serial.Devices)
	{
		if (!serialConfig.Enabled)
		{
			std::cout << "[Serial] Device \"" << serialConfig.Name << "\" disabled by rig settings." << std::endl;
			continue;
		}

		++desiredConnections;
		if (serialConfig.Port.empty())
		{
			std::cout << "[Serial] Device \"" << serialConfig.Name << "\" has no port configured." << std::endl;
			continue;
		}

		auto serialDevice = std::make_unique<io::SerialDevice>();
		auto opened = serialDevice->Open(
			serialConfig.Name,
			serialConfig.Port,
			serialConfig.BaudRate,
			[this](const io::SerialTriggerEvent& event)
			{
				std::scoped_lock lock(_serialIngressMutex);
				const auto dispatch = _rigInputDispatch.load(std::memory_order_acquire);
				const auto time = std::chrono::duration_cast<std::chrono::microseconds>(
					utils::Timer::GetTime().time_since_epoch()).count();
				if (!_serialIngress.Push({event, dispatch ? dispatch->Revision : 0u, ++_serialEnqueueSequence, time}) &&
					event.Device && std::find(_serialDroppedEndpoints.begin(), _serialDroppedEndpoints.end(),
						*event.Device) == _serialDroppedEndpoints.end())
					_serialDroppedEndpoints.push_back(*event.Device);
			});

		if (!opened)
			continue;

		_serialActiveEndpoints.push_back(serialDevice->DeviceName());
		_serialDevices.push_back(std::move(serialDevice));
		activeConnections++;
	}

	std::cout << "[Serial] Desired devices: " << desiredConnections
		<< ", connected devices: " << activeConnections << std::endl;
}

std::vector<std::string> MidiRouter::ConnectedSerialDeviceIds() const
{
	std::vector<std::string> ids;
	for (const auto& device : _serialDevices)
		if (device && device->IsOpen()) ids.push_back(device->DeviceName());
	return ids;
}

void MidiRouter::CloseSerial()
{
	if (_manualRouting) _manualRouting->RetireEndpoint(engine::TRIGGER_SERIAL,
		std::nullopt, engine::TRIGGER_INPUT_JOB, true);
	_serialActiveEndpoints.clear();
	_triggerLearnLifecycle.fetch_add(1u, std::memory_order_acq_rel);
	for (auto& serialDevice : _serialDevices)
	{
		if (serialDevice)
			serialDevice->Close();
	}

	_serialDevices.clear();
	{
		std::scoped_lock lock(_serialIngressMutex);
		_serialIngress.Clear();
		_serialDroppedEndpoints.clear();
	}
}

void MidiRouter::_ConsumeEditorAutomation(const std::vector<std::shared_ptr<engine::Station>>& stations,
	std::uint64_t globalSampleNow,
	const audio::AudioStreamParams& audioParams) noexcept
{
	// Always advance the sequence cursor so that touches made before Insert
	// was pressed are not replayed as soon as record mode is armed.
	const auto seq = vst::_lastTouchedParam.Sequence.load(std::memory_order_acquire);
	const bool newTouch = (seq != _lastEditorAutomationSeq);
	if (newTouch)
		_lastEditorAutomationSeq = seq;

	if (!_automationRecordHeld.load(std::memory_order_acquire))
		return;

	const unsigned int sampleRate = (audioParams.SampleRate > 0u) ? audioParams.SampleRate : 48000u;
	const auto cooldownSamples = static_cast<std::uint32_t>(
		(AutomationSuppressionCooldownMs * static_cast<double>(sampleRate)) / 1000.0);
	const auto nowSample = static_cast<std::uint32_t>(globalSampleNow);
	const auto expirySample = nowSample + cooldownSamples;

	// -----------------------------------------------------------------------
	// Part A — new VST touch: resolve (plugin, param, loop, lane) and replace
	// that parameter's next cool-down-sized future window with a held value.
	// -----------------------------------------------------------------------
	if (newTouch)
	{
		auto* plugin = vst::_lastTouchedParam.Plugin.load(std::memory_order_acquire);
		if (plugin)
		{
			const auto paramIdx = vst::_lastTouchedParam.ParameterIndex.load(std::memory_order_acquire);
			const auto value    = vst::_lastTouchedParam.Value.load(std::memory_order_acquire);

			std::shared_ptr<engine::Station> targetStation;
			AutomationPlayback::EditorTarget target;
			for (const auto& station : stations)
			{
				if (!station || station->IsRemote())
					continue;
				target = station->ResolveEditorAutomationTarget(plugin, paramIdx);
				if (target.Loop)
				{
					targetStation = station;
					break;
				}
			}

			const auto& targetLoop = target.Loop;
			if (!targetLoop)
			{
				std::cout << "[Automation] editor drag ignored: no recording loop owns plugin "
					<< static_cast<const void*>(plugin) << " (param " << paramIdx << ")\n";
			}
			else
			{
				const auto loopLen = targetLoop->LoopLengthSamps();
				if (loopLen > 0u)
				{
					const auto correction = target.Take->MidiAnchorCorrection();
					const auto loopSample = static_cast<std::uint32_t>(
						(nowSample - targetLoop->AutomationGlobalSampleOrigin() - static_cast<std::uint32_t>(correction)) % loopLen);
					const auto laneOpt = targetLoop->ResolveAutomationLaneFor(plugin, paramIdx);
					if (!laneOpt)
					{
						std::cout << "[Automation] editor drag ignored: no free automation lane for plugin "
							<< static_cast<const void*>(plugin) << " (param " << paramIdx << ")\n";
					}
					else
					{
						const auto laneIdx = *laneOpt;

						EditorTouchState* touchState = nullptr;
						for (auto& state : _editorTouchStates)
						{
							if (state.Active && state.Plugin == plugin && state.ParamIndex == paramIdx)
							{
								touchState = &state;
								break;
							}
						}
						if (!touchState)
						{
							for (auto& state : _editorTouchStates)
							{
								if (!state.Active)
								{
									touchState = &state;
									break;
								}
							}
						}

						if (!touchState)
						{
							std::cout << "[Automation] editor drag ignored: no free touch-state slot for plugin "
								<< static_cast<const void*>(plugin) << " (param " << paramIdx << ")\n";
						}
						else
						{
							// First touch in this record session: the slot was inactive because
							// Insert was just pressed (or because the previous cool-down
							// expired). Each real touch rewrites one bounded future hold window.
							const bool freshDrag = !touchState->Active;
							if (freshDrag)
							{
								touchState->Active     = true;
								touchState->Plugin     = plugin;
								touchState->ParamIndex = paramIdx;
								std::cout << "[Automation] fresh drag: lane " << laneIdx
									<< " overwrite started for param " << paramIdx << "\n";
							}

							touchState->Loop           = targetLoop;
							touchState->LastTouchSample = nowSample;

						if (targetLoop->WireEditorAutomationLane(laneIdx, plugin, paramIdx, plugin->StateId()))
							{
								std::cout << "[Automation] editor drag wired lane " << laneIdx
									<< " -> plugin " << static_cast<const void*>(plugin)
									<< " param " << paramIdx << "\n";
								targetStation->RebuildAutomationDispatch();
							}

							targetLoop->OverwriteAutomationWindow(laneIdx, loopSample, cooldownSamples, value);

							RefreshAutomationSuppression(plugin, paramIdx, nowSample, expirySample);
						}
					}
				}
			}
		}
	}

	// -----------------------------------------------------------------------
	// Part B — expire stale touch sessions. Between actual VST touch events we
	// only age out state; we do not write more points or extend suppression.
	// -----------------------------------------------------------------------
	for (auto& state : _editorTouchStates)
	{
		if (!state.Active)
			continue;

		if (static_cast<std::int32_t>(nowSample - state.LastTouchSample)
			> static_cast<std::int32_t>(cooldownSamples))
		{
			state.Active = false;
			continue;
		}

		auto loop = state.Loop.lock();
		if (!loop)
		{
			state.Active = false;
			continue;
		}
	}
}

void MidiRouter::_PublishKnobLookup()
{
	const auto& profile = Knobs.Profile();
	_reserved.store(std::make_shared<const KnobProfile>(profile));
	const auto routing = _rigInputDispatch.load();
	const auto* rig = routing && routing->Snapshot ? &routing->Snapshot->Rig : nullptr;
	_capturingControl = Knobs.Wiring();
	const auto capture = _capturingControl && !Knobs.Registration() ? std::make_shared<std::atomic<unsigned>>(0) : nullptr;
	if (const auto inputs = _midiInputs.load())
		for (const auto& input : *inputs) if (input)
			input->Controls.Configure(profile, input->ConfiguredName, rig, capture, input->DeviceSlot,
				Knobs.Registration() ? &*Knobs.Registration() : nullptr);
}

void MidiRouter::WiringShortcut(bool restore, const vst::IVstPlugin* editor)
{
	if (restore) Knobs.RestoreJobs();
	else Knobs.Wire(editor);
	if (!Knobs.RegistrationSubmitted()) _PublishKnobLookup();
}

void MidiRouter::_PumpKnobs()
{
	const auto lifecycle = _triggerLearnLifecycle.load();
	if (_knobLifecycle != lifecycle)
	{
		_knobLifecycle = lifecycle;
		Knobs.ChangedPorts();
		_PublishKnobLookup();
	}
	const auto inputs = _midiInputs.load();
	if (!inputs) return;
	const auto routing = _rigInputDispatch.load();
	const auto* rig = routing && routing->Snapshot ? &routing->Snapshot->Rig : nullptr;
	if (_capturingControl != Knobs.Wiring()) _PublishKnobLookup();
	// One upper bound across ports: a tick arriving on a later device
	// cannot overtake an overflow position on an already sampled port.
	const auto ceiling = Knobs.Fence();
	bool overflow = false;
	for (const auto& input : *inputs) if (input)
	{
		input->Controls.Lookup.collect();
		input->Controls.BeginPump(Knobs.ClockSample());
		const auto dropped = input->Controls.Events.DroppedCount();
		overflow |= dropped != input->LastKnobDrop;
		Knobs.Drops += dropped - input->LastKnobDrop;
		input->LastKnobDrop = dropped;
	}
	// Preserve physical ordering across devices without allocating a merge buffer.
	for (auto left = MaxLiveMidiEventsPerDispatchPass; left; --left)
	{
		MidiInputEndpoint* source = nullptr;
		KnobPort::Tick next{};
		for (const auto& input : *inputs) if (input)
		{
			KnobPort::Tick tick;
			if (input->Controls.Peek(tick) && tick.Sequence <= ceiling && (!source || tick.Sequence < next.Sequence))
			{
				source = input.get();
				next = tick;
			}
		}
		if (!source) break;
		source->Controls.Consume(next);
		if (next.Revision != source->Controls.Revision) continue;
		// A backend can be preempted between assigning a serial and publishing.
		// Never replay an older movement over a newer one from another port.
		// A recovered absolute position is still the newest for this
		// physical control. Its port has exactly one ordered producer.
		if (next.Sequence <= _lastMovement && !next.Recovered) { ++Knobs.Drops; continue; }
		_lastMovement = (std::max)(_lastMovement, next.Sequence);
		if (_loggingVerbose)
			std::cout << "[MIDI control] device=" << source->ConfiguredName
				<< " channel=" << (next.Event.Channel() + 1) << " CC=" << unsigned(next.Event.data1)
				<< " value=" << unsigned(next.Event.data2) << " wiring=" << Knobs.Wiring() << std::endl;
		Knobs.Receive(source->ConfiguredName, next, rig);
	}
	if (overflow && !Knobs.Wiring())
	{
		Knobs.Status = "MIDI control overflow - some movements lost";
		++Knobs.FeedbackRevision;
	}
	if (_capturingControl != Knobs.Wiring()) _PublishKnobLookup();
}

void MidiRouter::PumpMidi(const std::vector<std::shared_ptr<engine::Station>>& stations,
	std::uint64_t globalSampleNow,
	const io::UserConfig& userConfig,
	const audio::AudioStreamParams& audioParams) noexcept
{
	_ArmTriggerLearn();
	Knobs.ClockAt(static_cast<std::uint32_t>(globalSampleNow), audioParams.SampleRate);
	Knobs.Poll();
	_PumpKnobs();
	bool captureOverflow = false;
	MidiInputEndpoint::RigMidiIngressEvent queued{};
	const auto midiInputs = _midiInputs.load(std::memory_order_acquire);
	if (!midiInputs)
	{
		for (const auto& station : stations)
			if (station) station->CompleteMidiIngressPump(static_cast<std::uint32_t>(globalSampleNow), captureOverflow);

		_ConsumeEditorAutomation(stations, globalSampleNow, audioParams);
		return;
	}
	for (const auto& input : *midiInputs)
	{
		if (!input)
			continue;

		const auto observeDrop = [&]()
		{
			const auto dropped = input->Ingress.DroppedCount();
			if (dropped == input->LastDroppedCount) return false;
			captureOverflow = true;
			if (_manualRouting) _manualRouting->RetireEndpoint(engine::TRIGGER_MIDI,
				input->ConfiguredName, engine::TRIGGER_INPUT_JOB, false);
			std::cout << "[MIDI] Ingress queue dropped " << (dropped - input->LastDroppedCount)
				<< " event(s) on device " << input->ConfiguredName << ", total dropped=" << dropped << std::endl;
			input->LastDroppedCount = dropped;
			return true;
		};
		// Keep capture delivery intact. Following a drop, queued control presses
		// from the affected endpoint are quarantined while releases still drain.
		bool lost = observeDrop();
		while (input->Ingress.Pop(queued))
		{
			const auto dispatchState = _rigInputDispatch.load(std::memory_order_acquire);
			if (!dispatchState || !dispatchState->AcceptsPhysicalMidi(queued.RigRevision) ||
				!_liveMidiDispatchNotification || queued.RoutingGeneration !=
				_liveMidiDispatchNotification->RigIngressGeneration.load(std::memory_order_acquire))
				continue;
			const auto& ingress = queued.Event;
			const bool currentRevision = IsCurrentRigIngressRevision(queued.RigRevision, dispatchState->Revision);
			lost |= observeDrop();
			if (currentRevision)
			{
				const auto triggerEvent = DeriveStationEvent(ingress,
					_channelOverrideTriggers.load(std::memory_order_acquire) ? ForcedChannelOverride() : 0u);
				if (!queued.ReleaseOnly && _TriggerLearnArmed() && queued.CallbackArrivalMicros > _triggerLearnStartMicros)
					if (auto binding = io::TriggerBindingLearn::Midi(input->ConfiguredName, triggerEvent))
						_ObserveTriggerLearn(std::move(*binding), ingress.Channel());

				_DispatchMidiTriggerEvent(*input, triggerEvent, ingress.Channel(), queued.EffectiveStationChannel,
					queued.EventSteadyMicros, userConfig, audioParams, dispatchState, lost, queued.ReleaseOnly);
			}
			else if (_manualRouting)
			{
				unsigned int value, state;
				if (engine::Trigger::TryEncodeMidiEvent(ingress, value, state))
					_manualRouting->ReleaseQuarantinedBeforeReorder(dispatchState->Revision, queued.RigRevision,
						{engine::TRIGGER_MIDI, value, state, value, input->ConfiguredName,
							queued.EventSteadyMicros, ingress.sampleOffset, queued.EffectiveStationChannel});
			}
			if (queued.ReleaseOnly) continue;
			const auto msgType = ingress.MessageType();
			if (_loggingVerbose && (msgType == midi::MidiEvent::NoteOn || msgType == midi::MidiEvent::NoteOff))
			{
				const char* timestampSource = "initial-arrival";
				switch (queued.TimestampSource)
				{
				case midi::MidiTimestampSource::DriverDelta: timestampSource = "driver-delta"; break;
				case midi::MidiTimestampSource::InvalidDeltaFallback: timestampSource = "invalid-delta-fallback"; break;
				case midi::MidiTimestampSource::DiscontinuityFallback: timestampSource = "discontinuity-fallback"; break;
				default: break;
				}
				std::cout << "[MIDI Timestamp] device=\"" << input->ConfiguredName
					<< "\" slot=" << static_cast<unsigned int>(input->DeviceSlot)
					<< " edge=" << (ingress.IsNoteOn() ? "on" : "off")
					<< " channel=" << static_cast<unsigned int>(ingress.Channel() + 1u)
					<< " note=" << static_cast<unsigned int>(ingress.data1)
					<< " mappedSample=" << ingress.sampleOffset
					<< " eventMicros=" << queued.EventSteadyMicros
					<< " arrivalMicros=" << queued.CallbackArrivalMicros
					<< " arrivalMinusEventMicros=" << (queued.CallbackArrivalMicros - queued.EventSteadyMicros)
					<< " driverDeltaSeconds=" << queued.DriverDeltaSeconds
					<< " timestampSource=" << timestampSource
					<< " pumpSample=" << globalSampleNow << '\n';
			}
			if ((msgType >= 0x80u) && (msgType <= 0xE0u))
			{
				auto captureEvent = ingress;
				captureEvent.status = static_cast<std::uint8_t>(msgType | queued.EffectiveStationChannel);
				if (input->DeviceSlot < dispatchState->LiveMidi.RecipientsByDeviceSlot.size())
				{
					for (const auto& recipient : dispatchState->LiveMidi.RecipientsByDeviceSlot[input->DeviceSlot])
					{
						if (recipient.Station)
							recipient.Station->ObservePhysicalMidiForRecording(
								captureEvent, input->ConfiguredName);
					}
				}
			}

			// Control Change handling: legacy automation recording.
			constexpr std::uint8_t ControlChange = 0xB0u;
			if (msgType == ControlChange)
			{
				const auto stationEvent = DeriveStationEvent(ingress,
					_channelOverrideLive.load(std::memory_order_acquire) ? ForcedChannelOverride() : 0u);
				const auto channel = currentRevision ? stationEvent.Channel() : queued.EffectiveStationChannel;
				const auto cc = stationEvent.data1;

				// Recording: route the CC value into every mapped lane across stations.
				if (_automationRecordHeld.load(std::memory_order_acquire))
				{
					const auto matchKey = AutomationMapping::MakeMatchKey(channel, cc);
					const float value = static_cast<float>(stationEvent.data2) / 127.0f;
					for (const auto& station : stations)
					{
						if (!station || station->IsRemote())
							continue;

						for (const auto& take : station->GetLoopTakeSnapshot())
						{
							if (!take)
								continue;

							for (const auto& loop : take->GetMidiLoopSnapshot())
							{
								if (!loop)
									continue;

								const auto loopLen = loop->LoopLengthSamps();
								if (loopLen == 0u)
									continue;

							const double frac = std::fmod(
							static_cast<double>(static_cast<std::uint32_t>(globalSampleNow)
								- loop->AutomationGlobalSampleOrigin()
								- static_cast<std::uint32_t>(take->MidiAnchorCorrection())),
								static_cast<double>(loopLen)) / static_cast<double>(loopLen);
								for (std::size_t laneIdx = 0u; laneIdx < MidiLoop::MaxAutomationLanes; ++laneIdx)
								{
									auto& lane = loop->GetLane(laneIdx);
									if (lane.Mapping.MatchKey.load(std::memory_order_relaxed) == matchKey)
										loop->SetAutomationValueAtFrac(laneIdx, frac, value);
								}
							}
						}
					}
				}
			}

			if ((msgType != midi::MidiEvent::NoteOn) && (msgType != midi::MidiEvent::NoteOff))
				continue;


		}

		observeDrop();
	}

    for (const auto& station : stations)
        if (station) station->CompleteMidiIngressPump(static_cast<std::uint32_t>(globalSampleNow), captureOverflow);

	_ConsumeEditorAutomation(stations, globalSampleNow, audioParams);
}

void MidiRouter::PumpSerial(const io::UserConfig& userConfig,
	const audio::AudioStreamParams& audioParams) noexcept
{
	_ArmTriggerLearn();
	static const std::string EmptyDevice;
	const auto generation = _triggerLearnLifecycle.load(std::memory_order_acquire);
	if (_serialLearnStateGeneration != generation)
	{ _serialLearnStates.clear(); _serialLearnStateGeneration = generation; }
	const auto connected = ConnectedSerialDeviceIds();
	for (const auto& previous : _serialActiveEndpoints)
		if (_manualRouting && std::find(connected.begin(), connected.end(), previous) == connected.end())
			_manualRouting->RetireEndpoint(engine::TRIGGER_SERIAL, previous, engine::TRIGGER_INPUT_JOB, true);
	_serialActiveEndpoints = connected;
	std::vector<std::string> lost;
	while (true)
	{
		SerialIngressEvent queued{};
		std::uint64_t dropped;
		bool available;
		std::vector<std::string> droppedEndpoints;
		{
			std::scoped_lock lock(_serialIngressMutex);
			dropped = _serialIngress.DroppedCount();
			available = _serialIngress.Pop(queued);
			droppedEndpoints.swap(_serialDroppedEndpoints);
		}
		if (dropped != _lastSerialDropCount)
		{
			for (const auto& endpoint : droppedEndpoints)
			{
				if (_manualRouting) _manualRouting->RetireEndpoint(engine::TRIGGER_SERIAL,
					endpoint, engine::TRIGGER_INPUT_JOB, false);
				if (std::find(lost.begin(), lost.end(), endpoint) == lost.end()) lost.push_back(endpoint);
			}
			std::cout << "[Serial] Ingress queue dropped " << (dropped - _lastSerialDropCount)
				<< " event(s), total dropped=" << dropped << std::endl;
			_lastSerialDropCount = dropped;
		}
		if (!available) break;
		const auto dispatch = _rigInputDispatch.load(std::memory_order_acquire);
		if (!dispatch || !dispatch->AcceptsPhysicalMidi(queued.RigRevision) || !dispatch->Snapshot)
			continue;
		const auto& ev = queued.Event;
		const auto& device = ev.Device ? *ev.Device : EmptyDevice;
		if (_manualRouting && !device.empty() &&
			std::find(connected.begin(), connected.end(), device) == connected.end())
			continue;
		if (!IsCurrentRigIngressRevision(queued.RigRevision, dispatch->Revision))
		{
			if (_manualRouting)
				_manualRouting->ReleaseQuarantinedBeforeReorder(dispatch->Revision, queued.RigRevision,
					{engine::TRIGGER_SERIAL, ev.ButtonIndex, ev.IsPressed ? 1u : 0u, ev.ButtonIndex,
						device, queued.EventTimeUsec, {}});
			continue;
		}
		const auto gateOpen = _rigTriggerInputGate.TryAcceptJob(dispatch->Revision);
		base::Action action;
		action.SetActionTime(utils::Timer::GetTime());
		action.SetUserConfig(userConfig);
		action.SetAudioParams(audioParams);
		if (gateOpen && !device.empty())
		{
			const auto key = std::make_pair(device, ev.ButtonIndex);
			const auto old = _serialLearnStates.find(key);
			const bool changed = old == _serialLearnStates.end() || old->second != ev.IsPressed;
			_serialLearnStates[key] = ev.IsPressed;
			if (changed && _TriggerLearnArmed() && queued.Sequence > _triggerLearnSerialWatermark)
				_ObserveTriggerLearn(io::TriggerBindingLearn::Serial(device, ev.ButtonIndex, ev.IsPressed));
		}

		const auto dispatchNormal = [&](std::vector<engine::ManualTriggerRouting::NormalDestination>* recipients, bool pressOnly)
		{
			for (const auto& trigger : dispatch->Snapshot->InputDispatch.SerialTriggers)
			{
				if (!trigger) continue;
				std::optional<engine::KeyboardTriggerReceipt> admitted;
				trigger->QueueInputEvent(engine::TRIGGER_INPUT_JOB,
					dispatch->Revision,
					engine::TriggerSource::TRIGGER_SERIAL,
					ev.ButtonIndex,
					ev.IsPressed ? 1u : 0u,
					action,
					device, std::nullopt, std::nullopt, recipients ? &admitted : nullptr, nullptr, std::nullopt, pressOnly);
				if (admitted) recipients->push_back({trigger, std::move(*admitted)});
			}
		};
		if (_manualRouting)
		{
			_manualRouting->Route(dispatch->Revision, engine::TRIGGER_INPUT_JOB,
				{engine::TRIGGER_SERIAL, ev.ButtonIndex, ev.IsPressed ? 1u : 0u, ev.ButtonIndex, device, queued.EventTimeUsec, {}},
				true, gateOpen && std::find(lost.begin(), lost.end(), device) == lost.end(),
				[&](auto* recipients) { dispatchNormal(recipients, false); },
				[&](auto* recipients) { dispatchNormal(recipients, true); });
		}
		else if (gateOpen) dispatchNormal(nullptr, false);
	}
}

void MidiRouter::_DispatchMidiTriggerEvent(const MidiInputEndpoint& endpoint,
	const midi::MidiEvent& event, unsigned int physicalChannel, std::uint8_t effectiveStationChannel,
	std::int64_t eventSteadyMicros,
	const io::UserConfig& userConfig,
	const audio::AudioStreamParams& audioParams,
	const std::shared_ptr<const PublishedRigInputDispatch>& routes, bool lost, bool releaseOnly)
{
	if (!routes) return;
	base::Action triggerAction;
	triggerAction.SetUserConfig(userConfig);
	triggerAction.SetAudioParams(audioParams);
	triggerAction.SetActionTime(utils::Timer::GetTime());

	const auto gateOpen = _rigTriggerInputGate.TryAcceptJob(routes->Revision);
	const auto dispatchNormal = [&](std::vector<engine::ManualTriggerRouting::NormalDestination>* recipients, bool pressOnly)
	{
		for (const auto& route : routes->MidiTriggers)
		{
			if ((route.DeviceSlot != endpoint.DeviceSlot) || !route.Trigger)
				continue;

			const actions::TriggerAction::MidiCaptureSource captureSource{effectiveStationChannel, route.CaptureDeviceIndex};
			std::optional<engine::KeyboardTriggerReceipt> admitted;
			route.Trigger->QueueMidiInputEvent(engine::TRIGGER_INPUT_JOB,
				routes->Revision, event, triggerAction, eventSteadyMicros, route.DeviceName, captureSource,
				recipients ? &admitted : nullptr, pressOnly);
			if (admitted) recipients->push_back({route.Trigger, std::move(*admitted)});
		}
	};
	if (_manualRouting)
	{
		unsigned int value, state;
		if (engine::Trigger::TryEncodeMidiEvent(event, value, state))
			_manualRouting->Route(routes->Revision, engine::TRIGGER_INPUT_JOB,
				{engine::TRIGGER_MIDI, value, state, engine::Trigger::MidiValueOnChannel(value, physicalChannel),
					endpoint.ConfiguredName, eventSteadyMicros, event.sampleOffset, effectiveStationChannel},
				!releaseOnly, gateOpen && !lost,
				[&](auto* recipients) { dispatchNormal(recipients, false); },
				[&](auto* recipients) { dispatchNormal(recipients, true); });
	}
	else if (gateOpen && !releaseOnly) dispatchNormal(nullptr, false);
}

std::uint64_t MidiRouter::_PackLiveMidiInputConfig(std::uint32_t generation,
	std::uint8_t forcedChannelOverride,
	bool channelOverrideLive) noexcept
{
	return (static_cast<std::uint64_t>(generation) << 9u)
		| (channelOverrideLive ? LiveInputConfigAffectsLiveBit : 0u)
		| static_cast<std::uint64_t>(forcedChannelOverride);
}

std::uint32_t MidiRouter::_LiveMidiConfigGeneration(std::uint64_t config) noexcept
{
	return static_cast<std::uint32_t>(config >> 9u);
}

std::uint8_t MidiRouter::_LiveMidiConfigForcedChannel(std::uint64_t config) noexcept
{
	return static_cast<std::uint8_t>(config & LiveInputConfigChannelMask);
}

bool MidiRouter::_LiveMidiConfigAffectsLive(std::uint64_t config) noexcept
{
	return (config & LiveInputConfigAffectsLiveBit) != 0u;
}

void MidiRouter::_PublishLiveMidiInputConfig(std::uint32_t generation,
	std::uint8_t forcedChannelOverride,
	bool channelOverrideLive) noexcept
{
	if (_liveMidiDispatchNotification)
	{
		_liveMidiDispatchNotification->InputConfig.store(
			_PackLiveMidiInputConfig(generation, forcedChannelOverride, channelOverrideLive), std::memory_order_release);
	}
}

void MidiRouter::_StartLiveMidiDispatcher()
{
	if (_midiDispatchSuspended || _liveMidiDispatchThread.joinable() || !_liveMidiDispatchNotification || !_liveMidiDispatchNotification->WorkEvent || !_liveMidiStopEvent)
		return;

	ResetEvent(_liveMidiStopEvent);
	_liveMidiDispatchThread = std::thread([this]() { _LiveMidiDispatchLoop(); });
}

void MidiRouter::_StopLiveMidiDispatcher(bool releaseResources)
{
	if (_liveMidiStopEvent)
		SetEvent(_liveMidiStopEvent);
	if (_liveMidiDispatchThread.joinable())
		_liveMidiDispatchThread.join();

	if (!releaseResources)
		return;
	if (_liveMidiStopEvent)
		CloseHandle(_liveMidiStopEvent);
	_liveMidiStopEvent = nullptr;
	if (_liveMidiDispatchNotification && _liveMidiDispatchNotification->WorkEvent)
		CloseHandle(_liveMidiDispatchNotification->WorkEvent);
	_liveMidiDispatchNotification.reset();
}

void MidiRouter::_LiveMidiDispatchLoop() noexcept
{
	_DispatchAvailableLiveMidi();
	// Stop has priority even if continuous device traffic keeps Work signalled.
	const HANDLE handles[] = { _liveMidiStopEvent, _liveMidiDispatchNotification->WorkEvent };
	for (;;)
	{
		const auto waitResult = WaitForMultipleObjects(2u, handles, FALSE, INFINITE);
		if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_FAILED)
			break;
		if (waitResult != WAIT_OBJECT_0 + 1u)
			continue;
		_DispatchAvailableLiveMidi();
	}
}

void MidiRouter::_DispatchAvailableLiveMidi() noexcept
{
	const auto midiInputs = _midiInputs.load(std::memory_order_acquire);
	if (!midiInputs)
		return;

	for (std::size_t dispatched = 0u; dispatched < MaxLiveMidiEventsPerDispatchPass; ++dispatched)
	{
		std::shared_ptr<MidiInputEndpoint> selectedInput;
		LiveMidiIngressEvent selectedEvent{};
		for (const auto& input : *midiInputs)
		{
			LiveMidiIngressEvent candidate{};
			if (!input) continue;
			const auto drops = input->LiveIngress.DroppedCount();
			if (drops != input->LastLiveDrops)
			{
				input->LastLiveDrops = drops;
				const auto routes = _rigInputDispatch.load(std::memory_order_acquire);
				if (routes && input->DeviceSlot < routes->LiveMidi.RecipientsByDeviceSlot.size())
					for (const auto& recipient : routes->LiveMidi.RecipientsByDeviceSlot[input->DeviceSlot])
						if (recipient.Station) recipient.Station->LiveArpeggiator().LoseDevice(input->ConfiguredName);
			}
			if (!input->LiveIngress.Peek(candidate))
				continue;

			if (!selectedInput
				|| static_cast<std::int32_t>(candidate.Event.sampleOffset - selectedEvent.Event.sampleOffset) < 0
				|| (candidate.Event.sampleOffset == selectedEvent.Event.sampleOffset
					&& (input->DeviceSlot < selectedInput->DeviceSlot
						|| (input->DeviceSlot == selectedInput->DeviceSlot && candidate.Sequence < selectedEvent.Sequence))))
			{
				selectedInput = input;
				selectedEvent = candidate;
			}
		}

		if (!selectedInput)
			return;

		LiveMidiIngressEvent dispatchedEvent{};
		if (!selectedInput->LiveIngress.Pop(dispatchedEvent))
			continue;
		// Quarantine attacks from before the loss. Dry releases must still drain.
		if (dispatchedEvent.Drops != selectedInput->LastLiveDrops &&
			(dispatchedEvent.Event.IsNoteOn() || (dispatchedEvent.Event.MessageType() == 0xb0 &&
				dispatchedEvent.Event.data1 == 64 && dispatchedEvent.Event.data2 >= 64))) continue;

		const auto routes = _rigInputDispatch.load(std::memory_order_acquire);
		if (!routes || !routes->AcceptsPhysicalMidi(dispatchedEvent.RigRevision)
			|| dispatchedEvent.RoutingGeneration != routes->LiveMidi.Generation)
		{
			if (_loggingVerbose)
				std::cout << "[MIDI Live] drop stale route device=\"" << selectedInput->ConfiguredName
					<< "\" event-revision=" << dispatchedEvent.RigRevision
					<< " current-revision=" << (routes ? routes->Revision : 0u)
					<< " event-generation=" << dispatchedEvent.RoutingGeneration
					<< " current-generation=" << (routes ? routes->LiveMidi.Generation : 0u) << std::endl;
			continue;
		}
		if (selectedInput->DeviceSlot >= routes->LiveMidi.RecipientsByDeviceSlot.size())
		{
			if (_loggingVerbose)
				std::cout << "[MIDI Live] drop route has no device slot device=\""
					<< selectedInput->ConfiguredName << "\" slot="
					<< static_cast<unsigned int>(selectedInput->DeviceSlot) << std::endl;
			continue;
		}

		bool hasRecipient = false;
		for (const auto& recipient : routes->LiveMidi.RecipientsByDeviceSlot[selectedInput->DeviceSlot])
		{
			if (!recipient.Station)
				continue;

			hasRecipient = true;
			const auto queued = recipient.Station->TryEnqueueImmediateLiveMidi(dispatchedEvent.Event, selectedInput->ConfiguredName);
			if (_loggingVerbose)
			{
				std::cout << "[MIDI Live] device=\"" << selectedInput->ConfiguredName
					<< "\" " << MidiEvent::Direction(dispatchedEvent.Event);
				MidiEvent::LogDetail(std::cout, selectedInput->DeviceSlot, dispatchedEvent.Event);
				std::cout << " -> station=\"" << recipient.Station->Name()
					<< "\" queue=" << (queued ? "accepted" : "rejected") << std::endl;
			}
		}

		if (_loggingVerbose && !hasRecipient)
		{
			std::cout << "[MIDI Live] device=\"" << selectedInput->ConfiguredName
				<< "\" " << MidiEvent::Direction(dispatchedEvent.Event);
			MidiEvent::LogDetail(std::cout, selectedInput->DeviceSlot, dispatchedEvent.Event);
			std::cout << " -> no station accepts this device/channel" << std::endl;
		}
	}

	if (_liveMidiDispatchNotification && _liveMidiDispatchNotification->WorkEvent)
		SetEvent(_liveMidiDispatchNotification->WorkEvent);
}

midi::MidiRouter::ArpPorts midi::MidiRouter::TeachingInputs() const
{
	ArpPorts ports;
	if (const auto endpoints = _midiInputs.load())
		for (const auto& endpoint : *endpoints)
			if (endpoint) ports.emplace_back(endpoint->ConfiguredName, endpoint->Arp);
	return ports;
}
