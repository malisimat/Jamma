///////////////////////////////////////////////////////////
//
// Author 2024 Matt Jones
// Subject to the MIT license, see LICENSE file.
//
///////////////////////////////////////////////////////////

#include "VstChain.h"
#include "../audio/PlaybackDelay.h"
#include <cmath>
#include "RackFreeze.h"
#include "ReservedMidiEvents.h"
#include <algorithm>
#include <limits>

using namespace vst;

VstChain::VstChain() :
	_freeze(std::make_unique<RackFreeze>(this)),
	_plugins()
{
}

VstChain::~VstChain() = default;

void VstChain::BeginPrintBlock(bool covered, bool livePath) noexcept
{
	_covered = covered;
	_livePath = livePath;
	const bool suppress = covered || _freeze->Frozen() || _freeze->AudioState() == RackFreeze::State::Releasing;
	for (const auto& plugin : _plugins)
		if (plugin)
		{
			if (suppress && !plugin->PrintGate) plugin->_releaseGeneratedMidi = true;
			plugin->PrintGate = suppress;
			plugin->PrintReleasePending = false;
		}
}

bool VstChain::ProcessesBusInput(bool grouped) const noexcept
{
	// Instrument outputs are added to the bus. Group-local effects never
	// receive the parallel child mix, even when their output is audible.
	for (auto i = 0u; i < _plugins.size(); ++i)
		if ((!grouped || _slotGroupIds[i].empty()) && _plugins[i] && _plugins[i]->AudioEnabled()
			&& _plugins[i]->Role() == RenderRole::Effect) return true;
	return false;
}

bool VstChain::PrintComplete() const noexcept
{
	for (std::size_t i = 0; i < _plugins.size(); ++i)
		if (!_plugins[i] || _plugins[i]->PrintReleasePending ||
			!_freeze->Compatible(i, _plugins[i]->GetLatencySamples())) return false;
	return true;
}

void VstChain::AddPlugin(std::shared_ptr<IVstPlugin> plugin)
{
	if (plugin) AddSlot(std::move(plugin));
}

void VstChain::RemovePlugin(size_t index)
{
	if (index < _plugins.size())
	{
		_plugins.erase(_plugins.begin() + index);
		_slotGroupIds.erase(_slotGroupIds.begin() + index);
	}
}

std::shared_ptr<IVstPlugin> VstChain::GetPlugin(size_t index) const
{
	if (index < _plugins.size())
		return _plugins[index];

	return nullptr;
}

bool VstChain::IsActive() const noexcept
{
	for (const auto& p : _plugins)
	{
		if (p && p->IsLoaded() && !p->IsBypassed())
			return true;
	}

	return false;
}

int VstChain::PrintLatency(std::size_t slot) const noexcept
{
	int total = 0;
	for (auto i = std::size_t{}; i < _plugins.size(); ++i)
	{
		const auto& plugin = _plugins[i];
		if (!plugin || !plugin->AudioEnabled() || plugin->IsBypassed()) continue;
		const bool shared = _slotGroupIds[i].empty();
		if (shared)
		{
			if (slot != SIZE_MAX && _slotGroupIds[slot].empty() && i < slot) continue;
		}
		else if (slot == SIZE_MAX || i < slot || _slotGroupIds[i] != _slotGroupIds[slot]) continue;
		if (i != slot && plugin->Role() == RenderRole::Instrument) continue;
		total += std::clamp(plugin->GetLatencySamples(), 0, INT_MAX - total);
	}
	return total;
}

int VstChain::GetLatencySamples() const noexcept
{
	if (const auto fixed = _freeze->FixedLatency(); fixed >= 0) return fixed;
	int total = 0;
	for (const auto& plugin : _plugins)
	{
		if (!plugin || !plugin->IsLoaded() || plugin->IsBypassed() || !plugin->AudioEnabled()
			|| plugin->Role() == RenderRole::Instrument) continue;
		total += std::min(std::max(0, plugin->GetLatencySamples()), (std::numeric_limits<int>::max)() - total);
	}
	return total;
}

