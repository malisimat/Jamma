#include "ProjectCapture.h"
#include "VstSaveState.h"
#include "../audio/StereoLinks.h"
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

	void Plugin(Channel& channel, const std::shared_ptr<vst::IVstPlugin>& plugin, const std::filesystem::path& path)
	{
		const auto module = utils::EncodeUtf8(path.filename().wstring());
		if (!plugin || !plugin->IsLoaded() || !plugin->AudioEnabled() || plugin->HostedChannelCount() > 2
			|| (plugin->Role() == vst::RenderRole::Instrument && !plugin->MidiEnabled()))
		{
			_project.Omissions.push_back(channel.Name + " cannot map " + module + " (dry audio, MIDI may need an instrument)");
			return;
		}
		auto& effect = channel.Effects.emplace_back();
		effect.Name = plugin->Name();
		effect.Module = module;
		effect.Bypass = plugin->IsBypassed();
		effect.Instrument = plugin->Role() == vst::RenderRole::Instrument;
		effect.State = _saved.States.at(plugin.get());
		if (const auto v2 = dynamic_cast<const vst::Vst2Plugin*>(plugin.get())) effect.UniqueId = v2->UniqueId();
		if (const auto v3 = dynamic_cast<const vst::Vst3Plugin*>(plugin.get()))
		{
			effect.ClassId = v3->ComponentId();
			effect.UniqueId = Vst3Id(effect.ClassId);
		}
	}

	void Rack(Channel& channel, const auto& owner)
	{
		Saved::ForEachRackSlot(owner, [&](std::size_t, const auto& slot) {
			if (!slot.GroupId.empty())
				_project.Omissions.push_back(channel.Name + " parallel rack " +
					utils::EncodeUtf8(std::filesystem::path(slot.Path).filename().wstring()) + " cannot be placed in a serial chain");
			else Plugin(channel, slot.Plugin, slot.Path);
		}, SIZE_MAX); // MSVC v145 hits C1001 when instantiating the default argument here.
		if (std::ranges::any_of(owner.MidiChannelRoutes(), [](const auto& route) { return !route.PluginIds.empty(); }))
			_project.Warnings.push_back(channel.Name + " uses the parent MIDI send at unity, retaining original channels instead of custom targets.");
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
		Rack(channel, owner);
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
		auto& leaf = target.Leaves.emplace_back();
		leaf.Midi = true;
		leaf.Name = "MIDI " + std::to_string(target.Leaves.size()) + " " + stream->Id();
		leaf.Length = stream->LoopLengthSamps();
		leaf.Phase = take.MidiPhaseAfterReadersStopped(leaf.Length);
		leaf.Events = stream->ProjectPlaybackEvents();
		for (std::size_t i = 0; i < midi::MidiLoop::MaxAutomationLanes; ++i)
		{
			const auto points = stream->GetLane(i).PublishedPoints.load();
			if (points && points->PointCount)
			{
				_project.Omissions.push_back(leaf.Name + " parameter automation will be omitted");
				break;
			}
		}
		for (const auto& rack : take.MidiStreamRacks())
			if (rack.Stream == stream)
				for (std::size_t i = 0; i < rack.Configuration.Entries.size(); ++i)
					Plugin(leaf, rack.Chain ? rack.Chain->GetPlugin(i) : nullptr,
						utils::DecodeUtf8(rack.Configuration.Entries[i].Path));
	}

public:
	ProjectMaterial(const Saved& saved, ProjectSnapshot& project) : _saved(saved), _project(project) {}

	void Add(const engine::Station& station)
	{
		if (station.PendingProjectChanges()) throw std::runtime_error("Wait for Station changes to finish");
		ProjectSnapshot::Station output;
		output.Name = station.Name();
		output.Muted = station.RetainedMuted();
		for (const auto& take : station.GetLoopTakes())
		{
			if (!take || take->IsCaptureCancelled()) continue;
			if (take->HasPendingTriggerCapture()) throw std::runtime_error("Finish recording before exporting");
			if (!take->HasCompletedTimingMaterial()) continue;
			if (!take->ReadyForProjectAfterReadersStopped()) throw std::runtime_error("Wait for take timing and edits to settle");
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
		}
		if (output.Takes.empty()) return;
		Bus(output, station, station.SnapshotAudioRoutesForExport());
		if (station.RackInactive() || station.RackLatencySuspended())
		{
			output.Effects.clear();
			_project.Omissions.push_back(output.Name + " has an unavailable Station rack");
		}
		// A Jamma bus instrument adds its output to the existing audio.
		// A serial insert may replace that audio. Keep mixed paths dry.
		const auto protectAudio = [&](Channel& owner) {
			std::erase_if(owner.Effects, [&](const auto& fx) {
				if (!fx.Instrument) return false;
				_project.Omissions.push_back(owner.Name + " cannot add " + fx.Name + " without replacing recorded audio");
				return true;
			});
		};
		bool hasAudio = false;
		for (auto& take : output.Takes)
		{
			bool audioTake = false;
			for (auto& leaf : take.Leaves)
				if (!leaf.Midi) { protectAudio(leaf); audioTake = true; }
			if (audioTake) { protectAudio(take); hasAudio = true; }
		}
		if (hasAudio) protectAudio(output);
		const auto instrument = [](const auto& owner) {
			return std::ranges::any_of(owner.Effects, [](const auto& fx) { return fx.Instrument && !fx.Bypass; });
		};
		for (const auto& take : output.Takes)
			for (const auto& leaf : take.Leaves)
				if (leaf.Midi && !instrument(leaf) && !instrument(take) && !instrument(output))
					_project.Omissions.push_back(leaf.Name + " needs an instrument in REAPER to sound");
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
	ProjectMaterial material(*saved, project);
	for (const auto& station : stations)
		if (station && !station->IsRemote()) material.Add(*station);
	if (project.Stations.empty()) throw std::runtime_error("No completed local Loops to export");
	return project;
}
