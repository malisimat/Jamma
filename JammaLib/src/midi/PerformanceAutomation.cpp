#include "PerformanceAutomation.h"
#include "MidiRouter.h"
#include "../engine/Station.h"

using namespace midi;

double PerformanceAutomation::Route::Phase(std::uint32_t start, unsigned frame) const noexcept
{
	const auto origin = Origin + static_cast<std::uint32_t>(Take->MidiAnchorCorrection());
	const auto position = Take->HasPlaybackRateBlock() ? Take->MidiSourcePhaseAtFrame(frame, Length) :
		static_cast<double>(start + frame - origin);
	return std::fmod(position, static_cast<double>(Length)) / Length;
}

void PerformanceAutomation::Rebuild(const std::vector<std::shared_ptr<engine::Station>>& stations, audio::ProgramFx& fx, audio::ProgramFx* master)
{
	Receipts.Prune(stations);
	Conflict = false;
	auto routes = std::make_shared<Routes>();
	const auto wet = fx.Current();
	const auto insert = master ? master->Current() : nullptr;
	for (const auto& station : stations)
	{
		if (!station || station->IsRemote() || station->MembershipRemoving()) continue;
		for (const auto& take : station->GetLoopTakeSnapshot())
			for (const auto& loop : take->GetMidiLoopSnapshot())
			{
				if (!loop || !loop->CompletedLengthForEditor()) continue;
				for (unsigned i = 0; i < MidiLoop::MaxAutomationLanes; ++i)
				{
					auto& lane = loop->GetLane(i);
					const auto& target = lane.Mapping.SavedTarget;
					if (!lane.Mapping.IsActive()) continue;
					Route route{station, take, loop};
					route.Lane = &lane;
					route.Origin = loop->AutomationGlobalSampleOrigin();
					route.Length = loop->CompletedLengthForEditor();
					if (target.Scope == "stationSend" && target.PluginId == station->Id()) route.Send = &station->FxSend;
					else if (target.Scope == "trim" && target.PluginId == "returnA") route.Send = &fx.Trim;
					else if (target.Scope == "returnA" || target.Scope == "master")
					{
						const auto& rack = target.Scope == "master" ? insert : wet;
						if (!rack) continue;
						for (std::size_t slot = 0; slot < rack->Chain->NumPlugins(); ++slot)
						{
							const auto plugin = rack->Chain->GetPlugin(slot);
							if (!plugin || plugin->StateId() != target.PluginId) continue;
							const auto generation = plugin->ControlGeneration();
							const auto control = plugin->Describe(target.NativeId);
							if (!control || control->Name != target.Name || control->Class != target.Class) continue;
							route.Plugin = plugin;
							route.Generation = generation;
							route.NativeId = target.NativeId;
						}
					}
					if (!route.Send && !route.Plugin) continue;
					if (routes->size() == MaxRoutes || std::any_of(routes->begin(), routes->end(), [&](const auto& prior) {
						return route.Send ? prior.Send == route.Send : prior.Plugin == route.Plugin && prior.NativeId == route.NativeId;
					})) { Conflict = true; continue; }
					routes->push_back(std::move(route));
				}
			}
	}
	_routes.store(routes->empty() ? nullptr : std::move(routes));
}

const PerformanceAutomation::Route* PerformanceAutomation::For(const audio::SendGain& send) const noexcept
{
	if (_current) for (const auto& route : *_current)
		if (route.Send == &send && !route.Take->IsCaptureCancelled()) return &route;
	return nullptr;
}

void PerformanceAutomation::Parameters(const vst::VstChain& chain, std::uint32_t start, unsigned frames) const noexcept
{
	if (!_current || !frames) return;
	for (const auto& route : *_current)
	{
		auto* plugin = route.Plugin.get();
		if (!plugin || !chain.ContainsPlugin(plugin) || route.Take->IsCaptureCancelled()) continue;
		vst::IVstPlugin::PluginCallGuard guard(*plugin);
		unsigned index = 0;
		if (!guard || plugin->ControlGeneration() != route.Generation || !plugin->ResolveControl(route.NativeId, index) ||
			MidiRouter::IsParameterSuppressed(plugin, index, start + frames - 1)) continue;
		std::uint16_t cursor = 0;
		if (const auto value = route.Lane->ValueAtCursor(route.Phase(start, frames - 1), cursor))
			plugin->SetPlaybackParameter(index, *value);
	}
}

void PerformanceReceipts::Pin(std::uint64_t ticket, std::shared_ptr<engine::LoopTake> take,
	unsigned origin, unsigned length)
{
	_timing[ticket % _timing.size()].store(std::make_shared<const Timing>(Timing{std::move(take), origin, length, ticket}));
}

void PerformanceReceipts::Applied(std::uint64_t ticket, unsigned start, unsigned frame) noexcept
{
	const auto timing = _timing[ticket % _timing.size()].borrow();
	if (!timing || ticket < timing->First || !timing->Length || timing->Take->IsCaptureCancelled())
	{
		++Missed;
		return;
	}
	const auto& take = *timing->Take;
	const auto source = take.HasPlaybackRateBlock() ? take.MidiSourcePhaseAtFrame(frame, timing->Length) :
		static_cast<double>((start + frame - timing->Origin - static_cast<unsigned>(take.MidiAnchorCorrection())) % timing->Length);
	Push({ticket, source});
}

void PerformanceReceipts::Collect()
{
	for (auto& item : _timing) item.collect();
}

void PerformanceReceipts::Clear()
{
	MidiQueue<2048, PerformanceReceipt>::Clear();
	Missed = 0;
	for (auto& item : _timing) { item.store(nullptr); item.collect(); }
}

void PerformanceReceipts::Prune(const std::vector<std::shared_ptr<engine::Station>>& stations)
{
	for (auto& item : _timing) if (const auto timing = item.load())
	{
		const auto retained = std::any_of(stations.begin(), stations.end(), [&](const auto& station) {
			if (!station || station->IsRemote() || station->MembershipRemoving()) return false;
			const auto& takes = station->GetLoopTakes();
			return std::find(takes.begin(), takes.end(), timing->Take) != takes.end();
		});
		if (!retained) item.store(nullptr);
	}
}
