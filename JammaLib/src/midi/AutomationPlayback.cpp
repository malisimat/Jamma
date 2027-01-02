#include "AutomationPlayback.h"
#include <atomic>
#include <cmath>
#include "MidiLoop.h"
#include "MidiRouter.h"
#include "../engine/LoopTake.h"
#include "../vst/VstChain.h"

using midi::AutomationPlayback;

void AutomationPlayback::Rebuild(const std::vector<std::shared_ptr<engine::LoopTake>>& takes,
	const std::shared_ptr<vst::VstChain>& stationChain)
{
	// Scene-serialized non-audio ownership. Resolve observers against owning
	// chains before dereferencing; snapshots pin processors, loops and anchors.
	auto snapshot = std::make_shared<AutomationDispatchSnapshot>();
	snapshot->Generation = _nextAutomationDispatchGeneration++;

	for (const auto& take : takes)
	{
		if (!take)
			continue;

		for (const auto& midiLoop : take->GetMidiLoopSnapshot())
		{
			if (!midiLoop)
				continue;

			for (std::size_t laneIdx = 0u; laneIdx < midi::MidiLoop::MaxAutomationLanes; ++laneIdx)
			{
				if (snapshot->Count >= MaxAutomationDispatches)
					break;

				auto& lane = midiLoop->GetLane(laneIdx);
				if (!lane.Mapping.IsActive())
					continue;
				auto& target = lane.Mapping.SavedTarget;
				std::size_t pluginIndex = 0u;
				std::shared_ptr<vst::IVstPlugin> plugin;
				std::string scope;
				unsigned int loopIndex = 0u;
				if ((target.Scope.empty() || target.Scope == "station") && stationChain)
				{
					plugin = stationChain->FindPlugin(lane.Mapping.TargetPlugin, target.PluginId, pluginIndex);
					if (plugin) scope = "station";
				}
				if (!plugin && (target.Scope.empty() || target.Scope == "take"))
				{
					plugin = take->FindVstPlugin(lane.Mapping.TargetPlugin, target.PluginId, pluginIndex);
					// New rack per take transfers the processor, not the source
					// timeline. Only follow its explicit replacement relationship.
					if (!plugin && target.Scope == "take" && !target.PluginId.empty())
						for (const auto& replacement : takes)
						{
							if (!replacement || replacement->CapturedMidiStreamId().empty() ||
								!replacement->Replaces(*take, takes)) continue;
							auto moved = replacement->FindVstPlugin(nullptr, target.PluginId, pluginIndex);
							if (!moved) continue;
							if (plugin) { plugin.reset(); break; }
							plugin = std::move(moved);
						}
					if (plugin) scope = "take";
				}
				if (!plugin && (target.Scope.empty() || target.Scope == "loop"))
				{
					const auto& loops = take->GetLoops();
					for (std::size_t index = 0u; index < loops.size(); ++index)
					{
						if (!loops[index]) continue;
						plugin = loops[index]->FindVstPlugin(lane.Mapping.TargetPlugin, target.PluginId, pluginIndex);
						if (plugin) { scope = "loop"; loopIndex = static_cast<unsigned int>(index); break; }
					}
				}
				if (!plugin) continue; // Retain saved identity/curve, publish no unsafe observer.
				const auto generation = plugin->ControlGeneration();
				if (!target.Class.empty())
				{
					const auto control = plugin->Describe(target.NativeId);
					if (!control || control->Name != target.Name || control->Class != target.Class) continue;
					vst::IVstPlugin::PluginCallGuard guard(*plugin);
					if (!guard || generation != plugin->ControlGeneration() || !plugin->ResolveControl(target.NativeId, lane.Mapping.TargetParameterIndex)) continue;
				}
				lane.ResolveTarget(plugin);
				lane.Mapping.TargetPlugin = plugin.get();
				target.Scope = scope;
				target.PluginId = plugin->StateId();
				target.PluginIndex = static_cast<unsigned int>(pluginIndex);
				target.LoopIndex = loopIndex;

				const auto count = snapshot->Count++;
				snapshot->Plugins[count] = plugin;
				snapshot->Takes[count] = take;
				snapshot->Loops[count] = midiLoop;
				auto& entry = snapshot->Entries[count];
				entry.plugin = plugin.get();
				entry.paramIdx = lane.Mapping.TargetParameterIndex;
				if (!target.Class.empty()) entry.Native = target.NativeId;
				entry.MapGeneration = generation;
				entry.Binding = lane.Binding.load();
				entry.lane = &lane;
				entry.loopLengthSamps = midiLoop->LoopLengthSamps();
				entry.automationGlobalSampleOrigin = midiLoop->AutomationGlobalSampleOrigin();
				entry.take = take.get();
			}
		}
	}

	_automationDispatch.store(std::move(snapshot), std::memory_order_release);
}

AutomationPlayback::Prepared AutomationPlayback::PrepareRemoval(const Retain& retain)
{
	// Keep audible mappings intact for the very first block. Re-resolving
	// saved identities and remapping editor indices can then run off the gate.
	const auto current = _automationDispatch.load();
	if (!current) return {};
	auto next = std::make_shared<AutomationDispatchSnapshot>();
	next->Generation = _nextAutomationDispatchGeneration++;
	for (size_t i = 0; i < current->Count; ++i)
	{
		if (!retain(current->Takes[i], current->Loops[i], current->Entries[i].plugin)) continue;
		const auto slot = next->Count++;
		next->Entries[slot] = current->Entries[i];
		next->Takes[slot] = current->Takes[i];
		next->Loops[slot] = current->Loops[i];
		next->Plugins[slot] = current->Plugins[i];
	}
	return next;
}

