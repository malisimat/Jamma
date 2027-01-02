#include "ProjectCapture.h"
#include "FreezeFile.h"
#include "../engine/FreezeOperation.h"
#include "VstSaveState.h"
#include "../audio/StereoLinks.h"
#include "../midi/MidiChannelList.h"
#include "../vst/Vst2Plugin.h"
#include "../vst/Vst3Plugin.h"
#include "../utils/StringUtils.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

using namespace io;

class ProjectMaterial
{
	using Channel = ProjectSnapshot::Channel;
	using Saved = IoSessionExporter::VstSaveState;
	const Saved& _saved;
	ProjectSnapshot& _project;

	static std::uint32_t Vst3Id(const std::string& cid)
	{
		// REAPER hashes the Windows TUID bytes, whereas the project also
		// carries the canonical, printable component ID.
		if (cid.size() != 32) return 0;
		std::uint32_t hash = 2166136261u;
		for (unsigned index : {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15})
			hash = (hash ^ static_cast<std::uint32_t>(std::stoul(cid.substr(index * 2, 2), nullptr, 16))) * 16777619u;
		return hash & 0x7fffffff;
	}

	// The project stays editable. Do not wake racks or change Jamma playback.
	void NoteFrozenRack(const Channel& channel, const std::shared_ptr<vst::VstChain>& rack)
	{
		if (rack && rack->Freeze().Frozen())
			_project.Omissions.push_back(channel.Name +
				" uses Freeze. REAPER will use the original sources and available plug-ins without the frozen audio.");
	}

	void Plugin(Channel& channel, const std::shared_ptr<vst::IVstPlugin>& plugin, const std::filesystem::path& path,
		std::uint16_t channels = midi::AllMidiChannelMask, const std::string& group = {})
	{
		const auto module = utils::EncodeUtf8(path.filename().wstring());
		const bool instrument = plugin && plugin->Role() == vst::RenderRole::Instrument;
		// A restored Freeze slot is loaded for routing even if its module is missing.
		// Keep the slot as the state key, but obtain the VST ID from the real processor.
		const auto original = FreezeFile::OriginalPlugin(plugin.get());
		if (!original && instrument)
		{
			_project.Omissions.push_back(channel.Name + " is missing instrument " + module + ". Exported MIDI may be silent.");
			return;
		}
		if (!original || !plugin->IsLoaded() || !plugin->AudioEnabled()
			|| (instrument ? !plugin->MidiEnabled() : plugin->HostedChannelCount() > 2))
		{
			_project.Omissions.push_back(channel.Name + " cannot map " + module + " (dry audio, MIDI may need an instrument)");
			return;
		}
		auto& effect = channel.Effects.emplace_back();
		effect.Name = plugin->Name();
		effect.Module = module;
		effect.Bypass = plugin->IsBypassed();
		effect.Instrument = instrument;
		effect.GroupId = group;
		effect.MidiChannels = channels;
		if (instrument) effect.OutputChannels = std::clamp(plugin->HostedChannelCount(), 2u, 64u);
		effect.State = _saved.States.at(plugin.get());
		if (const auto v2 = dynamic_cast<const vst::Vst2Plugin*>(original)) effect.UniqueId = v2->UniqueId();
		if (const auto v3 = dynamic_cast<const vst::Vst3Plugin*>(original))
		{
			effect.ClassId = v3->ComponentId();
			effect.UniqueId = Vst3Id(effect.ClassId);
		}
	}

	void Rack(Channel& channel, const auto& owner)
	{
		const auto allowed = midi::MidiChannelList(owner.AllowedMidiChannels()).Mask;
		const auto& routes = owner.MidiChannelRoutes();
		Saved::ForEachRackSlot(owner, [&](std::size_t, const auto& slot) {
			// Station groups only receive explicit routes. Ordinary slots also
			// receive allowed channels with no specific destination.
			std::uint16_t mask = 0;
			for (unsigned i = 0; i < routes.size(); ++i)
			{
				const auto& ids = routes[i].PluginIds;
				if (ids.empty() ? slot.GroupId.empty() : std::ranges::contains(ids, slot.Identity))
					mask |= static_cast<std::uint16_t>(1u << i);
			}
			Plugin(channel, slot.Plugin, slot.Path, mask & allowed, slot.GroupId);
		}, SIZE_MAX); // MSVC v145 hits C1001 when instantiating the default argument here.
	}

