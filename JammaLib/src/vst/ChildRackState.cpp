#include "ChildRackState.h"
#include "RackState.h"
#include "../base/ActionReceiver.h"
#include "../utils/StringUtils.h"

#include <algorithm>
#include <iostream>
#include <utility>

using namespace vst;
using actions::JobAction;

std::shared_ptr<VstChain> ChildRackState::_StagedOrActiveChain() const
{
	return _flipVstChain.load(std::memory_order_acquire) ? _backVstChain : _vstChain.load();
}

bool ChildRackState::_PendingChangesLocked() const noexcept
{
	return !_requests.empty() || _flipVstChain.load(std::memory_order_acquire);
}

void ChildRackState::RetireChains() const
{
	RackState::RetireChain(_vstChain.load());
	RackState::RetireChain(_backVstChain);
}

void ChildRackState::UnloadAll()
{
	std::shared_ptr<VstChain> chain, staged;
	{
		std::lock_guard lock(_slotsMutex);
		chain = _vstChain.exchange(nullptr);
		staged = std::move(_backVstChain);
		_flipVstChain.store(false, std::memory_order_release);
		_pendingVstLoads.clear();
		_pendingVstUnloads.clear();
		_requests.clear();
		_pendingDeletedVstRouteIds.clear();
		_vstSavedEntries.clear();
	}
	RackState::RetireChain(std::move(chain));
	RackState::RetireChain(std::move(staged));
}

