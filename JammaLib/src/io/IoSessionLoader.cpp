#include "IoSessionLoader.h"
#include "FreezeFile.h"
#include "Constants.h"
#include "NativeMidiSidecar.h"
#include "../midi/MidiLoop.h"
#include <algorithm>
#include <filesystem>
#include <cmath>
#include <cwctype>
#include <iostream>
#include <map>
#include <limits>
#include <set>
#include <ranges>
#include <utility>

using namespace io;
using namespace engine;
using namespace audio;

IoSessionLoader::PreparedMedia IoSessionLoader::PrepareMedia(const JamFile& jam, const std::wstring& directory,
	std::stop_token stop, const AssetResolver& resolve, std::optional<unsigned int> expectedSampleRate,
	std::size_t mediaBudget)
{
	PreparedMedia result;
	std::vector<std::filesystem::path> recoveredDirectories;
	const auto recover = [&](AssetIssue issue, const auto& read, bool& recovered)
	{
		const auto attempt = [&](const std::filesystem::path& path, bool replacement) {
			auto remaining = mediaBudget;
			auto decoded = read(path.wstring(), replacement, [&](std::size_t bytes) {
				if (bytes > remaining) throw PreparedMediaBudgetExceeded{};
				remaining -= bytes;
			});
			// Failed decodes free their storage before the next attempt.
			if (decoded) mediaBudget = remaining;
			return decoded;
		};
		const auto savedPath = std::filesystem::path(utils::DecodeUtf8(issue.Name)).make_preferred();
		auto decoded = attempt(std::filesystem::path(directory) / savedPath, false);
		if (decoded || !resolve) return decoded;
		for (auto it = recoveredDirectories.rbegin(); it != recoveredDirectories.rend() && !stop.stop_requested(); ++it)
		{
			decoded = attempt(*it / savedPath.filename(), true);
			if (decoded)
			{
				std::rotate(it.base() - 1, it.base(), recoveredDirectories.end());
				recovered = true;
				return decoded;
			}
		}
		while (!stop.stop_requested())
		{
			const auto located = resolve(issue);
			if (!located || stop.stop_requested()) break;
			decoded = attempt(std::filesystem::path(*located), true);
			if (decoded)
			{
				const auto parent = std::filesystem::path(*located).parent_path();
				std::erase(recoveredDirectories, parent);
				recoveredDirectories.push_back(parent);
				recovered = true;
				break;
			}
			issue.Reason = "The selected file could not restore the saved material.";
		}
		return decoded;
	};
	result.Stations.reserve(jam.Stations.size());
	for (const auto& station : jam.Stations)
	{
		if (stop.stop_requested()) return {};
		auto& takes = result.Stations.emplace_back();
		takes.reserve(station.LoopTakes.size());
		for (const auto& take : station.LoopTakes)
		{
			auto& media = takes.emplace_back();
			media.Audio.reserve(take.Loops.size());
			for (const auto& loop : take.Loops)
			{
				if (stop.stop_requested()) return {};
				bool recovered = false;
				const auto read = [&](const std::wstring& path, bool replacement, const auto& reserveBytes) {
					return Loop::ReadSavedSamples(loop, path, replacement ? expectedSampleRate : std::nullopt,
						stop, reserveBytes);
				};
				media.Audio.push_back(JamFile::IsSafeSidecarPath(loop.Name)
					? recover({AssetKind::Wav, station.Name + " / " + take.Name, loop.Name,
						"The original WAV is missing or incompatible."}, read, recovered)
					: std::nullopt);
				media.AudioRecovered.push_back(recovered);
			}
			media.Midi.reserve(take.MidiStreams.size());
			auto midiLength = take.MidiPlayLength;
			for (const auto& midi : take.MidiStreams)
			{
				if (stop.stop_requested()) return {};
				bool recovered = false;
				const auto read = [&](const std::wstring& path, bool, const auto& reserveBytes) {
					auto decoded = LoopTake::ReadSavedMidi(midi, path, stop, reserveBytes);
					if (decoded && resolve)
					{
						if (take.MidiPlayIndex >= (midiLength ? midiLength : decoded->LogicalLength))
							decoded.reset();
						else if (std::ranges::any_of(decoded->Lanes, [](const auto& lane) {
							float previous = 0.0f;
							for (const auto& point : lane.Points)
							{
								const auto fraction = static_cast<float>(point.Fraction);
								if (!std::isfinite(static_cast<float>(point.Value)) || fraction < previous) return true;
								previous = fraction;
							}
							return false;
						})) decoded.reset();
					}
					return decoded;
				};
				media.Midi.push_back(midi.SidecarPath.empty() ? LoopTake::ReadSavedMidi(midi, {}, stop) :
					JamFile::IsSafeSidecarPath(midi.SidecarPath)
					? recover({AssetKind::Midi, station.Name + " / " + take.Name, midi.SidecarPath,
						"The original MIDI sidecar is missing or incompatible."}, read, recovered)
					: std::nullopt);
				media.MidiRecovered.push_back(recovered);
				if (media.Midi.back() && midiLength == 0ul) midiLength = media.Midi.back()->LogicalLength;
			}
		}
	}
	if (stop.stop_requested()) return {};
	return result;
}

