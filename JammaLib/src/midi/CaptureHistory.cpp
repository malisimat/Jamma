#include "CaptureHistory.h"
#include <cassert>
#include <algorithm>
#include "MidiBlockTiming.h"
#include "MidiDelivery.h"
#include "../engine/LoopTake.h"

using namespace midi;

void CaptureHistory::PedalState::Apply(const RecentPhysicalMidi& item)
{
	const auto& event = item.Event;
	const auto channel = event.Channel();
	if (event.IsSustain())
	{
		Down[channel] = event.data2 >= 64;
		if (!Down[channel])
			for (unsigned pitch = 0; pitch < 128; ++pitch)
				Tails.Clear(channel, static_cast<std::uint8_t>(pitch));
	}
	else if (event.IsNoteOn()) Tails.Clear(channel, event.data1);
	else if (event.IsNoteOff() && Down[channel] && item.PriorDeviceVelocity)
		Tails.Set(channel, event.data1, item.PriorDeviceVelocity);
}

void CaptureHistory::Observe(const MidiEvent& event, const std::string& deviceName,
	float sampleRate, bool channelAllowed)
{
	if (!event.IsControlChange() && !event.IsNoteOn() && !event.IsNoteOff()) return;
	if (!channelAllowed && !event.IsNoteOff() && !(event.IsSustain() && event.data2 < 64u)) return;
	{
		const auto channel = event.Channel();
		std::scoped_lock lock(_liveHeldMidiMutex);
		RecentPhysicalMidi entry{event, deviceName, 0u, 0u, ++_physicalMidiSequence, {}};
		if (event.IsSustain())
		{
			auto found = std::find_if(_liveSustainMidi.begin(), _liveSustainMidi.end(),
				[&](const auto& item) { return item.first == deviceName; });
			if (found == _liveSustainMidi.end())
			{
				_liveSustainMidi.push_back({deviceName, {}});
				found = std::prev(_liveSustainMidi.end());
			}
			auto& pedals = found->second;
			entry.PriorPedal = pedals.Values[channel];
			pedals.Values[channel] = event.data2;
			pedals.Down.set(channel, event.data2 >= 64u);
		}
		else if (!event.IsControlChange())
		{
			const auto note = static_cast<std::uint8_t>(event.data1 & 0x7Fu);
			const auto slot = midi::MidiNote::NoteSlot(channel, note);
			auto upsert = [&](const std::string& key) {
				auto it = std::find_if(_liveHeldMidi.begin(), _liveHeldMidi.end(),
					[&](const auto& item) { return item.first == key; });
				if (it == _liveHeldMidi.end())
				{
					_liveHeldMidi.push_back({key, MidiNoteSnapshot{}});
					it = std::prev(_liveHeldMidi.end());
				}
				const auto prior = it->second.Velocity[slot];
				if (event.IsNoteOn()) it->second.Set(channel, note, event.data2);
				else it->second.Clear(channel, note);
				return prior;
			};
			entry.PriorAnyVelocity = upsert("");
			entry.PriorDeviceVelocity = deviceName.empty() ? entry.PriorAnyVelocity : upsert(deviceName);
			if (deviceName.empty())
			{
				if (event.IsNoteOn()) _anonymousLiveHeldMidi.Set(channel, note, event.data2);
				else _anonymousLiveHeldMidi.Clear(channel, note);
			}
		}
		_recentPhysicalMidi.push_back(std::move(entry));
		// Capacity plus one second of activation grace, at the active format.
		// Scan all entries: endpoints are drained separately, not in time order.
		const auto retained = static_cast<std::int64_t>(sampleRate * 1.2f);
		auto drop = [&](const RecentPhysicalMidi& item) {
			_pedalBeforeHistory[item.Device].Apply(item);
			if (!_midiHistoryDroppedThroughSample || midi::MidiSampleDelta(item.Event.sampleOffset,
				*_midiHistoryDroppedThroughSample) > 0)
				_midiHistoryDroppedThroughSample = item.Event.sampleOffset;
		};
		std::erase_if(_recentPhysicalMidi, [&](const auto& item) {
			if (midi::MidiSampleDelta(event.sampleOffset, item.Event.sampleOffset) <= retained) return false;
			drop(item);
			return true;
		});
		if (_recentPhysicalMidi.size() > MaxHistoryEvents)
		{
			drop(_recentPhysicalMidi.front());
			_recentPhysicalMidi.erase(_recentPhysicalMidi.begin());
		}
	}
	// Job targets cover START -> publication. This is the only ordinary recording
	// delivery; published callback topology is deliberately not the capture list.
	for (auto& target : _midiCaptureTargets)
	{
		if (!target.ReceiveLiveMidi) continue;
		auto take = target.Take.lock();
		if (!take || take->IsCaptureCancelled()) continue;
		if (!take->IsIndependentRecording() && take->MidiTriggerCapturePending())
		{
			const auto& devices = take->MidiLoopDevices();
			if (std::ranges::none_of(devices, [&](const auto& name) { return name.empty() || name == deviceName; }))
				continue;
			// Between callbacks a device timestamp can lead the published rate
			// history. Defer only this overdub's copy, never monitoring or controls.
			if (!target.Pending.empty() || (take->HasCaptureRateMapping() &&
				MidiSampleDelta(event.sampleOffset, take->CaptureBoundarySample()) > 0))
			{
				if (target.Pending.size() >= MaxHistoryEvents) take->CancelCapture(true);
				else target.Pending.emplace_back(event, deviceName);
				continue;
			}
		}
		take->RecordMidiEvent(event, deviceName, event.sampleOffset);
	}
}

