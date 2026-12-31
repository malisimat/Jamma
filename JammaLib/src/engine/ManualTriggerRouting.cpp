#include "ManualTriggerRouting.h"

#include <limits>

using namespace engine;

std::int64_t ManualTriggerRouting::TimeUsec(const base::Action& action)
{
	return std::chrono::duration_cast<std::chrono::microseconds>(action.GetActionTime().time_since_epoch()).count();
}

void ManualTriggerRouting::PublishRig(std::shared_ptr<const RigSnapshot> rig)
{
	std::scoped_lock lock(_mutex);
	if (!rig || (_rig && rig->Revision <= _rig->Revision)) return;
	const bool reordered = _rig && rig->ReorderedFromRevision == _rig->Revision;
	_rig = std::move(rig);
	if (reordered)
	{
		_PublishView();
		return;
	}
	_pointers.clear();
	std::erase_if(_requested, [&](const auto& id)
	{
		return std::none_of(_rig->Triggers.begin(), _rig->Triggers.end(), [&](const auto& row) { return row.Id == id; });
	});
	if (!_requested.empty()) _Fence();
	else _PublishView();
}

bool ManualTriggerRouting::Toggle(std::uint64_t revision, const std::string& id)
{
	std::scoped_lock lock(_mutex);
	if (!_rig || _rig->Revision != revision || std::none_of(_rig->Triggers.begin(), _rig->Triggers.end(),
		[&](const auto& row) { return row.Id == id; })) return false;
	if (!std::erase(_requested, id)) _requested.push_back(id);
	++_request;
	_Fence();
	return true;
}

bool ManualTriggerRouting::CanReorderRig(std::uint64_t revision)
{
	std::scoped_lock lock(_mutex);
	return _rig && revision == _rig->Revision && !_closing && _pointers.empty() &&
		std::ranges::none_of(_holds, [](const auto& hold) { return !hold.Quarantined; }) &&
		std::all_of(_rig->Triggers.begin(), _rig->Triggers.end(), [](const auto& trigger)
		{
			return !trigger.Instance || (!trigger.Instance->HasPendingControlBoundary() &&
				trigger.Instance->CanApplyCaptureRouting());
		});
}

bool ManualTriggerRouting::PrepareRigChange(std::uint64_t nextRevision)
{
	std::scoped_lock lock(_mutex);
	if (_rigChange != nextRevision)
	{
		_rigChange = nextRevision;
		if (!_selected.empty() || _closing) _Fence();
	}
	return !_closing;
}

void ManualTriggerRouting::_PublishView()
{
	auto view = std::make_shared<View>();
	view->RigRevision = _rig->Revision;
	view->Request = _request;
	_selected.clear();
	for (std::size_t index = 0u; index < _rig->Triggers.size(); ++index)
	{
		const auto& row = _rig->Triggers[index];
		if (std::find(_requested.begin(), _requested.end(), row.Id) != _requested.end())
		{
			view->Selected.push_back(row.Id);
			_selected.push_back(index);
		}
	}
	_applied.store(std::move(view), std::memory_order_release);
}

void ManualTriggerRouting::_Fence()
{
	if (_closing) return;
	_closing = true;
	++_generation;
	_lastReleases.clear();
	for (auto& held : _holds)
	{
		held.Quarantined = true;
		held.Admitted = nullptr;
		held.NormalRecipients.clear();
	}
	for (auto& pointer : _pointers)
	{
		pointer.Admitted = nullptr;
		pointer.Legacy = false;
	}
	for (const auto& row : _rig->Triggers) row.Instance->RequestControlFence(_generation);
}

void ManualTriggerRouting::Pump(const std::function<void(const RigSnapshot&)>& quiescentBoundary)
{
	std::scoped_lock lock(_mutex);
	_Collect();
	if (!_closing) return;
	if (quiescentBoundary) quiescentBoundary(*_rig);
	if (!std::all_of(_rig->Triggers.begin(), _rig->Triggers.end(), [&](const auto& row)
		{ return row.Instance->ControlFenceAcknowledged(_generation); })) return;
	_batches.clear();
	_PublishView();
	_closing = false;
}

void ManualTriggerRouting::_Collect()
{
	_batches.remove_if([](const auto& batch)
	{
		return batch.Released && std::all_of(batch.Destinations.get(), batch.Destinations.get() + batch.Size,
			[](const auto& destination) { return destination.Gesture.Finished.load(std::memory_order_acquire); });
	});
}

