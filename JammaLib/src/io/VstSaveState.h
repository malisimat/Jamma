#pragma once

#include "IoSessionExporter.h"
#include <algorithm>
#include <stdexcept>
#include <unordered_map>

namespace io
{
	class IoSessionExporter::VstSaveState
	{
	public:
		struct Slot
		{
			std::string Identity;
			std::shared_ptr<vst::IVstPlugin> Plugin;
			bool operator==(const Slot&) const = default;
		};
		struct Rack
		{
			enum class Scope { Station, Take, Loop, ActiveTemplate, LiveTake, LiveLoop, MidiStream };
			Scope Owner;
			std::string Id;
			std::uint64_t Revision;
			std::vector<Slot> Slots;
			bool operator==(const Rack&) const = default;
		};

		static constexpr auto PendingRackMessage = "Wait for VST rack changes to finish, then retry Save";

		static bool HasPendingRackWork(const std::vector<std::shared_ptr<engine::Station>>& stations)
		{
			return std::ranges::any_of(stations, [](const auto& station) {
				return station && !station->IsRemote() && station->LiveRacks().HasPendingRackWorkForSave();
			});
		}

		static void ForEachRackSlot(const auto& owner, const auto& visit,
			std::size_t limit = (std::numeric_limits<std::size_t>::max)())
		{
			for (std::size_t index = 0; index < limit;)
			{
				auto page = owner.GetVstRackSlots(index);
				if (page.empty()) break;
				const auto count = std::min(page.size(), limit - index);
				for (std::size_t i = 0; i < count; ++i)
					visit(index++, page[i]);
			}
		}

		static std::vector<Rack> Topology(const std::vector<std::shared_ptr<engine::Station>>& stations, bool playbackOnly = false)
		{
			std::vector<Rack> topology;
			const auto addOwner = [&](Rack::Scope scope, const auto& owner) {
				Rack rack{scope, owner.Id(), owner.RackRevision(), {}};
				ForEachRackSlot(owner, [&](std::size_t, auto& slot) {
					if (playbackOnly && slot.Pending) throw std::runtime_error("Wait for playback rack changes to finish");
					if (playbackOnly && !slot.GroupId.empty()) slot.Plugin.reset();
					rack.Slots.push_back({std::move(slot.Identity), std::move(slot.Plugin)});
				});
				topology.push_back(std::move(rack));
			};
			const auto addGroup = [&](Rack::Scope scope, std::string id, unsigned int channel,
				const auto& entries, const auto& chain) {
				Rack rack{scope, std::move(id), channel, {}};
				for (std::size_t index = 0u; index < entries.size(); ++index)
					rack.Slots.push_back({entries[index].Id, chain ? chain->GetPlugin(index) : nullptr});
				topology.push_back(std::move(rack));
			};
			for (const auto& station : stations)
			{
				if (!station || station->IsRemote()) continue;
				if (playbackOnly && std::ranges::none_of(station->GetLoopTakes(), [](const auto& take) {
					return take && take->HasCompletedTimingMaterial();
				})) continue;
				if (playbackOnly && station->PendingProjectChanges())
					throw std::runtime_error("Wait for Station and rack changes to finish");
				addOwner(Rack::Scope::Station, *station);
				if (!playbackOnly)
				{
					if (const auto& active = station->LiveRacks().ActiveRackTemplate())
						addGroup(Rack::Scope::ActiveTemplate, station->Id(), active->Configuration.Channel,
							active->Configuration.Entries, active->Chain);
					for (const auto depth : {base::DEPTH_LOOPTAKE, base::DEPTH_LOOP})
						for (const auto& group : station->LiveRacks().LiveRackGroups(depth))
							addGroup(depth == base::DEPTH_LOOPTAKE ? Rack::Scope::LiveTake : Rack::Scope::LiveLoop,
								station->Id(), group.Configuration.Channel, group.Configuration.Entries, group.Chain);
				}
				for (const auto& take : station->GetLoopTakes())
				{
					if (!take || (playbackOnly && !take->HasCompletedTimingMaterial())) continue;
					if (playbackOnly && take->PendingRackChanges())
						throw std::runtime_error("Wait for take rack changes to finish");
					addOwner(Rack::Scope::Take, *take);
					for (const auto& loop : take->GetLoops())
					{
						if (!loop || (playbackOnly && !loop->LoopLength())) continue;
						if (playbackOnly && loop->PendingRackChanges())
							throw std::runtime_error("Wait for Loop rack changes to finish");
						addOwner(Rack::Scope::Loop, *loop);
					}
					for (const auto& rack : take->MidiStreamRacks())
						addGroup(Rack::Scope::MidiStream, rack.Stream->Id(), rack.Channel, rack.Configuration.Entries, rack.Chain);
				}
			}
			// Check both before and after state reads. A plug-in can pump
			// editor messages while a different slot is being captured.
			if (playbackOnly)
				for (const auto& rack : topology)
					for (const auto& slot : rack.Slots)
						if (slot.Plugin && slot.Plugin->HasPendingEditorEdits())
							throw std::runtime_error("Wait for plug-in editor changes to reach playback");
			return topology;
		}

		std::vector<Rack> Racks;
		std::unordered_map<const vst::IVstPlugin*, std::vector<std::uint8_t>> States;
	};
}
