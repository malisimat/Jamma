#include "StationLiveRacks.h"
#include "Station.h"

#include <algorithm>
#include <iostream>
#include <ranges>
#include <utility>

using namespace actions;
using namespace engine;

std::vector<JobAction> StationLiveRacks::TakeRackGroupJobs()
{
	_FinalizeAcceptedRackCaptures();
	_ArmUnassignedTemplate();
	std::vector<JobAction> jobs;
	for (const auto& load : _rackGroupLoads)
	{
		if (load->Dispatched) continue;
		if (load->ReturnedChain && !_station._CanRearmReturnedRack(*load->ReturnedChain, _returnRackAfterGeneration))
			continue;
		load->TargetFormat = _station._RackGroupFormat();
		JobAction job;
		job.JobActionType = JobAction::JOB_LOADVSTRACK;
		job.SourceId = _station.Id();
		job.Receiver = _station.ActionReceiver::shared_from_this();
		job.VstRackLoad = load;
		jobs.push_back(std::move(job));
		load->Dispatched = true;
	}

	return jobs;
}

std::vector<std::shared_ptr<vst::RackGroupLoadResult>> StationLiveRacks::TakeAutomaticRackLoadResults()
{
	return std::exchange(_automaticRackLoadResults, {});
}

void StationLiveRacks::_ReportAutomaticRackFailure(base::SelectDepth depth, const std::string& diagnostic)
{
	auto result = std::make_shared<vst::RackGroupLoadResult>();
	result->State = vst::RackGroupLoadResult::Status::Failed;
	result->Depth = depth;
	result->Diagnostic = diagnostic;
	result->TemplateRevision = _activeRackTemplateRevision;
	_automaticRackLoadResults.push_back(std::move(result));
}

bool StationLiveRacks::_ReturnDitchedTakeRack(const std::shared_ptr<LoopTake>& take)
{
	if (!_takeRackReturn || _takeRackReturn->Take.lock() != take) return false;
	auto& saved = *_takeRackReturn;
	const auto channel = saved.Rack.Channel;
	const auto reject = [&](const char* reason) {
		_ReportAutomaticRackFailure(base::DEPTH_STATION,
			"Could not return the take rack to MIDI ch " + std::to_string(channel) + ": " + reason);
		return false;
	};
	const auto successor = saved.Successor.lock();
	const bool pending = successor && _activeRackLoad == successor;
	const bool published = !_activeRackLoad && _activeRackTemplate && !saved.SuccessorGroup.empty() &&
		_activeRackTemplate->Configuration.Entries.front().GroupId == saved.SuccessorGroup;
	if (!pending && !published) return reject("the successor rack changed.");
	if (published && _station._HasSharedTemplateRecordings(saved.SuccessorGroup))
		return reject("Shared recordings use the successor rack.");
	if (published && _activeRackTemplate->Chain && std::ranges::any_of(_capturedRacks, [&](const auto& capture) {
		const auto owner = capture.Take.lock();
		return capture.Source == _activeRackTemplate->Chain && owner && owner != take && !owner->IsCaptureCancelled();
	})) return reject("another recording has reserved the successor rack.");
	const auto chain = saved.Chain.lock();
	if (!chain || take->PreparedVstChain() != chain || take->RackRevision() != saved.TakeRackRevision)
		return reject("the recorded rack changed.");
	if (_OccupiedRackChannels(take.get()) & (1u << (channel - 1u)))
		return reject("the channel is occupied.");

	auto prior = std::exchange(_activeRackTemplate, LiveRackGroup{saved.Rack, nullptr});
	// Reserve the returned channel as the take leaves the graph. Audio retires
	// its recorded MIDI and delay at the old mix point before the rack rearms.
	if (!_station._PublishAudioState(nullptr, nullptr, take.get()))
	{
		_activeRackTemplate = std::move(prior);
		return reject("the routing change could not be published.");
	}
	take->ReleaseReturnedRack(chain);
	if (pending)
	{
		std::erase(_rackGroupLoads, successor);
		successor->Result->State = vst::RackGroupLoadResult::Status::Failed;
	}
	if (prior && prior->Chain)
		for (std::size_t index = 0; index < prior->Chain->NumPlugins(); ++index)
			if (auto plugin = prior->Chain->GetPlugin(index))
			{
				_retiredRackEditors.push_back(plugin);
				vst::QueueForUiThreadDestroy(std::move(plugin));
			}
	_returnRackAfterGeneration = _station._AudioStateSnapshot()->Generation;
	_initialTemplateEntries = saved.InitialEntries;
	_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Return, saved.Rack));
	_activeRackLoad->ReturnedChain = chain;
	_activeRackLoad->InitialEntries = std::move(saved.InitialEntries);
	_activeRackLoad->CapturedEntries = std::move(saved.LiveEntries);
	return true;
}

const std::vector<StationLiveRacks::LiveRackGroup>& StationLiveRacks::LiveRackGroups(base::SelectDepth depth) const
{
	return _liveRackGroups[depth == base::DEPTH_LOOPTAKE || depth == base::DEPTH_LOOP ? depth : base::DEPTH_STATION];
}

bool StationLiveRacks::RemoveLiveRackGroup(base::SelectDepth depth, const std::string& groupId)
{
	if (_station.MembershipRemoving() || (depth != base::DEPTH_LOOPTAKE && depth != base::DEPTH_LOOP)) return false;
	auto& groups = _liveRackGroups[depth];
	const auto group = std::find_if(groups.begin(), groups.end(), [&](const auto& candidate) {
		return !candidate.Configuration.Entries.empty() && candidate.Configuration.Entries.front().GroupId == groupId;
	});
	if (group == groups.end()) return false;
	if (group->Chain && std::any_of(_capturedRacks.begin(), _capturedRacks.end(),
		[&](const auto& capture) { return capture.Source == group->Chain; }))
	{
		_rackTemplateDiagnostic = "This live rack is reserved by a recording.";
		return false;
	}
	auto chain = std::move(group->Chain);
	if (chain && !_station._PublishAudioState())
	{
		group->Chain = std::move(chain);
		_rackTemplateDiagnostic = "The live rack could not be removed from MIDI routing.";
		return false;
	}
	std::erase_if(_rackGroupLoads, [&](const auto& load) {
		return load->Restoring && !load->Result && load->Depth == depth &&
			!load->Configuration.Entries.empty() && load->Configuration.Entries.front().GroupId == groupId;
	});
	groups.erase(group);
	_AdoptAvailableLegacyTemplate();
	vst::RackState::RetireChain(std::move(chain));
	_rackTemplateDiagnostic.clear();
	_station._changesMade = true;
	return true;
}

std::optional<std::vector<io::JamFile::VstRackGroup>> StationLiveRacks::LiveRackEntriesAfterReadersStopped(base::SelectDepth depth,
	const vst::SavedStateLookup* savedState) const
{
	std::vector<io::JamFile::VstRackGroup> entries;
	for (const auto& group : LiveRackGroups(depth))
	{
		auto saved = group.Configuration;
		if (group.Chain && !vst::RackState::CaptureEntries(*group.Chain, saved.Entries, vst::RackState::StateCapture::ReadersStopped, savedState))
			return std::nullopt;
		entries.push_back(std::move(saved));
	}
	return entries;
}