bool ManualTriggerRouting::_MatchesRelease(const Hold& hold, const TriggerBinding& release, const PhysicalEdge& edge)
{
	// The held channel is physical. The release descriptor was pinned
	// using the effective channel from the press, before any override edit.
	const auto value = edge.Source == TRIGGER_MIDI ?
		Trigger::MidiValueOnChannel(release.Value, (hold.PhysicalValue >> 8u) & 0x0fu) : release.Value;
	return value == edge.PhysicalValue && release.State == edge.State;
}

ManualTriggerRouting::Batch* ManualTriggerRouting::_Prepare(std::optional<std::int64_t> previousRelease,
	const PhysicalEdge* press)
{
	auto& batch = _batches.emplace_back(_selected.size());
	for (std::size_t i = 0; i < batch.Size; ++i)
	{
		const auto& row = _rig->Triggers[_selected[i]];
		auto& destination = batch.Destinations[i];
		destination.Instance = row.Instance;
		destination.Gesture.PreviousReleaseUsec = previousRelease;
		if (!press || !press->EffectiveStationChannel) continue;

		// The control endpoint can occupy a different MIDI input slot for each recipient.
		actions::TriggerAction::MidiCaptureSource captureSource{*press->EffectiveStationChannel, std::nullopt};
		if (row.RigTriggerIndex < _rig->Rig.Triggers.size())
		{
			const auto& devices = _rig->Rig.Triggers[row.RigTriggerIndex].CaptureInputs.Midi;
			const auto device = std::find(devices.begin(), devices.end(), press->Device);
			if (device != devices.end() && std::distance(devices.begin(), device) <= (std::numeric_limits<std::uint16_t>::max)())
				captureSource.DeviceIndex = static_cast<std::uint16_t>(std::distance(devices.begin(), device));
		}
		destination.CaptureMidiSource = captureSource;
	}
	return &batch;
}

bool ManualTriggerRouting::_Queue(Batch& batch, TriggerControl control, TriggerEdge edge,
	TriggerInputDomain domain, std::int64_t time, std::optional<std::uint32_t> sample)
{
	for (std::size_t i = 0; i < batch.Size; ++i)
		if (!batch.Destinations[i].Instance->CanQueueManualEdge(domain)) return false;
	const auto sequence = ++_sequence;
	for (std::size_t i = 0; i < batch.Size; ++i)
	{
		auto& destination = batch.Destinations[i];
		if (edge == TRIGGER_EDGE_DOWN) destination.Gesture.Id = sequence;
		TriggerInputEdge input{_rig->Revision, 0u, control, edge, time, sample};
		if (edge == TRIGGER_EDGE_DOWN) input.CaptureMidiSource = destination.CaptureMidiSource;
		input.ManualSequence = sequence;
		input.ManualGeneration = _generation;
		input.Gesture = &destination.Gesture;
		input.CommittedSequence = &_committed;
		destination.Instance->QueueManualEdge(domain, input);
	}
	_committed.store(sequence, std::memory_order_release);
	if (edge == TRIGGER_EDGE_CANCEL)
		for (std::size_t i = 0; i < batch.Size; ++i)
			batch.Destinations[i].Instance->RequestControlDrain();
	if (edge != TRIGGER_EDGE_DOWN) batch.Released = true;
	return true;
}

