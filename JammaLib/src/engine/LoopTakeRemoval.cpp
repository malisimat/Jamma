#include "LoopTake.h"
#include "../graphics/MidiModel.h"
#include "../gui/GuiSlider.h"
#include "../vst/RackState.h"
#include "../vst/RackFreeze.h"
#include <algorithm>

using namespace engine;

std::optional<LoopTake::ChildEdit> LoopTake::PrepareChildRemoval(
	const std::vector<std::shared_ptr<Loop>>& removedAudio,
	const std::vector<std::shared_ptr<midi::MidiLoop>>& removedMidi) const
{
	std::scoped_lock lock(_midiCaptureMutex);
	if (IsCaptureCancelled() || IsArmed() || HasPendingTriggerCapture() || FirstMasterActivationPending() ||
		PendingChildMembership() || _loopsNeedUpdating.load() || _pendingCompletionGeneration.load() ||
		PendingRackChanges() || _loops.size() != _audioBuffers.size() || _loops.size() != _audioMixers.size() ||
		(!_recordInputChannels.empty() && _recordInputChannels.size() != _loops.size()) ||
		_midiLoops.size() != _midiLoopChannels.size() || _midiLoops.size() != _midiLoopDevices.size() ||
		(removedAudio.empty() && removedMidi.empty())) return {};

	ChildEdit edit;
	edit.RemovedAudio = removedAudio;
	edit.RemovedMidi = removedMidi;
	auto& state = *edit.Audio;
	std::vector<std::optional<unsigned>> lanes(_loops.size());
	std::vector<double> levels;
	for (unsigned i = 0; i < _loops.size(); ++i)
	{
		const auto& loop = _loops[i];
		if (!loop || loop->PendingRackChanges()) return {};
		if (std::ranges::find(removedAudio, loop) != removedAudio.end())
		{
			if (auto chain = loop->PreparedVstChain()) edit.Retired.push_back(chain);
			continue;
		}
		lanes[i] = static_cast<unsigned>(state.Loops.size());
		state.Loops.push_back(loop);
		state.AudioBuffers.push_back(_audioBuffers[i]);
		state.OutputMixers.push_back(_audioMixers[i]);
		levels.push_back(loop->Mixer()->UnmutedLevel());
		if (!_recordInputChannels.empty()) state.RecordInputChannels.push_back(_recordInputChannels[i]);
	}
	for (unsigned i = 0; i < _midiLoops.size(); ++i)
	{
		if (std::ranges::find(removedMidi, _midiLoops[i]) != removedMidi.end()) continue;
		edit.Streams.push_back(_midiLoops[i]);
		edit.Channels.push_back(_midiLoopChannels[i]);
		edit.Devices.push_back(_midiLoopDevices[i]);
	}
	if (state.Loops.size() + removedAudio.size() != _loops.size() ||
		edit.Streams.size() + removedMidi.size() != _midiLoops.size() ||
		(state.Loops.empty() && edit.Streams.empty())) return {};
	for (const auto& rack : _midiStreamRacks)
		if (std::ranges::find(removedMidi, rack.Stream) == removedMidi.end()) edit.Racks.push_back(rack);
		else if (rack.Chain) edit.Retired.push_back(rack.Chain);

	// Only compact internal lanes. Output mixers still address the original Station buses.
	// A custom crossfeed into a disappearing lane cannot be preserved by guessing a bus.
	if (!removedAudio.empty()) for (const auto& loop : state.Loops)
	{
		auto params = loop->Mixer()->GetBehaviourParams();
		if (auto wire = std::get_if<audio::WireMixBehaviourParams>(&params))
		{
			for (auto& lane : wire->Channels)
			{
				if (lane >= lanes.size() || !lanes[lane]) return {};
				lane = *lanes[lane];
			}
		}
		else if (auto pan = std::get_if<audio::PanMixBehaviourParams>(&params))
		{
			std::vector<float> compact(state.Loops.size());
			for (unsigned i = 0; i < pan->ChannelLevels.size(); ++i)
				if (pan->ChannelLevels[i] != 0.f)
				{
					if (i >= lanes.size() || !lanes[i]) return {};
					compact[*lanes[i]] = pan->ChannelLevels[i];
				}
			pan->ChannelLevels = std::move(compact);
		}
		else return {};
		edit.Wiring.push_back(std::visit(audio::MixerBehaviourFactory{}, params));
	}
	state.LoopRoutes.reserve(state.Loops.size());
	const auto leafCount = static_cast<unsigned>(state.Loops.size());
	for (unsigned i = 0; i < leafCount; ++i)
	{
		const auto& loop = state.Loops[i];
		if (removedAudio.empty()) state.LoopRoutes.push_back({loop->LoopChannel(), loop->Mixer()->CopyBehaviour(leafCount)});
		else state.LoopRoutes.push_back({i, edit.Wiring[i]->Clone(leafCount)});
	}
	for (const auto& [left, balance] : _stereoLinks)
		if (left + 1 < lanes.size() && lanes[left] && lanes[left + 1])
		{
			edit.Links.push_back({*lanes[left], balance});
			if (std::ranges::find(_capturePairs, left) != _capturePairs.end())
				edit.CapturePairs.push_back(*lanes[left]);
		}
	auto rows = audio::AudioMixer::SaveOutputRoutes(state.OutputMixers);
	if (!audio::StereoLayout::ValidLevels(edit.Links, levels) || !_CanRoute(edit.Links, rows)) return {};
	state.OrdinaryAudioCapture = _ordinaryAudioCapture && _triggerCaptureConfigured && edit.Streams.empty();
	if (state.Loops.empty())
	{
		const auto width = (std::max)(2u, NumBusChannels());
		for (unsigned i = 0; i < width; ++i)
		{
			if (i < _generatorMixers.size()) state.OutputMixers.push_back(_generatorMixers[i]);
			else
			{
				audio::MergeMixBehaviourParams merge;
				merge.Channels.push_back(i);
				auto mixer = std::make_shared<audio::AudioMixer>(GetMixerParams(_sizeParams.Size, merge));
				mixer->SetStationMuteControl(_stationMuteControl);
				mixer->SetUnmutedLevel(1.0);
				state.OutputMixers.push_back(std::move(mixer));
			}
		}
		rows = audio::AudioMixer::SaveOutputRoutes(state.OutputMixers);
	}
	state.Mix = std::make_shared<audio::RackMix>();
	state.Mix->Publish(edit.Links.empty() ? std::vector<double>{} : levels, &rows);
	const auto width = static_cast<unsigned>(state.OutputMixers.size());
	if (!removedAudio.empty())
	{
		// Stream instruments and take generators render into positional output
		// lanes shared with the audio Loops. Compaction could drop their right
		// channel or move a surviving voice to another bus, even at the same
		// processor width. Missing processors cannot prove a safe layout.
		if (!edit.Racks.empty()) return {};
		for (const auto& slot : GetVstRackSlots())
			if (!slot.Plugin) return {};
		if (const auto chain = _vstRack.ActiveChain())
		{
			for (size_t i = 0; i < chain->NumPlugins(); ++i)
			{
				const auto plugin = chain->GetPlugin(i);
				if (!plugin || plugin->Role() != vst::RenderRole::Effect || plugin->HostedChannelCount() > width)
					return {};
			}
			if (const auto pass = chain->Freeze().Current(); pass && pass->Audio.Layout.Channels != width) return {};
		}
	}
	if (!removedMidi.empty())
	{
		edit.MidiSnapshot = std::make_shared<const MidiLoopSnapshot>(edit.Streams);
		for (const auto& stream : edit.RemovedMidi)
			for (size_t i = 0; i < midi::MidiLoop::MaxAutomationLanes; ++i)
				if (auto& lane = stream->GetLane(i); lane.Mapping.IsActive())
					if (auto target = lane.ResolvedTarget.lock()) edit.InvalidatedAutomationTargets.push_back(std::move(target));
		std::ranges::sort(edit.InvalidatedAutomationTargets);
		const auto duplicates = std::ranges::unique(edit.InvalidatedAutomationTargets);
		edit.InvalidatedAutomationTargets.erase(duplicates.begin(), duplicates.end());
	}
	_PrepareScratch(state, width);
	return edit;
}