int VstChain::GetLatencySamplesFrom(std::size_t firstPlugin) const noexcept
{
	if (const auto fixed = _freeze->FixedLatency(firstPlugin); fixed >= 0) return fixed;
	int total = 0;
	for (auto index = firstPlugin; index < _plugins.size(); ++index)
	{
		const auto& plugin = _plugins[index];
		if (!plugin || !plugin->IsLoaded() || plugin->IsBypassed() || !plugin->AudioEnabled()) continue;
		if (index != firstPlugin && plugin->Role() == RenderRole::Instrument) continue;
		const auto latency = std::max(0, plugin->GetLatencySamples());
		total += std::min(latency, (std::numeric_limits<int>::max)() - total);
	}
	return total;
}

bool IVstPlugin::ReleaseGeneratedMidi(std::uint32_t blockStart) noexcept
{
	for (std::size_t pedal = 0; pedal < _generatedHeld.Pedals.size(); ++pedal)
	{
		if (_generatedHeld.Pedals[pedal].none()) continue;
		for (std::uint8_t channel = 0; channel < 16; ++channel)
		{
			if (!_generatedHeld.Pedals[pedal].test(channel)) continue;
			if (!_directHeld.Pedals[pedal].test(channel)
				&& !TrySendMidiEvent({blockStart, static_cast<std::uint8_t>(0xB0 | channel),
				HoldControllers[pedal], 0}, false)) return false;
			_generatedHeld.Pedals[pedal].reset(channel);
		}
	}
	if (_generatedHeld.Notes.none()) return true;
	for (std::size_t note = 0; note < _generatedHeld.Notes.size(); ++note)
	{
		if (!_generatedHeld.Notes.test(note)) continue;
		if (!_directHeld.Notes.test(note)
			&& !TrySendMidiEvent({blockStart, static_cast<std::uint8_t>(0x80 | (note / 128)),
			static_cast<std::uint8_t>(note % 128), 0}, false)) return false;
		_generatedHeld.Notes.reset(note);
	}
	return true;
}

void IVstPlugin::HeldMidi::Track(const midi::MidiEvent& event) noexcept
{
	if (event.IsNoteOn() || event.IsNoteOff())
	{
		const auto note = static_cast<std::size_t>(event.Channel()) * 128 + (event.data1 & 0x7f);
		Notes.set(note, event.IsNoteOn());
	}
	else if (event.MessageType() == 0xB0)
	{
		const auto pedal = std::find(HoldControllers.begin(), HoldControllers.end(), event.data1);
		if (pedal != HoldControllers.end())
			Pedals[pedal - HoldControllers.begin()].set(event.Channel(), event.data2 >= 64);
		else if (event.data1 == 121)
			for (auto& held : Pedals) held.reset(event.Channel());
		else if (event.data1 == 120 || event.data1 == 123)
			for (std::size_t key = 0; key < 128; ++key) Notes.reset(event.Channel() * 128u + key);
	}
}

bool IVstPlugin::TrySendDirectMidiEvent(const midi::MidiEvent& event, bool isRealtime) noexcept
{
	if (!TrySendMidiEvent(event, isRealtime)) return false;
	_directHeld.Track(event);
	return true;
}