void IoSessionLoader::AssignMissingIdentities(JamFile& jam)
{
	std::set<std::string> stationIds, takeIds, audioLoopIds, midiLoopIds, pluginIds;
	const auto reservePluginIds = [&](const auto& entries) {
		for (const auto& plugin : entries)
			if (!plugin.Id.empty()) pluginIds.insert(plugin.Id);
	};
	reservePluginIds(jam.Fx.Slots);
	reservePluginIds(jam.Master.Slots);
	for (const auto& station : jam.Stations)
	{
		if (!station.Id.empty()) stationIds.insert(station.Id);
		reservePluginIds(station.VstChain);
		if (station.ActiveRack) reservePluginIds(station.ActiveRack->Entries);
		for (const auto& group : station.LiveTakeRacks) reservePluginIds(group.Entries);
		for (const auto& group : station.LiveLoopRacks) reservePluginIds(group.Entries);
		for (const auto& take : station.LoopTakes)
		{
			if (!take.Id.empty()) takeIds.insert(take.Id);
			reservePluginIds(take.VstChain);
			for (const auto& loop : take.Loops)
			{
				if (!loop.Id.empty()) audioLoopIds.insert(loop.Id);
				reservePluginIds(loop.VstChain);
			}
			for (const auto& stream : take.MidiStreams)
			{
				if (!stream.Id.empty()) midiLoopIds.insert(stream.Id);
				if (stream.Rack) reservePluginIds(stream.Rack->Entries);
			}
		}
	}
	const auto assign = [](std::set<std::string>& used, std::string& id, std::string preferred, const char* kind)
	{
		if (!id.empty()) return;
		if (preferred.empty() || preferred.size() > 256u) preferred = kind;
		id = preferred;
		for (std::size_t suffix = 1u; !used.insert(id).second; ++suffix)
			id = std::string(kind) + ":" + std::to_string(suffix);
	};
	for (std::size_t stationIndex = 0u; stationIndex < jam.Stations.size(); ++stationIndex)
	{
		auto& station = jam.Stations[stationIndex];
		assign(stationIds, station.Id, "legacy:station:" + std::to_string(stationIndex), "station");
		for (std::size_t pluginIndex = 0u; pluginIndex < station.VstChain.size(); ++pluginIndex)
			assign(pluginIds, station.VstChain[pluginIndex].Id,
				station.Id + ":vst:" + std::to_string(pluginIndex), "vst");
		for (std::size_t takeIndex = 0u; takeIndex < station.LoopTakes.size(); ++takeIndex)
		{
			auto& take = station.LoopTakes[takeIndex];
			assign(takeIds, take.Id, take.Name.empty() ? station.Id + ":take:" + std::to_string(takeIndex) : take.Name, "take");
			for (std::size_t pluginIndex = 0u; pluginIndex < take.VstChain.size(); ++pluginIndex)
				assign(pluginIds, take.VstChain[pluginIndex].Id,
					take.Id + ":vst:" + std::to_string(pluginIndex), "vst");
			for (std::size_t loopIndex = 0u; loopIndex < take.Loops.size(); ++loopIndex)
			{
				auto& loop = take.Loops[loopIndex];
				assign(audioLoopIds, loop.Id, take.Id + ":loop:" + std::to_string(loopIndex), "loop");
				for (std::size_t pluginIndex = 0u; pluginIndex < loop.VstChain.size(); ++pluginIndex)
					assign(pluginIds, loop.VstChain[pluginIndex].Id,
						loop.Id + ":vst:" + std::to_string(pluginIndex), "vst");
			}
			for (std::size_t streamIndex = 0u; streamIndex < take.MidiStreams.size(); ++streamIndex)
				assign(midiLoopIds, take.MidiStreams[streamIndex].Id,
					take.Id + ":midi:" + std::to_string(streamIndex), "midi");
		}
	}
}