bool StationLiveRacks::SetRackTemplate(std::vector<io::JamFile::VstEntry> entries)
{
	if (_station.MembershipRemoving() || entries.empty() || entries.size() > vst::RackState::MaxRackPlugins) return false;
	_rackTemplate = std::move(entries);
	_rackTemplateDiagnostic.clear();
	_station._changesMade = true;
	return true;
}

base::SelectDepth StationLiveRacks::RackDepthForMode(io::JamFile::VstRackMode mode) noexcept
{
	using Mode = io::JamFile::VstRackMode;
	switch (mode)
	{
	case Mode::NewRackPerTake: return base::DEPTH_LOOPTAKE;
	case Mode::NewRackPerLoop: return base::DEPTH_LOOP;
	default: return base::DEPTH_STATION;
	}
}

bool StationLiveRacks::SetRackMode(io::JamFile::VstRackMode mode)
{
	if (_station.MembershipRemoving() || mode == _rackMode) return false;
	_rackMode = mode;
	_station._changesMade = true;
	return true;
}

std::optional<std::size_t> StationLiveRacks::_FirstTemplateInstrument(const vst::VstChain& chain)
{
	for (auto index = std::size_t{0u}; index < chain.NumPlugins(); ++index)
	{
		const auto plugin = chain.GetPlugin(index);
		if (plugin && plugin->Role() == vst::RenderRole::Instrument && plugin->MidiInput().Known && plugin->MidiInput().Notes)
			return index;
	}
	return {};
}

bool StationLiveRacks::TemplateChannelReserved(unsigned int zeroBasedChannel) const noexcept
{
	if (zeroBasedChannel >= 16u) return false;
	const auto channel = zeroBasedChannel + 1u;
	return (_activeRackTemplate && _activeRackTemplate->Configuration.Channel == channel)
		|| (_activeRackLoad && _activeRackLoad->Configuration.Channel == channel);
}

bool StationLiveRacks::SetActiveRackTemplateChannel(const std::string& groupId, std::uint64_t revision, unsigned int channel)
{
	const auto reject = [&](const char* reason) {
		_rackTemplateDiagnostic = "MIDI ch " + std::to_string(channel) + ": " + reason;
		return false;
	};
	if (channel < 1u || channel > 16u || _station.MembershipRemoving() || !_activeRackTemplate ||
		revision != _activeRackTemplateRevision || _activeRackTemplate->Configuration.Entries.front().GroupId != groupId)
		return reject("the active rack changed. Retry the cable edit.");
	auto& active = *_activeRackTemplate;
	const auto previous = active.Configuration.Channel;
	if (!active.Chain || !_FirstTemplateInstrument(*active.Chain))
		return reject("the active rack needs a playable MIDI instrument.");
	if (channel == previous)
	{
		_rackTemplateDiagnostic.clear();
		return true;
	}
	if (_activeRackLoad || std::ranges::any_of(_capturedRacks, [&](const auto& capture) {
		return capture.Source == active.Chain;
	})) return reject("the active rack is reserved by a recording or a load.");
	if (_OccupiedRackChannels() & (1u << (channel - 1u))) return reject("the channel is occupied.");

	active.Configuration.Channel = channel;
	if (!_station._PublishAudioState(nullptr, active.Chain.get()))
	{
		active.Configuration.Channel = previous;
		return reject("the MIDI route could not be published.");
	}
	++_activeRackTemplateRevision;
	_rackTemplateDiagnostic.clear();
	_station._changesMade = true;
	return true;
}

std::shared_ptr<vst::RackGroupLoadResult> StationLiveRacks::_QueueActiveRack(ActiveRackLoad kind,
	io::JamFile::VstRackGroup group, std::shared_ptr<vst::VstChain> source)
{
	auto load = std::make_shared<vst::RackGroupLoad>();
	load->Configuration = std::move(group);
	load->CaptureChain = std::move(source);
	load->Depth = RackDepthForMode(_rackMode);
	load->Result = std::make_shared<vst::RackGroupLoadResult>();
	load->Result->Depth = RackDepthForMode(_rackMode);
	load->Result->Channel = load->Configuration.Channel;
	load->Result->TemplateRevision = ++_activeRackTemplateRevision;
	if (kind == ActiveRackLoad::Edit)
	{
		load->CaptureInitialState = true;
		if (_activeRackTemplate) load->ReuseChain = _activeRackTemplate->Chain;
	}
	_activeRackLoadKind = kind;
	_activeRackLoad = load;
	_rackGroupLoads.push_back(load);
	_rackTemplateDiagnostic.clear();
	return load->Result;
}

bool StationLiveRacks::KeepsCaptureOwners(const LoopTake& take, const std::vector<std::shared_ptr<Loop>>& audio,
	const std::vector<std::shared_ptr<midi::MidiLoop>>& streams) const
{
	// Failed transfers and restored-stream loads can still be retried. Their
	// exact destinations must remain present for the lifetime of the reservation.
	for (const auto& capture : _capturedRacks)
		if ((capture.Source || capture.Job) && capture.Take.lock().get() == &take &&
			(std::ranges::find(streams, capture.Stream.lock()) == streams.end() ||
			 (capture.AudioOwner && std::ranges::find(audio, capture.AudioLoop.lock()) == audio.end()))) return false;
	return true;
}

bool StationLiveRacks::HasPendingRackWorkForSave() const
{
	// Active rack work includes successor publication and Ditch returns. A
	// capture handoff can still be pending after the trigger has finished.
	return _activeRackLoad || std::ranges::any_of(_capturedRacks, [](const auto& capture) {
		const auto take = capture.Take.lock();
		return capture.Source && !capture.Retry && take && !take->IsCaptureCancelled()
			&& (capture.Job || (!take->FirstMasterActivationPending() && take->HasCompletedTimingMaterial()));
	});
}

bool StationLiveRacks::CaptureActiveRackAfterReadersStopped(const vst::SavedStateLookup* savedState,
	std::optional<io::JamFile::VstRackGroup>& output) const
{
	output.reset();
	if (!_activeRackTemplate) return true;
	output = _activeRackTemplate->Configuration;
	return !_activeRackTemplate->Chain || vst::RackState::CaptureEntries(*_activeRackTemplate->Chain,
		output->Entries, vst::RackState::StateCapture::ReadersStopped, savedState);
}

