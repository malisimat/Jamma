#pragma once
#include "Station.h"
#include "PerformanceGroups.h"

namespace engine
{
	// Consent is tied to the complete inventory, including unselected/hidden siblings.
	struct TakeRemovalRequest
	{
		struct Child
		{
			std::shared_ptr<Loop> Audio;
			std::shared_ptr<midi::MidiLoop> Midi;
			std::string Id, Label;
			bool operator==(const Child&) const = default;
		};
		std::shared_ptr<Station> Owner;
		std::shared_ptr<LoopTake> Take;
		std::string StationId, TakeId;
		std::vector<Child> Children;
		std::vector<std::shared_ptr<Loop>> Audio;
		std::vector<std::shared_ptr<midi::MidiLoop>> Midi;
		std::string Label;
		bool Recording = false;
		static TakeRemovalRequest Capture(const std::shared_ptr<Station>& owner, const std::shared_ptr<LoopTake>& take,
			const std::vector<std::shared_ptr<Station>>& stations)
		{
			TakeRemovalRequest request{owner, take, owner->Id(), take->Id()};
			request.Children = Inventory(*take);
			request.Recording = take->IsArmed() || take->HasPendingTriggerCapture();
			const auto& takes = owner->GetLoopTakesInDisplayOrder();
			request.Label = "Station " + std::to_string(std::ranges::find(stations, owner) - stations.begin() + 1) +
				" / take " + std::to_string(std::ranges::find(takes, take) - takes.begin() + 1);
			return request;
		}
		bool Include(const std::shared_ptr<Loop>& audio, const std::shared_ptr<midi::MidiLoop>& midi)
		{
			if (!audio && !midi) return false;
			if (std::ranges::none_of(Children, [&](const auto& child) {
				return child.Audio == audio && child.Midi == midi;
			})) return false;
			if (audio) Audio.push_back(audio);
			else Midi.push_back(midi);
			return true;
		}
		bool Includes(const Child& child) const
		{
			return child.Audio ? std::ranges::find(Audio, child.Audio) != Audio.end() :
				std::ranges::find(Midi, child.Midi) != Midi.end();
		}
		size_t LoopCount() const { return Audio.size() + Midi.size(); }
		bool Whole() const { return LoopCount() == Children.size() || LoopCount() == 0; }

		static std::vector<Child> Inventory(const LoopTake& take, bool staged = false)
		{
			std::vector<Child> result;
			unsigned i = 0;
			for (const auto& loop : staged ? take.StagedLoops() : take.GetLoops())
				result.push_back({loop, {}, loop->Id(), "Audio " + std::to_string(++i)});
			i = 0;
			for (const auto& stream : take.GetMidiLoops())
			{
				const auto& devices = take.MidiLoopDevices();
				const auto& channels = take.MidiLoopChannels();
				const auto device = i < devices.size() && !devices[i].empty() ? devices[i] : "Any device";
				const auto channel = i < channels.size() ? std::to_string(channels[i] + 1) : "?";
				result.push_back({{}, stream, stream->Id(), "MIDI " + std::to_string(++i) + " / ch " + channel + " / " + device});
			}
			return result;
		}
		bool CaptureStillCovered() const
		{
			return !Take->IsCaptureCancelled() && (Recording || (!Take->IsArmed() && !Take->HasPendingTriggerCapture()));
		}
		bool Current(const std::vector<std::shared_ptr<Station>>& stations) const
		{
			if (!Owner || !Take || Owner->IsRemote() || Owner->MembershipRemoving() ||
				Owner->Id() != StationId || Take->Id() != TakeId || Take->PendingChildMembership() || !CaptureStillCovered() ||
				std::ranges::find(stations, Owner) == stations.end()) return false;
			const auto& takes = Owner->GetLoopTakes();
			return std::ranges::find(takes, Take) != takes.end() && Children == Inventory(*Take);
		}
		bool Contains(const GroupTargetId& id) const
		{
			if (id.StationId != StationId || id.TakeId != TakeId || id.Kind == GroupTargetKind::Station) return false;
			if (Whole()) return true;
			return std::ranges::any_of(Children, [&](const auto& child) {
				return child.Id == id.EntityId &&
					((id.Kind == GroupTargetKind::AudioLoop && std::ranges::find(Audio, child.Audio) != Audio.end()) ||
					(id.Kind == GroupTargetKind::MidiLoop && std::ranges::find(Midi, child.Midi) != Midi.end()));
			});
		}
		void Forget(PerformanceGroups& groups) const
		{
			groups.Forget([&](const GroupTargetId& id) { return Contains(id); });
		}
	};
}