void VstChain::RouteGeneratedMidi(IVstPlugin& destination, std::size_t first, std::size_t end,
	std::size_t sources, int numSamples) noexcept
{
	destination._releaseGeneratedMidi |= destination._generatedMidiSources != sources;
	destination._generatedMidiSources = sources;
	if (destination._releaseGeneratedMidi)
	{
		destination._releaseGeneratedMidi = !destination.ReleaseGeneratedMidi(_midiBlockStart);
		if (destination._releaseGeneratedMidi) return;
	}

	ReservedMidiEvents<midi::MidiEvent, IVstPlugin::GeneratedMidiCapacity> events;
	for (auto index = first; index < end; ++index)
	{
		const auto* source = _plugins[index].get();
		if (!source || !source->_generatedRouteReady) continue;
		for (std::size_t eventIndex = 0; eventIndex < source->_generatedCount; ++eventIndex)
		{
			const auto& event = source->_generatedMidi[eventIndex];
			if (event.sampleOffset >= static_cast<std::uint32_t>(numSamples)) continue;
			if (!events.Append(event)) destination._releaseGeneratedMidi = true;
		}
		destination._releaseGeneratedMidi |= source->_generatedOverflow;
	}

	// Track accepted events in the same order the SDK receives them.
	events.SortByOffset([](const midi::MidiEvent& event) { return event.sampleOffset; });
	for (std::size_t index = 0; index < events.Count(); ++index)
	{
		auto event = events.At(index);
		event.sampleOffset += _midiBlockStart;
		if (destination.TrySendMidiEvent(event, false)) destination._generatedHeld.Track(event);
		else destination._releaseGeneratedMidi = true;
	}
}

bool VstChain::ProcessRack(float* const* channels, float* const* scratch,
	int numChannels, int numSamples, bool routeMidi) noexcept
{
	return ProcessRackImpl(channels, scratch, numChannels, numSamples, false, true, routeMidi);
}

bool VstChain::ProcessRackMono(float* channel, float* scratch, int numSamples, bool renderInstruments) noexcept
{
	return ProcessRackImpl(&channel, &scratch, 1, numSamples, true, renderInstruments, renderInstruments);
}

bool VstChain::ProcessRackImpl(float* const* channels, float* const* scratch,
	int numChannels, int numSamples, bool mono, bool renderInstruments, bool routeMidi) noexcept
{
	if (!channels || !scratch || numChannels <= 0 || !channels[0] || !scratch[0] || numSamples <= 0
		|| static_cast<unsigned int>(numSamples) > constants::MaxBlockSize) return false;
	bool complete = true;
	std::size_t firstSource = 0;
	std::size_t sources = 0;
	for (std::size_t index = 0; index < _plugins.size(); ++index)
	{
		const auto& plugin = _plugins[index];
		if (!plugin) { complete = false; continue; }
		if (_freeze->Active() && !_freeze->Compatible(index, plugin->GetLatencySamples())) complete = false;
		if (routeMidi) plugin->_generatedRouteReady = false;
		const bool instrument = plugin->Role() == RenderRole::Instrument;
		if (!plugin->IsLoaded() || plugin->IsBypassed() || (!renderInstruments && instrument))
		{
			complete = false;
			if (routeMidi) plugin->_releaseGeneratedMidi |= plugin->_generatedMidiSources != 0;
			continue;
		}

		IVstPlugin::PluginCallGuard call(*plugin, true);
		if (!call || plugin->_missedMidiBlock)
		{
			complete = false;
			if (routeMidi) plugin->_releaseGeneratedMidi |= plugin->_generatedMidiSources != 0;
			continue;
		}

		plugin->FlushPendingMidiPanic();
		const auto midiInput = plugin->MidiInput();
		const bool receivesMidi = midiInput.Known && (midiInput.Notes || midiInput.Controllers);
		const auto priorNotes = plugin->_generatedHeld.Notes;
		const auto priorPedals = plugin->_generatedHeld.Pedals;
		if (plugin->PrintGate) complete &= !plugin->PrintReleasePending;
		if (routeMidi && receivesMidi)
		{
			RouteGeneratedMidi(*plugin, firstSource, index, sources, numSamples);
			if (plugin->PrintGate) complete &= !plugin->_releaseGeneratedMidi;
			firstSource = index;
			sources = 0;
		}

		const bool audioEnabled = plugin->AudioEnabled();
		auto* const* buffers = instrument || !audioEnabled ? scratch : channels;
		if (instrument || !audioEnabled)
		{
			for (int channel = 0; channel < numChannels; ++channel)
			{
				if (instrument) std::fill_n(scratch[channel], numSamples, 0.0f);
				else std::copy_n(channels[channel], numSamples, scratch[channel]);
			}
		}

		// The mono effect-only pass feeds bounce before the performance
		// timeline starts. Leave live edits for the audible DAC render.
		const auto controls = renderInstruments ? plugin->StageControls() : IVstPlugin::ControlBatch{};
		plugin->BeginGeneratedMidi();
		if (mono) plugin->ProcessBlock(buffers[0], numSamples);
		else plugin->ProcessBlockMulti(buffers, numChannels, numSamples);
		if (plugin->MidiBlockWasProcessed()) plugin->CommitControls(controls);

		if (instrument && audioEnabled)
			for (int channel = 0; channel < numChannels; ++channel)
				for (int sample = 0; sample < numSamples; ++sample)
					channels[channel][sample] += scratch[channel][sample];

		if (!routeMidi) continue;
		if (!plugin->MidiBlockWasProcessed())
		{
			complete = false;
			plugin->_generatedHeld.Notes |= priorNotes;
			for (std::size_t pedal = 0; pedal < priorPedals.size(); ++pedal)
				plugin->_generatedHeld.Pedals[pedal] |= priorPedals[pedal];
			plugin->_releaseGeneratedMidi |= receivesMidi;
			continue;
		}
		plugin->_generatedRouteReady = plugin->HasMidiOutput() && plugin->MidiEnabled();
		if (plugin->_generatedRouteReady)
		{
			// Track the source set independently of the events emitted this block.
			// A silent source still owns any earlier notes held by its receiver.
			const auto identity = reinterpret_cast<std::uintptr_t>(plugin.get());
			sources ^= identity + 0x9e3779b9u + (sources << 6u) + (sources >> 2u);
		}
	}
	return complete;
}