std::shared_ptr<vst::RackGroupLoadResult> StationLiveRacks::EditActiveRackTemplate(std::vector<io::JamFile::VstEntry> entries)
{
	if (_station.MembershipRemoving()) return {};
	if (_activeRackLoad || (_activeRackTemplate && _activeRackTemplate->Chain && std::ranges::any_of(_capturedRacks,
		[&](const auto& capture) { return capture.Source == _activeRackTemplate->Chain; })))
	{
		_rackTemplateDiagnostic = "The active rack is preparing a load or reserved by a recording.";
		return {};
	}
	if (entries.size() > vst::RackState::MaxRackPlugins)
	{
		_rackTemplateDiagnostic = "The active rack is full.";
		return {};
	}
	const auto* prior = _activeRackTemplate ? &_activeRackTemplate->Configuration : nullptr;
	const auto groupId = prior ? prior->Entries.front().GroupId : utils::GetGuid();
	for (auto& entry : entries)
	{
		if (entry.Id.empty()) entry.Id = utils::GetGuid();
		else if (!prior || !std::ranges::any_of(prior->Entries,
			[&](const auto& slot) { return slot.Id == entry.Id && slot.Path == entry.Path; })
			|| std::ranges::count(entries, entry.Id, &io::JamFile::VstEntry::Id) != 1)
		{
			_rackTemplateDiagnostic = "The active rack changed before the edit could be applied.";
			return {};
		}
		entry.GroupId = groupId;
	}
	const auto channel = prior ? prior->Channel : 0u;
	_legacyTemplateDepth.reset();
	return _QueueActiveRack(ActiveRackLoad::Edit, {channel, std::move(entries)});
}

void StationLiveRacks::_ArmUnassignedTemplate()
{
	if (_activeRackLoad || !_activeRackTemplate || !_activeRackTemplate->Chain || _activeRackTemplate->Configuration.Channel)
		return;
	const auto instrument = _FirstTemplateInstrument(*_activeRackTemplate->Chain);
	if (!instrument) return;
	const auto channel = vst::RackState::NextGroupChannel(_station._FirstRackChannelCursor(), _OccupiedRackChannels());
	if (!channel) return;
	_activeRackTemplate->Configuration.Channel = *channel;
	if (!_station._PublishAudioState(nullptr, _activeRackTemplate->Chain.get()))
	{
		_activeRackTemplate->Configuration.Channel = 0u;
		return;
	}
	auto result = std::make_shared<vst::RackGroupLoadResult>();
	result->State = vst::RackGroupLoadResult::Status::Ready;
	result->Depth = RackDepthForMode(_rackMode);
	result->Channel = *channel;
	result->FirstInstrument = _activeRackTemplate->Chain->GetPlugin(*instrument);
	result->TemplateRevision = ++_activeRackTemplateRevision;
	_automaticRackLoadResults.push_back(std::move(result));
	_rackTemplateDiagnostic.clear();
}

std::shared_ptr<vst::RackGroupLoadResult> StationLiveRacks::InstantiateRackTemplate()
{
	if (_station.MembershipRemoving()) return {};
	if (_activeRackLoad)
	{
		_rackTemplateDiagnostic = "The active rack is still preparing.";
		return {};
	}
	if (!_activeRackTemplate || !_activeRackTemplate->Chain)
	{
		if (_activeRackTemplate)
			return _QueueActiveRack(ActiveRackLoad::Restore, _activeRackTemplate->Configuration);
		_rackTemplateDiagnostic = "Add an instrument to the template rack first.";
		return {};
	}
	const auto& active = *_activeRackTemplate;
	const auto instrument = _FirstTemplateInstrument(*active.Chain);
	if (!instrument || !active.Configuration.Channel)
	{
		_rackTemplateDiagnostic = instrument ? "The MIDI channel grid is full." : "Add a MIDI instrument to play the active rack.";
		return {};
	}
	if (_rackMode != io::JamFile::VstRackMode::SharedStation)
	{
		auto result = std::make_shared<vst::RackGroupLoadResult>();
		result->State = vst::RackGroupLoadResult::Status::Ready;
		result->Channel = active.Configuration.Channel;
		result->Depth = RackDepthForMode(_rackMode);
		result->FirstInstrument = active.Chain->GetPlugin(*instrument);
		result->TemplateRevision = _activeRackTemplateRevision;
		return result;
	}
	if (std::ranges::any_of(_capturedRacks, [&](const auto& capture) {
		return capture.Source == active.Chain;
	}))
	{
		_rackTemplateDiagnostic = "The active rack is reserved by a recording.";
		return {};
	}
	if (_station._rackState.Inactive() || _station._rackState.LatencySuspended()
		|| _station._rackState.RackSlotCount() + active.Configuration.Entries.size() > vst::RackState::MaxRackPlugins)
	{
		_rackTemplateDiagnostic = "The Station rack cannot admit another group.";
		return {};
	}
	const auto channel = vst::RackState::NextGroupChannel(active.Configuration.Channel, _OccupiedRackChannels());
	if (!channel)
	{
		_rackTemplateDiagnostic = "The MIDI channel grid is full.";
		return {};
	}
	auto entries = _rackTemplate ? *_rackTemplate : _initialTemplateEntries;
	vst::RackState::AssignGroupIdentities(entries);
	return _QueueActiveRack(ActiveRackLoad::Promote, {*channel, std::move(entries)});
}

std::shared_ptr<vst::RackGroupLoadResult> StationLiveRacks::_QueueLiveRackCopy(base::SelectDepth depth,
	std::vector<io::JamFile::VstEntry> entries, std::shared_ptr<vst::VstChain> source, unsigned int excludedChannel)
{
	auto occupied = _OccupiedRackChannels();
	if (excludedChannel >= 1u && excludedChannel <= 16u)
		occupied |= static_cast<std::uint16_t>(1u << (excludedChannel - 1u));
	const auto channel = vst::RackState::NextGroupChannel(_lastRackGroupChannels[depth], occupied);
	if (!channel)
	{
		_rackTemplateDiagnostic = "The MIDI channel grid is full.";
		return {};
	}
	auto load = std::make_shared<vst::RackGroupLoad>();
	load->Configuration = {*channel, std::move(entries)};
	load->CaptureChain = std::move(source);
	if (!load->CaptureChain) vst::RackState::AssignGroupIdentities(load->Configuration.Entries);
	load->Depth = depth;
	load->Result = std::make_shared<vst::RackGroupLoadResult>();
	load->Result->Channel = *channel;
	load->Result->Depth = depth;
	const auto result = load->Result;
	_rackGroupLoads.push_back(std::move(load));
	_rackTemplateDiagnostic.clear();
	return result;
}