bool ManualTriggerRouting::Route(std::uint64_t revision, TriggerInputDomain domain, const PhysicalEdge& edge,
	bool allowPress, bool gateOpen, const NormalDispatch& normal, const NormalDispatch& normalPress)
{
	std::scoped_lock lock(_mutex);
	if (!_rig || revision != _rig->Revision) return false;
	bool released = false;
	bool manualRelease = false;
	for (auto held = _holds.begin(); held != _holds.end();)
	{
		const auto matchingRelease = [&](const TriggerBinding& release) { return _MatchesRelease(*held, release, edge); };
		if (held->Source != edge.Source || held->Device != edge.Device ||
			std::none_of(held->Releases.begin(), held->Releases.end(), matchingRelease))
		{
			++held;
			continue;
		}

		const bool manual = held->Quarantined || held->Admitted || !_selected.empty() || _closing;
		// The contextual keyboard owns ordinary keyboard releases, including its
		// initial release-only observation pass.
		const bool normalKeyboard = !manual && edge.Source == TRIGGER_KEY;
		if (normalKeyboard && !normal) return false;
		released = true;
		manualRelease |= manual;
		const auto kind = gateOpen ? TRIGGER_EDGE_UP : TRIGGER_EDGE_CANCEL;
		if (auto* batch = held->Admitted)
		{
			if (gateOpen) _lastReleases.insert_or_assign({held->Source, held->Device, held->PhysicalValue}, edge.TimeUsec);
			if (!_Queue(*batch, held->Control, kind, domain, edge.TimeUsec, edge.MidiSample)) _Fence();
		}
		if (!manual)
		{
			if (normalKeyboard && gateOpen) normal(nullptr);
			std::erase_if(held->NormalRecipients, [&](const auto& destination)
			{
				if (!destination.Receipt.Release) return true;
				if (!matchingRelease(*destination.Receipt.Release)) return false;
				if (!normalKeyboard)
					if (const auto instance = destination.Instance.lock())
						instance->QueueAdmittedControlEnd(destination.Receipt, domain, revision, kind,
							edge.TimeUsec, edge.MidiSample);
				return true;
			});
			std::erase_if(held->Releases, matchingRelease);
		}
		if (manual || held->Releases.empty() || (normalKeyboard && !gateOpen))
			held = _holds.erase(held);
		else
			++held;
		if (normalKeyboard) return false;
	}
	if (manualRelease) return true;

	const bool manual = !_selected.empty() || _closing;
	const auto* candidates = _rig->InputDispatch.ManualBindings.Find(edge.Source, edge.Value, edge.State);
	const auto* press = RigManualBindings::Press(candidates, edge.Source, edge.Value, edge.State, edge.Device);
	// In normal mode a pinned split release can also be a fresh press.
	// Dispatch only the new downs because receipt handling completed the ups.
	if (released && (!press || !gateOpen || !normalPress)) return false;
	const auto samePhysical = [&](const Hold& hold)
	{
		return hold.Source == edge.Source && hold.Device == edge.Device && hold.PhysicalValue == edge.PhysicalValue;
	};
	const auto duplicate = std::find_if(_holds.begin(), _holds.end(), samePhysical);
	if (duplicate != _holds.end() && (manual || duplicate->Quarantined)) return allowPress;
	std::vector<NormalDestination>* normalRecipients = nullptr;
	if (press && allowPress && duplicate == _holds.end())
	{
		auto& hold = _holds.emplace_back(Hold{edge.Source, edge.Device, edge.PhysicalValue, press->Control, revision});
		if (manual)
		{
			if (press->Binding.Release()) hold.Releases.push_back(*press->Binding.Release());
		}
		else
		{
			for (const auto& candidate : *candidates)
				if (candidate.Binding.Release() && candidate.Binding.Down().Test(edge.Source, edge.Value, edge.State, edge.Device))
					hold.Releases.push_back(*candidate.Binding.Release());
		}
		hold.Quarantined = !gateOpen || _closing;
		if (!manual && !hold.Quarantined) normalRecipients = &hold.NormalRecipients;
		if (manual && !hold.Quarantined)
		{
			const auto previous = _lastReleases.find({edge.Source, edge.Device, edge.PhysicalValue});
			hold.Admitted = _Prepare(previous == _lastReleases.end() ?
				std::optional<std::int64_t>{} : std::optional{previous->second}, &edge);
			if (!_Queue(*hold.Admitted, hold.Control, TRIGGER_EDGE_DOWN, domain, edge.TimeUsec, edge.MidiSample))
			{
				_batches.pop_back();
				hold.Admitted = nullptr;
				hold.Quarantined = true;
			}
		}
	}
	const auto& normalDispatch = released ? normalPress : normal;
	if (!manual && allowPress && gateOpen && normalDispatch) normalDispatch(normalRecipients);
	return manual && press && allowPress;
}

void ManualTriggerRouting::ReleaseQuarantinedBeforeReorder(std::uint64_t revision,
	std::uint64_t eventRevision, const PhysicalEdge& edge)
{
	std::scoped_lock lock(_mutex);
	if (!_rig || revision != _rig->Revision || eventRevision >= revision) return;
	std::erase_if(_holds, [&](const auto& hold)
	{
		return hold.Quarantined && hold.PressRevision <= eventRevision &&
			hold.Source == edge.Source && hold.Device == edge.Device &&
			std::ranges::any_of(hold.Releases, [&](const auto& release) { return _MatchesRelease(hold, release, edge); });
	});
}

void ManualTriggerRouting::RunNormal(std::uint64_t revision, const std::function<void()>& normal)
{
	std::scoped_lock lock(_mutex);
	if (_rig && revision == _rig->Revision && !_closing && _selected.empty()) normal();
}