void CaptureHistory::CompletePump(std::uint32_t deviceSample, bool overflow)
{
	if (overflow)
	{
		std::scoped_lock lock(_liveHeldMidiMutex);
		_midiHistoryDroppedThroughSample = deviceSample;
		for (auto& item : _liveSustainMidi) item.second.Values = {};
	}
	std::erase_if(_midiCaptureTargets, [&](auto& target) {
		auto take = target.Take.lock();
		if (!take || take->IsCaptureCancelled()) return true;
		// Editor-only takes still need the timing pump but own no input queues.
		if (overflow && target.ReceiveLiveMidi)
		{
			take->CancelCapture(true);
			return true;
		}
		// Each endpoint is ordered, but one device may lead another.
		std::erase_if(target.Pending, [&](const auto& input) {
			const auto& [event, device] = input;
			if (MidiSampleDelta(event.sampleOffset, deviceSample) > 0) return false;
			if (!take->IsCaptureCancelled()) take->RecordMidiEvent(event, device, event.sampleOffset);
			return true;
		});
		if (take->IsCaptureCancelled()) return true;
		take->CompleteMidiIngressPump(deviceSample);
		return !take->MidiTriggerCapturePending() && !take->IsArmed();
	});
}

std::optional<std::uint8_t> CaptureHistory::Replay::PedalFor(const std::string& device, std::uint8_t channel,
	std::optional<std::uint8_t> ifUnseen) const
{
	// Wildcards admit all subsequent events, but multiple independent pedals
	// have no single unambiguous initial value.
	std::optional<std::uint8_t> result;
	for (const auto& [name, pedals] : Sustain)
	{
		if (!device.empty() && name != device) continue;
		if (!pedals.Values[channel]) continue;
		if (result) return std::nullopt;
		result = pedals.Values[channel];
	}
	return result ? result : ifUnseen;
}