bool ChildRackState::ReconfigureVstFormat(float sampleRate, unsigned int blockSize)
{
	const auto chain = _vstChain.load();
	if (chain && !chain->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	return !_backVstChain || _backVstChain == chain || _backVstChain->ReconfigureAudioFormat(sampleRate, blockSize);
}

void ChildRackState::ReleaseReturnedRack(const std::shared_ptr<VstChain>& chain)
{
	std::lock_guard lock(_slotsMutex);
	if (_vstChain.load() == chain) _vstChain.store(nullptr);
	if (_backVstChain == chain) _backVstChain.reset();
}

std::string ChildRackState::_QueueLoadLocked(std::wstring path, std::vector<std::uint8_t> initialState,
	std::string identity, const std::string& retrySlot)
{
	JobAction job;
	job.JobActionType = JobAction::JOB_LOADVST;
	job.VstPath = std::move(path);
	job.VstInitialState = std::move(initialState);
	job.VstIdentity = identity.empty() ? utils::GetGuid() : std::move(identity);
	job.VstManaged = !retrySlot.empty();
	job.VstRequestId = utils::GetGuid();
	if (job.VstRequestId.empty()) return {};
	_requests.emplace(job.VstRequestId, Request{ job.JobActionType, job.VstIdentity, retrySlot });
	_pendingVstLoads.push_back(std::move(job));
	++_rackRevision;
	return _pendingVstLoads.back().VstIdentity;
}

std::string ChildRackState::LoadVstPlugin(std::wstring path, std::vector<std::uint8_t> initialState)
{
	std::lock_guard lock(_slotsMutex);
	if (_vstSavedEntries.size() + _requests.size() >= RackState::MaxRackPlugins) return {};
	return _QueueLoadLocked(std::move(path), std::move(initialState), {});
}

bool ChildRackState::LoadManagedVstPlugin(std::wstring path, const std::string& identity)
{
	if (path.empty()) return false;
	std::lock_guard lock(_slotsMutex);
	const auto found = identity.empty() ? _vstSavedEntries.begin()
		: std::find_if(_vstSavedEntries.begin(), _vstSavedEntries.end(), [&](const auto& entry) { return entry.Id == identity; });
	if (found == _vstSavedEntries.end())
	{
		if (!identity.empty() || _vstSavedEntries.size() + _requests.size() >= RackState::MaxRackPlugins) return false;
		return !_QueueLoadLocked(std::move(path), {}, {}).empty();
	}
	if (_PendingChangesLocked()) return false;
	const auto chain = _StagedOrActiveChain();
	const auto index = static_cast<std::size_t>(found - _vstSavedEntries.begin());
	if (chain && chain->GetPlugin(index)) return false;
	// Replacing a failed slot does not require another slot in the rack.
	return !_QueueLoadLocked(std::move(path), {}, identity, found->Id).empty();
}

void ChildRackState::UnloadVstPlugin(std::size_t index)
{
	std::lock_guard lock(_slotsMutex);
	JobAction job;
	job.JobActionType = JobAction::JOB_UNLOADVST;
	job.VstRequestId = utils::GetGuid();
	if (job.VstRequestId.empty()) return;
	job.VstIndex = index;
	if (index < _vstSavedEntries.size()) job.VstIdentity = _vstSavedEntries[index].Id;
	_requests.emplace(job.VstRequestId, Request{ job.JobActionType, job.VstIdentity, {} });
	_pendingVstUnloads.push_back(std::move(job));
	++_rackRevision;
}

bool ChildRackState::UnloadManagedVstPlugin(const std::string& identity)
{
	const auto slot = GetVstRackSlot();
	if (slot.Pending || identity.empty() || slot.Identity != identity) return false;
	UnloadVstPlugin(0u);
	return true;
}

bool ChildRackState::OnAction(JobAction action, Format format, const std::string& ownerId)
{
	switch (action.JobActionType)
	{
	case JobAction::JOB_LOADVST: return _Load(std::move(action), format, ownerId);
	case JobAction::JOB_UNLOADVST: return _Unload(action);
	default: return false;
	}
}

bool ChildRackState::CommitChain()
{
	if (!_flipVstChain.load(std::memory_order_acquire)) return false;
	std::lock_guard lock(_slotsMutex);
	if (!_flipVstChain.exchange(false, std::memory_order_acq_rel)) return false;
	for (auto& route : _midiRouting.Routes)
		for (const auto& identity : _pendingDeletedVstRouteIds) std::erase(route.PluginIds, identity);
	_pendingDeletedVstRouteIds.clear();
	_vstChain.store(_backVstChain);
	return true;
}

void ChildRackState::AppendPendingJobs(std::vector<JobAction>& jobs, const std::string& ownerId,
	base::ActionReceiver& receiver)
{
	std::lock_guard lock(_slotsMutex);
	for (auto* pending : { &_pendingVstUnloads, &_pendingVstLoads })
	{
		for (auto& job : *pending)
		{
			job.SourceId = ownerId;
			job.Receiver = receiver.shared_from_this();
			jobs.push_back(std::move(job));
		}
		pending->clear();
	}
}

void ChildRackState::SetAllowedMidiChannels(const std::vector<int>& channels)
{
	midi::MidiChannelList filtered(channels);
	const auto removed = static_cast<std::uint16_t>(_midiRouting.Mask & ~filtered.Mask);
	for (auto channel = 0u; channel < _midiRouting.Routes.size(); ++channel)
		if (removed & (1u << channel)) _midiRouting.Routes[channel] = {};
	_midiRouting.Channels = std::move(filtered.Channels);
	_midiRouting.Mask = filtered.Mask;
	++_rackRevision;
}

bool ChildRackState::SetMidiChannelRoutes(MidiRoutes routes, std::uint64_t revision)
{
	if (revision != Revision()) return false;
	std::string diagnostic;
	const auto allowed = RackState::ValidateChannelRoutes(routes, _midiRouting.Routes,
		GetVstRackSlots(), _midiRouting.Channels, diagnostic);
	if (!allowed) return false;
	SetAllowedMidiChannels(*allowed);
	_midiRouting.Routes = std::move(routes);
	return true;
}

bool ChildRackState::RestoreMidiRouting(const std::vector<int>& channels, MidiRoutes routes)
{
	{
		std::lock_guard lock(_slotsMutex);
		if (!io::JamFile::ValidSavedRouting(_vstSavedEntries, routes)) return false;
	}
	SetAllowedMidiChannels(channels);
	_midiRouting.Routes = std::move(routes);
	return true;
}

bool ChildRackState::TransferCapturedRack(ChildRackState& target, std::string streamId)
{
	if (&target == this || streamId.empty()) return false;
	std::scoped_lock lock(_slotsMutex, target._slotsMutex);
	if (_PendingChangesLocked() || target._PendingChangesLocked() || _midiRouting.CapturedStream.empty() ||
		!_vstChain.load() || target._vstChain.load() || !target._vstSavedEntries.empty()) return false;
	// The preceding Station render keeps its chain lease until the whole graph switches.
	target._vstChain.store(_vstChain.exchange(nullptr));
	target._backVstChain = std::move(_backVstChain);
	target._vstSavedEntries.swap(_vstSavedEntries);
	std::swap(target._midiRouting, _midiRouting);
	target._midiRouting.CapturedStream = std::move(streamId);
	++_rackRevision;
	++target._rackRevision;
	return true;
}

bool ChildRackState::InstallCapturedRack(const io::JamFile::MidiStreamRack& rack, unsigned int channel,
	std::string streamId, const std::shared_ptr<VstChain>& chain, const std::function<bool()>& publish)
{
	if (channel >= 16u || streamId.empty() || !rack.Valid() || !chain || chain->NumPlugins() != rack.Entries.size()) return false;
	MidiRouting routing{{static_cast<int>(channel + 1u)}, static_cast<std::uint16_t>(1u << channel),
		{}, std::move(streamId)};
	routing.Routes[channel].PluginIds = {rack.IngressPluginId};

	std::lock_guard lock(_slotsMutex);
	if (!_vstSavedEntries.empty() || !_requests.empty() || _vstChain.load()) return false;
	_vstSavedEntries = rack.Entries;
	std::swap(_midiRouting, routing);
	_vstChain.store(chain);
	if (publish())
	{
		++_rackRevision;
		return true;
	}
	_vstChain.store(nullptr);
	_vstSavedEntries.clear();
	std::swap(_midiRouting, routing);
	return false;
}

bool ChildRackState::LoadVstPluginSynchronously(io::JamFile::VstEntry saved, Format format, const std::string& ownerId, bool retainUnavailable)
{
	// Startup still owns this rack exclusively.
	const auto path = utils::DecodeUtf8(saved.Path);
	auto plugin = vst::MakePluginForPath(path);
	bool loaded = plugin->PreInit(path)
		&& plugin->Load(path, format.SampleRate, format.BlockSize, format.Channels, format.Layout);

	plugin->SetStateId(saved.Id);
	if (loaded)
	{
		const auto failure = vst::RackState::RestoreUnpublishedState(*plugin, saved.DecodeState(), !saved.State.empty());
		loaded = failure == nullptr;
		if (!loaded)
			std::cerr << "[ERROR][VST][restore] owner='" << ownerId << "' path='" << saved.Path
				<< "' id='" << plugin->StateId() << "' reason=" << failure << "; saved state retained" << std::endl;
		else
		{
			plugin->SetBypassed(saved.Bypass);
			plugin->SetAudioEnabled(saved.AudioEnabled);
			plugin->SetMidiEnabled(saved.MidiEnabled);
		}
	}
	saved.Id = plugin->StateId();
	if (!loaded) { vst::QueueForUiThreadDestroy(std::move(plugin)); plugin.reset(); }
	if (!loaded && !retainUnavailable) return false;

	const auto chain = _vstChain.load();
	auto replacement = std::make_shared<VstChain>();
	if (chain) replacement->AppendSlots(*chain);
	replacement->AddSlot(std::move(plugin));
	_vstChain.store(std::move(replacement), std::memory_order_release);
	_vstSavedEntries.push_back(std::move(saved));
	++_rackRevision;
	return loaded;
}

std::optional<io::JamFile::VstEntry> ChildRackState::_BeginLoad(const JobAction& action)
{
	if (action.VstRequestId.empty())
	{
		if (action.VstManaged) return std::nullopt;
		return io::JamFile::VstEntry{};
	}

	std::lock_guard lock(_slotsMutex);
	const auto request = _requests.find(action.VstRequestId);
	if (request == _requests.end() || !request->second.Matches(action)) return std::nullopt;

	request->second.Started = true;
	if (!action.VstManaged) return io::JamFile::VstEntry{};
	const auto retry = std::find_if(_vstSavedEntries.begin(), _vstSavedEntries.end(),
		[&](const auto& entry) { return entry.Id == request->second.RetrySlot; });
	if (retry != _vstSavedEntries.end()) return *retry;
	_requests.erase(request);
	return std::nullopt;
}

bool ChildRackState::_Load(JobAction action, Format format, const std::string& ownerId)
{
	auto initial = _BeginLoad(action);
	if (!initial)
	{
		if (action.PreInitPlugin) QueueForUiThreadDestroy(std::move(action.PreInitPlugin));
		return false;
	}
	auto saved = std::move(*initial);
	const auto retryId = saved.Id;
	auto path = utils::EncodeUtf8(action.VstPath);
	const bool samePath = saved.Path == path;
	const bool restoreSavedState = samePath && action.VstInitialState.empty() && !saved.State.empty();
	const auto decoded = restoreSavedState ? saved.DecodeState() : std::vector<std::uint8_t>{};
	const auto& state = action.VstInitialState.empty() ? decoded : action.VstInitialState;
	auto plugin = action.PreInitPlugin ? action.PreInitPlugin : vst::MakePluginForPath(action.VstPath);
	bool loaded = plugin->Load(action.VstPath, format.SampleRate, format.BlockSize, format.Channels, format.Layout);
	if (action.VstIdentity.empty()) action.VstIdentity = plugin->StateId();
	plugin->SetStateId(action.VstIdentity);
	saved.Id = action.VstIdentity;
	if (loaded)
	{
		const auto failure = vst::RackState::RestoreUnpublishedState(*plugin, state, restoreSavedState);
		loaded = failure == nullptr;
		if (!loaded)
			std::cerr << "[ERROR][VST][load] owner='" << ownerId << "' path='" << path
				<< "' id='" << saved.Id << "' reason=" << failure << "; saved state retained" << std::endl;
		else if (action.VstManaged)
		{
			plugin->SetBypassed(saved.Bypass);
			plugin->SetAudioEnabled(saved.AudioEnabled);
			plugin->SetMidiEnabled(saved.MidiEnabled);
		}
	}
	if (!loaded) vst::QueueForUiThreadDestroy(std::move(plugin));
	// A failed replacement leaves the original preset paired with its module path.
	if (loaded || saved.State.empty())
	{
		if (!action.VstInitialState.empty())
			saved.State = io::JamFile::VstEntry::EncodeState(action.VstInitialState);
		else if (!samePath)
			saved.State.clear();
		saved.Path = std::move(path);
	}
	std::unique_lock lock(_slotsMutex);
	const bool cancelled = !action.VstRequestId.empty() && !_requests.erase(action.VstRequestId);
	const auto retry = action.VstManaged ? std::find_if(_vstSavedEntries.begin(), _vstSavedEntries.end(),
		[&](const auto& entry) { return entry.Id == retryId; }) : _vstSavedEntries.end();
	if (cancelled || (action.VstManaged && retry == _vstSavedEntries.end()))
	{
		lock.unlock();
		if (plugin) QueueForUiThreadDestroy(std::move(plugin));
		return false;
	}
	// Multiple serialized jobs can complete before the UI publishes. Compose
	// against the latest delivered chain so no earlier edit is discarded.
	const auto chain = _StagedOrActiveChain();
	auto replacement = std::make_shared<VstChain>();
	if (chain) replacement->AppendSlots(*chain);
	if (action.VstManaged)
	{
		const auto index = static_cast<std::size_t>(retry - _vstSavedEntries.begin());
		replacement->ReplaceSlot(index, std::move(plugin));
		*retry = std::move(saved);
	}
	else
	{
		replacement->AddSlot(std::move(plugin));
		_vstSavedEntries.push_back(std::move(saved));
	}
	_backVstChain = std::move(replacement);
	++_rackRevision;
	_flipVstChain.store(true, std::memory_order_release);
	return true;
}

bool ChildRackState::_Unload(const JobAction& action)
{
	std::lock_guard lock(_slotsMutex);
	if (!action.VstRequestId.empty())
	{
		const auto request = _requests.find(action.VstRequestId);
		if (request == _requests.end() || !request->second.Matches(action)) return false;
		_requests.erase(request);
	}
	const auto chain = _StagedOrActiveChain();
	// Identity is captured when requested. An index alone can drift while queued.
	auto removeIndex = _vstSavedEntries.size();
	for (size_t i = 0u; i < _vstSavedEntries.size(); ++i)
		if (!action.VstIdentity.empty() && _vstSavedEntries[i].Id == action.VstIdentity) { removeIndex = i; break; }
	if (removeIndex < _vstSavedEntries.size())
	{
		auto replacement = std::make_shared<vst::VstChain>();
		if (chain) for (size_t i = 0u; i < chain->NumPlugins(); ++i)
		{
			auto existing = chain->GetPlugin(i);
			if (i == removeIndex) { if (existing) vst::QueueForUiThreadDestroy(std::move(existing)); }
			else replacement->AddSlot(std::move(existing), chain->SlotGroupId(i));
		}
		_pendingDeletedVstRouteIds.push_back(_vstSavedEntries[removeIndex].Id);
		_vstSavedEntries.erase(_vstSavedEntries.begin() + static_cast<std::ptrdiff_t>(removeIndex));
		_backVstChain = std::move(replacement);
		++_rackRevision;
		_flipVstChain.store(true, std::memory_order_release);
	}
	return true;
}

vst::VstRackSlot ChildRackState::GetVstRackSlot() const
{
	vst::VstRackSlot slot;
	std::lock_guard<std::mutex> lock(_slotsMutex);
	slot.Pending = _PendingChangesLocked();
	if (_vstSavedEntries.empty()) return slot;
	const auto& entry = _vstSavedEntries.front();
	slot.Path = utils::DecodeUtf8(entry.Path);
	slot.Identity = entry.Id;
	const auto chain = _vstChain.load(std::memory_order_acquire);
	slot.Plugin = chain ? chain->GetPlugin(0u) : nullptr;
	slot.Failed = !slot.Plugin;
	return slot;
}

std::vector<vst::VstRackSlot> ChildRackState::GetVstRackSlots(std::size_t offset) const
{
	std::lock_guard<std::mutex> lock(_slotsMutex);
	const auto chain = _StagedOrActiveChain();
	std::vector<vst::VstRackSlot> result;
	for (auto i = std::min(offset, _vstSavedEntries.size()); i < _vstSavedEntries.size() && result.size() < RackState::MaxRackPlugins; ++i)
	{
		vst::VstRackSlot slot;
		slot.Identity = _vstSavedEntries[i].Id;
		slot.Path = utils::DecodeUtf8(_vstSavedEntries[i].Path);
		slot.Plugin = chain ? chain->GetPlugin(i) : nullptr;
		slot.Pending = _PendingChangesLocked();
		slot.Failed = !slot.Plugin && !slot.Pending;
		result.push_back(std::move(slot));
	}
	return result;
}

bool ChildRackState::MoveSlot(const RackMove& move, RackMove::Scope scope, const std::string& ownerId)
{
	std::lock_guard<std::mutex> lock(_slotsMutex);
	if (!_requests.empty()
		|| !move.Valid(scope, ownerId, Revision(), _vstSavedEntries)) return false;
	const auto chain = _StagedOrActiveChain();
	auto replacement = move.Stage(chain, _vstSavedEntries);
	if (!replacement) return false;
	_backVstChain = std::move(replacement);
	++_rackRevision;
	_flipVstChain.store(true, std::memory_order_release);
	return true;
}

std::vector<io::JamFile::VstEntry> ChildRackState::VstEntries(const vst::SavedStateLookup* savedState) const
{
	std::shared_ptr<vst::VstChain> chain;
	std::vector<io::JamFile::VstEntry> entries;
	{
		std::lock_guard lock(_slotsMutex);
		entries = _vstSavedEntries;
		chain = _StagedOrActiveChain();
	}
	return vst::RackState::SaveEntries(chain.get(), std::move(entries), savedState);
}

std::shared_ptr<vst::IVstPlugin> ChildRackState::GetVstPlugin(size_t index) const
{
	auto chain = _vstChain.load(std::memory_order_acquire);
	if (!chain)
		return nullptr;

	return chain->GetPlugin(index);
}