std::optional<std::shared_ptr<Station>> IoSessionLoader::ReconstructStation(StationParams stationParams,
	AudioMixerParams mixerParams, JamFile::Station stationStruct, std::wstring dir,
	std::vector<LoopTake::PreparedMedia>* prepared, LoopTake::RestoredCounts* restored,
	const LoopTake::VstRestorer& restoreVst, const RackRestorer& restoreRack)
{
	LoopTake::RestoredCounts counts;
	if (prepared && prepared->size() != stationStruct.LoopTakes.size())
		return std::nullopt;
	std::cout << "[LOAD] Constructing station " << stationParams.Index << " '" << stationStruct.Name
		<< "' (takes=" << stationStruct.LoopTakes.size() << ", VSTs=" << stationStruct.VstChain.size() << ")." << std::endl;
	stationParams.Name = stationStruct.Name;
	stationParams.Id = stationStruct.Id;
	auto station = std::make_shared<Station>(stationParams, mixerParams);
	// Linked bus indices and remembered gaps are meaningful against the complete
	// saved mixer bank, even when the current device has a narrower DAC.
	const bool hasSavedStereoState = !stationStruct.StereoLinks.empty()
		|| !stationStruct.DisabledAutoLinks.empty()
		|| std::any_of(stationStruct.LoopTakes.begin(), stationStruct.LoopTakes.end(),
			[](const auto& take) { return !take.StereoLinks.empty(); });
	if (hasSavedStereoState)
		station->SetNumBusChannels(static_cast<unsigned int>(stationStruct.BusLevels.size()));
	station->SetRetainedMuted(stationStruct.Muted); // Before any restored take is attached/published.
	station->SetStationPhaseOffsetSamps(stationStruct.StationPhaseOffsetSamps);
	station->SetAllowedMidiChannels(stationStruct.AllowedMidiChannels);
	std::vector<std::string> identities;
	bool rackInactive = stationStruct.VstChain.size() > Station::MaxRackPlugins;
	for (std::size_t index = 0; index < stationStruct.VstChain.size(); ++index)
	{
		auto& entry = stationStruct.VstChain[index];
		// Legacy entries without identity receive a deterministic local identity.
		if (entry.Id.empty()) entry.Id = station->Id() + ":vst:" + std::to_string(index);
		if (!io::NativeMidiSidecar::ValidatePluginIdentity(entry.Id) || std::find(identities.begin(), identities.end(), entry.Id) != identities.end()) rackInactive = true;
		identities.push_back(entry.Id);
	}
	for (const auto& route : stationStruct.MidiChannelRoutes)
	{
		if (route.PluginIds.size() > Station::MaxRackPlugins) rackInactive = true;
		for (const auto& identity : route.PluginIds)
			if (identity.empty() || !io::NativeMidiSidecar::ValidatePluginIdentity(identity)) rackInactive = true;
	}
	station->RestoreSavedRack(stationStruct.VstChain, stationStruct.MidiChannelRoutes, rackInactive);
	// Legacy automation sidecars contain indices only. Give saved processors
	// deterministic IDs before reconstruction, including unavailable Take/Loop
	// slots, so later compaction cannot change the meaning of those bindings.
	for (std::size_t takeIndex = 0u; takeIndex < stationStruct.LoopTakes.size(); ++takeIndex)
	{
		auto& savedTake = stationStruct.LoopTakes[takeIndex];
		if (savedTake.Id.empty()) savedTake.Id = !savedTake.Name.empty() ? savedTake.Name
			: station->Id() + ":take:" + std::to_string(takeIndex);
		for (std::size_t pluginIndex = 0u; pluginIndex < savedTake.VstChain.size(); ++pluginIndex)
			if (savedTake.VstChain[pluginIndex].Id.empty()) savedTake.VstChain[pluginIndex].Id
				= savedTake.Id + ":vst:" + std::to_string(pluginIndex);
		for (std::size_t loopIndex = 0u; loopIndex < savedTake.Loops.size(); ++loopIndex)
			for (std::size_t pluginIndex = 0u; pluginIndex < savedTake.Loops[loopIndex].VstChain.size(); ++pluginIndex)
				if (savedTake.Loops[loopIndex].VstChain[pluginIndex].Id.empty()) savedTake.Loops[loopIndex].VstChain[pluginIndex].Id
					= savedTake.Id + ":loop:" + std::to_string(loopIndex) + ":vst:" + std::to_string(pluginIndex);
	}
	const auto probeModules = [&](const auto& entries) { return station->CanRestoreRackGroup(entries); };
	const auto recoverRackPaths = [&](auto& entries, const std::string& owner,
		bool requireInstrument, const std::string& ingress = {})
	{
		return restoreRack
			&& restoreRack(entries, owner, probeModules, [&](const auto& candidate) {
				return station->CanRestoreRackGroup(candidate, requireInstrument, ingress);
			}, true);
	};
	const bool frozen = FreezeFile::Present(stationStruct.VstChain);
	for (std::size_t index = 0u; !frozen && !rackInactive && index < stationStruct.VstChain.size(); )
	{
		const auto& vstEntry = stationStruct.VstChain[index];
		const auto first = index++;
		if (!vstEntry.GroupId.empty())
		{
			while (index < stationStruct.VstChain.size() && stationStruct.VstChain[index].GroupId == vstEntry.GroupId) ++index;
			const std::vector<JamFile::VstEntry> original(stationStruct.VstChain.begin() + first,
				stationStruct.VstChain.begin() + index);
			auto entries = original;
			const bool restored = restoreRack && restoreRack(entries, stationStruct.Name, probeModules,
				[&](const auto& candidate) { return station->RestoreStationRackGroup(candidate, false); }, false);
			if (!restored && !station->RestoreStationRackGroup(original))
				std::cerr << "[VST][restore] Station '" << stationStruct.Name << "': rack group " << vstEntry.GroupId << " is unavailable." << std::endl;
			else counts.VstPlugins += index - first;
			continue;
		}
		std::cout << "[LOAD] Station '" << stationStruct.Name << "': loading VST " << vstEntry.Path << std::endl;
		const auto load = [&](JamFile::VstEntry entry, bool retain) {
			return station->LoadVstPluginSynchronously(std::move(entry), retain);
		};
		if (!(restoreVst ? restoreVst(vstEntry, stationStruct.Name, load) : load(vstEntry, true)))
		{
			// Restore the station and rig target even when this optional processor is missing.
			std::cout << "[LOAD] Station '" << stationStruct.Name << "': failed VST " << vstEntry.Path
				<< "; continuing without it." << std::endl;
		}
		else ++counts.VstPlugins;
	}

	auto numTakes = (unsigned int)stationStruct.LoopTakes.size();
	utils::Size2d gap = { 4, 4 };
	auto takeHeight = numTakes > 0 ?
		stationParams.Size.Height - ((2 + numTakes - 1) * gap.Height) / numTakes :
		stationParams.Size.Height - (2 * gap.Height);
	takeHeight = takeHeight < 1u ? 1u : takeHeight;
	utils::Size2d takeSize = { stationParams.Size.Width - (2 * gap.Width), takeHeight };
	LoopTakeParams takeParams;
	takeParams.Size = { 80, 80 };
	takeParams.SampleRate = station->GetSampleRate();

	std::map<std::string, std::shared_ptr<LoopTake>> restoredTakes;
	auto takeCount = 0u;
	for (auto takeStruct : stationStruct.LoopTakes)
	{
		takeParams.ModelPosition = { (float)gap.Width, (float)(takeCount * takeHeight + gap.Height), 0.0 };
		// Legacy descriptors without identity receive one during import. Keep
		// the display name separate from job deduplication/group identity.
		// Legacy JAM manifests stored take identity in Name. Retain it so trigger
		// histories and source references survive migration to the explicit Id.
		takeParams.Id = !takeStruct.Id.empty() ? takeStruct.Id :
			!takeStruct.Name.empty() ? takeStruct.Name : utils::GetGuid();
		std::vector<unsigned> emitted;
		auto* takeMedia = prepared ? &(*prepared)[takeCount] : nullptr;
		LoopTake::RestoredCounts takeCounts;
		auto take = LoopTake::FromFile(takeParams, takeStruct, dir, takeMedia, &takeCounts, restoreVst, &emitted);
		counts.AudioLoops += takeCounts.AudioLoops;
		counts.MidiStreams += takeCounts.MidiStreams;
		counts.VstPlugins += takeCounts.VstPlugins;
		if (!take && takeMedia)
		{
			takeMedia->AudioRecovered.clear();
			takeMedia->MidiRecovered.clear();
		}

		if (take.has_value())
		{
			if (!restoredTakes.emplace(takeParams.Id, *take).second) return std::nullopt;
			if (restoreRack)
			{
				// Only recover racks of MIDI streams that survived material restoration.
				const auto restoredRacks = take.value()->MidiStreamRacks();
				for (auto rack : restoredRacks)
					if (!FreezeFile::Present(rack.Configuration.Entries)
						&& recoverRackPaths(rack.Configuration.Entries, stationStruct.Name + " / " + takeStruct.Name,
						true, rack.Configuration.IngressPluginId))
						take.value()->SetMidiStreamRack(std::move(rack), [] { return true; });
			}
			// AddTake installs default routes. Restore rows and links using the same
			// original-to-surviving slot mapping after both direct and prepared loads.
			station->AddTake(take.value());
			const auto missing = (std::numeric_limits<unsigned>::max)();
			auto compactLinks = takeStruct.StereoLinks;
			for (auto& link : compactLinks)
			{
				if (link.Left + 1u >= emitted.size()
					|| emitted[link.Left] == missing
					|| emitted[link.Left + 1u] != emitted[link.Left] + 1u)
				{
					const bool leftRestored = link.Left < emitted.size() && emitted[link.Left] != missing;
					const bool rightRestored = link.Left + 1u < emitted.size() && emitted[link.Left + 1u] != missing;
					if (leftRestored || rightRestored)
						std::cout << "Load: skipped Loop left one side of a stereo pair mono in take "
							<< takeStruct.Name << std::endl;
					link.Left = missing;
					continue;
				}
				link.Left = emitted[link.Left];
			}
			std::erase_if(compactLinks, [](const auto& link) {
				return link.Left == missing;
			});
			if (takeStruct.HasAudioRoutes)
			{
				const auto emittedCount = static_cast<std::size_t>(std::count_if(emitted.begin(), emitted.end(),
					[missing](unsigned value) { return value != missing; }));
				std::vector<std::vector<unsigned long>> compactRoutes(emittedCount);
				for (std::size_t savedIndex = 0u; savedIndex < emitted.size(); ++savedIndex)
					if (emitted[savedIndex] != missing
						&& savedIndex < takeStruct.AudioRoutes.size())
						compactRoutes[emitted[savedIndex]] = takeStruct.AudioRoutes[savedIndex];
				if (!take.value()->RestoreAudioRoutes(compactRoutes))
				{
					std::cout << "Load: invalid audio routes in take " << takeStruct.Name << std::endl;
					return std::nullopt;
				}
			}
			if (!take.value()->RestoreStereoLinks(std::move(compactLinks)))
			{
				std::cout << "Load: invalid stereo links in take " << takeStruct.Name << std::endl;
				return std::nullopt;
			}
		}

		takeCount++;
	}
	// Overdub endpoints belong to the same Station. History may be absent on this Rig.
	for (const auto& saved : stationStruct.LoopTakes)
	{
		if (saved.ReplacementSourceTakeId.empty()) continue;
		const auto source = restoredTakes.find(saved.ReplacementSourceTakeId);
		const auto replacement = restoredTakes.find(saved.Id);
		if (source == restoredTakes.end() || replacement == restoredTakes.end() || source == replacement)
		{
			std::cout << "[LOAD] Warning: skipped replacement '" << saved.Id
				<< "' for source '" << saved.ReplacementSourceTakeId << "'." << std::endl;
			continue;
		}
		replacement->second->AcquireReplacementSourceMute(source->second);
	}
	// Every acquisition re-arms suppression, so restore auditions after the last claim.
	for (const auto& saved : stationStruct.LoopTakes)
	{
		const auto take = restoredTakes.find(saved.Id);
		if (take != restoredTakes.end()) take->second->RestoreMuteAfterClaims(saved);
	}
	if (frozen)
	{
		auto rack = FreezeFile::Read(stationStruct.VstChain, stationStruct.Id, dir, FreezeFile::Children(stationStruct),
			station->GetSampleRate(), FreezeFile::Children(stationStruct, true));
		if (!rack || rackInactive) return std::nullopt;
		const auto pass = rack->Freeze().Current();
		const auto& layout = pass->Audio.Layout;
		if (!layout.Bus || layout.TakeIndex >= stationStruct.LoopTakes.size()) return std::nullopt;
		if (!FreezeFile::ValidAnchor(layout, stationStruct.LoopTakes[layout.TakeIndex])
			|| station->GetLoopTakeSnapshot().size() != stationStruct.LoopTakes.size()) pass->Incomplete = true;
		station->RestoreFrozen(stationStruct.VstChain, std::move(rack));
		counts.VstPlugins += stationStruct.VstChain.size();
	}
	if (hasSavedStereoState && !stationStruct.HasAudioRoutes)
		station->SetNumDacChannels(station->NumBusChannels());
	station->FxSend.SeedAfterDrain(stationStruct.FxSend);
	if (stationStruct.HasAudioRoutes && !station->RestoreAudioRoutes(stationStruct.AudioRoutes))
	{
		std::cout << "Load: invalid audio routes in station " << stationStruct.Name << std::endl;
		return std::nullopt;
	}
	if (!station->RestoreMixerLevels(stationStruct.MasterLevel, stationStruct.BusLevels))
		return std::nullopt;
	if (!station->RestoreStereoLinks(stationStruct.StereoLinks, stationStruct.DisabledAutoLinks))
	{
		std::cout << "Load: invalid stereo links in Station " << stationStruct.Name << std::endl;
		return std::nullopt;
	}
	// Skipping the last sidecar of a take must not reorder its surviving siblings.
	std::erase_if(stationStruct.TakeDisplayOrder, [&](const auto& id) { return !restoredTakes.contains(id); });
	station->RestoreTakeDisplayOrder(stationStruct.TakeDisplayOrder);
	// Empty stations are valid saved state: a station may contain its VST chain,
	// routing configuration, or simply be ready for a new take. Only malformed
	// station data should prevent the station from being reconstructed.
	for (const auto& take : station->GetLoopTakes())
	{
		if (!take)
			continue;
		const auto savedTake = std::find_if(stationStruct.LoopTakes.begin(), stationStruct.LoopTakes.end(),
			[&](const auto& saved) { return saved.Id == take->Id(); });

		for (const auto& stream : take->GetMidiLoopSnapshot())
		{
			for (std::size_t laneIndex = 0u; laneIndex < midi::MidiLoop::MaxAutomationLanes; ++laneIndex)
			{
				auto& mapping = stream->GetLane(laneIndex).Mapping;
				if (!mapping.IsActive()) continue;
				auto& savedTarget = mapping.SavedTarget;
				if (savedTarget.Scope == "returnA" || savedTarget.Scope == "master" || savedTarget.Scope == "stationSend" ||
					savedTarget.Scope == "takeSend" || savedTarget.Scope == "loopSend" || savedTarget.Scope == "trim") continue;
				// Migrate old station indices through the saved chain even if the rack
				// is inactive/missing: compaction must never redirect this lane later.
				if (savedTarget.PluginId.empty() && savedTarget.Scope == "station"
					&& savedTarget.PluginIndex < stationStruct.VstChain.size())
					savedTarget.PluginId = stationStruct.VstChain[savedTarget.PluginIndex].Id;
				if (savedTarget.PluginId.empty() && savedTake != stationStruct.LoopTakes.end())
				{
					if (savedTarget.Scope == "take" && savedTarget.PluginIndex < savedTake->VstChain.size())
						savedTarget.PluginId = savedTake->VstChain[savedTarget.PluginIndex].Id;
					else if (savedTarget.Scope == "loop" && savedTarget.LoopIndex < savedTake->Loops.size()
						&& savedTarget.PluginIndex < savedTake->Loops[savedTarget.LoopIndex].VstChain.size())
						savedTarget.PluginId = savedTake->Loops[savedTarget.LoopIndex].VstChain[savedTarget.PluginIndex].Id;
				}

				// Keep raw malformed rack metadata, scope/index and curve, but migrate
				// its legacy positional target to an explicit valid unavailable ID.
				if (savedTarget.PluginId.empty() || !io::NativeMidiSidecar::ValidatePluginIdentity(savedTarget.PluginId))
					savedTarget.PluginId = "unavailable:" + utils::GetGuid();
				std::shared_ptr<vst::IVstPlugin> plugin;
				if (savedTarget.Scope == "station")
					plugin = station->GetVstPlugin(savedTarget.PluginIndex);
				else if (savedTarget.Scope == "take")
					plugin = take->GetVstPlugin(savedTarget.PluginIndex);
				else if (savedTarget.Scope == "loop")
				{
					const auto loopIndex = savedTarget.LoopIndex;
					if (prepared)
					{
						if (savedTake != stationStruct.LoopTakes.end() && loopIndex < savedTake->Loops.size())
							if (const auto loop = take->FindStagedAudioLoopById(savedTake->Loops[loopIndex].Id))
								plugin = loop->GetVstPlugin(savedTarget.PluginIndex);
					}
					else
					{
						const auto& loops = take->GetLoops();
						if (loopIndex < loops.size() && loops[loopIndex])
							plugin = loops[loopIndex]->GetVstPlugin(savedTarget.PluginIndex);
					}
				}

				if (plugin && !savedTarget.PluginId.empty() && plugin->StateId() != savedTarget.PluginId) plugin.reset();
				if (!plugin || !stream->BindAutomationLaneTarget(laneIndex, plugin.get(), plugin->StateId()))
				{
					std::cout << "[LOAD] Station '" << stationStruct.Name
						<< "': retaining unavailable automation target." << std::endl;
				}
			}
		}
	}
	// Publish the completed pointer bindings as one immutable dispatch list before
	// this startup-built station is made visible to audio.
	station->RebuildAutomationDispatch();

	// Validate the complete pending take hierarchy before Scene admits audio.
	station->RefreshRackLatency();
	if (stationStruct.RackTemplate)
		recoverRackPaths(*stationStruct.RackTemplate, stationStruct.Name, false);
	if (stationStruct.ActiveRack)
		recoverRackPaths(stationStruct.ActiveRack->Entries, stationStruct.Name, false);
	for (auto& group : stationStruct.LiveTakeRacks)
		recoverRackPaths(group.Entries, stationStruct.Name, true);
	for (auto& group : stationStruct.LiveLoopRacks)
		recoverRackPaths(group.Entries, stationStruct.Name, true);
	station->RestoreRackTemplates(std::move(stationStruct.RackTemplate), std::move(stationStruct.LiveTakeRacks),
		std::move(stationStruct.LiveLoopRacks), stationStruct.RackMode, std::move(stationStruct.ActiveRack),
		stationStruct.AdoptLegacyRack, std::move(stationStruct.SharedTemplateRoutes));
	std::cout << "[LOAD] Constructed station '" << stationStruct.Name << "'." << std::endl;

	if (restored) *restored = counts;
	return station;
}