void VstChain::PollPendingChanges() const noexcept
{
	for (const auto& plugin : _plugins)
		if (plugin) plugin->PollPendingChanges();
}

void VstChain::ProcessBlock(float* monoBuf, int numSamps) noexcept
{
	if (_plugins.empty())
		return;

	// Number of samples must not exceed the pre-allocated scratch size.
	if (numSamps <= 0 || static_cast<unsigned int>(numSamps) > constants::MaxBlockSize)
		return;

	// Run each plugin in sequence.  Each plugin modifies monoBuf in-place
	// (or is a no-op if bypassed / unloaded).
	for (const auto& p : _plugins)
	{
		if (p)
		{
			IVstPlugin::PluginCallGuard call(*p, true);
			if (call) { p->FlushPendingMidiPanic(); p->ProcessBlock(monoBuf, static_cast<int32_t>(numSamps)); }
		}
	}
}

void VstChain::ProcessBlockStereo(float* leftBuf, float* rightBuf, int numSamps) noexcept
{
	if (_plugins.empty())
		return;

	if (numSamps <= 0 || static_cast<unsigned int>(numSamps) > constants::MaxBlockSize)
		return;

	for (const auto& p : _plugins)
	{
		if (p)
		{
			IVstPlugin::PluginCallGuard call(*p, true);
			if (call) { p->FlushPendingMidiPanic(); p->ProcessBlockStereo(leftBuf, rightBuf, static_cast<int32_t>(numSamps)); }
		}
	}
}

void VstChain::ProcessBlockMulti(float* const* channelBufs, int numChannels, int numSamps) noexcept
{
	if (_plugins.empty())
		return;

	if (!channelBufs || numChannels <= 0 || numSamps <= 0
		|| static_cast<unsigned int>(numSamps) > constants::MaxBlockSize)
		return;

	for (const auto& p : _plugins)
	{
		if (p)
		{
			IVstPlugin::PluginCallGuard call(*p, true);
			if (call) { p->FlushPendingMidiPanic(); p->ProcessBlockMulti(channelBufs, numChannels, static_cast<int32_t>(numSamps)); }
		}
	}
}