actions::ActionResult ManualTriggerRouting::Direct(const std::shared_ptr<Trigger>& instance, bool activate,
	std::uint64_t revision, const actions::TouchAction& action, bool gateOpen)
{
	std::scoped_lock lock(_mutex);
	if (!_rig || revision != _rig->Revision) return actions::ActionResult::NoAction();
	if (std::none_of(_rig->Triggers.begin(), _rig->Triggers.end(),
		[&](const auto& entry) { return entry.Instance == instance; }))
		return actions::ActionResult::NoAction();
	const auto control = activate ? TRIGGER_CONTROL_ACTIVATE : TRIGGER_CONTROL_DITCH;
	const auto pointer = std::find_if(_pointers.begin(), _pointers.end(), [&](const auto& held)
	{
		return held.Source == action.Touch && held.Index == action.Index;
	});
	const bool down = action.State == actions::TouchAction::TOUCH_DOWN;
	if (down && pointer == _pointers.end() && gateOpen && !_closing)
	{
		auto& pressed = _pointers.emplace_back(PointerHold{instance.get(), action.Touch, action.Index, control});
		if (_selected.empty())
		{
			pressed.Legacy = true;
			return instance->QueueExternalControlAction(activate, true, action, revision);
		}
		// Every pedal follows the applied Manual selection. Its pointer keeps
		// those exact recipients through release or cancellation.
		pressed.Admitted = _Prepare();
		if (!_Queue(*pressed.Admitted, control, TRIGGER_EDGE_DOWN, TRIGGER_INPUT_UI, TimeUsec(action), {}))
		{
			_batches.pop_back();
			pressed.Admitted = nullptr;
		}
	}
	else if (!down && pointer != _pointers.end() && pointer->Control == control && pointer->Instance == instance.get())
	{
		auto* batch = pointer->Admitted;
		const auto legacy = pointer->Legacy;
		_pointers.erase(pointer);
		if (batch)
		{
			if (!_Queue(*batch, control, gateOpen ? TRIGGER_EDGE_UP : TRIGGER_EDGE_CANCEL,
				TRIGGER_INPUT_UI, TimeUsec(action), {})) _Fence();
		}
		else if (legacy && gateOpen && !_closing)
			return instance->QueueExternalControlAction(activate, false, action, revision);
	}
	return {true, {}, {}, actions::ACTIONRESULT_DEFAULT, nullptr, {}};
}

void ManualTriggerRouting::RetireEndpoint(TriggerSource source, std::optional<std::string_view> device,
	TriggerInputDomain domain, bool reset)
{
	std::scoped_lock lock(_mutex);
	const auto affected = [&](const auto& hold)
	{
		return hold.Source == source && (!device || *device == hold.Device);
	};
	for (auto& hold : _holds)
	{
		if (!affected(hold)) continue;
		const auto time = std::chrono::duration_cast<std::chrono::microseconds>(
			utils::Timer::GetTime().time_since_epoch()).count();
		for (const auto& destination : hold.NormalRecipients)
			if (const auto instance = destination.Instance.lock())
				instance->QueueAdmittedControlEnd(destination.Receipt, domain, _rig->Revision, TRIGGER_EDGE_CANCEL, time);
		hold.NormalRecipients.clear();
		if (hold.Admitted && !_Queue(*hold.Admitted, hold.Control, TRIGGER_EDGE_CANCEL, domain, 0, {}))
			_Fence();
		hold.Admitted = nullptr;
		hold.Quarantined = true;
	}
	if (reset)
	{
		std::erase_if(_holds, affected);
		std::erase_if(_lastReleases, [&](const auto& entry)
		{
			const auto& [entrySource, entryDevice, value] = entry.first;
			return source == entrySource && (!device || *device == entryDevice);
		});
	}
}

void ManualTriggerRouting::RetirePointers()
{
	std::scoped_lock lock(_mutex);
	for (const auto& pointer : _pointers)
	{
		if (pointer.Legacy || (pointer.Admitted && !_Queue(*pointer.Admitted, pointer.Control,
			TRIGGER_EDGE_CANCEL, TRIGGER_INPUT_UI, 0, {})))
		{
			_Fence();
			break;
		}
	}
	_pointers.clear();
}

void ManualTriggerRouting::ResetAfterReadersStopped()
{
	std::scoped_lock lock(_mutex);
	if (!_rig) return;
	_Fence();
	// Scene has reset the Trigger queues and structural borrowers.
	_batches.clear();
	_pointers.clear();
}
