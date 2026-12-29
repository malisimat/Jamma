#include "LinkedGain.h"
#include <algorithm>
#include <format>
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
		if (!slider || (slider != leader && slider->Dragging())) return {};
		if (!seen.insert(slider.get()).second) continue;
		if (slider == leader) { grabbed = true; edit._leader = edit.Size(); }
		if (right) ++edit._pairs;
		edit._members.push_back({item.Id, item.Owner, item.Take, item.Audio, right, slider, slider->UndoEpoch(), start, balance,
			right ? item.Audio->Mixer()->UnmutedLevel() : 0., right ? right->Mixer()->UnmutedLevel() : 0.});
	}
	if (!grabbed || edit.Size() < 2 || !edit.Current(stations)) return {};
	return edit;
}

LinkedGain::Member::Binding LinkedGain::Member::Resolve(const Stations& stations, unsigned& channel) const
{
	const auto station = Owner.lock();
	const auto slider = Slider.lock();
	if (!station || station->IsRemote() || station->Id() != Id.StationId ||
		std::ranges::find(stations, station) == stations.end() || !slider || slider->UndoEpoch() != Epoch)
		return Binding::Stale;
	const auto availability = station->MembershipRemoving() ? Binding::Blocked : Binding::Current;
	if (Id.Kind == GroupTargetKind::Station)
		return station->GetGuiRack()->GetMasterSlider() == slider ? availability : Binding::Stale;
	const auto take = Take.lock();
	const auto& takes = station->GetLoopTakes();
	if (!take || take->IsCaptureCancelled() || take->Id() != Id.TakeId || std::ranges::find(takes, take) == takes.end())
		return Binding::Stale;
	if (Id.Kind == GroupTargetKind::Take)
		return take->GetGuiRack()->GetMasterSlider() == slider ? availability : Binding::Stale;
	const auto loop = Audio.lock();
	const auto right = Right.lock();
	if (!loop || loop->Id() != Id.EntityId || (Balance && !right)) return Binding::Stale;
	if (take->PendingChildMembership()) return Binding::Blocked;
	const auto& loops = take->GetLoops();
	const auto found = std::ranges::find(loops, loop);
	if (found == loops.end()) return Binding::Stale;
	channel = static_cast<unsigned>(found - loops.begin());
	if (take->GetGuiRack()->GetChannelSlider(channel) != slider) return Binding::Stale;
	const auto* link = audio::StereoLayout::Member(take->GetStereoLinks(), channel);
	if (!link) return Balance ? Binding::Stale : availability;
	if (!Balance || link->Left != channel || channel + 1 >= loops.size() || loops[channel + 1] != right)
		return Binding::Stale;
	return Balance == link->Balance ? availability : Binding::Blocked;
}

bool LinkedGain::Current(const Stations& stations) const
{
	unsigned channel = 0;
	return std::ranges::all_of(_members, [&](const auto& member) {
		return member.Resolve(stations, channel) == Member::Binding::Current;
	});
}

double LinkedGain::Member::Level() const
{
	if (Id.Kind == GroupTargetKind::Station) return Owner.lock()->MasterLevelForExport();
	if (Id.Kind == GroupTargetKind::Take) return Take.lock()->MasterLevelForExport();
	const auto left = Audio.lock()->Mixer()->UnmutedLevel();
	return Balance ? (std::max)(left, Right.lock()->Mixer()->UnmutedLevel()) : left;
}

bool LinkedGain::Member::Changed() const
{
	if (!Balance) return Level() != Start;
	return Audio.lock()->Mixer()->UnmutedLevel() != LeftStart || Right.lock()->Mixer()->UnmutedLevel() != RightStart;
}

void LinkedGain::Member::Write(const Stations& stations, double value) const
{
	unsigned channel = 0;
	if (Resolve(stations, channel) != Binding::Current) return;
	if (Balance && value == Start)
	{
		if (Changed()) Take.lock()->RestoreStereoGain(channel, LeftStart, RightStart);
		return;
	}
	if (Level() == value) return;
	if (Id.Kind == GroupTargetKind::Station) Owner.lock()->SetMasterGain(value);
	else if (Id.Kind == GroupTargetKind::Take) Take.lock()->SetMasterGain(value);
	else Take.lock()->SetChannelControl(channel, value);
}

std::string LinkedGain::Apply(const Stations& stations, bool reset)
{
	const auto leader = Leader();
	const auto& scale = leader->ScaleParams();
	const auto& grabbed = _members[_leader];
	const auto delta = scale.ValueToFraction(leader->Value()) - scale.ValueToFraction(grabbed.Start);
	if (!reset && delta == 0. && (grabbed.Balance || leader->Value() != grabbed.Start))
	{
		// A sub-scale gain and silence occupy the same travel position.
		grabbed.Write(stations, grabbed.Start);
		leader->SynchronizeValueFromOwner(grabbed.Start);
	}
	size_t limited = 0;
	for (const auto& member : _members)
	{
		const double travel = scale.ValueToFraction(member.Start) + delta;
		if (travel <= 0. || travel >= 1.) ++limited;
		if (&member == &grabbed) continue; // Already delivered by the slider.
		member.Write(stations, reset ? 1. : delta == 0. ? member.Start :
			scale.FractionToValue(std::clamp(travel, 0., 1.)));
	}
	const auto scope = grabbed.Id.Kind == GroupTargetKind::Station ? "Station" :
		grabbed.Id.Kind == GroupTargetKind::Take ? "take" : "Loop";
	auto text = std::format("{} {} faders | {:+.1f} dB", Size(), scope,
		delta * (GuiSliderParams::RackMaxDecibels - GuiSliderParams::RackMinDecibels));
	if (limited) text += std::format(" | {} at limit", limited);
	if (_pairs) text += std::format(" | {} stereo", _pairs);
	if (_skipped) text += std::format(" | {} MIDI skipped", _skipped);
	return text;
}

void LinkedGain::Cancel(const Stations& stations)
{
	// Never let a rebound slider send a rollback to its new receiver.
	if (auto slider = Leader()) slider->AbandonDrag();
	for (const auto& member : _members) member.Write(stations, member.Start);
}

std::shared_ptr<base::ActionUndo> LinkedGain::Finish()
{
	std::erase_if(_members, [](const Member& member) { return !member.Changed(); });
	if (_members.empty()) return {};
	return std::make_shared<LinkedGainUndo>(std::move(*this));
}

LinkedGain::RestoreResult LinkedGain::Restore(const Stations& stations) const
{
	bool blocked = false;
	for (const auto& member : _members)
	{
		unsigned channel = 0;
		const auto binding = member.Resolve(stations, channel);
		if (binding == Member::Binding::Stale) return RestoreResult::Stale;
		if (binding == Member::Binding::Blocked || member.Slider.lock()->Dragging()) blocked = true;
	}
	if (blocked) return RestoreResult::Blocked;
	for (const auto& member : _members) member.Write(stations, member.Start);
	return RestoreResult::Restored;
}
