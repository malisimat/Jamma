#include "StationOutputRoutes.h"
#include "AudioMixer.h"
#include "LiveInputMonitor.h"

#include <algorithm>
#include <iostream>

using namespace audio;

void StationOutputRoutes::Publish(std::span<const std::shared_ptr<AudioMixer>> mixers, std::string_view stationName)
{
	auto routes = std::make_shared<View>();
	const auto revision = _nextRevision++;
	routes->Revision = revision;
	routes->Buses.reserve(mixers.size());
	const auto previous = _routes.load();
	for (const auto& mixer : mixers)
	{
		auto params = mixer->GetBehaviourParams();
		auto& outputs = routes->Buses.emplace_back();
		if (auto* wire = std::get_if<WireMixBehaviourParams>(&params)) outputs.Playback = std::move(wire->Channels);
		else if (auto* merge = std::get_if<MergeMixBehaviourParams>(&params)) outputs.Playback = std::move(merge->Channels);
		outputs.Monitor = outputs.Playback;
		std::sort(outputs.Monitor.begin(), outputs.Monitor.end());
		outputs.Monitor.erase(std::unique(outputs.Monitor.begin(), outputs.Monitor.end()), outputs.Monitor.end());
		const auto bus = routes->Buses.size() - 1u;
		if (outputs.Monitor.size() > LiveInputMonitor::MaxDacDestinations)
		{
			if (!previous || bus >= previous->Buses.size() || outputs.Playback != previous->Buses[bus].Playback)
				std::cout << "[Audio] Station \"" << stationName << "\" bus " << bus + 1u << " exceeds the live monitor limit of "
					<< LiveInputMonitor::MaxDacDestinations << " DAC destinations; highest destinations are omitted\n";
			outputs.Monitor.resize(LiveInputMonitor::MaxDacDestinations);
		}
	}
	_routes.store(std::move(routes));
	_revision.store(revision, std::memory_order_release);
}

std::shared_ptr<StationOutputRoutes> StationOutputRoutes::BuildForMixerBank(
	std::span<const std::shared_ptr<AudioMixer>> mixers, std::string_view stationName) const
{
	auto bank = std::make_shared<StationOutputRoutes>();
	// Existing monitor fades compare revisions even when the mixer bank is replaced.
	bank->_nextRevision = _nextRevision;
	bank->Publish(mixers, stationName);
	// Seed the retained render lease while no other reader or writer can reach the bank.
	bank->_audioRoutes = bank->_routes.borrow();
	return bank;
}

void StationOutputRoutes::Collect()
{
	_routes.collect();
}

const StationOutputRoutes::View* StationOutputRoutes::ReadAtAudioBoundary() noexcept
{
	const auto revision = _revision.load(std::memory_order_acquire);
	if (revision && (!_audioRoutes || _audioRoutes->Revision < revision))
	{
		auto updated = _routes.borrow();
		if (updated) _audioRoutes = std::move(updated);
	}
	return _audioRoutes.get();
}
