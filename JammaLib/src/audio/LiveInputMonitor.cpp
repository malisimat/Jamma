#include "stdafx.h"
#include "LiveInputMonitor.h"

#include <algorithm>

using namespace audio;

void LiveInputMonitor::Prepare(unsigned int outputChannels, unsigned int frameCapacity)
{
	_frameCapacity = frameCapacity;
	_output.resize(static_cast<std::size_t>(outputChannels) * frameCapacity);
	_programActivity.resize(_programInputs.size() * frameCapacity);
	_touched.assign(outputChannels, 0u);
	_touchedChannels.clear();
	_touchedChannels.reserve(outputChannels);
	_routeCount = 0u;
	_programCount = 0u;
	_hasRigRevision = false;
}

bool LiveInputMonitor::BeginBlock(const float* input, unsigned int inputChannels, unsigned int frames,
	std::uint64_t rigRevision, std::span<const LiveInputRoute> routes) noexcept
{
	for (const auto channel : _touchedChannels) _touched[channel] = 0u;
	_touchedChannels.clear();
	_programCount = 0u;
	if (!input || inputChannels == 0u || frames == 0u || frames > _frameCapacity || _touched.empty())
	{
		_routeCount = 0u;
		_hasRigRevision = false;
		return false;
	}
	if (!_routeCount && routes.empty()) return false;

	_input = input;
	_inputChannels = inputChannels;
	_frames = frames;
	if (!_hasRigRevision || _rigRevision != rigRevision)
	{
		_UpdateInputs(routes);
		_rigRevision = rigRevision;
		_hasRigRevision = true;
	}
	for (unsigned int i = 0u; i < _routeCount; ++i)
	{
		_routes[i].Seen = false;
		_routes[i].ProgramFrames = nullptr;
	}
	return _routeCount != 0u;
}

void LiveInputMonitor::_UpdateInputs(std::span<const LiveInputRoute> routes) noexcept
{
	routes = routes.first((std::min)(routes.size(), static_cast<std::size_t>(MaxInputRoutes)));
	for (unsigned int i = 0u; i < _routeCount; ++i) _routes[i].Desired = false;
	unsigned int admitted = 0u;
	for (const auto& route : routes)
	{
		if (admitted == MaxInputRoutes) break;
		if (!route.Target || route.AdcChannel >= _inputChannels) continue;
		const auto end = _routes.begin() + _routeCount;
		const auto existing = std::find_if(_routes.begin(), end, [&](const auto& entry) { return entry.Key == route; });
		if (existing != end)
		{
			if (!existing->Desired) ++admitted;
			existing->Desired = true;
			continue;
		}
		auto next = end;
		if (_routeCount == _routes.size())
		{
			// Retain every desired route when rapid revisions fill the outgoing slots.
			next = std::find_if(_routes.begin(), end, [&](const auto& entry) {
				return !entry.Desired && std::find(routes.begin(), routes.end(), entry.Key) == routes.end();
			});
			if (next == end) break;
		}
		else ++_routeCount;
		next->Key = route;
		next->StationGeneration = 0u;
		next->Desired = true;
		next->WasAudible = false;
		next->DacCount = 0u;
		++admitted;
	}
}

bool LiveInputMonitor::SelectStation(const engine::Station* station) noexcept
{
	_stationRouteCount = 0u;
	for (unsigned int i = 0u; i < _routeCount; ++i)
		if (_routes[i].Key.Target == station) _stationRoutes[_stationRouteCount++] = &_routes[i];
	return _stationRouteCount != 0u;
}

bool LiveInputMonitor::SelectBus(unsigned int bus, std::uint64_t stationGeneration,
	std::span<const unsigned int> outputs, float masterGain, bool muted) noexcept
{
	_masterGain = masterGain;
	_busRouteCount = 0u;
	for (unsigned int i = 0u; i < _stationRouteCount; ++i)
	{
		auto& route = *_stationRoutes[i];
		if (route.Key.BusChannel != bus) continue;
		route.Seen = true;
		const bool audible = route.Desired && !muted;
		if (route.StationGeneration != stationGeneration || route.WasAudible != audible)
		{
			_UpdateOutputs(route, audible ? outputs : std::span<const unsigned int>{});
			route.StationGeneration = stationGeneration;
			route.WasAudible = audible;
		}
		if (route.DacCount) _busRoutes[_busRouteCount++] = &route;
	}
	return _busRouteCount != 0u;
}

void LiveInputMonitor::DacRoute::SetDesired(bool desired) noexcept
{
	if (Desired == desired) return;
	Desired = desired;
	const auto target = Desired ? 1.0f : 0.0f;
	Remaining = Level == target ? 0u : FadeFrames;
	Step = (target - Level) / FadeFrames;
}

