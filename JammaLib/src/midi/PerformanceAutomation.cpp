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

void PerformanceAutomation::Reset()
{
	if (const auto previous = _routes.load())
		for (const auto& route : *previous) if (route.Send) route.Send->Automated = false;
	_current.reset();
	_routes.store(nullptr);
	_routes.collect();
	Receipts.Clear();
}

static bool Overlaps(const PerformanceAutomation::Route& route, const audio::ProgramFx& fx)
{
	if (!route.Send || route.Send == &fx.Trim) return false;
	const auto& station = *route.Owner;
	if (route.Send == &station.FxSend)
	{
		for (const auto& take : station.GetLoopTakes())
		{
			if (take->FxSend.InUse()) return true;
			for (const auto& loop : take->GetLoops()) if (loop->FxSend.InUse()) return true;
		}
		return false;
	}
	if (station.FxSend.InUse()) return true;
	if (route.Send != &route.Take->FxSend) return route.Take->FxSend.InUse();
	for (const auto& loop : route.Take->GetLoops()) if (loop->FxSend.InUse()) return true;
	return false;
}

void PerformanceAutomation::Rebuild(const std::vector<std::shared_ptr<engine::Station>>& stations, audio::ProgramFx& fx, audio::ProgramFx* master)
{
	Receipts.Prune(stations);
	const auto previous = _routes.load();
	if (previous) for (const auto& route : *previous) if (route.Send) route.Send->Automated = false;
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
					route.Binding = lane.Binding.load();
					route.Origin = loop->AutomationGlobalSampleOrigin();
					route.Length = loop->CompletedLengthForEditor();
					if (target.Scope == "stationSend" && target.PluginId == station->Id()) route.Send = &station->FxSend;
					else if (target.Scope == "takeSend" && target.PluginId == take->Id()) route.Send = &take->FxSend;
					else if (target.Scope == "loopSend")
					{
						for (const auto& child : take->GetLoops()) if (child->Id() == target.PluginId)
						{
							route.PinnedSend = std::shared_ptr<audio::SendGain>(child, &child->FxSend);
							route.Send = route.PinnedSend.get();
							break;
						}
					}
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
					if (routes->size() == MaxRoutes || Overlaps(route, fx) || std::any_of(routes->begin(), routes->end(), [&](const auto& prior) {
						return route.Send ? prior.Send == route.Send : prior.Plugin == route.Plugin && prior.NativeId == route.NativeId;
					})) { Conflict = true; continue; }
					if (route.Send) route.Send->Automated = true;
					routes->push_back(std::move(route));
				}
			}
	}
	// Fence readback from an already borrowed route before another source
	// can open. The final audible value becomes the new manual setting.
	if (previous) for (const auto& route : *previous)
		if (route.Send && !route.Send->Automated) route.Send->Set(route.Send->Value());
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
			if (route.Binding == route.Lane->Binding.load()) plugin->SetPlaybackParameter(index, *value);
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
	if (!timing || ticket != timing->Ticket || !timing->Length || timing->Take->IsCaptureCancelled())
	{
		++Missed;
		return;
	}
	const auto& take = *timing->Take;
	const auto source = take.HasPlaybackRateBlock() ? take.MidiSourcePhaseAtFrame(frame, timing->Length) :
		static_cast<double>((start + frame - timing->Origin - static_cast<unsigned>(take.MidiAnchorCorrection())) % timing->Length);
	if (!Push({ticket, source})) ++Missed;
}

void PerformanceReceipts::Release(std::uint64_t ticket)
{
	auto& slot = _timing[ticket % capacity];
	if (const auto timing = slot.load(); timing && timing->Ticket == ticket)
	{
		slot.store(nullptr);
		if (slot.collect()) _retired.push_back(ticket % capacity);
	}
}

void PerformanceReceipts::Collect()
{
	std::erase_if(_retired, [&](size_t index) { return !_timing[index].collect(); });
}

void PerformanceReceipts::Clear()
{
	MidiQueue<2048, PerformanceReceipt>::Clear();
	Missed = 0;
	_retired.clear();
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
		if (!retained) Release(timing->Ticket);
	}
}
