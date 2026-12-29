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
	edit.RemovedAudio = !removedAudio.empty();
	edit.RemovedMidi = !removedMidi.empty();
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
		// Take racks reopen with the exact lane count. A wider processor
		// could play from scratch today but would be unavailable on reload.
		if (const auto chain = _vstRack.ActiveChain())
		{
			for (size_t i = 0; i < chain->NumPlugins(); ++i)
				if (const auto plugin = chain->GetPlugin(i); plugin && plugin->HostedChannelCount() > width) return {};
			if (const auto pass = chain->Freeze().Current(); pass && pass->Audio.Layout.Channels != width) return {};
		}
		// Private MIDI lanes can be wider than the take. Match the prepared
		// render width exactly or a surviving print would read silence.
		for (const auto& rack : edit.Racks)
			if (rack.Chain)
				if (const auto pass = rack.Chain->Freeze().Current())
				{
					auto channels = width;
					for (size_t i = 0; i < rack.Chain->NumPlugins(); ++i)
						if (const auto plugin = rack.Chain->GetPlugin(i))
							channels = (std::max)(channels, plugin->HostedChannelCount());
					if (pass->Audio.Layout.Channels != channels) return {};
				}
	}
	_PrepareScratch(state, width);
	return edit;
}

void LoopTake::CommitChildRemoval(ChildEdit& edit)
{
	std::scoped_lock lock(_midiCaptureMutex);
	const auto& state = *edit.Audio;
	if (_loops != state.Loops)
	{
		for (const auto& loop : _loops)
			if (std::ranges::find(state.Loops, loop) == state.Loops.end())
			{
				loop->DeSelect();
				loop->DetachGuiOwnershipForRetirement();
			}
		for (unsigned i = 0; i < _loops.size(); ++i)
			if (auto slider = _guiRack->GetChannelSlider(i)) slider->InvalidateUndoHistory();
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
	}
	if (_midiLoops != edit.Streams)
	{
		for (const auto& stream : _midiLoops)
			if (std::ranges::find(edit.Streams, stream) == edit.Streams.end())
			{
				// Automation can drive an effect with no recorded note route.
				for (size_t i = 0; i < midi::MidiLoop::MaxAutomationLanes; ++i)
					if (auto& lane = stream->GetLane(i); lane.Mapping.IsActive()) lane.Changed();
				stream->RequestHeldFlush();
				if (auto model = stream->Model()) { model->DeSelect(); RemoveChild(model); model->SetParent(nullptr); }
			}
		_midiLoops = std::move(edit.Streams);
		_midiLoopChannels = std::move(edit.Channels);
		_midiLoopDevices = std::move(edit.Devices);
		_midiStreamRacks = std::move(edit.Racks);
		_midiRecordSeededHeld.clear();
		_midiOverdubSession.Reset();
		if (_midiLoops.empty())
		{
			_midiVisualLoopLength.store(0);
			_midiVisualPlayIndex.store(0);
		}
		_midiLoopSnapshot.store(std::make_shared<const MidiLoopSnapshot>(_midiLoops));
	}
	_CommitStagedChildren(_loops, _backLoops);
	_mix = state.Mix;
	_audioState.store(edit.Audio);
	_changesMade = true;
	if (_automationTopologyChanged) _automationTopologyChanged();
}

// Rebuild presentation only after the audio block gate has reopened.
void LoopTake::FinishChildRemoval(const ChildEdit& edit)
{
	std::scoped_lock lock(_midiCaptureMutex);
	if (edit.RemovedAudio)
	{
		_guiRack->SetNumInputChannels(static_cast<unsigned>(_backLoops.size()));
		_guiRack->ClearRoutes();
		for (unsigned i = 0; i < _audioMixers.size(); ++i)
			for (auto bus : _audioMixers[i]->RoutedOutputs()) _guiRack->AddRoute(i, bus);
	}
	if (edit.RemovedMidi && !_midiLoops.empty())
		if (auto model = _midiLoops.front()->Model())
		{
			model->SetSelectionRing(true);
			_midiLoops.front()->QueueModelUpdateFromEvents(_midiVisualLoopLength.load(), true);
		}
	_WireVuSliders();
	_guiRack->SetStereoLinks(_stereoLinks, _ChannelLevels());
	_ArrangeChildren();
	if (IsSelected())
		SetGroupSelected(std::ranges::any_of(_loops, [](const auto& loop) { return loop->IsSelected(); }) ||
			std::ranges::any_of(_midiLoops, [](const auto& stream) { return stream->Model() && stream->Model()->IsSelected(); }));
}