void StationLiveRacks::RestoreRackTemplates(std::optional<std::vector<io::JamFile::VstEntry>> rackTemplate,
	std::vector<io::JamFile::VstRackGroup> liveTakeRacks, std::vector<io::JamFile::VstRackGroup> liveLoopRacks,
	io::JamFile::VstRackMode mode, std::optional<io::JamFile::VstRackGroup> activeRack,
	bool adoptLegacyRack)
{
	_rackTemplate = std::move(rackTemplate);
	_rackMode = mode;
	const auto valid = [](const auto& group) {
		return group.Channel <= 16u && !group.Entries.empty() && group.Entries.size() <= vst::RackState::MaxRackPlugins;
	};
	const auto ensureIdentities = [](auto& group) {
		const auto& identity = group.Entries.front().GroupId;
		if (identity.empty() || std::ranges::any_of(group.Entries, [&](const auto& entry) {
			return entry.GroupId != identity || entry.Id.empty();
		})) vst::RackState::AssignGroupIdentities(group.Entries);
	};
	const auto restore = [&](base::SelectDepth depth, std::vector<io::JamFile::VstRackGroup>& groups) {
		for (auto& group : groups)
		{
			if (!group.Channel || !valid(group)) continue;
			ensureIdentities(group);
			_liveRackGroups[depth].push_back({group, nullptr});
			_lastRackGroupChannels[depth] = group.Channel;
			auto load = std::make_shared<vst::RackGroupLoad>();
			load->Configuration = std::move(group);
			load->Depth = depth;
			load->Restoring = true;
			_rackGroupLoads.push_back(std::move(load));
		}
	};
	restore(base::DEPTH_LOOPTAKE, liveTakeRacks);
	restore(base::DEPTH_LOOP, liveLoopRacks);
	if (!activeRack && adoptLegacyRack)
	{
		_legacyTemplateDepth = RackDepthForMode(mode);
		_AdoptAvailableLegacyTemplate();
		if (!_station._sharedTemplateRoutes.empty()) _station._PublishAudioState();
		return;
	}
	if (!activeRack || !valid(*activeRack))
	{
		if (!_station._sharedTemplateRoutes.empty()) _station._PublishAudioState();
		return;
	}
	ensureIdentities(*activeRack);
	const auto occupied = _OccupiedRackChannels();
	if (activeRack->Channel && (occupied & (1u << (activeRack->Channel - 1u)))) activeRack->Channel = 0u;
	_activeRackTemplate = LiveRackGroup{*activeRack, nullptr};
	_initialTemplateEntries = activeRack->Entries;
	_station._PublishAudioState();
	_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Restore, std::move(*activeRack)));
}

void StationLiveRacks::_AdoptAvailableLegacyTemplate()
{
	if (!_legacyTemplateDepth || _activeRackTemplate || _activeRackLoad) return;
	auto& groups = _liveRackGroups[*_legacyTemplateDepth];
	for (auto position = std::size_t{0u}; position < groups.size(); ++position)
	{
		auto& candidate = groups[position];
		const auto& identity = candidate.Configuration.Entries.front().GroupId;
		if (std::ranges::any_of(_rackGroupLoads, [&](const auto& load) {
			return load->Restoring && load->Depth == *_legacyTemplateDepth && !load->Configuration.Entries.empty()
				&& load->Configuration.Entries.front().GroupId == identity;
		})) return; // Wait for this earlier candidate before choosing another.
		if (!candidate.Chain) continue;
		const auto instrument = _FirstTemplateInstrument(*candidate.Chain);
		if (!instrument) continue;
		const auto originalChannel = candidate.Configuration.Channel;
		auto selected = std::move(candidate);
		groups.erase(groups.begin() + position);
		const auto occupied = _OccupiedRackChannels();
		if (originalChannel && (occupied & (1u << (originalChannel - 1u))))
			selected.Configuration.Channel = vst::RackState::NextGroupChannel(_station._FirstRackChannelCursor(), occupied).value_or(0u);
		_activeRackTemplate = std::move(selected);
		const auto& active = *_activeRackTemplate;
		if (!_station._PublishAudioState(nullptr, active.Configuration.Channel ? active.Chain.get() : nullptr))
		{
			auto restore = std::move(*_activeRackTemplate);
			_activeRackTemplate.reset();
			restore.Configuration.Channel = originalChannel;
			groups.insert(groups.begin() + position, std::move(restore));
			continue;
		}
		_legacyTemplateDepth.reset();
		_initialTemplateEntries = active.Configuration.Entries;
		auto result = std::make_shared<vst::RackGroupLoadResult>();
		result->State = vst::RackGroupLoadResult::Status::Ready;
		result->Depth = RackDepthForMode(_rackMode);
		result->Channel = active.Configuration.Channel;
		result->FirstInstrument = active.Chain->GetPlugin(*instrument);
		result->TemplateRevision = ++_activeRackTemplateRevision;
		if (!result->Channel) result->Diagnostic = "The MIDI channel grid is full.";
		_automaticRackLoadResults.push_back(std::move(result));
		_station.RebuildAutomationDispatch();
		return;
	}
	_legacyTemplateDepth.reset();
	if (!_rackTemplate || _rackTemplate->empty() || _rackTemplate->size() > vst::RackState::MaxRackPlugins) return;
	io::JamFile::VstRackGroup fallback{0u, *_rackTemplate};
	vst::RackState::AssignGroupIdentities(fallback.Entries);
	_activeRackTemplate = LiveRackGroup{fallback, nullptr};
	_initialTemplateEntries = fallback.Entries;
	_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Restore, std::move(fallback)));
}

bool StationLiveRacks::_PromoteActiveRack(std::optional<LiveRackGroup> replacement)
{
	if (!_activeRackTemplate || !_activeRackTemplate->Chain || !_activeRackTemplate->Configuration.Channel
		|| _station._rackState.LatencySuspended()) return false;
	auto outgoing = std::exchange(_activeRackTemplate, std::move(replacement));
	const auto required = _activeRackTemplate && _activeRackTemplate->Configuration.Channel
		? _activeRackTemplate->Chain.get() : nullptr;
	if (!_station._InstallStationRackGroup(outgoing->Configuration, outgoing->Chain, required))
	{
		_activeRackTemplate = std::move(outgoing);
		return false;
	}
	return true;
}