std::optional<CaptureHistory::Replay> CaptureHistory::PrepareReplay(std::uint32_t earliest, const LiveArpSettings* arp) const
{
	Replay result;
	{
		std::scoped_lock lock(_liveHeldMidiMutex);
		// Admission includes one second of structural/debounce grace. Missing
		// retained events fail explicitly, never substitute a held attack.
		if (_midiHistoryDroppedThroughSample &&
			midi::MidiSampleDelta(*_midiHistoryDroppedThroughSample, earliest) >= 0)
		{
			return std::nullopt;
		}
		result.Held = _liveHeldMidi;
		result.Sustain = _liveSustainMidi;
		if (arp) for (const auto& device : arp->Devices)
		{
			PedalState pedal;
			if (auto it = _pedalBeforeHistory.find(device); it != _pedalBeforeHistory.end()) pedal = it->second;
			for (const auto& item : _recentPhysicalMidi)
				if (item.Device == device && MidiSampleDelta(item.Event.sampleOffset, earliest) < 0)
					pedal.Apply(item);
			for (std::uint8_t ch = 0; ch < 16; ++ch)
			{
				if (!pedal.Down[ch] || !arp->Matches(device, ch)) continue;
				for (std::uint8_t pitch = 0; pitch < 128; ++pitch)
					if (const auto velocity = pedal.Tails.Velocity[MidiNote::NoteSlot(ch, pitch)])
					{
						result.Events.push_back({MidiEvent::MakeNoteOn(earliest, ch, pitch, velocity), device, 0, 0, 0, {}, true});
						result.Events.push_back({MidiEvent::MakeNoteOff(earliest + 1, ch, pitch), device, 0, 0, 0, {}, true});
					}
			}
		}
		for (auto it = _recentPhysicalMidi.rbegin(); it != _recentPhysicalMidi.rend(); ++it)
		{
			if (midi::MidiSampleDelta(it->Event.sampleOffset, earliest) < 0) continue;
			result.Events.push_back(*it);
			const auto channel = it->Event.Channel();
			if (it->Event.IsControlChange())
			{
				if (it->Event.IsSustain())
					for (auto& [device, pedals] : result.Sustain)
						if (device == it->Device)
						{
							pedals.Values[channel] = it->PriorPedal;
							pedals.Down.set(channel, it->PriorPedal.value_or(0u) >= 64u);
						}
				continue;
			}
			const auto note = it->Event.data1;
			auto restore = [&](const std::string& device, std::uint8_t velocity) {
				auto found = std::find_if(result.Held.begin(), result.Held.end(),
					[&](const auto& item) { return item.first == device; });
				if (found == result.Held.end()) return;
				if (velocity) found->second.Set(channel, note, velocity);
				else found->second.Clear(channel, note);
			};
			restore("", it->PriorAnyVelocity);
			if (!it->Device.empty()) restore(it->Device, it->PriorDeviceVelocity);
		}
	}
	std::stable_sort(result.Events.begin(), result.Events.end(), [earliest](const auto& a, const auto& b) {
		const auto left = midi::MidiSampleDelta(a.Event.sampleOffset, earliest);
		const auto right = midi::MidiSampleDelta(b.Event.sampleOffset, earliest);
		if (left != right) return left < right;
		return a.Sequence < b.Sequence;
	});
	return result;
}

std::optional<std::pair<std::uint8_t, std::string>> CaptureHistory::LatestNoteOn(
	const std::vector<std::string>& devices, std::uint32_t through) const
{
	std::scoped_lock lock(_liveHeldMidiMutex);
	const RecentPhysicalMidi* latest = nullptr;
	// Endpoints are drained separately. Use event time, with ingestion order
	// breaking ties for note-ons at the same sample.
	for (const auto& item : _recentPhysicalMidi)
	{
		if (!item.Event.IsNoteOn() || MidiSampleDelta(item.Event.sampleOffset, through) > 0 ||
			std::ranges::find(devices, item.Device) == devices.end()) continue;
		if (!latest || MidiSampleDelta(item.Event.sampleOffset, latest->Event.sampleOffset) >= 0)
			latest = &item;
	}
	if (latest) return std::pair{latest->Event.Channel(), latest->Device};
	return std::nullopt;
}

void CaptureHistory::ClearSources(MidiDelivery& delivery, const std::unique_lock<std::mutex>& reservation) noexcept
{
	assert(reservation.owns_lock() && reservation.mutex() == &_liveHeldMidiMutex);
	// A full synthetic queue must not lose the releases of a Station
	// that may stay live after a rejected membership transition.
	for (const auto& source : _liveHeldMidi)
		if (source.first.empty()) _pendingLostLiveMidiNoteOffs |= source.second.Held;
	_liveHeldMidi.clear();
	for (const auto& pedal : _liveSustainMidi) _pendingLostSustain |= pedal.second.Down;
	_liveSustainMidi.clear();
	_recentPhysicalMidi.clear();
	_pedalBeforeHistory.clear();
	_midiHistoryDroppedThroughSample.reset();
	_anonymousLiveHeldMidi = {};
	_FlushPendingReleasesLocked(delivery);
}