void LoopTake::PrepareChildRemovalAdoption(base::PreparedAudioAdoptions& adoptions, const ChildEdit& edit)
{
	if (edit.MidiSnapshot) adoptions.Prepare(_midiLoopSnapshot, edit.MidiSnapshot);
	adoptions.Prepare(_audioState, edit.Audio);
}

void LoopTake::AdoptChildRemovalAtAudioBoundary(ChildEdit& edit) noexcept
{
	for (const auto& stream : edit.RemovedMidi)
	{
		stream->RequestHeldFlush();
		stream->InvalidateAutomationBindings();
	}
	for (const auto& target : edit.InvalidatedAutomationTargets) target->MarkEdited();
	if (edit.MidiSnapshot)
	{
		if (edit.MidiSnapshot->empty())
		{
			_midiVisualLoopLength.store(0);
			_midiVisualPlayIndex.store(0);
		}
		_midiLoopSnapshot.AdoptPreparedAtAudioBoundary(edit.MidiSnapshot.get());
	}
	_audioState.AdoptPreparedAtAudioBoundary(edit.Audio.get());
}

void LoopTake::CommitChildRemoval(ChildEdit& edit)
{
	// The Station has adopted the prepared snapshots before transferring ownership.
	const auto& state = *edit.Audio;
	if (_loops != state.Loops)
	{
		for (unsigned i = 0; i < state.Loops.size(); ++i)
		{
			state.Loops[i]->SetLoopChannel(i);
			state.Loops[i]->Mixer()->ExchangeBehaviour(edit.Wiring[i]);
		}
		_backLoops = state.Loops;
		_backAudioBuffers = _audioBuffers = state.AudioBuffers;
		if (_backLoops.empty())
		{
			_generatorMixers = state.OutputMixers;
			_audioMixers.clear();
		}
		else _audioMixers = state.OutputMixers;
		_backAudioMixers = _audioMixers;
		_recordInputChannels = state.RecordInputChannels;
		_capturePairs = std::move(edit.CapturePairs);
		_stereoLinks = std::move(edit.Links);
		_loops = _backLoops;
	}
	if (_midiLoops != edit.Streams)
	{
		// Quick Learn follows the recorded stream through compaction, including
		// when an empty sibling inherits the removed stream's display index.
		for (auto i = _arpAttacks.size(); i > 0; --i)
			if (std::ranges::find(edit.RemovedMidi, _midiLoops[i - 1]) != edit.RemovedMidi.end())
				_arpAttacks.erase(_arpAttacks.begin() + (i - 1));
		_midiLoops = std::move(edit.Streams);
		_midiLoopChannels = std::move(edit.Channels);
		_midiLoopDevices = std::move(edit.Devices);
		_midiStreamRacks = std::move(edit.Racks);
		_midiRecordSeeds.clear();
		_midiOverdubSession.Reset();
		_midiLoopSnapshot.store(std::move(edit.MidiSnapshot));
	}
	_mix = state.Mix;
	_audioState.store(edit.Audio);
	_changesMade = true;
	if (_automationTopologyChanged) _automationTopologyChanged();
}