void StationLiveRacks::_CompleteActiveRack(const std::shared_ptr<vst::RackGroupLoad>& load)
{
	const auto kind = _activeRackLoadKind;
	_activeRackLoad.reset();
	std::erase(_rackGroupLoads, load);
	auto& result = *load->Result;
	result.Depth = RackDepthForMode(_rackMode);
	const auto fail = [&](std::string diagnostic) {
		_rackTemplateDiagnostic = std::move(diagnostic);
		result.Diagnostic = _rackTemplateDiagnostic;
		result.State = vst::RackGroupLoadResult::Status::Failed;
	};
	const bool removing = kind == ActiveRackLoad::Edit && load->Configuration.Entries.empty();
	auto chain = std::move(load->PreparedChain);
	if (!removing && (load->TargetFormat != _station._RackGroupFormat() || !chain))
	{
		if (kind == ActiveRackLoad::Successor)
		{
			_activeRackTemplate = LiveRackGroup{load->Configuration, nullptr};
			_initialTemplateEntries = load->Configuration.Entries;
		}
		fail(load->CaptureChain && !load->CaptureSucceeded
			? "The live VST state could not be read. The recorded rack is still playable."
			: "The template could not be prepared. Check the audio format, plugins and latency, then retry.");
		return;
	}
	const auto instrumentIndex = chain ? _FirstTemplateInstrument(*chain) : std::nullopt;
	if (kind == ActiveRackLoad::Promote && !instrumentIndex)
	{
		fail("The replacement template needs a MIDI instrument. The original MIDI channel is still playable.");
		return;
	}
	auto active = load->Configuration;
	if (instrumentIndex && !active.Channel)
		active.Channel = vst::RackState::NextGroupChannel(_station._FirstRackChannelCursor(), _OccupiedRackChannels()).value_or(0u);
	if (!instrumentIndex) active.Channel = 0u;
	const auto required = active.Channel ? chain.get() : nullptr;
	auto prior = _activeRackTemplate;
	if (prior && prior->Chain && kind == ActiveRackLoad::Edit
		&& _station._HasSharedTemplateRecordings(prior->Configuration.Entries.front().GroupId))
	{
		const auto oldInstrument = _FirstTemplateInstrument(*prior->Chain);
		if (!instrumentIndex || !oldInstrument || prior->Chain->GetPlugin(*oldInstrument) != chain->GetPlugin(*instrumentIndex))
		{
			fail("Shared recordings are using this instrument. Promote the active rack before replacing it.");
			return;
		}
	}
	auto replacement = chain ? std::optional{LiveRackGroup{active, chain}} : std::nullopt;
	if (kind == ActiveRackLoad::Promote)
	{
		if (!_PromoteActiveRack(std::move(replacement)))
		{
			fail("The Station rack could not admit the active group. The original MIDI channel is still playable.");
			return;
		}
	}
	else
	{
		_activeRackTemplate = std::move(replacement);
		if (!_station._PublishAudioState(nullptr, required))
		{
			_activeRackTemplate = kind == ActiveRackLoad::Successor && !prior ?
				std::optional{LiveRackGroup{active, nullptr}} : std::move(prior);
			fail("The active template could not publish its MIDI route.");
			return;
		}
	}
	const auto priorChain = prior ? prior->Chain : nullptr;
	const auto contains = [](const auto& slots, const auto& plugin) {
		if (slots)
			for (auto index = std::size_t{0u}; index < slots->NumPlugins(); ++index)
				if (slots->GetPlugin(index) == plugin) return true;
		return false;
	};
	if (kind == ActiveRackLoad::Edit && priorChain)
		for (auto index = std::size_t{0u}; index < priorChain->NumPlugins(); ++index)
		{
			const auto old = priorChain->GetPlugin(index);
			if (old && !contains(chain, old)) vst::QueueForUiThreadDestroy(old);
		}

	auto initial = load->InitialEntries.empty() ? active.Entries : std::move(load->InitialEntries);
	if (kind == ActiveRackLoad::Edit)
		for (auto& entry : initial)
		{
			const auto seed = std::ranges::find(_initialTemplateEntries, entry.Id, &io::JamFile::VstEntry::Id);
			if (seed != _initialTemplateEntries.end()) entry = *seed;
		}
	_initialTemplateEntries = std::move(initial);
	if (chain)
		for (auto index = std::size_t{0u}; index < active.Entries.size(); ++index)
		{
			const auto plugin = chain->GetPlugin(index);
			const auto& entry = active.Entries[index];
			if (kind == ActiveRackLoad::Edit && contains(priorChain, plugin))
			{
				plugin->SetBypassed(entry.Bypass);
				plugin->SetAudioEnabled(entry.AudioEnabled);
				plugin->SetMidiEnabled(entry.MidiEnabled);
			}
			else if (kind == ActiveRackLoad::Edit) result.EditedPlugin = plugin;
		}
	if (instrumentIndex) result.FirstInstrument = chain->GetPlugin(*instrumentIndex);
	result.Channel = active.Channel;
	if (kind == ActiveRackLoad::Return)
		result.Diagnostic = "Take rack returned to MIDI ch " + std::to_string(result.Channel)
			+ (load->CaptureSucceeded ? "." : ". The live patch could not be restored.");
	if (!removing && !result.Channel)
		result.Diagnostic = instrumentIndex ? "The MIDI channel grid is full." : "Add a MIDI instrument to play the active rack.";
	_rackTemplateDiagnostic = result.Diagnostic;
	result.State = vst::RackGroupLoadResult::Status::Ready;
	load->Installed = true;
	_station._changesMade = true;
	_station.RebuildAutomationDispatch();
}

std::shared_ptr<midi::MidiLoop> StationLiveRacks::_AdmitCapturedRack(const std::shared_ptr<LoopTake>& take, const std::shared_ptr<vst::VstChain>& chain,
	base::SelectDepth routeDepth, unsigned int channel, const std::optional<std::string>& device, bool hasAudio)
{
	const bool activeTemplate = _activeRackTemplate && _activeRackTemplate->Chain == chain;
	const auto depth = activeTemplate ? RackDepthForMode(_rackMode) : routeDepth;
	const bool sharedTemplate = activeTemplate && depth == base::DEPTH_STATION;
	if (!activeTemplate)
	{
		const auto& groups = LiveRackGroups(depth);
		if (!std::ranges::any_of(groups, [&](const auto& group) {
			return group.Chain == chain && group.Configuration.Channel == channel + 1u;
		})) return {};
	}
	if (!sharedTemplate && std::ranges::any_of(_capturedRacks,
		[&](const auto& capture) { return capture.Source == chain; })) return {};

	auto stream = take->ResolveCapturedMidiStream(channel, device);
	auto audioLoop = depth == base::DEPTH_LOOP && hasAudio
		? take->ResolveCapturedAudioLoop() : nullptr;
	if (!stream)
	{
		_ReportCaptureAdmissionFailure("The recording rack needs a unique MIDI capture stream.");
		return {};
	}
	const auto ingress = _FirstTemplateInstrument(*chain);
	if (!ingress) return {};
	if (activeTemplate && !sharedTemplate && _activeRackLoad)
	{
		auto result = _activeRackLoad->Result;
		result->Diagnostic = "The recording reserved the active rack before its pending change could be published.";
		result->State = vst::RackGroupLoadResult::Status::Failed;
		std::erase(_rackGroupLoads, std::exchange(_activeRackLoad, nullptr));
	}
	CapturedRack capture;
	capture.Take = take;
	capture.AudioLoop = audioLoop;
	capture.Stream = stream;
	capture.Monitor = chain->GetPlugin(*ingress);
	capture.Source = sharedTemplate ? nullptr : chain;
	capture.Depth = depth;
	capture.Channel = channel;
	capture.IngressIndex = *ingress;
	capture.AudioOwner = !!audioLoop;
	capture.ActiveTemplate = activeTemplate;
	capture.SharedTemplate = sharedTemplate;
	capture.OwnerRevision = audioLoop ? audioLoop->RackRevision() : take->RackRevision();
	_capturedRacks.push_back(std::move(capture));
	return sharedTemplate ? stream : nullptr;
}

void StationLiveRacks::_FinalizeAcceptedRackCaptures()
{
	std::erase_if(_capturedRacks, [&](const auto& capture) {
		const auto sharedStream = capture.SharedTemplate ? capture.Stream : std::weak_ptr<midi::MidiLoop>{};
		if (_station._KeepCaptureForTake(capture.Take.lock(), sharedStream)) return false;
		std::erase(_rackGroupLoads, capture.Job);
		return true;
	});
	for (auto& capture : _capturedRacks)
	{
		const auto take = capture.Take.lock();
		if (!capture.Source || capture.Job || capture.Retry || !take || take->FirstMasterActivationPending() ||
			!take->HasCompletedTimingMaterial() || (capture.ActiveTemplate && _activeRackLoad)) continue;
		if (_HandOffCapturedRack(capture)) continue;
		_DeferFailedHandoff(capture);
	}
}