void CaptureHistory::LoseDevice(const std::string& deviceName) noexcept
{
	if (deviceName.empty())
		return;
	midi::MidiNoteSnapshot released;
	{
		std::scoped_lock lock(_liveHeldMidiMutex);
		std::erase_if(_recentPhysicalMidi, [&](const auto& entry) { return entry.Device == deviceName; });
		auto lost = std::find_if(_liveHeldMidi.begin(), _liveHeldMidi.end(),
			[&deviceName](const auto& entry) { return entry.first == deviceName; });
		if (lost != _liveHeldMidi.end())
		{
			released = lost->second;
			_liveHeldMidi.erase(lost);
		}
		auto pedal = std::find_if(_liveSustainMidi.begin(), _liveSustainMidi.end(), [&](const auto& item) { return item.first == deviceName; });
		if (pedal != _liveSustainMidi.end())
		{
			auto releasedPedal = pedal->second.Down;
			_liveSustainMidi.erase(pedal);
			for (const auto& healthy : _liveSustainMidi) releasedPedal &= ~healthy.second.Down;
			_pendingLostSustain |= releasedPedal;
		}
		_pedalBeforeHistory.erase(deviceName);
		std::erase_if(_recentPhysicalMidi, [&](const auto& item) { return item.Device == deviceName; });
		auto remaining = _anonymousLiveHeldMidi;
		for (const auto& entry : _liveHeldMidi)
			if (!entry.first.empty())
				for (size_t slot = 0; slot < midi::MidiNote::TotalNoteSlots; ++slot)
					if (entry.second.Held.test(slot)) {
						remaining.Held.set(slot);
						remaining.Velocity[slot] = entry.second.Velocity[slot];
					}
		released.Held &= ~remaining.Held;
		auto aggregate = std::find_if(_liveHeldMidi.begin(), _liveHeldMidi.end(),
			[](const auto& entry) { return entry.first.empty(); });
		if (aggregate != _liveHeldMidi.end()) aggregate->second = remaining;
		_pendingLostLiveMidiNoteOffs |= released.Held;
	}
}

void CaptureHistory::FlushPendingReleases(MidiDelivery& delivery) noexcept
{
	std::scoped_lock lock(_liveHeldMidiMutex);
	_FlushPendingReleasesLocked(delivery);
}

void CaptureHistory::_FlushPendingReleasesLocked(MidiDelivery& delivery) noexcept
{
	delivery.FlushPendingLostPlaybackMidi();
	// Job producer only. Retain release bits across a full synthetic queue;
	// a surviving endpoint taking ownership of the same note suppresses release.
	for (auto channel = 0u; channel < 16u; ++channel)
		if (_pendingLostSustain.test(channel))
		{
			const bool healthy = std::any_of(_liveSustainMidi.begin(), _liveSustainMidi.end(), [channel](const auto& item) { return item.second.Down.test(channel); });
			if (!healthy && !delivery.TryEnqueueSourceLossRelease({0u, static_cast<std::uint8_t>(0xb0u | channel), 64u, 0u}, delivery.LiveSustainRevision(channel))) return;
			_pendingLostSustain.reset(channel);
		}
	if (_pendingLostLiveMidiNoteOffs.none()) return;
	const auto aggregate = std::find_if(_liveHeldMidi.begin(), _liveHeldMidi.end(),
		[](const auto& entry) { return entry.first.empty(); });
	if (aggregate != _liveHeldMidi.end())
		_pendingLostLiveMidiNoteOffs &= ~aggregate->second.Held;
	for (std::uint8_t channel = 0; channel < 16; ++channel)
		for (std::uint8_t note = 0; note < 128; ++note)
		{
			const auto slot = midi::MidiNote::NoteSlot(channel, note);
			if (_pendingLostLiveMidiNoteOffs.test(slot))
			{
				if (!delivery.TryEnqueueSourceLossRelease(MidiEvent::MakeNoteOff(0u, channel, note),
					delivery.LiveNoteOnRevision(slot)))
					return;
				_pendingLostLiveMidiNoteOffs.reset(slot);
			}
		}
}

void CaptureHistory::Reset()
{
	std::scoped_lock lock(_liveHeldMidiMutex);
	_liveHeldMidi.clear();
	for (const auto& pedal : _liveSustainMidi) _pendingLostSustain |= pedal.second.Down;
	_liveSustainMidi.clear();
	_recentPhysicalMidi.clear();
	_pedalBeforeHistory.clear();
	_midiHistoryDroppedThroughSample.reset();
	_anonymousLiveHeldMidi = {};
	_pendingLostLiveMidiNoteOffs.reset();
}

void CaptureHistory::ClearRecent()
{
	std::scoped_lock lock(_liveHeldMidiMutex);
	_recentPhysicalMidi.clear();
	_pedalBeforeHistory.clear();
	_midiHistoryDroppedThroughSample.reset();
}