	void Bus(Channel& channel, const auto& owner, const audio::StereoRows& routes)
	{
		channel.Gain = owner.MasterLevelForExport();
		const auto levels = owner.BusLevelsForExport();
		channel.Width = static_cast<unsigned int>(std::max(routes.size(), levels.size()));
		for (unsigned i = 0; i < channel.Width; ++i)
		{
			const auto gain = i < levels.size() ? levels[i] : 1;
			if (i >= routes.size() || routes[i].empty()) channel.Sends.push_back({i, UINT_MAX, gain});
			else for (auto destination : routes[i])
				channel.Sends.push_back({i, static_cast<unsigned>(destination), gain});
		}
	}

	void Audio(ProjectSnapshot::Take& target, const engine::Loop& loop)
	{
		if (!loop.CanUseAsTimingReference() || loop.AppliedPlaybackOffsetSamps() != loop.TotalPlaybackOffsetSamps())
			throw std::runtime_error("Wait for audio recording and phase changes to finish");
		auto& leaf = target.Leaves.emplace_back();
		leaf.Name = "Audio " + std::to_string(target.Leaves.size()) + " " + loop.Id();
		leaf.Muted = loop.IsUserOrSourceMuted();
		leaf.Length = loop.LoopLength();
		leaf.Phase = loop.FractionalBodyPlayIndex() - loop.AppliedPlaybackOffsetSamps();
		leaf.Samples = loop.ExportCrossfadedSamplesQuiescent();
		leaf.Gain = loop.Mixer()->UnmutedLevel();
		const auto params = loop.Mixer()->GetBehaviourParams();
		if (const auto pan = std::get_if<audio::PanMixBehaviourParams>(&params))
		{
			for (unsigned n = 0; n < pan->ChannelLevels.size(); ++n)
				leaf.Sends.push_back({0, n, pan->ChannelLevels[n]});
		}
		else for (auto channel : loop.Mixer()->RoutedOutputs()) leaf.Sends.push_back({0, channel});
		if (loop.SpectralEdit() || loop.SpectralPlayback())
			_project.Omissions.push_back(leaf.Name + " uses the original audio without spectral edits");
		NoteFrozenRack(leaf, loop.PreparedVstChain());
		Rack(leaf, loop);
	}

	static bool JoinStereo(ProjectSnapshot::Take& target, const audio::StereoLink& link)
	{
		auto& left = target.Leaves[target.Leaves.size() - 2];
		auto& right = target.Leaves.back();
		if (left.Length != right.Length || left.Phase != right.Phase || left.Muted != right.Muted ||
			!left.Effects.empty() || !right.Effects.empty() || link.Left + 1 >= (std::min)(target.Width, 128u) ||
			!audio::StereoLayout::ValidLevels({{0, link.Balance}}, {left.Gain, right.Gain})) return false;

		// Pan mixers also list silent destinations. Keep only the two local wires.
		const auto laneGain = [](const auto& leaf, unsigned lane) {
			double gain = 0;
			for (const auto& send : leaf.Sends)
			{
				if (!send.Gain) continue;
				if (gain || send.Destination != lane || !std::isfinite(send.Gain) || send.Gain < 0) return 0.0;
				gain = send.Gain;
			}
			return gain;
		};
		const auto l = laneGain(left, link.Left), r = laneGain(right, link.Left + 1);
		if (!l || l != r) return false;
		left.Name = "Stereo " + std::to_string(link.Left + 1) + "/" + std::to_string(link.Left + 2);
		left.Gain = (std::max)(left.Gain, right.Gain);
		left.Balance = link.Balance;
		left.Sends = {{0, link.Left, l}};
		left.RightSamples = std::move(right.Samples);
		target.Leaves.pop_back();
		return true;
	}