void AutomationPlayback::ProcessBlock(std::uint32_t blockStartSample,
	std::uint32_t numSamps) noexcept
{
	const auto snapshot = _automationDispatch.borrow();
	if (!snapshot)
		return;

	// Detect a newly published list and reset per-entry playback state so
	// stale cursors and last-values from the previous list are never used.
	if (snapshot->Generation != _automationDispatchGeneration)
	{
		_automationDispatchGeneration = snapshot->Generation;
		for (auto& s : _automationPlaybackState)
		{
			s.cursorIdx = 0u;
			s.stateGeneration = 0u;
			s.lastValue = -2.0f;
		}
	}

	const auto count = snapshot->Count;
	auto dispatchSample = blockStartSample + ((numSamps > 0u) ? (numSamps - 1u) : 0u);

	for (std::size_t i = 0u; i < count; ++i)
	{
		const auto& entry = snapshot->Entries[i];
		if (!entry.plugin || !entry.lane || (entry.take && entry.take->IsCaptureCancelled()))
			continue;

		// Editor-driven recording leaves a short per-parameter cool-down so a just
		// dragged parameter is not snapped back to its recorded curve the instant
		// automation record is released. Only the matching (plugin, parameter) pair
		// is held off; all other automation plays normally. Sample-domain deadline,
		// so the audio thread never reads a wall clock.
		if (midi::MidiRouter::IsParameterSuppressed(entry.plugin, entry.paramIdx, dispatchSample))
		{
			_automationPlaybackState[i].lastValue = -2.f;
			continue;
		}

		// Apply the live anchor correction from the owning LoopTake. The frozen
		// automationGlobalSampleOrigin was baked at dispatch rebuild; the correction accumulates
		// remote NINJAM wrap re-anchor deltas without requiring a rebuild.
		const std::int32_t correction = entry.take ? entry.take->MidiAnchorCorrection() : 0;
		const auto effectiveAutomationGlobalSampleOrigin = entry.automationGlobalSampleOrigin
			+ static_cast<std::uint32_t>(correction);
		const auto sourcePosition = entry.take && entry.take->HasPlaybackRateBlock()
			? entry.take->MidiSourcePhaseAtFrame(numSamps ? numSamps - 1u : 0u, entry.loopLengthSamps)
			: static_cast<double>(dispatchSample - effectiveAutomationGlobalSampleOrigin);
		const double frac = (entry.loopLengthSamps > 0u)
			? std::fmod(
				sourcePosition,
				static_cast<double>(entry.loopLengthSamps))
					/ static_cast<double>(entry.loopLengthSamps)
			: 0.0;

		auto& state = _automationPlaybackState[i];
		const auto val = entry.lane->ValueAtCursor(frac, state.cursorIdx);
		if (!val || entry.Binding != entry.lane->Binding.load()) continue;

		const auto generation = entry.plugin->AutomationGeneration();
		if (generation != state.stateGeneration || std::abs(*val - state.lastValue) > AutomationEpsilon)
		{
			vst::IVstPlugin::PluginCallGuard call(*entry.plugin);
			if (!call) continue;
			unsigned index = entry.paramIdx;
			if (entry.Native && (entry.plugin->ControlGeneration() != entry.MapGeneration ||
				!entry.plugin->ResolveControl(*entry.Native, index) || index != entry.paramIdx)) continue;
			entry.plugin->SetPlaybackParameter(index, *val);
			state.lastValue = *val;
			state.stateGeneration = generation;
		}
	}
}

void AutomationPlayback::ClearAfterReadersStopped()
{
	_automationDispatch.store(nullptr);
	_automationDispatch.collect();
}

std::shared_ptr<midi::MidiLoop> AutomationPlayback::LastRecordedLoop(const std::shared_ptr<engine::LoopTake>& take)
{
	std::shared_ptr<midi::MidiLoop> last;
	if (!take)
		return last;

	for (const auto& loop : take->GetMidiLoopSnapshot())
	{
		if (loop && loop->LoopLengthSamps() > 0u)
			last = loop;
	}
	return last;
}

AutomationPlayback::EditorTarget AutomationPlayback::MappedTarget(const vst::IVstPlugin* plugin, unsigned parameter) const
{
	const auto snapshot = _automationDispatch.load();
	if (snapshot) for (std::size_t i = 0; i < snapshot->Count; ++i)
	{
		const auto& entry = snapshot->Entries[i];
		if (entry.plugin == plugin && entry.paramIdx == parameter &&
			entry.MapGeneration == plugin->ControlGeneration() && entry.Binding == entry.lane->Binding.load())
			return {snapshot->Loops[i], snapshot->Takes[i]};
	}
	return {};
}

AutomationPlayback::EditorTarget AutomationPlayback::ResolveEditorTarget(const vst::IVstPlugin* plugin,
	const std::vector<std::shared_ptr<engine::LoopTake>>& takes, const std::shared_ptr<vst::VstChain>& ownerChain)
{
	if (!plugin)
		return {};

	// Take-level ownership: record into the owning take's last recorded loop.
	for (const auto& take : takes)
	{
		if (take && take->OwnsPlugin(plugin))
		{
			if (auto loop = LastRecordedLoop(take))
				return {std::move(loop), take};
		}
	}

	// The parent chain records into the last recorded MIDI loop across its takes.
	if (ownerChain && ownerChain->ContainsPlugin(plugin))
	{
		EditorTarget last;
		for (const auto& take : takes)
		{
			if (auto loop = LastRecordedLoop(take))
				last = {std::move(loop), take};
		}
		return last;
	}

	return {};
}