// Copy the current trajectory before the source loses any streams. Capture
// history stays with the original take and is never copied on audio.
void LoopTake::_AdoptSplitPlaybackAtAudioBoundary(const LoopTake& source) noexcept
{
	// The pending group mute has just been applied. A split has no replacement
	// link of its own, so retain any suppression as ordinary take mute.
	if (source.IsUserOrSourceMuted())
	{
		SetGroupMutedAudio(true);
		_masterMixer->Mute();
		_masterMixer->InitialiseMuteBeforePlayback();
	}
	_recordingBaselinePacked.store(source._recordingBaselinePacked.load());
	_recordingPhaseMap = source._recordingPhaseMap;
	_audioTimingGeneration = source._audioTimingGeneration;
	_desiredLocalTransportOffsetSamps.store(source._desiredLocalTransportOffsetSamps.load());
	_appliedLocalTransportOffsetSamps = source._appliedLocalTransportOffsetSamps;
	_appliedSharedPlaybackOffset = source._appliedSharedPlaybackOffset;
	_sharedPlaybackTrajectoryActive.store(source._sharedPlaybackTrajectoryActive.load());
	_sourceVelocity = source._sourceVelocity;
	_sourcePhaseError = source._sourcePhaseError;
	_pendingSourcePhaseCorrection = source._pendingSourcePhaseCorrection;
	_sourceTransitionActive = source._sourceTransitionActive;
	_sourceTrajectoryInitialised = source._sourceTrajectoryInitialised;
	_sourceFollowingRemote = source._sourceFollowingRemote;
	_previousRemoteSourceRate = source._previousRemoteSourceRate;
	_settledSourceStep.store(source._settledSourceStep.load());
	if (!_loops.empty())
	{
		_pendingTimingCorrectionSamps.store(source._pendingTimingCorrectionSamps.load());
		_timingCorrectionGeneration.store(source._timingCorrectionGeneration.load());
		for (const auto& loop : _loops) loop->SetCaptureSourceMuteControl(_captureSourceMuteControl);
	}
	if (_midiLoops.empty()) return;
	_midiVisualLoopLength.store(source._midiVisualLoopLength.load());
	_midiVisualPlayIndex.store(source._midiVisualPlayIndex.load());
	_midiAnchorCorrection.store(source._midiAnchorCorrection.load());
	_midiSceneAnchor.store(source._midiSceneAnchor.load());
	_hasMidiSceneAnchor.store(source._hasMidiSceneAnchor.load());
	_midiSourceWhole = source._midiSourceWhole;
	_midiSourceFraction = source._midiSourceFraction;
	_midiSourceOriginInitialised = source._midiSourceOriginInitialised;
}