	void Midi(ProjectSnapshot::Take& target, const engine::LoopTake& take, const std::shared_ptr<midi::MidiLoop>& stream)
	{
		if (!stream || !stream->LoopLengthSamps()) throw std::runtime_error("MIDI source length is unavailable");
		auto events = stream->ProjectPlaybackEvents();
		for (std::size_t i = 0; i < midi::MidiLoop::MaxAutomationLanes; ++i)
		{
			const auto points = stream->GetLane(i).PublishedPoints.load();
			if (points && points->PointCount)
			{
				_project.Omissions.push_back("MIDI " + stream->Id() + " parameter automation will be omitted");
				break;
			}
		}
		// Recording allocates a stream for each armed device/channel pair.
		// Only played events count, before the RPP writer adds its end marker.
		if (events.empty()) return;
		auto& leaf = target.Leaves.emplace_back();
		leaf.Midi = true;
		leaf.Name = "MIDI " + std::to_string(events.front().Channel() + 1) + " " + stream->Id();
		leaf.Length = stream->LoopLengthSamps();
		leaf.Phase = take.MidiPhaseAfterReadersStopped(leaf.Length);
		leaf.Events = std::move(events);
		for (const auto& rack : take.MidiStreamRacks())
			if (rack.Stream == stream)
			{
				NoteFrozenRack(leaf, rack.Chain);
				for (std::size_t i = 0; i < rack.Configuration.Entries.size(); ++i)
					Plugin(leaf, rack.Chain ? rack.Chain->GetPlugin(i) : nullptr,
						utils::DecodeUtf8(rack.Configuration.Entries[i].Path));
			}
	}

public:
	ProjectMaterial(const Saved& saved, ProjectSnapshot& project) : _saved(saved), _project(project) {}

	void Add(const engine::Station& station)
	{
		if (station.PendingProjectChanges()) throw std::runtime_error("Wait for Station changes to finish");
		ProjectSnapshot::Station output;
		output.Name = station.Name();
		output.Muted = station.RetainedMuted();
		unsigned int takeNumber = 0;
		for (const auto& take : station.GetLoopTakes())
		{
			++takeNumber;
			if (!take || take->IsCaptureCancelled()) continue;
			if (take->HasPendingTriggerCapture()) throw std::runtime_error("Finish recording before exporting");
			if (!take->HasCompletedTimingMaterial()) continue;
			if (const auto pending = take->PendingProjectChangeAfterReadersStopped(); !pending.empty())
				throw std::runtime_error("Wait for " + std::string(pending) + " on " + output.Name
					+ " take " + std::to_string(takeNumber));
			auto& target = output.Takes.emplace_back();
			target.Name = "Take " + std::to_string(output.Takes.size()) + " " + take->Id();
			target.Muted = take->IsUserOrSourceMuted();
			target.RecordingRate = take->RecordingPlaybackRate();
			Bus(target, *take, take->PlaybackRoutesForExport());
			const auto& loops = take->GetLoops();
			const auto& links = take->GetStereoLinks();
			for (size_t i = 0; i < loops.size(); ++i)
			{
				if (!loops[i] || !loops[i]->LoopLength()) continue;
				const auto omissions = _project.Omissions.size();
				Audio(target, *loops[i]);
				// Link indices refer to the original slots, before empty loops are skipped.
				const auto link = std::ranges::find(links, i, &audio::StereoLink::Left);
				if (link == links.end() || i + 1 >= loops.size() || !loops[i + 1] || !loops[i + 1]->LoopLength()) continue;
				++i;
				Audio(target, *loops[i]);
				// An omitted rack or spectral edit belongs to its original mono item.
				if (omissions != _project.Omissions.size() || !JoinStereo(target, *link))
					_project.Warnings.push_back(target.Name + " keeps linked loops " + std::to_string(i) + "/"
						+ std::to_string(i + 1) + " as separate mono items");
			}
			for (const auto& stream : take->GetMidiLoops()) Midi(target, *take, stream);
			if (target.Leaves.empty()) output.Takes.pop_back();
			else
			{
				NoteFrozenRack(target, take->PreparedVstChain());
				Rack(target, *take);
			}
		}
		if (output.Takes.empty()) return;
		Bus(output, station, station.SnapshotAudioRoutesForExport());
		NoteFrozenRack(output, engine::FreezeOperation::StationChain(station));
		Rack(output, station);
		if (station.RackInactive() || station.RackLatencySuspended())
		{
			output.Effects.clear();
			_project.Omissions.push_back(output.Name + " has an unavailable Station rack");
		}
		const auto instruments = [](const Channel& owner) {
			std::uint16_t mask = 0;
			for (const auto& fx : owner.Effects)
				if (fx.Instrument && !fx.Bypass) mask |= fx.MidiChannels;
			return mask;
		};
		const auto stationChannels = instruments(output);
		for (const auto& take : output.Takes)
		{
			const auto takeChannels = stationChannels | instruments(take);
			for (const auto& leaf : take.Leaves)
			{
				if (!leaf.Midi) continue;
				const auto channels = takeChannels | instruments(leaf);
				if (std::ranges::any_of(leaf.Events, [channels](const auto& ev) { return !(channels & (1u << ev.Channel())); }))
					_project.Omissions.push_back(leaf.Name + " needs an instrument in REAPER to sound");
			}
		}
		_project.Stations.push_back(std::move(output));
	}
};