void StationLiveRacks::_DeferFailedHandoff(CapturedRack& capture)
{
	capture.Retry = true;
	_station._PublishAudioState();
	_ReportAutomaticRackFailure(capture.Depth,
		"The recording was retained with MIDI. Its live rack could not be transferred. Use Retry VST on the take.");
}

bool StationLiveRacks::_HandOffCapturedRack(CapturedRack& capture, const vst::RackGroupLoad* capturedState)
{
	const auto take = capture.Take.lock();
	const auto stream = capture.Stream.lock();
	const auto loop = capture.AudioLoop.lock();
	if (!take || !stream || (capture.AudioOwner && !loop) || take->IsCaptureCancelled() ||
		(!capture.Retry && (loop ? loop->RackRevision() : take->RackRevision()) != capture.OwnerRevision))
		return false;

	auto& groups = _liveRackGroups[capture.Depth];
	const auto group = std::ranges::find_if(groups, [&](const auto& candidate) { return candidate.Chain == capture.Source; });
	auto* active = capture.ActiveTemplate && _activeRackTemplate && _activeRackTemplate->Chain == capture.Source
		? &*_activeRackTemplate : nullptr;
	if (capture.ActiveTemplate ? !active : group == groups.end()) return false;
	if (active && _activeRackLoad) return false;
	const auto& source = active ? *active : *group;
	if (capture.IngressIndex >= source.Configuration.Entries.size() ||
		!vst::RackState::LatencyFeasible(*capture.Source, _station._RackFormat().MaxChildLatency)) return false;

	capture.CopyForSharedPlayback = active && _station._HasSharedTemplateRecordings(source.Configuration.Entries.front().GroupId);
	if (capture.CopyForSharedPlayback)
	{
		auto job = std::make_shared<vst::RackGroupLoad>();
		job->Configuration = source.Configuration;
		job->CaptureChain = capture.Source;
		job->Depth = capture.Depth;
		capture.Job = job;
		capture.Retry = false;
		_rackGroupLoads.push_back(std::move(job));
		return true;
	}

	if (active && capture.Depth == base::DEPTH_LOOPTAKE && !capturedState)
	{
		// Capture the live patch before recorded controllers or automation can
		// change it. The accepted stream waits for the ownership publication.
		auto job = std::make_shared<vst::RackGroupLoad>();
		job->Configuration = source.Configuration;
		job->CaptureChain = capture.Source;
		job->CaptureOnly = true;
		capture.Job = job;
		_rackGroupLoads.push_back(std::move(job));
		return true;
	}

	const io::JamFile::MidiStreamRack configuration{source.Configuration.Entries,
		source.Configuration.Entries[capture.IngressIndex].Id};
	const auto publish = [&] { return _station._PublishAudioState(nullptr, capture.Source.get()); };
	const auto streamOwner = capture.Depth == base::DEPTH_LOOP && !loop;

	// The old snapshot retains the live chain until audio adopts the new owner.
	// Publish a graph with the transferred processors in exactly one render lane.
	if (active) active->Chain.reset();
	else group->Chain.reset();
	capture.Installed = capture.Source;
	const auto installed = streamOwner
		? take->SetMidiStreamRack({stream, capture.Channel, configuration, capture.Source}, publish)
		: loop
			? loop->InstallCapturedRack(configuration, capture.Channel, stream->Id(), capture.Source, publish)
			: take->InstallCapturedRack(configuration, capture.Channel, stream->Id(), capture.Source, publish);
	if (!installed)
	{
		if (active) active->Chain = capture.Source;
		else group->Chain = capture.Source;
		capture.Installed.reset();
		return false;
	}
	capture.Retry = false;
	if (capture.Depth == base::DEPTH_LOOPTAKE)
		for (auto lane = std::size_t{0u}; lane < midi::MidiLoop::MaxAutomationLanes; ++lane)
		{
			auto& mapping = stream->GetLane(lane).Mapping;
			auto& target = mapping.SavedTarget;
			std::size_t index = 0u;
			if (target.Scope == "station" && capture.Source->FindPlugin(mapping.TargetPlugin, target.PluginId, index))
				target = {"take", capture.Source->GetPlugin(index)->StateId(), static_cast<unsigned int>(index), 0u};
		}
	if (active)
	{
		_takeRackReturn.reset();
		if (capture.Depth == base::DEPTH_LOOPTAKE)
			_takeRackReturn = TakeRackReturn{take, capture.Installed, take->RackRevision(),
				{capture.Channel + 1u, configuration.Entries}, _initialTemplateEntries};
		_activeRackTemplate.reset();
		_initialTemplateEntries.clear();
		++_activeRackTemplateRevision;
		const auto channel = vst::RackState::NextGroupChannel(capture.Channel + 1u, _OccupiedRackChannels());
		const auto* liveEntries = capturedState && capturedState->CaptureSucceeded ? &capturedState->CapturedEntries : nullptr;
		if (_takeRackReturn && liveEntries) _takeRackReturn->LiveEntries = *liveEntries;
		const auto* seed = _rackTemplate ? &*_rackTemplate : liveEntries;
		if (seed || capturedState)
		{
			auto entries = seed ? *seed : configuration.Entries;
			vst::RackState::AssignGroupIdentities(entries);
			if (_takeRackReturn) _takeRackReturn->SuccessorGroup = entries.front().GroupId;
			if (seed)
			{
				_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Successor,
					{channel.value_or(0u), std::move(entries)}));
				if (_takeRackReturn) _takeRackReturn->Successor = _activeRackLoad;
			}
			else
			{
				_activeRackTemplate = LiveRackGroup{{0u, std::move(entries)}, nullptr};
				_rackTemplateDiagnostic = "The live VST state could not be read. The recorded rack is still playable.";
				_ReportAutomaticRackFailure(capture.Depth, _rackTemplateDiagnostic);
			}
			capture.Source.reset();
		}
		else
			_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Successor,
				{channel.value_or(0u), configuration.Entries}, std::move(capture.Source)));
	}
	else
	{
		groups.erase(group);
		auto result = _QueueLiveRackCopy(capture.Depth, configuration.Entries, std::move(capture.Source), capture.Channel + 1u);
		if (result) _automaticRackLoadResults.push_back(std::move(result));
		else _ReportAutomaticRackFailure(capture.Depth, "The recorded rack was retained. " + _rackTemplateDiagnostic);
	}
	_station.RebuildAutomationDispatch();
	return true;
}

void StationLiveRacks::_QueueRestoredMidiStreamRacks(const std::shared_ptr<LoopTake>& take)
{
	for (const auto& rack : take->MidiStreamRacks())
	{
		if (rack.Chain) continue;
		auto job = std::make_shared<vst::RackGroupLoad>();
		job->Configuration = {rack.Channel + 1u, rack.Configuration.Entries};
		job->Depth = base::DEPTH_LOOP;
		CapturedRack capture;
		capture.Take = take;
		capture.Stream = rack.Stream;
		capture.Channel = rack.Channel;
		capture.Job = job;
		const auto ingress = std::find_if(rack.Configuration.Entries.begin(), rack.Configuration.Entries.end(),
			[&](const auto& entry) { return entry.Id == rack.Configuration.IngressPluginId; });
		capture.IngressIndex = static_cast<std::size_t>(ingress - rack.Configuration.Entries.begin());
		_capturedRacks.push_back(std::move(capture));
		_rackGroupLoads.push_back(std::move(job));
	}
}