void VstChain::BeginMidiBlock(std::uint32_t blockStartSample, std::uint32_t numSamples, bool discontinuity) noexcept
{
	_midiBlockStart = blockStartSample;
	for (const auto& p : _plugins)
	{
		if (p)
		{
			IVstPlugin::PluginCallGuard call(*p, true);
			// A poll can finish after this boundary and before ProcessRack.
			// Never render with the previous block's MIDI window or points.
			p->_missedMidiBlock = !call;
			p->_releaseGeneratedMidi |= discontinuity && p->_generatedMidiSources != 0;
			if (call) { p->BeginMidiBlock(blockStartSample, numSamples); p->FlushPendingMidiPanic(); }
		}
	}
}

void VstChain::UpdateHostTime(const HostTimeState& state) noexcept
{
	for (const auto& p : _plugins)
	{
		if (p)
		{
			IVstPlugin::PluginCallGuard call(*p);
			if (call) p->UpdateHostTime(state);
		}
	}
}

void VstChain::SendMidiEvent(const midi::MidiEvent& event, bool isRealtime) noexcept
{
	for (const auto& p : _plugins)
	{
		if (p)
		{
			IVstPlugin::PluginCallGuard call(*p, true);
			if (call) { p->FlushPendingMidiPanic(); p->TrySendDirectMidiEvent(event, isRealtime); }
		}
	}
}

void VstChain::SendMidiEventToPlugin(size_t index, const midi::MidiEvent& event, bool isRealtime) noexcept
{
	if (index < _plugins.size() && _plugins[index])
	{
		IVstPlugin::PluginCallGuard call(*_plugins[index], true);
		if (call) { _plugins[index]->FlushPendingMidiPanic(); _plugins[index]->TrySendDirectMidiEvent(event, isRealtime); }
	}
}

bool VstChain::PendingProgramEdits() const noexcept
{
	for (const auto& plugin : _plugins)
		if (plugin && (plugin->HasPendingEditorEdits() || plugin->ControlsPending())) return true;
	return false;
}

// Program inserts have no MIDI fanout, instrument summation or width adaptation.
// A skipped SDK call must never be mistaken for a valid wet buffer.
std::optional<unsigned> VstChain::ProgramLatency() const noexcept
{
	unsigned total = 0;
	for (const auto& plugin : _plugins)
	{
		if (!plugin || !plugin->IsLoaded() || !plugin->StereoEffect() ||
			plugin->IsBypassed() || !plugin->AudioEnabled()) return {};
		const auto delay = plugin->GetLatencySamples();
		if (delay < 0 || static_cast<unsigned>(delay) > audio::PlaybackDelay::MaxDelaySamps - total) return {};
		total += static_cast<unsigned>(delay);
	}
	return total;
}

VstChain::ProgramResult VstChain::ProcessProgram(float* const* channels, unsigned int frames, const HostTimeState& time, unsigned latency) noexcept
{
	if (_plugins.empty() || !ProgramLatency()) return ProgramResult::Invalid;
	if (ProgramLatency() != latency) return ProgramResult::LatencyChanged;
	for (const auto& plugin : _plugins)
	{
		IVstPlugin::PluginCallGuard guard(*plugin);
		if (!guard || plugin->AttachingEditor()) return ProgramResult::Interrupted;
		plugin->UpdateHostTime(time);
		plugin->BeginMidiBlock(static_cast<std::uint32_t>(time.samplePos), frames);
		const auto controls = plugin->StageControls();
		plugin->BeginGeneratedMidi();
		plugin->ProcessBlockMulti(channels, 2, static_cast<int>(frames));
		if (!plugin->MidiBlockWasProcessed()) return ProgramResult::Interrupted;
		if (plugin->ConsumeProgramEditFailure()) return ProgramResult::Invalid;
		plugin->CommitControls(controls);
		if (!plugin->StereoEffect() || !ProgramLatency()) return ProgramResult::Invalid;
		if (ProgramLatency() != latency) return ProgramResult::LatencyChanged;
		for (auto i = 0u; i < frames; ++i)
			if (!std::isfinite(channels[0][i]) || !std::isfinite(channels[1][i])) return ProgramResult::Invalid;
	}
	return ProgramResult::Complete;
}