bool IoSessionLoader::VstRecovery::TryRestore(AssetIssue issue, const AssetResolver& resolve,
	const std::function<bool(const std::filesystem::path&)>& attempt)
{
	const auto filename = std::filesystem::path(utils::DecodeUtf8(issue.Name)).filename();
	for (auto it = _directories.rbegin(); it != _directories.rend(); ++it)
	{
		if (!attempt(*it / filename)) continue;
		std::rotate(it.base() - 1, it.base(), _directories.end());
		return true;
	}
	while (const auto located = resolve(issue))
	{
		const std::filesystem::path path(*located);
		if (attempt(path))
		{
			const auto parent = path.parent_path();
			std::erase(_directories, parent);
			_directories.push_back(parent);
			return true;
		}
		issue.Reason = "The selected VST could not open or restore the saved plugin state.";
	}
	return false;
}

IoSessionLoader::ReconstructedSession IoSessionLoader::Reconstruct(const JamFile& jam,
	const RigFile& rig, const std::wstring& directory, PreparedMedia* prepared, const AssetResolver& resolve,
	unsigned int runtimeSampleRate)
{
	ReconstructedSession result;
	if (prepared && prepared->Stations.size() != jam.Stations.size())
		return result;
	auto media = prepared ? std::exchange(*prepared, PreparedMedia{}) : PreparedMedia{};
	VstRecovery vstRecovery;
	LoopTake::VstRestorer restoreVst;
	RackRestorer restoreRack;
	const auto extension = [](const std::filesystem::path& path) {
		auto ext = path.extension().wstring();
		std::ranges::transform(ext, ext.begin(), [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
		return ext;
	};
	const auto missingModule = [&](const JamFile::VstEntry& entry) {
		const auto original = std::filesystem::path(utils::DecodeUtf8(entry.Path));
		const auto expected = extension(original);
		std::error_code error;
		return (expected == L".dll" || expected == L".vst3") && !std::filesystem::exists(original, error) && !error;
	};
	if (resolve)
	{
		restoreVst = [&](const auto& saved, const auto& owner, const auto& load)
		{
			const auto original = std::filesystem::path(utils::DecodeUtf8(saved.Path));
			const auto expected = extension(original);
			if (!missingModule(saved)) return load(saved, true);

			const auto attempt = [&](const std::filesystem::path& path) {
				std::error_code error;
				if (extension(path) != expected || !std::filesystem::exists(path, error)) return false;
				auto entry = saved;
				entry.Path = utils::EncodeUtf8(path.wstring());
				if (!load(std::move(entry), false)) return false;
				++result.Recovered.VstPlugins;
				return true;
			};
			if (vstRecovery.TryRestore({AssetKind::Vst, owner, saved.Path, "The original VST module is missing."},
				resolve, attempt)) return true;
			return load(saved, true);
		};
		restoreRack = [&](auto& entries, const auto& owner, const auto& probe, const auto& finish, bool deferred)
		{
			std::vector<std::size_t> missing;
			for (std::size_t index = 0u; index < entries.size(); ++index)
				if (missingModule(entries[index])) missing.push_back(index);
			if (missing.empty()) return false;

			// An installed member can make the rack unavailable regardless of the selected replacement.
			auto installed = entries;
			std::erase_if(installed, missingModule);
			if (!installed.empty() && !probe(installed))
			{
				if (deferred) result.Skipped.VstPlugins += entries.size();
				return false;
			}

			auto candidate = entries;
			auto priorRecovery = vstRecovery;
			const auto priorCount = result.Recovered.VstPlugins;
			for (const auto index : missing)
			{
				const auto attempt = [&](JamFile::VstEntry located, bool retain) {
					if (retain) return false;
					candidate[index] = std::move(located);
					if (index == missing.back()) return finish(candidate);
					return probe(std::vector<JamFile::VstEntry>{candidate[index]});
				};
				if (restoreVst(entries[index], owner + " (Skip leaves this rack unavailable)", attempt)) continue;
				vstRecovery = std::move(priorRecovery);
				result.Recovered.VstPlugins = priorCount;
				if (deferred) result.Skipped.VstPlugins += entries.size();
				return false;
			}
			entries = std::move(candidate);
			return true;
		};
	}
	JamFile restoredJam = jam;
	AssignMissingIdentities(restoredJam);
	result.HudAudioInputCount = std::max(1u, rig.User.Audio.NumChannelsIn);
	for (const auto& triggerCfg : rig.Triggers)
	{
		for (const auto& input : triggerCfg.CaptureInputs.Audio)
			result.HudAudioInputCount = std::max(result.HudAudioInputCount, input.Channel + 1u);
	}

	result.HudMidiInputs.reserve(rig.User.Midi.Devices.size());
	for (const auto& device : rig.User.Midi.Devices)
	{
		if (device.Enabled && !device.Id.empty())
			result.HudMidiInputs.push_back(device.Id);
	}

	result.TriggerParameters.DebounceMs = rig.User.Trigger.DebounceMs;

	StationParams stationParams;
	// Freeze validates the clock while constructing racks, before Scene attaches
	// the Station. Prefer the actual device rate over the Rig's requested rate.
	const auto rate = runtimeSampleRate ? runtimeSampleRate : rig.User.Audio.SampleRate;
	if (rate) stationParams.SampleRate = static_cast<float>(rate);
	stationParams.Index = 0;
	stationParams.Position = { 20, 20 };
	stationParams.ModelPosition = { -50, -20 };
	stationParams.Size = { 136, 300 };
	stationParams.FadeSamps = rig.User.Loop.FadeSamps > constants::MaxLoopFadeSamps ?
		constants::MaxLoopFadeSamps :
		rig.User.Loop.FadeSamps;

	MergeMixBehaviourParams mergeParams;
	AudioMixerParams mixerParams = Station::GetMixerParams(stationParams.Size, mergeParams);
	result.Stations.reserve(restoredJam.Stations.size());
	result.StationDescriptors.reserve(restoredJam.Stations.size());

	size_t stationDescriptorIndex = 0u;
	for (const auto& stationStruct : restoredJam.Stations)
	{
		auto* stationMedia = prepared ? &media.Stations[stationDescriptorIndex] : nullptr;
		LoopTake::RestoredCounts counts;
		const auto priorVstCount = result.Recovered.VstPlugins;
		const auto priorVstSkips = result.Skipped.VstPlugins;
		const auto priorRecovery = vstRecovery;
		auto station = ReconstructStation(stationParams, mixerParams, stationStruct, directory, stationMedia, &counts,
			restoreVst, restoreRack);
		if (!station)
		{
			result.Recovered.VstPlugins = priorVstCount;
			result.Skipped.VstPlugins = priorVstSkips;
			vstRecovery = priorRecovery;
		}
		result.Skipped.VstPlugins += stationStruct.VstChain.size();
		for (const auto& take : stationStruct.LoopTakes)
		{
			result.Skipped.AudioLoops += take.Loops.size();
			result.Skipped.MidiStreams += take.MidiStreams.size();
			result.Skipped.VstPlugins += take.VstChain.size();
			for (const auto& loop : take.Loops) result.Skipped.VstPlugins += loop.VstChain.size();
			if (restoreRack)
				for (const auto& stream : take.MidiStreams)
					if (stream.Rack) result.Skipped.VstPlugins += stream.Rack->Entries.size();
		}
		result.Skipped.AudioLoops -= counts.AudioLoops;
		result.Skipped.MidiStreams -= counts.MidiStreams;
		result.Skipped.VstPlugins -= counts.VstPlugins;
		if (station.has_value())
		{
			if (stationMedia)
				for (const auto& take : *stationMedia)
				{
					result.Recovered.AudioLoops += std::ranges::count(take.AudioRecovered, true);
					result.Recovered.MidiStreams += std::ranges::count(take.MidiRecovered, true);
				}
			if (restoreRack)
				for (const auto& take : station.value()->GetLoopTakes())
					for (const auto& rack : take->MidiStreamRacks())
					{
						result.Skipped.VstPlugins -= rack.Configuration.Entries.size();
						if (!rack.Chain && std::ranges::none_of(rack.Configuration.Entries, missingModule))
							++result.Recovered.PendingMidiRacks;
					}

			result.Stations.push_back(station.value());
			result.StationDescriptors.push_back(stationStruct);
			result.HasFrozenRacks |= FreezeFile::Present(stationStruct.VstChain);
			for (const auto& take : stationStruct.LoopTakes)
			{
				result.HasFrozenRacks |= FreezeFile::Present(take.VstChain);
				for (const auto& loop : take.Loops)
					result.HasFrozenRacks |= FreezeFile::Present(loop.VstChain);
				for (const auto& stream : take.MidiStreams)
					result.HasFrozenRacks |= stream.Rack && FreezeFile::Present(stream.Rack->Entries);
			}
			stationParams.Index++;
			stationParams.Position += { 600, 0 };
			stationParams.ModelPosition += { 600, 0 };
		}
		else
		{
			if (!stationStruct.StereoLinks.empty() || !stationStruct.DisabledAutoLinks.empty() ||
				std::ranges::any_of(stationStruct.LoopTakes, [](const auto& take) { return !take.StereoLinks.empty(); }))
			{
				result.FatalError = true;
				result.Stations.clear();
				result.StationDescriptors.clear();
				std::cout << "[LOAD] Explicit Station stereo state could not be restored; rejecting session." << std::endl;
				return result;
			}
			std::cout << "[LOAD] Station descriptor " << stationDescriptorIndex << " '" << stationStruct.Name
				<< "' was not constructed; continuing with the remaining stations." << std::endl;
		}
		stationDescriptorIndex++;
	}
	std::cout << "[LOAD] Constructed " << result.Stations.size() << " of " << restoredJam.Stations.size()
		<< " station descriptor(s)." << std::endl;
	if (jam.TransportInitialised && jam.Version == JamFile::VERSION_V && jam.MasterLengthSamps != 0ul)
		result.SavedMaster = MasterPosition{ jam.MasterLengthSamps, jam.AbsoluteSamplePos };
	return result;
}

void IoSessionLoader::RestoreTriggerHistories(const std::vector<JamFile::TriggerHistory>& histories,
	const RigSnapshot& initialRig, const std::vector<std::shared_ptr<Station>>& stations)
{
	// History refers to take identity in the saved session, even when the rig
	// has since selected a different station. Never guess an unavailable owner.
	const auto resolve = [&stations](const std::string& id)
		-> std::pair<std::shared_ptr<Station>, std::shared_ptr<LoopTake>> {
		if (id.empty()) return {};
		std::pair<std::shared_ptr<Station>, std::shared_ptr<LoopTake>> match;
		for (const auto& station : stations)
			for (const auto& take : station->GetLoopTakeSnapshot())
				if (take && take->Id() == id)
				{
					if (match.second)
					{
						std::cout << "[LOAD] Warning: ambiguous history take '" << id << "'." << std::endl;
						return {};
					}
					match = {station, take};
				}
		if (!match.second) std::cout << "[LOAD] Warning: unavailable history take '" << id << "'." << std::endl;
		return match;
	};
	for (const auto& runtime : initialRig.Triggers)
	{
		if (!runtime.Instance)
			continue;
		auto saved = std::find_if(histories.begin(), histories.end(),
			[&runtime](const io::JamFile::TriggerHistory& history) { return history.TriggerId == runtime.Id; });
		if (saved == histories.end())
			continue;
		std::vector<TriggerTake> takes;
		std::vector<std::pair<std::shared_ptr<base::TriggerPunchTarget>,
			std::shared_ptr<base::TriggerPunchTarget>>> pins;
		takes.reserve(saved->Takes.size());
		for (const auto& take : saved->Takes)
		{
			const auto source = resolve(take.SourceTakeId);
			const auto target = resolve(take.TargetTakeId);
			takes.push_back({ static_cast<decltype(TriggerTake{}.SourceType)>(take.SourceType), take.SourceTakeId, take.TargetTakeId, target.first });
			pins.emplace_back(source.second, target.second);
		}
		runtime.Instance->RestoreTakes(std::move(takes), std::move(pins));
	}
}