bool StationLiveRacks::CanRetryCapturedRacks(const std::shared_ptr<LoopTake>& take) const
{
	return take && std::any_of(_capturedRacks.begin(), _capturedRacks.end(), [&](const auto& capture) {
		return capture.Retry && (capture.Source || capture.Job) && capture.Take.lock() == take;
	});
}

bool StationLiveRacks::RetryCapturedRacks(const std::shared_ptr<LoopTake>& take)
{
	bool queued = false;
	for (auto& capture : _capturedRacks)
	{
		if (!capture.Retry || capture.Take.lock() != take) continue;
		if (capture.Source)
		{
			queued |= _HandOffCapturedRack(capture);
			continue;
		}
		if (!capture.Job) continue;
		auto job = std::make_shared<vst::RackGroupLoad>();
		job->Depth = capture.Job->Depth;
		job->Configuration = capture.Job->Configuration;
		capture.Job = job;
		capture.Retry = false;
		_rackGroupLoads.push_back(std::move(job));
		queued = true;
	}
	return queued;
}

void StationLiveRacks::_CompleteCapturedRack(CapturedRack& capture, const std::shared_ptr<vst::VstChain>& chain,
	const std::shared_ptr<vst::IVstPlugin>& instrument)
{
	const auto take = capture.Take.lock();
	const auto stream = capture.Stream.lock();
	const auto loop = capture.AudioLoop.lock();
	const auto load = capture.Job;
	if (!stream || !_station._HasCaptureTake(take))
	{
		capture.Job.reset();
		capture.Source.reset();
		return;
	}

	const auto channel = load->Configuration.Channel - 1u;
	std::string ingress;
	if (capture.IngressIndex < load->Configuration.Entries.size())
		ingress = load->Configuration.Entries[capture.IngressIndex].Id;

	const io::JamFile::MidiStreamRack configuration{load->Configuration.Entries, std::move(ingress)};
	const auto publish = [&] {
		if (!capture.CopyForSharedPlayback) return _station._PublishAudioState(nullptr, chain.get());
		return _activeRackTemplate && _activeRackTemplate->Chain == capture.Source
			&& _PromoteActiveRack(std::nullopt);
	};
	const auto routed = chain && configuration.Valid() ? chain->GetPlugin(capture.IngressIndex) : nullptr;
	capture.Installed = chain;
	const auto install = [&] {
		if (!capture.CopyForSharedPlayback || (capture.Depth == base::DEPTH_LOOP && !capture.AudioOwner))
			return take->SetMidiStreamRack({stream, channel, configuration, chain}, publish);
		if (capture.AudioOwner)
			return loop && loop->InstallCapturedRack(configuration, channel, stream->Id(), chain, publish);
		return take->InstallCapturedRack(configuration, channel, stream->Id(), chain, publish);
	};
	if (!instrument || !routed || routed->Role() != vst::RenderRole::Instrument || !routed->MidiInput().Notes
		|| !vst::RackState::LatencyFeasible(*chain, _station._RackFormat().MaxChildLatency) || !install())
	{
		capture.Installed.reset();
		capture.Retry = true;
		if (capture.CopyForSharedPlayback) capture.Job.reset();
		_station._PublishAudioState();
		_rackTemplateDiagnostic = _station.Name() + " / MIDI channel " + std::to_string(capture.Channel + 1u) +
			": recorded VST rack unavailable. The capture was retained. Use Retry VST on the recorded take.";
		_ReportAutomaticRackFailure(capture.Depth, _rackTemplateDiagnostic);
		return;
	}
	load->Installed = true;
	capture.Job.reset();
	_rackTemplateDiagnostic.clear();
	if (capture.CopyForSharedPlayback)
	{
		_takeRackReturn.reset();
		capture.Source.reset();
		_initialTemplateEntries.clear();
		++_activeRackTemplateRevision;
		const auto next = vst::RackState::NextGroupChannel(channel + 1u, _OccupiedRackChannels());
		auto entries = _rackTemplate ? *_rackTemplate : configuration.Entries;
		vst::RackState::AssignGroupIdentities(entries);
		_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Successor, {next.value_or(0u), std::move(entries)}));
	}
	_station.RebuildAutomationDispatch();
}

void StationLiveRacks::_CompleteRackGroup(const std::shared_ptr<vst::RackGroupLoad>& load)
{
	if (!load || std::ranges::find(_rackGroupLoads, load) == _rackGroupLoads.end()) return;
	// A live state read can miss its exclusive SDK window. Try again on a
	// later UI pump without holding the Scene lock or spinning against audio.
	if (load->CaptureChain && !load->CaptureSucceeded && ++load->CaptureAttempts < 3u)
	{
		load->Dispatched = false;
		return;
	}

	if (load->CaptureOnly)
	{
		const auto capture = std::ranges::find(_capturedRacks, load, &CapturedRack::Job);
		std::erase(_rackGroupLoads, load);
		if (capture == _capturedRacks.end()) return;
		capture->Job.reset();
		if (!_HandOffCapturedRack(*capture, load.get())) _DeferFailedHandoff(*capture);
		return;
	}
	if (load->CaptureChain && load->CaptureSucceeded) load->Configuration.Entries = std::move(load->CapturedEntries);
	if (load == _activeRackLoad)
	{
		_CompleteActiveRack(load);
		return;
	}
	const auto capture = std::find_if(_capturedRacks.begin(), _capturedRacks.end(),
		[&](const auto& candidate) { return candidate.Job == load; });
	const bool formatMatches = load->TargetFormat == _station._RackGroupFormat();
	auto prepared = std::move(load->PreparedChain);
	const auto chain = formatMatches ? prepared : nullptr;
	const auto fail = [&](std::string diagnostic) {
		_rackTemplateDiagnostic = std::move(diagnostic);
		std::cerr << "[VST][rack] Station '" << _station.Name() << "' channel " << load->Configuration.Channel
			<< ": " << _rackTemplateDiagnostic << std::endl;
		if (load->Result)
		{
			load->Result->Diagnostic = _rackTemplateDiagnostic;
			load->Result->State = vst::RackGroupLoadResult::Status::Failed;
		}
		std::erase(_rackGroupLoads, load);
		if (load->Restoring) _AdoptAvailableLegacyTemplate();
	};
	const auto instrument = chain ? _FirstTemplateInstrument(*chain) : std::nullopt;
	const auto firstInstrument = instrument ? chain->GetPlugin(*instrument) : nullptr;
	if (capture != _capturedRacks.end())
	{
		_CompleteCapturedRack(*capture, chain, firstInstrument);
		std::erase(_rackGroupLoads, load);
		return;
	}
	if (!formatMatches) { fail("The audio format changed while the VST rack was loading. Retry the rack load."); return; }
	if (!chain) { fail("The VST rack could not be prepared. Check plugin availability, state, and latency."); return; }
	if (!firstInstrument) { fail("The VST rack has no playable MIDI instrument."); return; }

	if (load->Depth == base::DEPTH_STATION)
	{
		if (!_station._InstallStationRackGroup(load->Configuration, chain))
		{
			fail("The Station rack could not publish the reserved MIDI channel.");
			return;
		}
		_station.RebuildAutomationDispatch();
	}
	else
	{
		auto& groups = _liveRackGroups[load->Depth];
		if (!load->Restoring) groups.push_back({load->Configuration, nullptr});
		const auto found = std::find_if(groups.begin(), groups.end(), [&](const auto& group) {
			return group.Configuration.Channel == load->Configuration.Channel && !group.Configuration.Entries.empty()
				&& group.Configuration.Entries.front().GroupId == load->Configuration.Entries.front().GroupId;
		});
		if (found == groups.end())
		{
			fail("The live rack destination is no longer available.");
			return;
		}
		found->Chain = chain;
		if (!_station._PublishAudioState(nullptr, chain.get()))
		{
			if (load->Restoring) found->Chain.reset();
			else groups.erase(found);
			fail("The live rack could not publish its MIDI route.");
			return;
		}
	}
	load->Installed = true;
	if (!load->Restoring && load->Depth != base::DEPTH_STATION) _lastRackGroupChannels[load->Depth] = load->Configuration.Channel;
	if (load->Result)
	{
		load->Result->FirstInstrument = firstInstrument;
		load->Result->State = vst::RackGroupLoadResult::Status::Ready;
	}
	_rackTemplateDiagnostic.clear();
	std::erase(_rackGroupLoads, load);
	if (load->Restoring) _AdoptAvailableLegacyTemplate();
}