void LoopTake::_RefreshMidiSelectionRing()
{
	if (_midiLoops.empty()) return;
	const auto& first = _midiLoops.front();
	if (auto model = first->Model())
	{
		model->SetSelectionRing(true);
		first->QueueModelUpdateFromEvents(_midiVisualLoopLength.load(), true);
	}
}

// Rebuild presentation only after the audio block gate has reopened.
void LoopTake::FinishChildRemoval(const ChildEdit& edit)
{
	std::scoped_lock lock(_midiCaptureMutex);
	for (const auto& stream : edit.RemovedMidi)
		if (auto model = stream->Model()) { model->DeSelect(); RemoveChild(model); model->SetParent(nullptr); }
	_RemoveStagedChildren(edit.RemovedAudio);
	if (!edit.RemovedAudio.empty())
	{
		for (const auto& loop : edit.RemovedAudio)
		{
			loop->DeSelect();
			loop->DetachGuiOwnershipForRetirement();
		}
		for (unsigned i = 0; i < _guiRack->NumInputChannels(); ++i)
			if (auto slider = _guiRack->GetChannelSlider(i)) slider->InvalidateUndoHistory();
		_guiRack->SetNumInputChannels(static_cast<unsigned>(_backLoops.size()));
		_guiRack->ClearRoutes();
		for (unsigned i = 0; i < _audioMixers.size(); ++i)
			for (auto bus : _audioMixers[i]->RoutedOutputs()) _guiRack->AddRoute(i, bus);
	}
	if (!edit.RemovedMidi.empty()) _RefreshMidiSelectionRing();
	_WireVuSliders();
	_guiRack->SetStereoLinks(_stereoLinks, _ChannelLevels());
	_ArrangeChildren();
	if (IsSelected())
		SetGroupSelected(std::ranges::any_of(_loops, [](const auto& loop) { return loop->IsSelected(); }) ||
			std::ranges::any_of(_midiLoops, [](const auto& stream) { return stream->Model() && stream->Model()->IsSelected(); }));
}
