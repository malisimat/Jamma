#include "LinkedGain.h"
#include <algorithm>
#include <unordered_set>

using namespace gui;
using namespace engine;

std::optional<LinkedGain> LinkedGain::Capture(const Stations& stations, base::SelectDepth depth,
	const std::shared_ptr<GuiSlider>& leader)
{
	if (!leader) return {};
	LinkedGain edit;
	bool grabbed = false;
	std::unordered_set<const GuiSlider*> seen;
	for (auto& item : HierarchySelection::SelectedLocal(HierarchySelection::BorrowLocked(stations), depth))
	{
		if (item.Midi) { ++edit._skipped; continue; }
		const auto rack = item.Take ? item.Take->GetGuiRack() : item.Owner->GetGuiRack();
		auto slider = rack->GetMasterSlider();
		double start = item.Take ? item.Take->MasterLevelForExport() : item.Owner->MasterLevelForExport();
		std::shared_ptr<Loop> right;
		std::optional<float> balance;
		if (item.Audio)
		{
			const auto& loops = item.Take->GetLoops();
			const auto found = std::ranges::find(loops, item.Audio);
			if (found == loops.end() || item.Take->PendingChildMembership()) return {};
			auto channel = static_cast<unsigned>(found - loops.begin());
			// Check the actual grab before canonicalizing a selected right peer.
			const auto* link = audio::StereoLayout::Member(item.Take->GetStereoLinks(), channel);
			if (link)
			{
				if (link->Left + 1 >= loops.size()) return {};
				right = loops[link->Left + 1];
				balance = link->Balance;
				channel = link->Left;
			}
			slider = rack->GetChannelSlider(channel);
			if (slider == leader && item.Audio != loops[channel]) continue;
			item.Audio = loops[channel];
			item.Id.EntityId = item.Audio->Id();
			start = item.Audio->Mixer()->UnmutedLevel();
			if (right) start = (std::max)(start, right->Mixer()->UnmutedLevel());
		}
		if (!slider) return {};
		if (!seen.insert(slider.get()).second) continue;
		if (slider == leader) { grabbed = true; edit._leader = edit.Size(); }
		if (right) ++edit._pairs;
		edit._members.push_back({item.Id, item.Owner, item.Take, item.Audio, right, slider, slider->UndoEpoch(), start, balance});
	}
	if (!grabbed || edit.Size() < 2 || !edit.Current(stations)) return {};
	return edit;
}

bool LinkedGain::Member::Resolve(const Stations& stations, unsigned& channel) const
{
	const auto station = Owner.lock();
	const auto slider = Slider.lock();
	if (!station || station->IsRemote() || station->MembershipRemoving() || station->Id() != Id.StationId ||
		std::ranges::find(stations, station) == stations.end() || !slider || slider->UndoEpoch() != Epoch) return false;
	if (Id.Kind == GroupTargetKind::Station) return station->GetGuiRack()->GetMasterSlider() == slider;
	const auto take = Take.lock();
	const auto& takes = station->GetLoopTakes();
	if (!take || take->IsCaptureCancelled() || take->Id() != Id.TakeId || std::ranges::find(takes, take) == takes.end()) return false;
	if (Id.Kind == GroupTargetKind::Take) return take->GetGuiRack()->GetMasterSlider() == slider;
	const auto loop = Audio.lock();
	const auto& loops = take->GetLoops();
	const auto found = std::ranges::find(loops, loop);
	if (!loop || found == loops.end() || loop->Id() != Id.EntityId || take->PendingChildMembership()) return false;
	channel = static_cast<unsigned>(found - loops.begin());
	if (take->GetGuiRack()->GetChannelSlider(channel) != slider) return false;
	const auto* link = audio::StereoLayout::Member(take->GetStereoLinks(), channel);
	if (!link) return !Balance;
	return link->Left == channel && Balance == link->Balance && channel + 1 < loops.size() && loops[channel + 1] == Right.lock();
}

bool LinkedGain::Current(const Stations& stations) const
{
	unsigned channel = 0;
	return std::ranges::all_of(_members, [&](const auto& member) { return member.Resolve(stations, channel); });
}