void StationLiveRacks::_CancelRackGroupLoads(bool preserveActiveLoad)
{
	const auto keep = preserveActiveLoad ? _activeRackLoad : nullptr;
	for (const auto& load : _rackGroupLoads)
		if (load != keep && load->Result)
		{
			load->Result->Diagnostic = "The Station rack load was cancelled.";
			load->Result->State = vst::RackGroupLoadResult::Status::Failed;
		}
	std::erase_if(_rackGroupLoads, [&](const auto& load) { return load != keep; });
	if (!keep)
	{
		_activeRackLoad.reset();
		++_activeRackTemplateRevision;
	}
	_capturedRacks.clear();
	_takeRackReturn.reset();
	_legacyTemplateDepth.reset();
	std::erase_if(_automaticRackLoadResults, [&](const auto& result) { return !keep || keep->Result != result; });
}

std::uint16_t StationLiveRacks::_OccupiedRackChannels(const LoopTake* removedTake) const
{
	auto occupied = _station._OccupiedRackChannels(removedTake);
	const auto occupy = [&](unsigned int channel) {
		if (channel >= 1u && channel <= 16u) occupied |= static_cast<std::uint16_t>(1u << (channel - 1u));
	};
	for (const auto depth : {base::DEPTH_LOOPTAKE, base::DEPTH_LOOP})
		for (const auto& group : LiveRackGroups(depth)) occupy(group.Configuration.Channel);
	if (_activeRackTemplate) occupy(_activeRackTemplate->Configuration.Channel);
	for (const auto& load : _rackGroupLoads) occupy(load->Configuration.Channel);
	return occupied;
}

bool StationLiveRacks::RoutesAvailable(const std::array<midi::MidiChannelRoute, 16>& current,
	const std::array<midi::MidiChannelRoute, 16>& proposed)
{
	_rackTemplateDiagnostic.clear();
	for (auto channel = 0u; channel < proposed.size(); ++channel)
		if (TemplateChannelReserved(channel) && current[channel].PluginIds != proposed[channel].PluginIds
			&& !proposed[channel].PluginIds.empty())
		{
			_rackTemplateDiagnostic = "The active template has reserved this MIDI channel.";
			return false;
		}
	for (const auto& load : _rackGroupLoads)
	{
		if (std::any_of(_capturedRacks.begin(), _capturedRacks.end(),
			[&](const auto& captured) { return captured.Job == load; })) continue;
		if (load->Configuration.Channel < 1u || load->Configuration.Channel > 16u) continue;
		const auto channel = load->Configuration.Channel - 1u;
		if (current[channel].PluginIds.empty() && !proposed[channel].PluginIds.empty())
		{
			_rackTemplateDiagnostic = "A VST rack load has reserved this MIDI channel.";
			return false;
		}
	}
	return true;
}

void StationLiveRacks::RetireChains() const
{
	if (_activeRackTemplate) vst::RackState::RetireChain(_activeRackTemplate->Chain);
	for (const auto& groups : _liveRackGroups)
		for (const auto& group : groups) vst::RackState::RetireChain(group.Chain);
}

void StationLiveRacks::ClearAfterReadersStopped()
{
	_CancelRackGroupLoads();
	RetireChains();
	_activeRackTemplate.reset();
	_initialTemplateEntries.clear();
	++_activeRackTemplateRevision;
	for (auto& groups : _liveRackGroups) groups.clear();
	_lastRackGroupChannels = {};
}

bool StationLiveRacks::Reconfigure(float sampleRate, unsigned int blockSize)
{
	for (const auto& groups : _liveRackGroups)
		for (const auto& group : groups)
			if (group.Chain && !group.Chain->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	return true;
}

bool StationLiveRacks::RemoveTake(const std::shared_ptr<LoopTake>& take, bool returnRack)
{
	const bool returnedRack = returnRack && _ReturnDitchedTakeRack(take);
	if (_takeRackReturn && _takeRackReturn->Take.lock() == take) _takeRackReturn.reset();
	std::erase_if(_capturedRacks, [&](const auto& capture) {
		if (capture.Take.lock() != take) return false;
		std::erase(_rackGroupLoads, capture.Job);
		return true;
	});
	return returnedRack;
}

void StationLiveRacks::VisitTransferredRacks(const TransferVisitor& visit) const
{
	for (const auto& capture : _capturedRacks)
		if (!capture.CopyForSharedPlayback)
			if (const auto installed = capture.Installed.lock())
				visit(installed, capture.AudioOwner, capture.IngressIndex);
}

void StationLiveRacks::VisitPendingStreams(const LoopTake& take,
	const std::function<void(const std::shared_ptr<midi::MidiLoop>&)>& visit) const
{
	for (const auto& capture : _capturedRacks)
		if (!capture.Retry && (capture.Source || capture.Job) && capture.Take.lock().get() == &take && capture.Installed.expired())
			visit(capture.Stream.lock());
}

std::optional<StationLiveRacks::TransferredMonitor> StationLiveRacks::TransferredMonitorFor(
	const std::shared_ptr<vst::VstChain>& chain) const
{
	const auto capture = std::ranges::find_if(_capturedRacks, [&](const auto& entry) { return entry.Installed.lock() == chain; });
	if (capture != _capturedRacks.end() && !capture->CopyForSharedPlayback)
		if (auto plugin = capture->Monitor.lock()) return TransferredMonitor{std::move(plugin), capture->Channel};
	return std::nullopt;
}

void StationLiveRacks::_ReportCaptureAdmissionFailure(const char* diagnostic)
{
	_rackTemplateDiagnostic = diagnostic;
	std::cerr << "[VST][record] " << diagnostic << '\n';
}