ProjectSnapshot ProjectCapture::Capture(const std::vector<std::shared_ptr<engine::Station>>& stations,
	std::mutex& sceneMutex, const engine::Quantiser& quantiser, const audio::AudioHost& host,
	unsigned int frequency, const std::function<bool()>& busyLocked)
{
	const auto saved = IoSessionExporter::CaptureVstStateOnUiThread(stations, sceneMutex, true);
	if (!saved) throw std::runtime_error("A playback rack is busy. Retry export after edits finish.");
	ProjectSnapshot project;
	std::scoped_lock lock(sceneMutex);
	using Saved = IoSessionExporter::VstSaveState;
	if (busyLocked() || Saved::HasPendingRackWork(stations) || saved->Racks != Saved::Topology(stations, true))
		throw std::runtime_error("Session or rack changed while reading plug-ins. Retry export.");
	const auto clock = quantiser.Clock();
	const auto rate = host.ObservePlaybackRate();
	if (!clock || !rate || !host.LocalTimingSettledAfterReadersStopped() || quantiser.LocalMasterTimingPending())
		throw std::runtime_error("Select Stay local and wait for playback rate and phase to settle");
	const auto position = clock->LocalMusicalPosition(frequency);
	if (!position.IsValid) throw std::runtime_error("Choose a local master with a usable beat count before exporting");
	project.SampleRate = frequency;
	project.Rate = rate->Applied;
	project.MasterLength = clock->SeedSourceLength();
	project.MasterRecordingRate = clock->MasterRecordingPlaybackRate();
	project.MasterPhase = clock->SampOffset() + clock->MusicalFractionAtAudioBoundary();
	project.Beats = clock->MasterBeatsPerInterval();
	// These processors sit downstream of the editable Station graph.
	// Neither the global return nor Master is translated to REAPER.
	const auto enabled = [](const audio::ProgramFx& bus) {
		const auto rack = bus.Current();
		return rack && rack->Enabled.load() && rack->Chain->NumPlugins() && !bus.Fault.load();
	};
	if (enabled(host.Master))
		project.Omissions.emplace_back("The Master rack will be omitted. Output level and tone may change.");
	if (enabled(host.Fx))
		project.Omissions.emplace_back("Global FX (FX A), including its sends and return, will be omitted.");
	ProjectMaterial material(*saved, project);
	for (const auto& station : stations)
		if (station && !station->IsRemote()) material.Add(*station);
	if (project.Stations.empty()) throw std::runtime_error("No completed local Loops to export");
	return project;
}
