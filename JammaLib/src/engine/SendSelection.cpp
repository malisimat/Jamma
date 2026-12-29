#include "SendSelection.h"
#include "Station.h"
#include <set>

using namespace engine;

SendSource SendSource::Whole(const std::shared_ptr<Station>& station)
{
	return {station, {}, std::shared_ptr<audio::SendGain>(station, &station->FxSend),
		"stationSend", station->Id(), station->Name()};
}

void SendSelection::CloseAll(const std::vector<std::shared_ptr<Station>>& stations)
{
	for (const auto& station : stations) if (station && !station->IsRemote())
	{
		station->FxSend.Close();
		for (const auto& take : station->GetLoopTakes())
		{
			take->FxSend.Close();
			for (const auto& loop : take->GetLoops()) loop->FxSend.Close();
		}
	}
}

static bool FeedsProgram(const audio::StereoRows& routes, unsigned bus)
{
	return bus < routes.size() && std::ranges::any_of(routes[bus], [](auto channel) { return channel < 2; });
}

static bool ChildFeedsProgram(const audio::StereoRows& routes, const audio::StereoRows& parent, const Loop* leaf)
{
	const auto reaches = [&](unsigned bus) {
		return bus < routes.size() && std::ranges::any_of(routes[bus], [&](auto dest) { return FeedsProgram(parent, dest); });
	};
	if (!leaf)
	{
		for (unsigned bus = 0; bus < routes.size(); ++bus) if (reaches(bus)) return true;
		return false;
	}
	const auto behaviour = leaf->Mixer()->GetBehaviourParams();
	if (auto pan = std::get_if<audio::PanMixBehaviourParams>(&behaviour))
	{
		for (unsigned bus = 0; bus < pan->ChannelLevels.size(); ++bus)
			if (pan->ChannelLevels[bus] && reaches(bus)) return true;
		return false;
	}
	return std::ranges::any_of(leaf->Mixer()->RoutedOutputs(), reaches);
}

SendSelection SendSelection::Resolve(const std::vector<std::shared_ptr<Station>>& stations, unsigned depth,
	bool follow, const base::GuiElement* reference)
{
	SendSelection result;
	std::set<std::pair<std::string,std::string>> seen;
	const auto add = [&](SendSource source, const base::GuiElement* view, std::string reason) {
		if (!seen.emplace(source.Scope, source.Id).second) return;
		if (result.Reason.empty()) result.Reason = std::move(reason);
		if (view && view == reference) result.Sources.insert(result.Sources.begin(), std::move(source));
		else result.Sources.push_back(std::move(source));
	};
	const auto observe = [&](const audio::SendGain& gain, const std::string& label, bool suspended) {
		result.Drops += gain.Drops();
		if (const auto value = gain.Value(); value > 0)
			result.Activity += " " + label + (suspended ? " suspended" : " " + std::to_string(static_cast<int>(100 * value)) + "%");
	};
	for (const auto& station : stations)
	{
		if (!station || station->IsRemote() || station->MembershipRemoving()) continue;
		const auto routes = station->SnapshotAudioRoutesForExport();
		bool routed = false;
		for (unsigned i = 0; i < routes.size(); ++i) routed |= FeedsProgram(routes, i);
		auto whole = SendSource::Whole(station);
		observe(station->FxSend, whole.Label, !routed);
		bool selected = depth == base::DEPTH_STATION && station->IsSelected();
		std::string activeChild;
		unsigned t = 0;
		for (const auto& take : station->GetLoopTakes())
		{
			const auto name = whole.Label + " T" + std::to_string(++t);
			const bool takeSelected = depth == base::DEPTH_LOOPTAKE && take->IsSelected();
			selected |= takeSelected;
			const auto outputs = take->PlaybackRoutesForExport();
			const auto reason = [&](const Loop* leaf) -> std::string {
				if (const auto hidden = station->ChildSendReason(*take, leaf != nullptr); !hidden.empty()) return hidden;
				if (!ChildFeedsProgram(outputs, routes, leaf)) return "No independent route to 1/2";
				return {};
			};
			if (take->FxSend.InUse()) activeChild = name;
			observe(take->FxSend, name, take->FxSend.InUse() && !reason(nullptr).empty());
			std::string activeLeaf;
			unsigned l = 0;
			for (const auto& loop : take->GetLoops())
			{
				const auto label = name + " L" + std::to_string(++l);
				if (loop->FxSend.InUse()) activeChild = activeLeaf = label;
				observe(loop->FxSend, label, loop->FxSend.InUse() && !reason(loop.get()).empty());
				if (depth != base::DEPTH_LOOP || !loop->IsSelected()) continue;
				selected = true;
				if (!follow) continue;
				auto why = reason(loop.get());
				if (station->FxSend.InUse()) why = "Already sending " + whole.Label;
				else if (take->FxSend.InUse()) why = "Already sending " + name;
				add({station, take, std::shared_ptr<audio::SendGain>(loop, &loop->FxSend),
					"loopSend", loop->Id(), label}, loop.get(), std::move(why));
			}
			if (takeSelected && follow)
			{
				auto why = reason(nullptr);
				if (station->FxSend.InUse()) why = "Already sending " + whole.Label;
				else if (!activeLeaf.empty()) why = "Already sending " + activeLeaf;
				add({station, take, std::shared_ptr<audio::SendGain>(take, &take->FxSend),
					"takeSend", take->Id(), name}, take.get(), std::move(why));
			}
			if (depth == base::DEPTH_LOOP)
				for (const auto& midi : take->GetMidiLoops()) if (auto model = midi->Model(); model && model->IsSelected())
				{
					selected = true;
					if (follow) result.Reason = "MIDI has no isolated audio";
				}
		}
		if (selected && (!follow || depth == base::DEPTH_STATION))
			add(std::move(whole), station.get(), !routed ? "Not routed to 1/2" :
				activeChild.empty() ? "" : "Already sending " + activeChild);
	}
	return result;
}