void LiveInputMonitor::_UpdateOutputs(InputRoute& input, std::span<const unsigned int> outputs) noexcept
{
	// The Station publishes sorted, distinct destinations. Playback retains the
	// entire list; the dry monitor admits the lowest destinations up to its budget.
	outputs = outputs.first((std::min)(outputs.size(), static_cast<std::size_t>(MaxDacDestinations)));
	for (unsigned int i = 0u; i < input.DacCount; ++i)
	{
		auto& dac = input.Dacs[i];
		dac.SetDesired(std::binary_search(outputs.begin(), outputs.end(), dac.Channel));
	}
	for (const auto channel : outputs)
	{
		if (channel >= _touched.size()) continue;
		const auto end = input.Dacs.begin() + input.DacCount;
		if (std::any_of(input.Dacs.begin(), end, [channel](const auto& dac) { return dac.Channel == channel; })) continue;
		auto next = end;
		if (input.DacCount == input.Dacs.size())
		{
			next = std::find_if(input.Dacs.begin(), end, [](const auto& dac) { return !dac.Desired; });
			if (next == end) break;
		}
		else ++input.DacCount;
		*next = {};
		next->Channel = channel;
		next->SetDesired(true);
	}
}

void LiveInputMonitor::MixBus(const float* busGains, float busGain, unsigned int frames, unsigned int offset) noexcept
{
	for (unsigned int inputIndex = 0u; inputIndex < _busRouteCount; ++inputIndex)
	{
		auto& route = *_busRoutes[inputIndex];
		for (unsigned int dacIndex = 0u; dacIndex < route.DacCount; ++dacIndex)
		{
			auto& dac = route.Dacs[dacIndex];
			if (dac.Silent()) continue;
			auto* program = dac.Channel < 2u ? _TouchProgramInput(route) + offset : nullptr;
			auto* output = _TouchOutput(dac.Channel) + offset;
			const auto* input = _input + static_cast<std::size_t>(offset) * _inputChannels + route.Key.AdcChannel;
			const auto steadyGain = _masterGain * busGain;
			const auto fading = (std::min)(frames, dac.Remaining);
			for (auto frame = 0u; frame < fading; ++frame)
			{
				const auto gain = busGains ? _masterGain * busGains[frame] : steadyGain;
				output[frame] += input[static_cast<std::size_t>(frame) * _inputChannels] * gain * dac.Level;
				if (program) program[frame] |= (gain * dac.Level != 0.f);
				dac.Level += dac.Step;
			}
			dac.Remaining -= fading;
			if (dac.Remaining == 0u) dac.Level = dac.Desired ? 1.0f : 0.0f;
			if (!dac.Desired) continue;
			if (busGains)
			{
				for (auto frame = fading; frame < frames; ++frame)
				{
					output[frame] += input[static_cast<std::size_t>(frame) * _inputChannels] * _masterGain * busGains[frame];
					if (program) program[frame] |= (_masterGain * busGains[frame] != 0.f);
				}
			}
			else
			{
				for (auto frame = fading; frame < frames; ++frame)
					output[frame] += input[static_cast<std::size_t>(frame) * _inputChannels] * steadyGain;
				if (program && steadyGain != 0.f) std::fill(program + fading, program + frames, 1u);
			}
		}
	}
}

unsigned char* LiveInputMonitor::_TouchProgramInput(InputRoute& route) noexcept
{
	if (route.ProgramFrames) return route.ProgramFrames;
	// All routes for one ADC mark the same frames. An inactive path cannot clear an active one.
	auto index = 0u;
	while (index < _programCount && _programInputs[index].Channel != route.Key.AdcChannel) ++index;
	auto* frames = _programActivity.data() + static_cast<std::size_t>(index) * _frameCapacity;
	if (index == _programCount)
	{
		std::fill_n(frames, _frames, 0u);
		_programInputs[_programCount++] = {route.Key.AdcChannel, {frames, _frames}};
	}
	route.ProgramFrames = frames;
	return frames;
}

float* LiveInputMonitor::_TouchOutput(unsigned int channel) noexcept
{
	auto* output = _output.data() + static_cast<std::size_t>(channel) * _frameCapacity;
	if (!_touched[channel])
	{
		std::fill_n(output, _frames, 0.0f);
		_touched[channel] = 1u;
		_touchedChannels.push_back(channel);
	}
	return output;
}

const float* LiveInputMonitor::OutputChannel(unsigned int channel) const noexcept
{
	return channel < _touched.size() && _touched[channel]
		? _output.data() + static_cast<std::size_t>(channel) * _frameCapacity : nullptr;
}

void LiveInputMonitor::EndBlock(float* output, unsigned int outputChannels, unsigned int firstChannel) noexcept
{
	for (const auto channel : _touchedChannels)
	{
		if (channel < firstChannel || channel >= outputChannels) continue;
		const auto* monitor = OutputChannel(channel);
		for (auto frame = 0u; frame < _frames; ++frame)
			output[static_cast<std::size_t>(frame) * outputChannels + channel] += monitor[frame];
	}
	for (unsigned int index = 0u; index < _routeCount;)
	{
		auto& route = _routes[index];
		if (!route.Seen)
		{
			// The Station or its bus is unavailable. Keep accepted routes so an
			// empty bus added later can start with a fresh fade.
			route.DacCount = 0u;
			route.StationGeneration = 0u;
		}
		else
		{
			route.DacCount = static_cast<unsigned int>(std::remove_if(route.Dacs.begin(),
				route.Dacs.begin() + route.DacCount, [](const auto& dac) { return dac.Silent(); }) - route.Dacs.begin());
		}
		if (!route.Desired && !route.DacCount) route = _routes[--_routeCount];
		else ++index;
	}
}
