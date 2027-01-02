#include "Station.h"
#include "../graphics/MidiModel.h"
#include "RackAudioRoutes.h"
#include "../vst/VstAudioBuffers.h"
#include "../vst/RackFreeze.h"
#include "FreezeOperation.h"
#include "../audio/LiveInputMonitor.h"
#include "../audio/StationOutputRoutes.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <thread>
#include "../midi/MidiBlockTiming.h"
#include "../midi/MidiChannelList.h"
#include "../midi/MidiRouter.h"
#include "../io/NativeMidiSidecar.h"
#include "../io/IoSessionLoader.h"
#include "../gui/GuiVstRack.h"
#include "../utils/MathUtils.h"

using namespace engine;
using namespace audio;
using namespace actions;
using namespace base;
using namespace midi;
using resources::ResourceLib;
using utils::Size2d;
using gui::GuiRackParams;

unsigned int Station::_ResolveSampleRate(std::optional<io::UserConfig> cfg,
	std::optional<audio::AudioStreamParams> params)
{
	if (params.has_value() && (params.value().SampleRate > 0u))
		return params.value().SampleRate;

	if (cfg.has_value() && (cfg.value().Audio.SampleRate > 0u))
		return cfg.value().Audio.SampleRate;

	return constants::DefaultSampleRate;
}

Station::Station(StationParams params,
	AudioMixerParams mixerParams) :
	Jammable(params),
	_flipTakeBuffer(false),
	_flipAudioBuffer(false),
	_name(std::make_shared<const std::string>(params.Name)),
	_id(params.Id.empty() ? utils::GetGuid() : params.Id),
	_fadeSamps(params.FadeSamps),
	_lastBufSize(constants::MaxBlockSize),
	_clock(std::shared_ptr<utils::Timer>()),
	_stationModel(std::make_shared<graphics::StationModel>()),
	_guiRack(nullptr),
	_masterMixer(nullptr),
	_loopTakes(),
	_backLoopTakes(),
	_loopTakeSnapshot(nullptr),
	_audioMixers(),
	_backAudioMixers(),
	_audioBuffers(),
	_backAudioBuffers(),
	_outputRoutes(std::make_shared<StationOutputRoutes>()),
	_allowedMidiChannels(midi::AllMidiChannels),
	_allowedMidiChannelMask(midi::AllMidiChannelMask),
	_midiSeamMergeWindowMs(params.MidiSeamMergeWindowMs),
	_sampleRate(params.SampleRate),
	_blockSize(512u)
{
	_masterMixer = std::make_shared<AudioMixer>(mixerParams);
	_stationModel->SetParams(params.StationLevelFallRate);
	_guiRack = std::make_shared<gui::GuiRack>(_GetRackParams(params.Size));
	_guiRack->Stereo.LinkError = [this](unsigned left) { return _LinkError(left); };
	_guiRack->Stereo.ToggleLink = [this](unsigned left) { ToggleStereoLink(left); };
	_guiRack->Stereo.CanRoute = [this](const audio::StereoRows& rows) { return _CanRoute(_stereoLinks, rows); };

	//_children.push_back(_masterMixer);
	_children.push_back(_guiRack);

	SetNumBusChannels(_DefaultNumBusChannels);

	_WireVuSliders();
	_PublishLoopTakeSnapshot(true);
	_PublishAudioState();
}

Station::~Station()
{
	_guiRack->Stereo = {};
	_rackState.RetireChainsOnUiThread();
	_liveRacks.RetireChains();
}

std::optional<std::shared_ptr<Station>> Station::FromFile(StationParams stationParams,
	AudioMixerParams mixerParams, io::JamFile::Station stationStruct, std::wstring dir)
{
	return io::IoSessionLoader::ReconstructStation(std::move(stationParams), std::move(mixerParams),
		std::move(stationStruct), std::move(dir));
}

void Station::RestoreSavedRack(const std::vector<io::JamFile::VstEntry>& entries,
	std::array<midi::MidiChannelRoute, 16> routes, bool inactive)
{
	_rackState.RestoreSaved(entries, std::move(routes), inactive);
}

std::vector<std::vector<unsigned long>> Station::SnapshotAudioRoutesForExport() const
{
	return AudioMixer::SaveOutputRoutes(_audioMixers);
}

void Station::SetMasterGain(double value, bool reflect)
{
	_masterMixer->SetUnmutedLevel(value);
	if (reflect) _guiRack->GetMasterSlider()->SetValue(value, true);
}

double Station::MasterLevelForExport() const
{
	return _masterMixer ? _masterMixer->UnmutedLevel() : AudioMixer::DefaultLevel;
}

std::vector<double> Station::BusLevelsForExport() const
{
	return AudioMixer::SaveBusLevels(_audioMixers);
}

void Station::ResetMixerLevels()
{
	_ResetMixerControls();
	_ResetMixerGains();
	_RefreshMix();
}

void Station::_ResetMixerGains()
{
	// Keep route rows and manual exclusions. A neutral balance makes equal
	// channel gains valid even when the last take had been panned hard.
	for (auto& link : _stereoLinks) link.Balance = 0.f;
	if (_masterMixer) _masterMixer->SetUnmutedLevel(AudioMixer::DefaultLevel);
	for (const auto& mixer : _backAudioMixers)
		if (mixer) mixer->SetUnmutedLevel(AudioMixer::DefaultLevel);
	if (_flipAudioBuffer)
		for (const auto& mixer : _audioMixers)
			if (mixer) mixer->SetUnmutedLevel(AudioMixer::DefaultLevel);
}

void Station::_ResetMixerControls()
{
	const auto endGesture = [](const auto& slider) {
		if (!slider) return;
		slider->ClearPointerState();
		slider->InvalidateUndoHistory();
	};
	endGesture(_guiRack->GetMasterSlider());
	for (unsigned i = 0; i < _backAudioMixers.size(); ++i)
		endGesture(_guiRack->GetChannelSlider(i));
	if (auto master = _guiRack->GetMasterSlider()) master->SetValue(AudioMixer::DefaultLevel, true);
}

bool Station::RestoreMixerLevels(double masterLevel, const std::vector<double>& busLevels)
{
	if (!std::isfinite(masterLevel) || std::any_of(busLevels.begin(), busLevels.end(),
		[](double level) { return !std::isfinite(level); }))
		return false;
	if (busLevels.size() > (std::max)(_audioMixers.size(), _backAudioMixers.size()))
		return false;
	if (!_stereoLinks.empty())
	{
		auto candidate = _ChannelLevels();
		if (busLevels.size() > candidate.size()) return false;
		std::ranges::copy(busLevels, candidate.begin());
		if (!StereoLayout::ValidLevels(_stereoLinks, candidate)) return false;
	}
	if (_masterMixer)
		_masterMixer->SetUnmutedLevel(masterLevel);
	if (_guiRack)
	{
		if (const auto slider = _guiRack->GetMasterSlider())
			slider->SetValue(masterLevel, true);
	}
	for (std::size_t index = 0u; index < busLevels.size(); ++index)
	{
		if (index < _audioMixers.size() && _audioMixers[index]) _audioMixers[index]->SetUnmutedLevel(busLevels[index]);
		if (index < _backAudioMixers.size() && _backAudioMixers[index]) _backAudioMixers[index]->SetUnmutedLevel(busLevels[index]);
		if (_guiRack)
		{
			if (const auto slider = _guiRack->GetChannelSlider(static_cast<unsigned int>(index)))
				slider->SetValue(busLevels[index], true);
		}
	}
	_RefreshMix();
	return true;
}

bool Station::RestoreAudioRoutes(const std::vector<std::vector<unsigned long>>& routes)
{
	auto candidate = routes;
	if (candidate.size() < _backAudioMixers.size()) candidate.resize(_backAudioMixers.size());
	if (!_CanRoute(_stereoLinks, candidate) || !RackAudioRoutes::Restore(*_guiRack, _audioMixers, _backAudioMixers, routes,
		static_cast<unsigned int>(io::JamFile::MaxAudioRouteChannels)))
		return false;
	_dacInitialized = true;
	_outputRoutes->Publish(_audioMixers, Name());
	_guiRack->SetStereoLinks(_stereoLinks, _ChannelLevels());
	return true;
}

AudioMixerParams Station::GetMixerParams(utils::Size2d stationSize,
	audio::BehaviourParams behaviour)
{
	AudioMixerParams mixerParams;
	mixerParams.Size = { 110, stationSize.Height };
	mixerParams.Position = { 6, 6 };
	mixerParams.Behaviour = behaviour;

	return mixerParams;
}

void Station::SetSize(utils::Size2d size)
{
	GuiElement::SetSize(size);

	_ArrangeChildren();
}

graphics::CameraBounds Station::CameraDeckBoundsInWorld() const
{
	if (!_stationModel) return {};
	const auto deck = _stationModel->CameraLocalBounds().Transformed(
		{ 0.0f, _StationModelYOffset, 0.01f }, 1.0f);
	return deck.Transformed(PresentationModelPosition(), static_cast<float>(ModelScale()));
}

float Station::CameraTakeVisualScale() const noexcept
{
	return _masterMixer ? static_cast<float>(_masterMixer->UnmutedLevel()) : 1.0f;
}

bool Station::FrozenMidiInput(const midi::MidiLoop& stream) const
{
	if (const auto state = _AudioStateSnapshot())
		for (const auto& inputs : state->Prints)
			if (inputs.Rack->Freeze().Frozen() && std::ranges::count(inputs.Streams, &stream)) return true;
	return false;
}

bool Station::ConsumeMidiOverload() const
{
	bool overload = _midiDelivery.Arp.ConsumeOverload();
	if (const auto state = _AudioStateSnapshot())
		for (const auto& destination : state->Midi.MidiDestinations)
			if (destination) overload |= destination->Overloaded.exchange(false, std::memory_order_relaxed);
	return overload;
}

std::string Station::ChildSendReason(const LoopTake& take, bool leaf) const
{
	const auto state = _AudioStateSnapshot();
	if (!state || !state->Sends.Available()) return "Parent bus unavailable";
	if (state->StationRack && state->StationRack->Freeze().Active() && !state->StationRack->Freeze().Layout().SeparateInput)
		return "Station print hides children";
	for (size_t i = 0; i < state->OwnedLoopTakes.size(); ++i)
	{
		if (state->OwnedLoopTakes[i].get() != &take) continue;
		const auto& render = *state->TakeRenders[i];
		if (!leaf) return state->IndependentTakes[i] ? "" : "Shared instrument";
		if (!render.IndependentLoops) return "Overlapping Loop wires";
		if (render.Chain && render.Chain->Freeze().Active() && !render.Chain->Freeze().Layout().SeparateInput)
			return "Take print hides loops";
		return render.Sends.Available() ? "" : "Loop bus unavailable";
	}
	return "Waiting for parent";
}

bool Station::HasFrozenRack() const
{
	const auto rack = FreezeOperation::StationChain(*this);
	return rack && rack->Freeze().Frozen();
}

bool Station::Mute()
{
	bool changed = !_retainedMute->exchange(true, std::memory_order_acq_rel);
	if (HasFrozenRack()) return changed;
	for (const auto& take : GetLoopTakes()) if (take) changed |= take->Mute();
	return changed;
}

bool Station::UnMute()
{
	bool changed = _retainedMute->exchange(false, std::memory_order_acq_rel);
	if (changed && HasFrozenRack()) return true;
	for (const auto& take : GetLoopTakes()) if (take) changed |= take->UnMute();
	return changed;
}

bool Station::AllTakesMuted() const
{
	const auto& takes = GetLoopTakes();
	return RetainedMuted() || (!takes.empty() && std::all_of(takes.begin(), takes.end(),
		[](const auto& take) { return take && take->IsMuted(); }));
}

void Station::Draw3d(base::DrawContext& ctx,
	unsigned int numInstances,
	base::DrawPass pass)
{
	if (!_isVisible)
		return;

	auto& glCtx = dynamic_cast<graphics::GlDrawContext&>(ctx);
	auto pos = PresentationModelPosition();
	auto scale = ModelScale();

	_modelScreenPos = glCtx.ProjectScreen(pos);
	glCtx.PushMvp(glm::translate(glm::mat4(1.0), glm::vec3(pos.X, pos.Y, pos.Z)));
	glCtx.PushMvp(glm::scale(glm::mat4(1.0), glm::vec3(scale, scale, scale)));

	// Draw halo deck before children so the rack/loops render on top.
	const auto stationVisualScale = _masterMixer ? static_cast<float>(_masterMixer->UnmutedLevel()) : 1.0f;
	for (auto& take : GetLoopTakes())
		take->SetParentVisualScale(stationVisualScale);
	if (_stationModel)
	{
		_stationModel->SetMuted(AllTakesMuted());
		glCtx.PushMvp(glm::translate(glm::mat4(1.0), glm::vec3(0.0f, _StationModelYOffset, 0.01f)));
		const auto stationPeak = _masterMixer ? _masterMixer->VuPeakLevel() : 0.0f;
		_stationModel->SetStationState(GlobalId(), IsSelected(), _isPicking3d, stationPeak,
			static_cast<std::uint8_t>(GetVisualState()));
		_stationModel->Draw3d(ctx, 1, pass);
		glCtx.PopMvp();
	}

	for (auto& child : _children)
		child->Draw3d(ctx, 1, pass);

	if (_stationModel && pass == base::PASS_SCENE)
	{
		RefreshQuantisationOverlayFromClock();
		_stationModel->DrawQuantisationOverlay(ctx, numInstances, pass);
	}

	glCtx.PopMvp();
	glCtx.PopMvp();
}

utils::Position3d Station::TopCapModelPosition() const
{
	auto position = PresentationModelPosition();
	position.Y += static_cast<float>(ModelScale() * _StationModelYOffset);
	return position;
}

utils::Position3d Station::PresentationModelPosition() const
{
	auto position = ModelPosition();
	position.X += _movePreview;
	position.X += _stationModel ? _stationModel->PresentationOffsetX() : 0.0f;
	return position;
}

void Station::BeginPresentationMove(float startX)
{
	if (_stationModel) _stationModel->BeginPresentationMove(startX - ModelPosition().X);
}

bool Station::AdvancePresentationMove(float elapsedSeconds)
{
	return _stationModel && _stationModel->AdvancePresentationMove(elapsedSeconds);
}

void Station::FinishPresentationMove() noexcept
{
	if (_stationModel) _stationModel->FinishPresentationMove();
}

utils::Position2d Station::Position() const
{
	return _modelScreenPos;
}

unsigned int Station::NumInputChannels(base::Audible::AudioSourceType source) const
{
	switch (source)
	{
	case Audible::AUDIOSOURCE_ADC:
	case Audible::AUDIOSOURCE_MONITOR:
	case Audible::AUDIOSOURCE_BOUNCE:
	case Audible::AUDIOSOURCE_LOOPS:
	case Audible::AUDIOSOURCE_MIXER:
		return NumBusChannels();
	}
	return 0u;
}

unsigned int Station::NumOutputChannels(base::Audible::AudioSourceType source) const
{
	return Station::NumInputChannels(source);
}

void Station::Zero(unsigned int numSamps,
	Audible::AudioSourceType source)
{
	auto state = _BorrowAudioState();
	if (!state)
		return;

	if ((Audible::AUDIOSOURCE_LOOPS == source) || (Audible::AUDIOSOURCE_MIXER == source))
	{
		for (auto& channel : state->AudioBuffers)
		{
			if (channel)
				channel->Zero(numSamps);
		}
	}

	for (auto index=std::size_t{0u};index<state->OwnedLoopTakes.size();++index)
		if (const auto& take=state->OwnedLoopTakes[index])
			take->ZeroPrepared(numSamps, source, state->TakeRenders[index].get());
}

// Only called when outputting to DAC
void Station::WriteBlock(const std::shared_ptr<base::MultiAudioSink> dest,
	const std::shared_ptr<Trigger> trigger,
	int indexOffset,
	unsigned int numSamps,
	std::uint32_t blockStartSample, const audio::DacRenderContext* dac)
{
	auto ptr = Sharable::shared_from_this();
	auto state = _BorrowAudioState();
	if (!state.ReadSucceeded())
	{
		_midiBlockDiscontinuity = true;
		return;
	}
	if (!state) return;
	struct RoutingScope
	{
		const AudioState*& Active;
		const AudioState* Previous;
		~RoutingScope() { Active = Previous; }
	} scope{_renderAudioState, _renderAudioState};
	_renderAudioState = state.get();

	auto sampsToRead = std::min(numSamps, constants::MaxBlockSize);
	const auto channelCount = std::min(state->AudioBuffers.size(), state->AudioMixers.size());
	const auto& chain = state->Midi.MidiChain;
	const bool vstActive = channelCount > 0u && chain && chain->NumPlugins() > 0u;
	// Begin and fan out MIDI before any descendant processor renders this block.
	// Bounce renders keep the established audio-only source-capture coordinates.
	if (!trigger)
	{
		_DeliverMidiBlock(*state, sampsToRead, blockStartSample, dac);
		_automationPlayback.ProcessBlock(blockStartSample, sampsToRead);
		_audioRenderedStateGeneration = state->Generation;
	}
	const auto& owner = state->StationRack;
	const bool printing = !trigger && owner && owner->Freeze().Active();
	const bool covered = printing && owner->Freeze().Frozen();
	const bool separate = printing && owner->Freeze().Layout().SeparateInput;
	auto* fx = !trigger && dac && !IsRemote() ? dac->Fx : nullptr;
	auto children = state->Sends.Begin(!printing || separate ? fx : nullptr, sampsToRead,
		chain ? static_cast<unsigned>(std::max(0, chain->GetLatencySamples())) : 0u);
	auto stationSink = std::dynamic_pointer_cast<MultiAudioSink>(ptr);
	for (auto index = std::size_t{0u}; index < state->OwnedLoopTakes.size(); ++index)
		if (const auto& take = state->OwnedLoopTakes[index])
			take->WriteBlock(stationSink, trigger, indexOffset, numSamps, trigger ? nullptr : dac,
				state->TakeRenders[index].get(), covered && !separate, children.get(), state->IndependentTakes[index]);
	const auto mixInputs = [&] {
		_PrepareVstScratch(*state, sampsToRead, separate);
		if (!trigger)
		{
			_MixRackGroups(*state, state->TransientGroups, sampsToRead, true);
			_MixRackOutputTails(*state, sampsToRead);
		}
	};
	if (separate)
		for (auto* channel : state->VstBlockPtrs) std::fill_n(channel, sampsToRead, 0.f);
	else mixInputs();
	bool complete = _MixRackGroups(*state, state->StationGroups, sampsToRead, !trigger);
	if (vstActive && (!covered || owner->LivePath()))
		complete &= chain->ProcessRack(state->VstBlockPtrs.data(), state->InstrumentPtrs.data(),
			static_cast<int>(state->VstRenderChannels), sampsToRead, !trigger);
	if (printing)
	{
		const auto index = owner->Freeze().Layout().TakeIndex;
		if (index < state->OwnedLoopTakes.size())
			state->OwnedLoopTakes[index]->ProcessPrintedBus(*state->TakeRenders[index], *owner,
				state->VstBlockPtrs, sampsToRead, !indexOffset && !RetainedMuted(), complete && owner->PrintComplete());
		else
		{
			// A Ditch can remove the phase anchor itself. Finish retiring the
			// old bus even if there is no surviving take to drive its fade.
			auto layout = owner->Freeze().Layout();
			owner->Freeze().Observe(layout, 0.0, false, complete, state->VstBlockPtrs, sampsToRead);
		}
	}
	else if (!trigger && owner) owner->Freeze().RememberPlayback(sampsToRead, complete && !indexOffset && !RetainedMuted());

	if (separate) mixInputs();
	if (!trigger) midi::MidiDelivery::RecoverSkippedBlocks(state->Midi);
	// Child mutes sit upstream of the bus print. Retained Station mute
	// must still silence it, including during a warm restore.
	auto masterLevel = printing && RetainedMuted() ? 0.0f : static_cast<float>(_masterMixer->Level());
	auto masterPeak = 0.0f;

	if (channelCount == 0u)
	{
		_masterMixer->UpdateVu(0.0f, sampsToRead);
		_masterMixer->Offset(sampsToRead);
		return;
	}

	auto* monitor = !trigger && dac ? dac->Monitor : nullptr;
	if (monitor && !monitor->SelectStation(this)) monitor = nullptr;
	const bool monitorMuted = monitor && RetainedMuted();
	const bool ownSend = fx && fx->BeginSource(FxSend);
	const auto& mix = state->Mix->Read();
	const auto* routes = state->OutputRoutes->ReadAtAudioBoundary();
	for (auto i = 0u; i < channelCount; i++)
	{
		auto* scratch = state->VstBlockPtrs[i];
		for (auto samp = 0u; samp < sampsToRead; samp++)
		{
			scratch[samp] *= masterLevel;
			auto absSamp = std::abs(scratch[samp]);
			if (absSamp > masterPeak)
				masterPeak = absSamp;
		}

		const auto* bus = routes ? &routes->Buses[i] : nullptr;
		const auto outputs = bus ? std::span<const unsigned int>{bus->Playback} : std::span<const unsigned int>{};
		const bool monitorBus = monitor && bus && monitor->SelectBus(i, routes->Revision, bus->Monitor, masterLevel, monitorMuted);
		const audio::SendTap tap{fx, nullptr, children ? children->Output(i) : nullptr, masterLevel, ownSend};
		state->AudioMixers[i]->WriteBlock(dest, scratch, sampsToRead, &outputs, monitorBus ? monitor : nullptr,
			AuditionExcludedAudio ? &AudioMixer::Silence : mix.Target(i), nullptr, ownSend || tap.Children ? &tap : nullptr);
	}

	_masterMixer->UpdateVu(masterPeak, sampsToRead);
	_masterMixer->Offset(sampsToRead);
}

int Station::CurrentVstLatencySamps() const noexcept
{
	const auto state = _AudioStateSnapshot();
	if (!state) return 0;
	auto latency = state->Midi.MidiChain ? state->Midi.MidiChain->GetLatencySamples() : 0;
	for (const auto& group : state->StationGroups) latency = std::max(latency, static_cast<int>(group.PathLatencySamps));
	return latency;
}

void Station::PollPlaybackPluginChanges() const noexcept
{
	const auto state = _AudioStateSnapshot();
	if (!state) return;
	if (state->Midi.MidiChain) state->Midi.MidiChain->PollPendingChanges();
	for (const auto& group : state->StationGroups) group.Chain->PollPendingChanges();
	for (const auto& group : state->TransientGroups) group.Chain->PollPendingChanges();
	for (const auto& chain : state->LatencySuspendedLiveGroups) chain->PollPendingChanges();
	for (auto index=std::size_t{0u};index<state->OwnedLoopTakes.size();++index)
		if (const auto& take=state->OwnedLoopTakes[index])
			take->PollPlaybackPluginChanges(state->TakeRenders[index].get());
}

unsigned int Station::RecordedPlaybackLatencySamps() const noexcept
{
	const auto state = _AudioStateSnapshot();
	const auto stationLatency = static_cast<unsigned int>(state && state->Midi.MidiChain ? std::max(0,state->Midi.MidiChain->GetLatencySamples()) : 0);
	if (!state) return stationLatency;
	auto longest = static_cast<std::uint64_t>(stationLatency);
	for (const auto path : state->Midi.DestinationPathLatency) longest = std::max(longest, path);

	for (auto index=std::size_t{0u};index<state->OwnedLoopTakes.size();++index)
		if (const auto& take=state->OwnedLoopTakes[index]) longest = std::max(longest,
			static_cast<std::uint64_t>(stationLatency) + take->RecordedPlaybackLatencySamps(state->TakeRenders[index].get()));
	return static_cast<unsigned int>(std::min(longest,
		static_cast<std::uint64_t>((std::numeric_limits<unsigned int>::max)())));
}

bool Station::CanConfigureRecordedPlaybackCompensation(unsigned int referenceLatencySamps) const noexcept
{
	const auto state = _AudioStateSnapshot();
	if (state && state->StationRack && !state->StationRack->Freeze().CanSetReference(referenceLatencySamps)) return false;
	if (state)
		for (const auto& rack : state->Midi.Racks)
			if (rack.Chain && !rack.Chain->Freeze().CanSetReference(referenceLatencySamps)) return false;
	const auto stationLatency = static_cast<unsigned int>(state && state->Midi.MidiChain ? std::max(0,state->Midi.MidiChain->GetLatencySamples()) : 0);
	if (!state) return true;
	for (auto index=std::size_t{0u};index<state->OwnedLoopTakes.size();++index)
		if (const auto& take=state->OwnedLoopTakes[index]; take && !take->CanConfigureRecordedPlaybackCompensation(
			referenceLatencySamps, stationLatency, state->TakeRenders[index].get())) return false;
	for (const auto* lanes : {&state->TransientGroups, &state->StationGroups})
		for (const auto& group : *lanes)
		{
			if (group.PathLatencySamps > referenceLatencySamps) return false;
			for (const auto& delay : group.Compensation)
				if (!delay->CanConfigure(referenceLatencySamps - group.PathLatencySamps)) return false;
		}
	for (const auto& rack : state->CapturedRackDelays)
	{
		if (rack.PathLatencySamps > referenceLatencySamps) return false;
		for (const auto& delay : *rack.Compensation)
			if (!delay->CanConfigure(referenceLatencySamps - rack.PathLatencySamps)) return false;
	}
	return midi::MidiDelivery::CanConfigureCompensation(state->Midi, referenceLatencySamps);
}

bool Station::ConfigureRecordedPlaybackCompensation(unsigned int referenceLatencySamps)
{
	if (!CanConfigureRecordedPlaybackCompensation(referenceLatencySamps)) return false;
	const auto state = _AudioStateSnapshot();
	const auto stationLatency = static_cast<unsigned int>(state && state->Midi.MidiChain ? std::max(0,state->Midi.MidiChain->GetLatencySamples()) : 0);
	if (!state) return true;
	for (auto index=std::size_t{0u};index<state->OwnedLoopTakes.size();++index)
		if (const auto& take=state->OwnedLoopTakes[index]; take && !take->ConfigureRecordedPlaybackCompensation(
			referenceLatencySamps, stationLatency, state->TakeRenders[index].get())) return false;
	for (const auto* lanes : {&state->TransientGroups, &state->StationGroups})
		for (const auto& group : *lanes)
			for (const auto& delay : group.Compensation)
				if (!delay->Configure(referenceLatencySamps - group.PathLatencySamps)) return false;
	for (const auto& rack : state->CapturedRackDelays)
		for (const auto& delay : *rack.Compensation)
			if (!delay->Configure(referenceLatencySamps - rack.PathLatencySamps)) return false;
	if (!ConfigureRecordedMidiCompensation(referenceLatencySamps)) return false;
	if (!IsRemote() && !state->OwnedLoopTakes.empty())
		state->Sends.Prepare(std::min(state->AudioMixers.size(), state->AudioBuffers.size()), stationLatency, stationLatency);
	if (state->StationRack) state->StationRack->Freeze().SetReference(referenceLatencySamps);
	for (const auto& rack : state->Midi.Racks)
		if (rack.Chain) rack.Chain->Freeze().SetReference(referenceLatencySamps);
	return true;
}

bool Station::ConfigureRecordedMidiCompensation(unsigned int referenceLatencySamps) noexcept
{
	const auto state = _AudioStateSnapshot();
	return !state || midi::MidiDelivery::ConfigureCompensation(state->Midi, referenceLatencySamps);
}

void Station::_PrepareVstScratch(const AudioState& state, unsigned int sampsToRead, bool add) noexcept
{
	const auto channelCount = std::min(state.AudioBuffers.size(), state.AudioMixers.size());
	for (auto channel = channelCount; !add && channel < state.VstBlockPtrs.size(); ++channel)
		std::fill_n(state.VstBlockPtrs[channel], sampsToRead, 0.0f);
	for (auto i = 0u; i < channelCount; i++)
	{
		auto* scratch = (i < state.VstBlockPtrs.size()) ? state.VstBlockPtrs[i] : nullptr;
		if (!scratch)
			continue;

		const auto& source = state.AudioBuffers[i];
		source->Delay(sampsToRead);
		auto sourcePtr = source->PlaybackRead(add ? state.InstrumentPtrs[i] : scratch, sampsToRead);
		if (add)
			for (auto j = 0u; j < sampsToRead; ++j) scratch[j] += sourcePtr[j];
		else if (sourcePtr != scratch)
			std::copy(sourcePtr, sourcePtr + sampsToRead, scratch);
	}
}

bool Station::_MixRackGroups(const AudioState& state, std::span<const RackRenderLane> groups,
	unsigned int sampsToRead, bool routeMidi) noexcept
{
	bool complete = true;
	for (const auto& group : groups)
	{
		for (auto* channel : group.Channels) std::fill_n(channel, sampsToRead, 0.0f);
		complete &= group.Chain->ProcessRack(group.Channels.data(), state.InstrumentPtrs.data(),
			static_cast<int>(group.Channels.size()), sampsToRead, routeMidi);
		for (std::size_t channel = 0u; channel < group.Channels.size(); ++channel)
		{
			auto* samples = group.Channels[channel];
			if (channel < group.Compensation.size()) group.Compensation[channel]->Process(samples, sampsToRead);
			auto* output = state.VstBlockPtrs[channel];
			for (auto sample = 0u; sample < sampsToRead; ++sample) output[sample] += samples[sample];
			if (routeMidi && state.StationRack && groups.data() == state.TransientGroups.data()
				&& !state.StationRack->Freeze().Layout().SeparateInput
				&& std::any_of(samples, samples + sampsToRead, [](float value) { return value != 0.0f; }))
				state.StationRack->Freeze().LiveInput(true, 0u);
		}
	}
	return complete;
}

void Station::_MixRackOutputTails(const AudioState& state, unsigned int sampsToRead) noexcept
{
	if (state.InstrumentPtrs.empty()) return;
	auto* scratch = state.InstrumentPtrs.front();
	for (const auto& tail : state.RackOutputTails)
	{
		const auto remaining = tail->Remaining.load(std::memory_order_relaxed);
		const auto count = std::min(remaining, sampsToRead);
		if (!count) continue;
		const auto width = std::min(tail->Compensation.size(), state.VstBlockPtrs.size());
		for (auto channel = std::size_t{1u}; channel < width; ++channel)
		{
			std::fill_n(scratch, count, 0.0f);
			tail->Compensation[channel]->Process(scratch, count);
			auto* output = state.VstBlockPtrs[channel];
			for (auto sample = 0u; sample < count; ++sample) output[sample] += scratch[sample];
		}
		tail->Remaining.store(remaining - count, std::memory_order_release);
	}
}

void Station::_DeliverMidiBlock(const AudioState& state, unsigned int sampsToRead,
	std::uint32_t blockStartSample, const audio::DacRenderContext* dac) noexcept
{
	midi::MidiDelivery::BeginRetiredBlock(state.Midi, blockStartSample, sampsToRead);
	vst::HostTimeState hostTime;
	hostTime.sampleRate = static_cast<double>(_sampleRate);
	hostTime.isPlaying  = true;
	if (_clock)
	{
		// NINJAM replaces the musical Timer epoch to establish remote phase.
		// VST project time must remain continuous across that normal follow
		// operation; scene time is the callback-owned monotonic ruler.
		hostTime.samplePos = _clock->SceneSamplePos();
	}
	else
	{
		hostTime.samplePos = static_cast<std::uint64_t>(blockStartSample);
	}
	if (_clock)
	{
		const auto musicalPosition = _clock->CurrentMusicalPosition(
			static_cast<unsigned int>(_sampleRate));
		if (musicalPosition.IsValid)
		{
			hostTime.ppqPos = musicalPosition.Ppq;
			hostTime.hasPpqPos = true;
			hostTime.musicalPositionChanged = musicalPosition.PositionChanged;
			hostTime.tempo = musicalPosition.Tempo;
			hostTime.bpi = musicalPosition.BeatsPerInterval;
		}
	}
	const auto boundary = [&](vst::VstChain& chain) {
		chain.Freeze().Boundary(!dac || dac->RestoreHeadroom, _midiBlockDiscontinuity || (dac && dac->Interrupted),
			dac ? &dac->Timing : nullptr, blockStartSample, sampsToRead);
	};
	for (const auto& inputs : state.Prints)
	{
		auto& freeze = inputs.Rack->Freeze();
		if (!freeze.Active()) continue;
		freeze.CheckInputs(inputs.Revision());
		// A temporary audition must never become a permanent print. MIDI
		// can feed an audio Loop rack as well as a bus. Private MIDI streams
		// always fade downstream of their own print.
		if (inputs.Output == PrintInputs::Scope::MidiStream || freeze.Frozen()) continue;
		const auto excluded = [](const auto* input) { return input->AuditionExcludedAudio; };
		if (std::ranges::any_of(inputs.Streams, excluded) || (inputs.Output == PrintInputs::Scope::Bus &&
			(std::ranges::any_of(inputs.Takes, excluded) || std::ranges::any_of(inputs.Loops, excluded))))
			freeze.LiveInput(true, 0u);
	}
	if (state.StationRack) boundary(*state.StationRack);
	for (const auto& rack : state.Midi.Racks)
		if (rack.Chain && rack.Chain != state.StationRack) boundary(*rack.Chain);
	const auto suppressed = [](vst::VstChain* chain) {
		if (!chain) return false;
		auto& freeze = chain->Freeze();
		return freeze.Frozen() || freeze.AudioState() == vst::RackFreeze::State::Releasing;
	};
	const bool separate = state.StationRack && state.StationRack->Freeze().Layout().SeparateInput;
	const bool bus = suppressed(state.StationRack.get());
	if (state.StationRack && state.StationRack != state.Midi.MidiChain)
		state.StationRack->BeginPrintBlock(false, state.LivePath);
	for (const auto& rack : state.Midi.Racks)
		if (rack.Chain)
		{
			const bool covered = (bus && rack.Chain != state.StationRack && !rack.TransientDepth && (!separate || !rack.Take))
				|| (suppressed(rack.Parent) && !rack.Parent->Freeze().Layout().SeparateInput);
			rack.Chain->BeginPrintBlock(covered, rack.Chain == state.StationRack ? state.LivePath : rack.LivePath);
			rack.Chain->UpdateHostTime(hostTime);
			rack.Chain->BeginMidiBlock(blockStartSample, sampsToRead, _midiBlockDiscontinuity);
		}
	auto arpClock = hostTime.hasPpqPos && hostTime.tempo > 0
		? midi::LiveArp::Clock{hostTime.ppqPos, hostTime.sampleRate * 60.0 / hostTime.tempo}
		: _midiDelivery.Arp.Preview(blockStartSample, static_cast<unsigned>(_sampleRate));
	// SHFT delays the station's grid in master samples. Keep plugin PPQ unchanged.
	const auto masterLength = _clock ? _clock->SeedSourceLength() : 0ul;
	if (hostTime.hasPpqPos && masterLength)
		arpClock.Beats -= static_cast<double>(_liveArpPhaseOffsetSamps.load(std::memory_order_relaxed))
			* _clock->MasterBeatsPerInterval() / masterLength;
	if (hostTime.hasPpqPos && masterLength && _liveRateBlock.Frames == sampsToRead && !_liveRateBlock.IsConstant())
		arpClock.Rate = &_liveRateBlock;
	_midiDelivery.ProcessBlock(state.Midi, state.InstrumentPtrs,
		_membershipRemoving, sampsToRead, blockStartSample, _midiBlockDiscontinuity, AuditionExcludedAudio, arpClock);
	// Dispatch wins even on the block that would have adopted a checked lap.
	std::bitset<midi::MidiDelivery::MaxRackSlots> live;
	bool stationLive = false;
	for (auto i = 0u; i < state.Midi.MidiDestinations.size(); ++i)
	{
		const auto& dest = *state.Midi.MidiDestinations[i];
		if (!dest.LiveActivity && dest.LiveHeld.none() && dest.LiveSustain.none()) continue;
		const auto index = state.Midi.DestinationRacks[i];
		live[index] = true;
		const auto& rack = state.Midi.Racks[index];
		stationLive |= !separate || (!rack.Take && !rack.TransientDepth);
		if (auto* parent = rack.Parent; parent && !parent->Freeze().Layout().SeparateInput)
			for (auto j = 0u; j < state.Midi.Racks.size(); ++j)
				if (state.Midi.Racks[j].Chain.get() == parent) live[j] = true;
	}
	for (auto i = 0u; i < state.Midi.Racks.size(); ++i)
		if (const auto& rack = state.Midi.Racks[i]; rack.Take && rack.Chain)
			rack.Chain->Freeze().LiveInput(live[i], sampsToRead);
	if (state.StationRack) state.StationRack->Freeze().LiveInput(stationLive, sampsToRead);
	_midiBlockDiscontinuity = false;
}

void Station::RebuildAutomationDispatch()
{
	++midi::PerformanceAutomation::Revision;
	const auto chain = _rackState.ActiveChain();
	const auto state = _AudioStateSnapshot();
	if (!state || !state->ActiveTemplateChain)
	{
		_automationPlayback.Rebuild(GetLoopTakeSnapshot(), chain);
		return;
	}
	auto combined = std::make_shared<vst::VstChain>();
	if (chain) combined->AppendSlots(*chain);
	combined->AppendSlots(*state->ActiveTemplateChain);
	_automationPlayback.Rebuild(GetLoopTakeSnapshot(), combined);
}

midi::AutomationPlayback::EditorTarget Station::ResolveEditorAutomationTarget(const vst::IVstPlugin* plugin, unsigned parameter) const
{
	if (!plugin) return {};
	// Existing curves keep their original clock after an instrument transfer.
	if (auto mapped = _automationPlayback.MappedTarget(plugin, parameter); mapped.Loop) return mapped;
	const auto state = _AudioStateSnapshot();
	const auto active = state && state->ActiveTemplateChain && state->ActiveTemplateChain->ContainsPlugin(plugin);
	return midi::AutomationPlayback::ResolveEditorTarget(plugin, GetLoopTakeSnapshot(),
		active ? state->ActiveTemplateChain : _rackState.ActiveChain());
}

void Station::EndMultiPlay(unsigned int numSamps)
{
	auto state = _BorrowAudioState();
	if (!state)
		return;

	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->EndMultiPlay(numSamps);

	for (auto& buffer : state->AudioBuffers)
	{
		buffer->EndWrite(numSamps, true);
		buffer->EndPlay(numSamps);
	}
}

void Station::ApplyFirstMasterRecordingAtAudioBoundary(utils::Timer& clock, std::uint64_t blockStartSample,
	bool followingRemote) noexcept
{
	if (MembershipRemoving()) return;
	auto request = _firstMasterRecording.borrow();
	if (!request || request->Clock.get() != &clock
		|| request->Timing.Version <= _firstMasterRecordingConsumed.load(std::memory_order_relaxed)) return;
	auto state = _BorrowAudioState();
	if (!state.ReadSucceeded()) return;
	const auto take = request->Take.get();
	const bool present = state && std::any_of(state->OwnedLoopTakes.begin(), state->OwnedLoopTakes.end(),
		[take](const auto& member) { return member.get() == take; });
	if (take->IsCaptureCancelled() || !take->FirstMasterActivationPending())
	{
		_firstMasterRecordingScene.store(clock.SceneSamplePos(), std::memory_order_relaxed);
		_firstMasterRecordingPhase.store(take->MidiPlayIndex(), std::memory_order_relaxed);
		_firstMasterRecordingStatus.store(0u, std::memory_order_relaxed);
		clock.ConsumeRecordingSeedAtAudioBoundary(request->Timing.Version);
		_firstMasterRecordingConsumed.store(request->Timing.Version, std::memory_order_release);
		return;
	}
	// Activate transport while the audio tail is still recording. Playback checks
	// source readiness per range; full capture completion must not gate it.
	const auto takeState = take->TakeState();
	if (!present || (takeState != LoopTake::STATE_PLAYING
		&& takeState != LoopTake::STATE_PLAYINGRECORDING)) return;
	// Trigger stamps are device samples; Scene/transport are separate rulers.
	// A timestamp may be just ahead of this boundary; preserve that signed age.
	const auto rawOrigin = take->CaptureTiming().TriggerSample.value_or(
		request->Timing.RecordOrigin + static_cast<std::uint32_t>(take->CaptureTiming().DelaySamps));
	const auto elapsed = midi::MidiSampleDelta(static_cast<std::uint32_t>(blockStartSample), rawOrigin);
	const auto sourcePosition = take->CaptureSourcePositionAtDeviceSample(static_cast<std::uint32_t>(blockStartSample));
	const auto triggerPosition = sourcePosition ? static_cast<std::int64_t>(std::floor(*sourcePosition))
		- take->CaptureTiming().DelaySamps : static_cast<std::int64_t>(elapsed);
	if (!take->ActivateFirstMasterMidiAtAudioBoundary(triggerPosition, rawOrigin)) return;
	const bool installMaster = clock.RecordingSeedReadyAtAudioBoundary(request->Timing.Version)
		&& clock.SeedSourceLength() == 0ul;
	if (installMaster)
	{
		clock.SetQuantisation(request->Timing.GrainSamps, request->Timing.Type);
		clock.SetSeedSourceLength(request->Timing.LengthSamps);
		clock.SetMasterRecordingPlaybackRate(take->RecordingPlaybackRate());
		// This take establishes master zero at its compensated content origin.
		clock.SetMasterLoopSampleOffset(take->MidiPlayIndex());
	}
	_firstMasterRecordingScene.store(clock.SceneSamplePos(), std::memory_order_relaxed);
	_firstMasterRecordingPhase.store(take->MidiPlayIndex(), std::memory_order_relaxed);
	_firstMasterRecordingStatus.store(installMaster ? 1u : 2u, std::memory_order_relaxed);
	clock.ConsumeRecordingSeedAtAudioBoundary(request->Timing.Version,
		installMaster && !followingRemote ? std::optional{blockStartSample} : std::nullopt);
	_firstMasterRecordingConsumed.store(request->Timing.Version, std::memory_order_release);
}

void Station::SetCaptureInputHistoryAtAudioBoundary(const audio::InputHistoryView& history) noexcept
{
	auto state = _BorrowAudioState();
	if (state) for (const auto& take : state->OwnedLoopTakes)
		if (take) take->SetCaptureInputHistoryAtAudioBoundary(history);
}

bool Station::PlaybackRateAligned() const noexcept
{
	auto state = _BorrowAudioState();
	if (!state.ReadSucceeded()) return false;
	if (state) for (const auto& take : state->OwnedLoopTakes)
		if (take && !take->PlaybackRateAligned()) return false;
	return true;
}

void Station::ResetPlaybackRateHistoryForDevice(unsigned int sampleRate)
{
	_captureMusicalHistory.store(nullptr, std::memory_order_release);
	for (const auto& take : GetLoopTakeSnapshot())
		if (take) take->ResetPlaybackRateHistoryForDevice(sampleRate);
}

void Station::CancelRateCapturesBefore(std::uint64_t earliest) noexcept
{
	auto state = _BorrowAudioState();
	if (state) for (const auto& take : state->OwnedLoopTakes)
		if (take) take->CancelRateCaptureBefore(earliest);
}

std::uint64_t Station::RequiredRateHistoryStart(std::uint64_t fallback) const noexcept
{
	auto state = _BorrowAudioState();
	if (!state.ReadSucceeded()) return 0u;
	if (state) for (const auto& take : state->OwnedLoopTakes)
		if (take) fallback = (std::min)(fallback, take->RequiredRateHistoryStart(fallback));
	return fallback;
}

bool Station::RecordedMasterCandidatePrecedes(const Station* left, const Station* right) noexcept
{
	const auto byId = left->Id().compare(right->Id());
	// Imported duplicate IDs can only be distinguished for this object's lifetime.
	return byId != 0 ? byId < 0 : std::less<const Station*>{}(left, right);
}

std::vector<const Station*> Station::OrderLocalRecordedMasterCandidates(
	const std::vector<std::shared_ptr<Station>>& stations)
{
	std::vector<const Station*> order;
	order.reserve(stations.size());
	for (const auto& station : stations)
		if (station && !station->IsRemote()) order.push_back(station.get());
	std::sort(order.begin(), order.end(), RecordedMasterCandidatePrecedes);
	return order;
}

std::optional<RecordedMasterReference> Station::FirstRecordedMasterReference() const noexcept
{
    const auto state = _BorrowAudioState();
    if (!state) return std::nullopt;
    for (size_t i = 0; i < state->OwnedLoopTakes.size(); ++i)
    {
        const auto& take = state->OwnedLoopTakes[i];
        if (!take || !take->IsIndependentRecording() ||
            !take->IsCompletedRecordingAtAudioBoundary(*state->TakeRenders[i])) continue;
        const auto geometry = take->RecordingGeometry();
        if (geometry.IntervalLengthSamps && geometry.Bpi)
            return RecordedMasterReference{geometry.IntervalLengthSamps, geometry.Bpi, take->RecordingPlaybackRate()};
    }
    return std::nullopt;
}

std::optional<bool> Station::CanApplyRemotePlaybackRate(unsigned long remoteLength, unsigned long legacySourceLength) const noexcept
{
    if (remoteLength == 0ul) return false;
    const auto state = _BorrowAudioState();
    if (!state.ReadSucceeded()) return std::nullopt;
    if (!state) return true;
    for (const auto& take : state->OwnedLoopTakes)
    {
        if (!take) continue;
        const auto recordedLength = take->RecordingMasterLengthSamps();
        const auto sourceLength = recordedLength ? recordedLength : legacySourceLength;
        // The fixed reader prepares up to 5x including the 25% seek budget.
        const auto slope = sourceLength ? static_cast<double>(sourceLength) / remoteLength : 1.0;
        if (slope < 0.25 || slope > 4.0) return false;
    }
    return true;
}

bool Station::CanBeginPlaybackRateBlock(const audio::PlaybackRateBlock& block, std::uint64_t deviceStart,
	bool followingRemote, double legacyRemoteRate, bool allowContinuation) noexcept
{
	auto state = _BorrowAudioState();
	if (!state.ReadSucceeded()) return false;
	if (state) for (const auto& take : state->OwnedLoopTakes)
		if (take && !take->CanBeginPlaybackRateBlock(block, deviceStart, followingRemote, legacyRemoteRate, allowContinuation)) return false;
	return true;
}

void Station::BeginPlaybackRateBlock(const audio::PlaybackRateBlock& block, std::uint64_t deviceStart,
	const audio::PlaybackRateHistory* history, bool followingRemote, double legacyRemoteRate) noexcept
{
	_liveRateBlock = followingRemote ? audio::PlaybackRateBlock{} : block;
	_captureMusicalHistory.store(history, std::memory_order_release);
	auto state = _BorrowAudioState();
	if (!state) return;
	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->BeginPlaybackRateBlock(block, deviceStart, history, followingRemote, legacyRemoteRate);
}

void Station::BeginCaptureAudioBoundary(std::uint64_t blockStartSample,
    std::uint64_t sceneSample, std::uint64_t absoluteSample,
    std::optional<std::uint32_t> earliestPhysicalSample, const RemoteTransportGeometry& recordingGeometry,
    const utils::Timer* localClock) noexcept
{
    if (earliestPhysicalSample)
    {
        _captureEarliestPhysicalSample.store(*earliestPhysicalSample, std::memory_order_relaxed);
        _captureHistoryEpochKnown.store(true, std::memory_order_release);
    }
    if (_midiFormatEpochPending.exchange(false, std::memory_order_acq_rel))
    {
        _midiFormatEpochSample.store(static_cast<std::uint32_t>(blockStartSample), std::memory_order_relaxed);
        _midiFormatEpochKnown.store(true, std::memory_order_release);
    }
    _captureBoundaryRevision.fetch_add(1u, std::memory_order_seq_cst);
    _captureAbsoluteBoundary.store(absoluteSample, std::memory_order_seq_cst);
    _captureDeviceBoundary.store(static_cast<std::uint32_t>(blockStartSample), std::memory_order_seq_cst);
    _captureBoundaryRevision.fetch_add(1u, std::memory_order_seq_cst);
    auto state = _BorrowAudioState();
    if (!state) return;
    for (const auto& take : state->OwnedLoopTakes)
        if (take)
        {
            take->CaptureRecordingBaselineAtAudioBoundary(recordingGeometry, sceneSample);
            take->BeginCaptureAudioBoundary(blockStartSample, sceneSample, absoluteSample, localClock);
        }
}

void Station::ApplyAcceptedTimingCorrection(long long deltaSamps,
	std::uint64_t generation, bool relocateMidi) noexcept
{
	auto state = _BorrowAudioState();
	if (!state)
		return;

	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->ApplyAcceptedTimingCorrection(deltaSamps, generation, relocateMidi);
}

void Station::ApplyRemoteTiming(const ninjam::RemoteLoopTiming& timing) noexcept
{
	const auto state = _BorrowAudioState();
	if (!state) return;
	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->ApplyRemoteTiming(timing);
}

void Station::CaptureSceneAnchors(std::uint64_t sceneCoordinateSamps) noexcept
{
	auto state = _BorrowAudioState();
	if (!state)
		return;

	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->CaptureSceneAnchors(sceneCoordinateSamps);
}

void Station::InvalidateSceneAnchors() noexcept
{
	auto state = _BorrowAudioState();
	if (!state)
		return;

	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->InvalidateSceneAnchors();
}

void Station::ResetTimingEpoch() noexcept
{
	auto state = _BorrowAudioState();
	if (!state)
		return;
	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->ResetTimingEpoch();
}

void Station::CaptureMappedSourceAnchors(std::int64_t sourceCoordinateSamps, std::uint64_t sceneSample) noexcept
{
	auto state = _BorrowAudioState();
	if (!state)
		return;
	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->CaptureMappedSourceAnchors(sourceCoordinateSamps, sceneSample);
}

void Station::RestoreMappedSourceCoordinate(std::int64_t sourceCoordinateSamps, std::uint64_t sceneSample) noexcept
{
	auto state = _BorrowAudioState();
	if (!state)
		return;
	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->RestoreMappedSourceCoordinate(sourceCoordinateSamps, sceneSample);
}

void Station::SetLocalTransportOffsetSamps(long long targetSamps, double masterRecordingRate,
    unsigned long remoteLength, unsigned long legacySourceLength) noexcept
{
	auto state = _BorrowAudioState();
	if (!state)
		return;

	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->SetLocalTransportOffsetSamps(targetSamps, masterRecordingRate, remoteLength, legacySourceLength);
}

void Station::OnBlockWriteChannel(unsigned int channel,
	const base::AudioWriteRequest& request,
	int writeOffset)
{
	// Base class routes bus sources to _audioBuffers via _InputChannel
	// (no-op for record sources since _InputChannel returns nullptr)
	MultiAudioSink::OnBlockWriteChannel(channel, request, writeOffset);

	// Fan out record sources to all loop takes
	// (during recording, loop takes may use any/all ADC channels)
	switch (request.source)
	{
	case Audible::AUDIOSOURCE_ADC:
	case Audible::AUDIOSOURCE_MONITOR:
	case Audible::AUDIOSOURCE_BOUNCE:
		{
			auto state = _BorrowAudioState();
			if (!state)
				break;

			for (const auto& take : state->OwnedLoopTakes)
				if (take) take->OnBlockWriteChannel(channel, request, writeOffset);
		}
		break;
	}
}

void Station::EndMultiWrite(unsigned int numSamps,
	bool updateIndex,
	Audible::AudioSourceType source)
{
	auto state = _BorrowAudioState();
	if (!state)
		return;

	for (const auto& take : state->OwnedLoopTakes)
	{
		if (take)
		{

			take->EndMultiWrite(numSamps, updateIndex, source);
		}
	}
}

void Station::SetSelectDepth(base::SelectDepth depth)
{
	Jammable::SetSelectDepth(depth);
	const bool atStation = (depth == base::SelectDepth::DEPTH_STATION);
	if (_guiRack)
		_guiRack->SetVisible(atStation);
	if (_stationModel)
		_stationModel->SetVisible(atStation);
}

bool Station::ContainsOverdubSource(const std::shared_ptr<LoopTake>& source) const
{
	const auto& takes = GetLoopTakes();
	return !MembershipRemoving() && source && !source->IsCaptureCancelled() &&
		std::find(takes.begin(), takes.end(), source) != takes.end();
}

std::string Station::OverdubSourceRejection(const std::shared_ptr<LoopTake>& source) const
{
	if (!ContainsOverdubSource(source)) return "Overdub source is no longer in this station";
	if (!source->IsCompletedRecording() || source->HasPendingTriggerCapture())
		return "Overdub source is still recording";
	if (source->GetLoops().empty() && source->GetMidiLoops().empty())
		return "Overdub source has no recorded material";
	if (!source->GetMidiLoops().empty() && !source->HasMidiDevicePhaseObservation())
		return "Overdub source has no coherent MIDI device phase";
	return {};
}

ActionResult Station::OnAction(KeyAction action)
{
	return ActionResult::NoAction();
}

ActionResult Station::OnAction(GuiAction action)
{
	if (MembershipRemoving()) return ActionResult::NoAction();
	const bool isRackAction =
		(action.ElementType == GuiAction::ACTIONELEMENT_RACK) ||
		(action.ElementType == GuiAction::ACTIONELEMENT_ROUTER) ||
		(action.ElementType == GuiAction::ACTIONELEMENT_TOGGLE) ||
		(action.ElementType == GuiAction::ACTIONELEMENT_MIDIQUANTISATION);

	auto res = isRackAction ? ActionResult::NoAction() : GuiElement::OnAction(action);
	if (!_isEnabled || !_isVisible || res.IsEaten) return res;

	if (action.ElementType == GuiAction::ACTIONELEMENT_MIDIQUANTISATION)
	{
		if (_receiver) _receiver->OnAction(action);
	}

	const auto intent = gui::GuiRack::DecodeControlAction(action);
	if (const auto* panel = std::get_if<gui::GuiRack::PanelOpened>(&intent))
	{
		if (panel->State == GuiRackParams::RACK_ROUTER) _CollapseOtherTakeRouters();
		else if (panel->State == GuiRackParams::RACK_CHANNELS) _CollapseOtherTakeRoutersToChannels();
	}
	else if (std::holds_alternative<gui::GuiRack::MidiGridOpened>(intent))
		_CollapseMidiGrids();
	else if (const auto* count = std::get_if<gui::GuiRack::InputCountChange>(&intent))
		SetNumBusChannels(count->Count);
	else if (const auto* routes = std::get_if<gui::GuiRack::RouteChange>(&intent))
	{
		StereoRows rows(_backAudioMixers.size());
		for (auto channel = 0u; channel < rows.size(); ++channel)
		{
			const auto outputs = routes->OutputsFor(channel);
			rows[channel].assign(outputs.begin(), outputs.end());
		}
		RestoreAudioRoutes(rows);
	}
	else if (const auto* level = std::get_if<gui::GuiRack::LevelChange>(&intent))
	{
		if (level->Index == 0u) SetMasterGain(level->Value, false);
		else SetChannelControl(level->Index - 1u, level->Value);
	}
	return res;
}

StationVisualState Station::GetVisualState() const noexcept
{
	// Only job/UI callers acquire weak takes. The callback neither walks mutable
	// membership nor owns a display cache; retired audio states retain its borrowers.
	const auto snapshot = _LoopTakeSnapshotState();
	StationVisualState visual = StationVisualState::STATIONSTATE_DEFAULT;
	std::uint64_t newestSerial = 0u;
	bool hasActive = false;
	bool hasTail = false;
	if (snapshot)
	{
		for (const auto& weakTake : snapshot->Members)
		{
			const auto take = weakTake.lock();
			if (!take)
				continue;
			const auto presentation = take->GetPresentation();
			if (presentation.Mode == LoopTake::PresentationMode::Tail)
			{
				hasTail = true;
				continue;
			}
			StationVisualState mode;
			switch (presentation.Mode)
			{
			case LoopTake::PresentationMode::Record: mode = StationVisualState::STATIONSTATE_RECORDING; break;
			case LoopTake::PresentationMode::Overdub: mode = StationVisualState::STATIONSTATE_OVERDUBBING; break;
			case LoopTake::PresentationMode::Punch: mode = StationVisualState::STATIONSTATE_PUNCHIN; break;
			default: continue;
			}
			if (!hasActive || presentation.Serial > newestSerial)
			{
				visual = mode;
				newestSerial = presentation.Serial;
				hasActive = true;
			}
		}
	}
	return hasActive ? visual : hasTail ? StationVisualState::STATIONSTATE_ENDRECORDING
		: StationVisualState::STATIONSTATE_DEFAULT;
}

void Station::_SetTakePresentation(LoopTake& take, LoopTake::PresentationMode mode) noexcept
{
	// A repeated punch command is a no-op and must not steal display recency.
	if (take.GetPresentation().Mode != mode)
		take.SetPresentation(mode, _nextPresentationSerial++);
	else if (take.GetPresentation().Serial == 0u)
		take.SetPresentation(mode, _nextPresentationSerial++);
}

void Station::Reset()
{
	_midiDelivery.Arp.Clear();
	if (const auto rack = _rackState.ActiveChain()) rack->Freeze().Discard();
	_CancelMasterRecordingSeedOnOwner();
	SetRetainedMuted(false);
	FlushLiveHeldMidiNotes();
	for (const auto& take : GetLoopTakeSnapshot())
	{
		take->CancelCapture();
		_midiDelivery.QueueLostPlaybackMidi(take, false);
		take->DetachGuiOwnershipForRetirement();
	}
	Jammable::Reset();
	_sharedTemplateRoutes.clear();
	_captureHistory.Reset();
	_liveRacks._CancelRackGroupLoads(true);

	if (_stationModel)
		_stationModel->ResetStationLevel();

	for (auto& take : _loopTakes)
	{
		auto child = std::find(_children.begin(), _children.end(), take);
		if (_children.end() != child)
			_children.erase(child);
	}
	_loopTakes.clear();
	_backLoopTakes.clear();
	// Commit the cleared take list to the audio snapshot as well.
	_flipTakeBuffer = true;
	_changesMade = true;
	_PublishLoopTakeSnapshot();

}

std::shared_ptr<LoopTake> Station::AddTake()
{
	LoopTakeParams takeParams;
	takeParams.Id = Name() + "-TK-" + utils::GetGuid();
	takeParams.Size = { 100,100 };
	takeParams.FadeSamps = _fadeSamps;
	takeParams.SampleRate = _sampleRate;
	takeParams.MidiSeamMergeWindowMs = _midiSeamMergeWindowMs;

	MergeMixBehaviourParams mergeParams;
	auto mixerParams = LoopTake::GetMixerParams(takeParams.Size, mergeParams);
	auto take = std::make_shared<LoopTake>(takeParams, mixerParams);
	auto settings = take->MidiQuantisation();
	settings.Fraction = _defaultMidiQuantisationFraction;
	take->SetMidiQuantisation(settings);
	AddTake(take);

	return take;
}

void Station::SetRemoteMidiQuantisationGrid(const RemoteTransportGeometry& geometry,
	std::int64_t originSamps, bool resetBaseGrid, unsigned long legacySourceLength)
{
	_remoteMidiGrid = geometry;
	_remoteMidiGridOriginSamps = originSamps;
	_remoteMidiSourceLength = legacySourceLength;
	const auto apply = [&](const auto& takes) {
		for (const auto& take : takes)
			if (take)
			{
				take->SetRemoteMidiQuantisationGrid(geometry, originSamps, legacySourceLength);
				if (resetBaseGrid) take->SetMidiBaseGrid(0u, 0u);
			}
	};
	apply(_loopTakes);
	apply(_backLoopTakes);
}

void Station::SetCameraRecordingPublisher(const std::shared_ptr<CameraRecordingPublisher>& publisher)
{
	_cameraRecordingPublisher = publisher;
	for (const auto& take : _loopTakes) take->SetCameraRecordingPublisher(publisher);
	for (const auto& take : _backLoopTakes) take->SetCameraRecordingPublisher(publisher);
}

void Station::_BindTake(const std::shared_ptr<LoopTake>& take)
{
	take->SetReceiver(ActionReceiver::shared_from_this());
	const std::weak_ptr<Station> weakStation = std::dynamic_pointer_cast<Station>(ActionReceiver::shared_from_this());
	take->SetRoutingStation(weakStation);
	take->SetAutomationTopologyChangedCallback([weakStation] {
		if (const auto station = weakStation.lock())
		{
			station->_automationDispatchDirty = true;
			station->_changesMade = true;
		}
	});
	take->SetCameraRecordingPublisher(_cameraRecordingPublisher);
}

void Station::AddTake(std::shared_ptr<LoopTake> take)
{
	FreezeOperation::WakeForMembership(*this);
	take->SetStationMuteControl(_retainedMute);
	_BindTake(take);
	take->SetSampleRate(_sampleRate, _midiSeamMergeWindowMs);
	take->SetupBuffers(_lastBufSize);
	take->SetNumBusChannels(NumBusChannels());
	take->SetSelectDepth(CurrentSelectDepth());
	take->SetLogging(_loggingConfig);
	take->SetGlobalMidiQuantState(_globalMidiQuantState);
	take->SetRemoteMidiQuantisationGrid(_remoteMidiGrid, _remoteMidiGridOriginSamps, _remoteMidiSourceLength);
	take->SetInitialLocalTransportOffsetSamps(TransportOffsetSamps());
	_backLoopTakes.push_back(take);
	_liveRacks._QueueRestoredMidiStreamRacks(take);
	_ApplyMidiQuantisationPhaseOffset();
	_flipTakeBuffer = true;
	_changesMade = true;
	_PublishLoopTakeSnapshot();
}

bool Station::RemoveChildren(const std::shared_ptr<LoopTake>& take, LoopTake::ChildEdit& edit)
{
	Removal batch;
	batch.Partial.emplace(take, &edit);
	if (!PrepareRemoval(batch)) return false;
	AdoptRemovalAtAudioBoundary(batch);
	CommitRemoval(batch);
	FinishRemoval(batch);
	return true;
}

bool Station::PrepareIncoming(Removal& batch, const std::shared_ptr<LoopTake>& source,
	const LoopTake::ChildEdit* remaining)
{
	if (!source || !source->HasSettledPlayback() || source->PendingChildMembership() || source->PendingRackChanges() ||
		source->NumBusChannels() != NumBusChannels() || source->IsPunchMuted() ||
		std::ranges::any_of(source->GetLoops(), [](const auto& loop) { return loop->PendingRackChanges(); }) ||
		_loopTakes.size() + batch.Incoming.size() >= io::JamFile::MaxTakesPerStation) return false;
	if (!remaining)
	{
		batch.Incoming.push_back(source);
		return true;
	}
	// Build both halves with the same lane compaction and crossfeed checks.
	// Neither half may steal a stream from a dedicated instrument.
	if (!source->MidiStreamRacks().empty()) return false;
	for (const auto& stream : remaining->RemovedMidi)
		if (source->CapturedMidiStreamId() == stream->Id()) return false;
	for (const auto& loop : source->GetLoops())
	{
		const auto& id = loop->CapturedMidiStreamId();
		if (id.empty()) continue;
		const bool movingHost = std::ranges::count(remaining->RemovedAudio, loop) != 0;
		const bool movingStream = std::ranges::any_of(remaining->RemovedMidi,
			[&](const auto& stream) { return stream->Id() == id; });
		if (movingHost != movingStream) return false;
	}
	auto part = source->PrepareChildRemoval(remaining->Audio->Loops, remaining->Streams);
	if (!part) return false;
	LoopTakeParams params;
	params.Size = source->GetSize();
	params.SampleRate = _sampleRate;
	params.MidiSeamMergeWindowMs = _midiSeamMergeWindowMs;
	params.FadeSamps = _fadeSamps;
	auto take = std::make_shared<LoopTake>(params, LoopTake::GetMixerParams(params.Size, MergeMixBehaviourParams{}));
	take->SetNumBusChannels(NumBusChannels());
	take->_lastBufSize = _lastBufSize;
	take->_state.store(LoopTake::STATE_PLAYING);
	take->_recordedSampCount.store(source->NumRecordedSamps());
	take->RestoreRecordingPlaybackRate(source->RecordingPlaybackRate());
	take->_midiQuantisationPacked.store(source->_midiQuantisationPacked.load());
	take->_globalMidiQuantStatePacked.store(source->_globalMidiQuantStatePacked.load());
	take->_midiBaseGridPacked.store(source->_midiBaseGridPacked.load());
	take->_midiBaseGridRecordingRate.store(source->_midiBaseGridRecordingRate.load());
	take->_midiTransportStartSamps.store(source->_midiTransportStartSamps.load());
	take->_midiInheritedPhaseOffsetSamps.store(source->_midiInheritedPhaseOffsetSamps.load());
	take->_desiredSharedPlaybackOffset.store(source->_desiredSharedPlaybackOffset.load());
	take->_independentRecording = source->IsIndependentRecording();
	take->SetMasterGain(source->MasterLevelForExport());
	take->_loops = take->_backLoops = part->Audio->Loops;
	take->_audioBuffers = take->_backAudioBuffers = part->Audio->AudioBuffers;
	if (!take->_loops.empty()) take->_audioMixers = take->_backAudioMixers = part->Audio->OutputMixers;
	else
	{
		// A MIDI-only split needs independent generator mixers.
		part->Audio->OutputMixers = take->_generatorMixers;
		part->Audio->Mix = take->_mix;
	}
	take->_recordInputChannels = part->Audio->RecordInputChannels;
	take->_stereoLinks = part->Links;
	take->_capturePairs = part->CapturePairs;
	take->_mix = part->Audio->Mix;
	take->_audioState.store(part->Audio);
	take->_midiLoops = part->Streams;
	take->_midiLoopChannels = part->Channels;
	take->_midiLoopDevices = part->Devices;
	// Do not republish quantisation on a source still playing in the old
	// graph. A failed move must leave the source's current image intact.
	take->_midiLoopSnapshot.store(std::make_shared<const LoopTake::MidiLoopSnapshot>(part->Streams));
	take->_arpClose = source->_arpClose;
	for (size_t i = 0; i < source->_midiLoops.size(); ++i)
		if (std::ranges::count(part->Streams, source->_midiLoops[i]) && i < source->_arpAttacks.size())
			take->_arpAttacks.push_back(source->_arpAttacks[i]);
	batch.Incoming.push_back(take);
	batch.Splits.push_back({source, take, std::move(*part)});
	return true;
}

bool Station::PrepareRemoval(Removal& batch)
{
	if (IsRemote() || MembershipRemoving() || PendingProjectChanges() || _backLoopTakes != _loopTakes ||
		_liveRacks.HasPendingRackWorkForSave() || (batch.Whole.empty() && batch.Partial.empty() && batch.Incoming.empty())) return false;
	for (const auto& take : batch.Whole)
		if (!_HasCaptureTake(take) || batch.Partial.contains(take) ||
			std::ranges::count(batch.Whole, take) != 1) return false;
	for (const auto& [take, edit] : batch.Partial)
		if (!_HasCaptureTake(take) || !edit || take->IsArmed() || take->PendingChildMembership() ||
			!_liveRacks.KeepsCaptureOwners(*take, edit->Audio->Loops, edit->Streams)) return false;
	// The render list also filters cancelled captures. Never use it to
	// decide structural membership or to retire an unrequested sibling.
	batch.Survivors = _backLoopTakes;
	for (const auto& incoming : batch.Incoming)
	{
		if (std::ranges::any_of(batch.Survivors, [&](const auto& item) { return item->Id() == incoming->Id(); })) return false;
		batch.Survivors.push_back(incoming);
	}
	for (const auto& take : batch.Whole) std::erase(batch.Survivors, take);
	// MIDI device refresh can enqueue source-loss releases outside the Scene lock.
	// Serialize its producer through routing preparation and the final queue append.
	batch.HeldLock = _captureHistory.ReserveSources();
	if (!batch.HeldLock || !_PublishAudioState(nullptr, nullptr, nullptr, &batch)) return false;
	if (batch.Moving)
	{
		// A processor transferred to another Station must never also run in
		// this Station's discarded-output retirement lane.
		if (_midiDelivery.HasUnconsumedRemovedBinding()) return false;
		const auto previous = _AudioStateSnapshot();
		auto& midi = batch.Next->Midi;
		for (const auto& retired : midi.RetiredMidiDestinations)
			if (previous && std::ranges::count(previous->Midi.MidiDestinations, retired))
				batch.Departing.push_back(retired);
		for (const auto& destination : batch.Departing)
			std::erase(midi.RetiredMidiDestinations, destination);
		std::erase_if(midi.BoundaryReleases, [&](const auto& binding) {
			return std::ranges::count(batch.Departing, binding->Destination) != 0;
		});
	}
	// Even a partial edit advances membership. Publish matching chronology
	// and generation so display reconciliation and export can read it.
	auto snapshot = std::make_shared<LoopTakeSnapshot>();
	snapshot->Generation = LoopTakeRevision() + 1u;
	snapshot->Members.assign(batch.Survivors.begin(), batch.Survivors.end());
	batch.Snapshot = std::move(snapshot);
	if (!batch.Incoming.empty())
		if (const auto prior = _AudioStateSnapshot()) batch.StationRackToWake = prior->StationRack.get();
	if (!batch.Whole.empty())
	{
		if (const auto prior = _AudioStateSnapshot())
		{
			batch.StationRackToWake = prior->StationRack.get();
			for (const auto& rack : prior->Midi.Racks)
				if (rack.Chain && std::ranges::any_of(batch.Whole, [&](const auto& take) { return take.get() == rack.Take; }))
					batch.RemovedRacks.push_back(rack.Chain);
		}
		if (!batch.Moving && batch.Survivors.empty())
		{
			batch.Next->Mix = std::make_shared<RackMix>();
			batch.Next->Mix->Publish(std::vector<double>(_stereoLinks.empty() ? 0u : _backAudioMixers.size(), AudioMixer::DefaultLevel));
		}
	}
	batch.Automation = _automationPlayback.PrepareRemoval([&](const auto& take, const auto& stream, const auto* plugin) {
		const auto partial = batch.Partial.find(take);
		const bool timelineLeaves = std::ranges::count(batch.Whole, take) ||
			(partial != batch.Partial.end() && std::ranges::count(partial->second->RemovedMidi, stream));
		const auto owns = [plugin](const auto& chain) { return chain->ContainsPlugin(plugin); };
		const bool rackLeaves = std::ranges::any_of(batch.RemovedRacks, owns) ||
			std::ranges::any_of(batch.Partial, [&](const auto& item) { return std::ranges::any_of(item.second->Retired, owns); });
		// Local VST dispatch is Station-owned. A split must carry both ends
		// together. Shared FX, Master and send curves have their own resolver.
		if (batch.Moving)
		{
			if (timelineLeaves != rackLeaves) batch.SeparatesAutomation = true;
			// A transfer through successive overdubs also depends on each
			// intermediate replacement link staying in the same Station.
			else if (!batch.Whole.empty())
				for (const auto& owner : _loopTakes)
					if (owner != take && owner->OwnsPlugin(plugin) && owner->Replaces(*take, _loopTakes) &&
						!owner->Replaces(*take, timelineLeaves ? batch.Whole : batch.Survivors))
						batch.SeparatesAutomation = true;
		}
		return !timelineLeaves && !rackLeaves;
	});
	if (batch.SeparatesAutomation) return false;
	// Hold the capture writers across preparation and audio adoption.
	_retiredAudioStates.reserve(_retiredAudioStates.size() + 1);
	for (const auto& [take, edit] : batch.Partial)
	{
		if (!batch.CaptureLocks.emplace_back(take->ReserveChildRemoval())) return false;
		take->PrepareChildRemovalAdoption(batch.Adoptions, *edit);
	}
	batch.Adoptions.Prepare(_audioState, batch.Next);
	_automationPlayback.PrepareRemovalAdoption(batch.Adoptions, batch.Automation);
	return true;
}

void Station::AdoptRemovalAtAudioBoundary(Removal& batch) noexcept
{
	if (batch.StationRackToWake)
		batch.StationRackToWake->Freeze().Invalidate(true);
	for (const auto& take : batch.Whole)
	{
		if (!batch.Moving) take->AdoptCancellationAtAudioBoundary();
		else for (const auto& stream : take->GetMidiLoops()) stream->InvalidateAutomationBindings();
	}
	for (const auto& destination : batch.Departing)
	{
		if (destination->Plugin) destination->Plugin->RequestMidiPanic();
		destination->RetirementReleased.store(true);
	}
	for (const auto& retirement : batch.Next->Midi.InactiveBindings)
		if (std::ranges::count(batch.Departing, retirement.Binding->Destination))
		{
			retirement.Binding->HasHeld.store(false);
			retirement.Binding->QueuedEvents.store(0);
			retirement.Binding->ReleaseConsumed.store(true);
		}
	for (const auto& split : batch.Splits)
		split.Target->_AdoptSplitPlaybackAtAudioBoundary(*split.Source);
	for (const auto& take : batch.Incoming)
	{
		take->SetStationMuteControl(_retainedMute);
		for (const auto& stream : take->GetMidiLoops()) stream->RequestHeldFlush();
	}
	for (const auto& [take, edit] : batch.Partial) take->AdoptChildRemovalAtAudioBoundary(*edit);
	if (!batch.Moving && !batch.Whole.empty() && batch.Survivors.empty())
	{
		if (_masterMixer) _masterMixer->ResetGainAtAudioBoundary();
		for (const auto& mixer : batch.Next->AudioMixers)
			if (mixer) mixer->ResetGainAtAudioBoundary();
	}
	_midiDelivery.AdoptPreparedAtAudioBoundary(batch.Next->Midi);
	_automationPlayback.AdoptRemovalAtAudioBoundary(batch.Automation);
	_liveMidiAdmissionGeneration.store(batch.Next->Generation, std::memory_order_release);
	_audioState.AdoptPreparedAtAudioBoundary(batch.Next.get());
}

void Station::CommitRemoval(Removal& batch)
{
	// Transfer ownership of the snapshot already in use by audio.
	_EstablishReopenedPrintBaselines(*batch.Next);
	if (auto retired = _audioState.exchange(batch.Next))
		_retiredAudioStates.push_back({batch.Next->Generation, std::move(retired)});
	_automationPlayback.PublishRemoval(std::move(batch.Automation));
	if (!batch.Whole.empty() || !batch.Incoming.empty())
	{
		// Deleting material does not disconnect physical inputs. The prepared
		// graph retires obsolete bindings while surviving live owners keep playing.
		if (!batch.Moving) for (const auto& take : batch.Whole)
		{
			_CancelMasterRecordingSeedOnOwner(take.get());
			take->FinishAdoptedCancellation();
		}
		_backLoopTakes = std::move(batch.Survivors);
		if (!batch.Moving && _backLoopTakes.empty())
		{
			for (auto& link : _stereoLinks) link.Balance = 0.f;
			_mix = batch.Next->Mix;
		}
		_loopTakes = _backLoopTakes;
	}
	for (const auto& [take, edit] : batch.Partial) take->CommitChildRemoval(*edit);
	for (auto& split : batch.Splits)
		for (unsigned i = 0; i < split.Part.Wiring.size(); ++i)
		{
			auto& loop = split.Target->_loops[i];
			loop->SetLoopChannel(i);
			loop->Mixer()->ExchangeBehaviour(split.Part.Wiring[i]);
		}
	batch.CaptureLocks.clear();
	_midiDelivery.CommitPrepared(batch.Next->Midi);
	batch.HeldLock.unlock();
	const auto generation = batch.Snapshot->Generation;
	_loopTakeSnapshot.store(std::move(batch.Snapshot), std::memory_order_release);
	_loopTakeRevision.store(generation, std::memory_order_release);
}

void Station::FinishRemoval(const Removal& batch)
{
	FreezeOperation::CheckBeforeSave(*this);
	for (const auto& [take, edit] : batch.Partial) take->FinishChildRemoval(*edit);
	if (!batch.Whole.empty())
	{
		// Discarding the last print can free a large sample buffer.
		if (!batch.Moving) for (const auto& rack : batch.RemovedRacks) rack->Freeze().Discard();
		_RemoveStagedChildren(batch.Whole);
		for (const auto& take : batch.Whole)
		{
			_liveRacks.RemoveTake(take, false);
			if (!batch.Moving) take->DetachGuiOwnershipForRetirement();
		}
		if (!batch.Moving && _backLoopTakes.empty())
		{
			_ResetMixerControls();
			_guiRack->SetStereoLinks(_stereoLinks, _ChannelLevels());
		}
		_ArrangeChildren();
	}
	if (batch.Moving)
	{
		// Replacement links are Station-local in a JAM. Preserve the audible
		// mute as a normal mute when only one endpoint leaves.
		const auto detach = [&](const auto& take) {
			const auto source = take->_replacementSource.lock();
			if (!source || std::ranges::count(batch.Whole, take) == std::ranges::count(batch.Whole, source)) return;
			if (source->IsReplacementMuted()) source->SetGroupMutedAudio(true);
			take->_ReleaseReplacementSourceMute();
			take->_rackOverdubSource.reset();
		};
		for (const auto& take : batch.Whole) detach(take);
		for (const auto& take : _loopTakes) detach(take);
	}
	for (const auto& split : batch.Splits)
	{
		const auto& take = split.Target;
		take->_RefreshMidiSelectionRing();
		for (const auto& loop : take->_loops) take->_children.push_back(loop);
		for (const auto& stream : take->_midiLoops)
			if (const auto model = stream->Model()) take->_children.push_back(model);
		take->_guiRack->SetNumInputChannels(static_cast<unsigned>(take->_loops.size()));
		take->_guiRack->ClearRoutes();
		for (unsigned i = 0; i < take->_audioMixers.size(); ++i)
			for (auto bus : take->_audioMixers[i]->RoutedOutputs()) take->_guiRack->AddRoute(i, bus);
		take->_WireVuSliders();
		take->_guiRack->SetStereoLinks(take->_stereoLinks, take->_ChannelLevels());
	}
	for (const auto& take : batch.Incoming)
	{
		_BindTake(take);
		take->SetParent(GuiElement::shared_from_this());
		take->SetIndex(static_cast<unsigned>(_children.size()));
		_children.push_back(take);
		take->Init();
		take->SetSelectDepth(CurrentSelectDepth());
		take->SetRemoteMidiQuantisationGrid(_remoteMidiGrid, _remoteMidiGridOriginSamps, _remoteMidiSourceLength);
	}
	if (!batch.Incoming.empty())
	{
		_ArrangeChildren();
		_ApplyMidiQuantisationPhaseOffset();
	}
	RebuildAutomationDispatch();
	_PruneSharedTemplateRoutes();
	if (!_backLoopTakes.empty()) RefreshStereoAvailability();
}

bool Station::DitchTake(const std::shared_ptr<LoopTake>& take) noexcept
{
	if (!take) return false;
	const auto found = std::find(_backLoopTakes.begin(), _backLoopTakes.end(), take);
	if (found == _backLoopTakes.end()) return false;
	auto target = *found;
	_DitchLoopTake(target, TakeRemoval::ExplicitDitch);
	return true;
}

std::vector<std::shared_ptr<LoopTake>> Station::GetLoopTakeSnapshot() const
{
	std::vector<std::shared_ptr<LoopTake>> takes;
	auto snapshot = _LoopTakeSnapshotState();
	if (!snapshot)
		return takes;

	takes.reserve(snapshot->Members.size());
	for (const auto& weakTake : snapshot->Members)
	{
		if (auto take = weakTake.lock())
			takes.push_back(std::move(take));
	}

	return takes;
}

unsigned int Station::NumTakes() const
{
	return _HasUncommittedChanges() ?
		(unsigned int)_backLoopTakes.size() :
		(unsigned int)_loopTakes.size();
}

std::string Station::Name() const
{
	return *_name.load(std::memory_order_acquire);
}

void Station::SetName(std::string name)
{
	_name.store(std::make_shared<const std::string>(std::move(name)), std::memory_order_release);
}

void Station::SetClock(std::shared_ptr<utils::Timer> clock)
{
	_clock = clock;
}

void Station::SetQuantisationParams(std::optional<engine::QuantisationParams> params, bool confirm)
{
	if (_stationModel) _stationModel->SetQuantisationParams(params, confirm);
}

void Station::ClearQuantisationParams()
{
	SetQuantisationParams(std::nullopt);
}

void Station::SetQuantisationOverlayAlpha(float alpha) noexcept
{
	if (_stationModel) _stationModel->SetQuantisationOverlayAlpha(alpha);
}

void Station::SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState state) noexcept
{
	if (_globalMidiQuantState == state)
		return;

	_globalMidiQuantState = state;
	for (auto& take : _loopTakes)
	{
		if (take)
			take->SetGlobalMidiQuantState(state);
	}
	for (auto& take : _backLoopTakes)
	{
		if (take)
			take->SetGlobalMidiQuantState(state);
	}
}

void Station::SetTransportOffsetLoopFrac(double loopFrac) noexcept
{
	const auto signedLoopFrac = std::isfinite(loopFrac) ?
		std::clamp(loopFrac, -1.0, 1.0) : 0.0;
	_transportOffsetLoopFrac.store(signedLoopFrac,
		std::memory_order_release);
}

std::int32_t Station::TransportOffsetSamps() const noexcept
{
	const auto loopFrac = _transportOffsetLoopFrac.load(std::memory_order_acquire);
	if (std::abs(loopFrac) < 1.0e-9)
		return 0;

	const auto masterLoopSamps = _clock ? _clock->SeedSourceLength() : 0ul;
	if (masterLoopSamps == 0ul)
		return 0;

	// Negative control values advance the source cursor, including new-take alignment.
	auto offset = static_cast<std::int64_t>(std::llround(-loopFrac * static_cast<double>(masterLoopSamps)));
	if (offset > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()))
		offset = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max());
	else if (offset < static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()))
		offset = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min());

	return static_cast<std::int32_t>(offset);
}

void Station::SetGlobalPhaseOffsetSamps(std::int32_t offsetSamps) noexcept
{
	if (_globalPhaseOffsetSamps == offsetSamps)
		return;

	_globalPhaseOffsetSamps = offsetSamps;
	_ApplyMidiQuantisationPhaseOffset();
}

void Station::SetStationPhaseOffsetSamps(std::int32_t offsetSamps) noexcept
{
	if (_stationPhaseOffsetSamps == offsetSamps)
		return;

	_stationPhaseOffsetSamps = offsetSamps;
	_ApplyMidiQuantisationPhaseOffset();
}

void Station::_ApplyMidiQuantisationPhaseOffset() noexcept
{
	auto combined = static_cast<std::int64_t>(_globalPhaseOffsetSamps)
		+ static_cast<std::int64_t>(_stationPhaseOffsetSamps);
	if (combined > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()))
		combined = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max());
	else if (combined < static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()))
		combined = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min());

	const auto inherited = static_cast<std::int32_t>(combined);
	_liveArpPhaseOffsetSamps.store(inherited, std::memory_order_relaxed);
	for (auto& take : _loopTakes)
	{
		if (take)
			take->SetMidiQuantisationInheritedPhaseOffset(inherited);
	}
	for (auto& take : _backLoopTakes)
	{
		if (take)
			take->SetMidiQuantisationInheritedPhaseOffset(inherited);
	}

	// Quantisation overlay state is refreshed on the render thread, so keep this
	// path off the audio callback and only mutate the GUI model from the main/render path.
	RefreshQuantisationOverlayFromClock();
}

void Station::RefreshQuantisationOverlayFromClock()
{
	if (!_stationModel) return;
	const bool quantisable = _clock && _clock->IsQuantisable() && _stationModel->QuantisationOverlayEnabled();
	auto visuals = quantisable ? LoopTake::QuantisationVisualsFor(GetLoopTakes()) : std::vector<engine::QuantisationLoopTakeVisual>{};
	for (auto& visual : visuals) visual.MasterAudioOffsetSamps = _masterAudioReferenceOffsetSamps;
	const auto stationContainsMidi = quantisable && std::any_of(GetLoopTakes().begin(), GetLoopTakes().end(),
		[](const auto& take) { return take && !take->GetMidiLoops().empty(); });
	graphics::StationModel::ApplyQuantisationColourScope(visuals,
		CurrentSelectDepth() == base::SelectDepth::DEPTH_STATION, stationContainsMidi);
	_stationModel->RefreshQuantisationOverlay(quantisable, quantisable ? _clock->QuantiseSamps() : 0u, visuals);
}

void Station::SetupBuffers(unsigned int bufSize)
{
	_lastBufSize = bufSize;
	_blockSize = bufSize;

	auto& buffers = (_flipAudioBuffer && _HasUncommittedChanges()) ?
		_backAudioBuffers :
		_audioBuffers;

	for (auto& buf : buffers)
	{
		buf->SetSize(bufSize);
		buf->Reset();
	}

	for (auto& take : _loopTakes)
		take->SetupBuffers(bufSize);
	for (auto& take : _backLoopTakes)
		take->SetupBuffers(bufSize);
}

bool Station::ReconfigureVstFormat(float sampleRate, unsigned int blockSize)
{
	const auto chain = _rackState.ActiveChain();
	if (chain && !chain->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	if (_rackState.StagedChain() && _rackState.StagedChain() != chain && !_rackState.StagedChain()->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	if (!_liveRacks.Reconfigure(sampleRate, blockSize)) return false;
	return _ReconfigureChildVstFormats(_loopTakes, _backLoopTakes, sampleRate, blockSize);
}

void Station::SetSampleRate(float sampleRate, std::optional<unsigned int> midiSeamMergeWindowMs)
{
	// Rate changes require stopped callbacks; live policy refresh leaves rate state untouched.
	if (_sampleRate != sampleRate)
	{
		_captureHistory.ClearRecent();
		_midiFormatEpochKnown.store(false, std::memory_order_release);
		_midiFormatEpochPending.store(true, std::memory_order_release);
		_sampleRate = sampleRate;
	}
	if (midiSeamMergeWindowMs)
		_midiSeamMergeWindowMs = *midiSeamMergeWindowMs;
	for (auto& take : _loopTakes)
		take->SetSampleRate(sampleRate, _midiSeamMergeWindowMs);
	for (auto& take : _backLoopTakes)
		take->SetSampleRate(sampleRate, _midiSeamMergeWindowMs);
}

void Station::SetLogging(const io::LoggingConfig& config) noexcept
{
	base::Jammable::SetLogging(config);

	for (auto& take : _loopTakes)
	{
		if (take)
			take->SetLogging(config);
	}

	for (auto& take : _backLoopTakes)
	{
		if (take)
			take->SetLogging(config);
	}
}

bool Station::StageVstJob(actions::JobAction& action)
{
    return _rackState.StageCompatibleJob(action);
}

void Station::ResetVstRackAfterReadersStopped()
{
    // Operational reset: all readers are drained, but normal publication resumes.
    _automationPlayback.ClearAfterReadersStopped();
    ReleaseMidiAfterAudioRemoval();
    const auto retire=[](const std::shared_ptr<const AudioState>& state) {
        if(!state) return;
        vst::RackState::RetireChain(state->Midi.MidiChain);
        for(const auto& destination:state->Midi.MidiDestinations)
            if(destination && destination->Plugin) vst::QueueForUiThreadDestroy(destination->Plugin);
    };
    retire(_audioState.exchange(nullptr));
    for(const auto& state:_retiredAudioStates) retire(state.State);
    _retiredAudioStates.clear();
    _midiDelivery.ClearAfterReadersStopped();
	_liveRacks.ClearAfterReadersStopped();
	_sharedTemplateRoutes.clear();
	_rackState.ResetAfterReadersStopped();
    _rackState.CommitChain();
    _PublishAudioState(); RebuildAutomationDispatch(); _changesMade=true;
}

void Station::ForceUnloadAllVstPlugins()
{
	// Shutdown owns this thread after audio and job readers have stopped. There
	// will be no later audio acknowledgement to reclaim retired routing owners.
	_automationPlayback.ClearAfterReadersStopped();
	const auto drainState = [](const std::shared_ptr<const AudioState>& state) {
		if (!state) return;
		vst::RackState::RetireChain(state->Midi.MidiChain);
		for (const auto& destination : state->Midi.MidiDestinations)
			if (destination && destination->Plugin)
				vst::QueueForUiThreadDestroy(destination->Plugin);
	};
	drainState(_audioState.exchange(nullptr, std::memory_order_acq_rel));
	for (const auto& retired : _retiredAudioStates)
		drainState(retired.State);
	_retiredAudioStates.clear();
	_midiDelivery.ClearAfterReadersStopped();
	_liveRacks.ClearAfterReadersStopped();
	_sharedTemplateRoutes.clear();
	_rackState.ClearAfterReadersStopped();
	for (auto& take : _loopTakes)
	{
		if (take)
			take->ForceUnloadAllVstPlugins();
	}
	for (auto& take : _backLoopTakes)
	{
		if (take)
			take->ForceUnloadAllVstPlugins();
	}
	_PublishAudioState();
}

void Station::SetNumBusChannels(unsigned int chans)
{
	const auto levels = _ChannelLevels();
	const auto routes = AudioMixer::SaveOutputRoutes(_backAudioMixers);
	std::erase_if(_stereoLinks, [chans](const auto& link) { return link.Left + 1 >= chans; });
	_backAudioBuffers.clear();
	_backAudioMixers.clear();
	_guiRack->ClearRoutes();
	_guiRack->SetNumInputChannels(chans);

	for (unsigned int i = 0; i < chans; i++)
	{
		_backAudioBuffers.push_back(std::make_shared<audio::AudioBuffer>(_lastBufSize));

		MergeMixBehaviourParams mergeParams;
		if (i < routes.size()) mergeParams.Channels.assign(routes[i].begin(), routes[i].end());
		else if (const auto outputs = _guiRack->NumOutputChannels())
			mergeParams.Channels.push_back(i % outputs);

		auto mixerParams = LoopTake::GetMixerParams(_guiParams.Size, mergeParams);
		auto mixer = std::make_shared<audio::AudioMixer>(mixerParams);
		mixer->SetUnmutedLevel(i < levels.size() ? levels[i] : 1.0);
		_backAudioMixers.push_back(mixer);
		for (auto output : mergeParams.Channels) _guiRack->AddRoute(i, output);
	}

	_flipAudioBuffer = true;
	_changesMade = true;

	for (auto& take : _backLoopTakes)
		take->SetNumBusChannels(chans);
}

void Station::SetNumAdcChannels(unsigned int chans)
{
}

void Station::SetNumDacChannels(unsigned int chans)
{
	auto rows = AudioMixer::SaveOutputRoutes(_backAudioMixers);
	if (!_dacInitialized && chans)
	{
		// Repeat the device's channel order for buses beyond its physical width.
		for (unsigned i = 0; i < rows.size(); ++i) rows[i] = {i % chans};
		// A pair linked before device negotiation must never wrap R back to
		// DAC 1. Reuse a complete pair if the preferred send would overlap.
		std::vector<unsigned> reserved;
		for (const auto& link : _stereoLinks)
		{
			auto output = link.Left % chans;
			if (output + 1u >= chans) output = 0u;
			if (!StereoLayout::Reserve(reserved, output)) output = reserved.front();
			rows[link.Left] = {output};
			rows[link.Left + 1u] = {output + 1u};
		}
		_dacInitialized = true;
	}
	for (const auto& link : _stereoLinks)
		if (std::ranges::any_of(rows[link.Left + 1], [chans](auto output) { return output >= chans; }))
			std::cout << "[Audio] Station " << Name() << " lost a stereo send on buses "
				<< link.Left + 1 << "/" << link.Left + 2 << " after DAC resize\n";
	StereoLayout::Trim(rows, _stereoLinks, chans);
	_masterMixer->SetMaxChannels(chans);
	_guiRack->SetNumOutputChannels(chans);
	if (RackAudioRoutes::Restore(*_guiRack, _audioMixers, _backAudioMixers, rows, chans))
	{
		_outputRoutes->Publish(_audioMixers, Name());
		_guiRack->SetStereoLinks(_stereoLinks, _ChannelLevels());
	}
}

unsigned int Station::NumBusChannels() const
{
	return (_HasUncommittedChanges() && _flipAudioBuffer) ?
		(unsigned int)_backAudioBuffers.size() :
		(unsigned int)_audioBuffers.size();
}

void Station::OnBounce(unsigned int numSamps,
	const io::UserConfig& config,
	const std::optional<audio::AudioStreamParams>& params)
{
	const auto outputLatency = params ? params->HeardOutputLatency() : 0u;
	const auto sampleRate = params ? params->SampleRate : config.Audio.SampleRate;
	const auto inputLatency = params ? params->InputLatency : 0u;
	const auto sourceAge = (std::max)(inputLatency, config.TriggerLoopAlignmentSamps(sampleRate));
	const auto sourceOffset = -static_cast<long>(sourceAge + outputLatency);
	auto state = _BorrowAudioState();
	if (!state)
		return;

	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->ProcessActiveBounce(sourceOffset, numSamps);
}

bool Station::LayoutTakeRacks(const glm::mat4& viewProjection, utils::Size2d viewport)
{
	constexpr int padding = 8;
	std::vector<std::pair<std::shared_ptr<LoopTake>, int>> visibleTakes;
	std::optional<int> previousTop;
	bool crossing = false;
	bool changed = false;
	const auto stationPosition = PresentationModelPosition();
	const auto stationClip = viewProjection * glm::vec4(stationPosition.X, stationPosition.Y, stationPosition.Z, 1.0f);
	if (stationClip.w <= 0.0f) return false;
	const auto stationY = static_cast<int>((stationClip.y / stationClip.w + 1.0f) * 0.5f * viewport.Height);
	for (const auto& take : GetLoopTakesInDisplayOrder())
	{
		const auto rack = take->GetGuiRack();
		if (!rack || !take->IsVisible()) continue;
		const auto takePosition = take->ModelPosition();
		const auto scale = static_cast<float>(ModelScale());
		const auto clip = viewProjection * glm::vec4(
			stationPosition.X + takePosition.X * scale,
			stationPosition.Y + takePosition.Y * scale,
			stationPosition.Z + takePosition.Z * scale, 1.0f);
		if (clip.w <= 0.0f) continue;
		const auto centreY = static_cast<int>((clip.y / clip.w + 1.0f) * 0.5f * viewport.Height);
		visibleTakes.emplace_back(take, centreY);
		crossing |= take->HasMovePreview();
	}

	// Keep the single-take size as the maximum, but use the projected spacing
	// for multiple takes instead of dividing the fixed station control height.
	int rackHeight = (std::max)(1, static_cast<int>(_CalcTakeHeight(_sizeParams.Size.Height, 1u))
		- 2 * static_cast<int>(_Gap.Height));
	if (visibleTakes.size() > 1u)
	{
		// Size from projected slots, even when two moving centres coincide.
		// During a crossing each rack follows its own actual projected Y.
		if (crossing)
		{
			auto next = stationPosition;
			next.Y += static_cast<float>(ModelScale()) * _CalcTakeHeight(_sizeParams.Size.Height,
				static_cast<unsigned int>(_displayTakes.size()));
			const auto clip = viewProjection * glm::vec4(next.X, next.Y, next.Z, 1.0f);
			if (clip.w > 0)
			{
				const int step = std::abs(static_cast<int>((clip.y / clip.w + 1.0f) * 0.5f * viewport.Height) - stationY);
				rackHeight = (std::min)(rackHeight, (std::max)(1, step - padding));
			}
		}
		else
		{
			std::stable_sort(visibleTakes.begin(), visibleTakes.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
			for (size_t i = 1; i < visibleTakes.size(); ++i)
				rackHeight = (std::min)(rackHeight, (std::max)(1, visibleTakes[i].second - visibleTakes[i - 1].second - padding));
		}
	}
	for (const auto& [take, centreY] : visibleTakes)
	{
		const auto rack = take->GetGuiRack();
		const auto vstRack = rack->VstRack();
		if (vstRack) vstRack->SetStacked(visibleTakes.size() > 1u);
		const auto extension = vstRack ? static_cast<int>(vstRack->BottomExtension()) : 0;
		auto size = rack->GetSize();
		const auto targetHeight = rack->ConstrainHeight(visibleTakes.size() > 1u
			? static_cast<unsigned int>((std::max)(1, rackHeight - extension - rack->SendRowHeight())) : take->GetSize().Height);
		if (size.Height != targetHeight)
		{
			size.Height = targetHeight;
			rack->SetSize(size);
			changed = true;
		}
		const auto height = static_cast<int>(rack->GetSize().Height);
		// Anchor the first rack to its take. Later racks stop approaching their
		// predecessor at the padding limit, without switching layout modes.
		auto bottom = visibleTakes.size() > 1u ? centreY - rackHeight / 2 + extension : centreY - height / 2;
		if (!crossing && previousTop) bottom = (std::max)(bottom, *previousTop + padding + extension);
		previousTop = bottom + height + rack->SendRowHeight();
		auto position = rack->Position();
		position.Y = bottom - stationY - take->Position().Y;
		const auto slider = rack->GetMasterSlider();
		position.X = -take->Position().X - slider->Position().X - static_cast<int>(slider->GetSize().Width / 2u);
		if (position.X != rack->Position().X || position.Y != rack->Position().Y)
		{
			rack->SetPosition(position);
			changed = true;
		}
	}
	return changed;
}

void Station::SetRackVisibility(bool showStationRack, bool showLoopTakeRacks)
{
	// Set the visibility of the Station (master/channels/router) rack
	_guiRack->SetVisible(showStationRack);

	// Set the visibility of each LoopTake rack
	for (auto& take : _loopTakes)
	{
		take->SetRackVisibility(showLoopTakeRacks);
	}
}

bool Station::AcceptsLiveMidiChannel(std::uint8_t channel) const noexcept
{
	const auto state = _BorrowAudioState();
	return state && channel < state->Midi.LiveRackIndices.size() && state->Midi.LiveRackIndices[channel].has_value();
}

std::optional<Station::LiveRackSelection> Station::ResolveLiveRack(std::uint8_t channel) const
{
	const auto state = _AudioStateSnapshot();
	if (!state || channel >= state->Midi.LiveRackIndices.size()) return {};
	const auto rackIndex = state->Midi.LiveRackIndices[channel];
	if (!rackIndex) return {};
	const auto& rack = state->Midi.Racks[*rackIndex];
	return LiveRackSelection{rack.LiveDepth(), rack.GroupId, rack.Chain,
		state->Midi.LiveRouteGenerations[channel], rack.TransientDepth.has_value()};
}

void Station::SetAllowedMidiChannels(const std::vector<int>& channels)
{
	const auto oldMask = _allowedMidiChannelMask.load(std::memory_order_acquire);
	midi::MidiChannelList filtered(channels);
	const auto removedMask = static_cast<std::uint16_t>(oldMask & ~filtered.Mask);

	_allowedMidiChannels = std::move(filtered.Channels);
	_allowedMidiChannelMask.store(filtered.Mask, std::memory_order_release);
	_rackState.ClearChannelRoutes(removedMask);
	// Publish the enable mask and cables together, even for a mask-only edit.
	_PublishAudioState();
	_changesMade = true;

	if (_guiRack)
		_guiRack->SetAllowedMidiChannels(_allowedMidiChannels, true);
}

bool Station::TryEnqueueImmediateLiveMidi(const MidiEvent& event, std::string_view device) noexcept
{
	if (MembershipRemoving()) return false;
	const auto state = _BorrowAudioState();
	return _midiDelivery.TryEnqueueImmediateLiveMidi(event, state ? &state->Midi : nullptr,
		state ? 0u : _liveMidiAdmissionGeneration.load(std::memory_order_acquire), device);
}

void Station::ResetLiveMidiWhileQuiescent() noexcept
{
	_midiDelivery.ResetLiveMidiWhileQuiescent();
}

bool Station::TryEnqueueSyntheticLiveMidi(const MidiEvent& event) noexcept
{
	if (MembershipRemoving()) return false;
	return _midiDelivery.TryEnqueueSyntheticLiveMidi(event);
}

void Station::ObservePhysicalMidiForRecording(const MidiEvent& event, const std::string& deviceName)
{
	if (MembershipRemoving()) return;
	_captureHistory.Observe(event, deviceName, _sampleRate, true);
}

void Station::CompleteMidiIngressPump(std::uint32_t deviceSample, bool overflow)
{
	_captureHistory.CompletePump(deviceSample, overflow);
}

void Station::FlushLiveHeldMidiNotes() noexcept
{
	_midiDelivery.Arp.Silence();
	_captureHistory.ClearSources(_midiDelivery);
}

void Station::FlushLiveHeldMidiNotesForDevice(const std::string& deviceName) noexcept
{
	if (deviceName.empty()) return;
	_midiDelivery.Arp.LoseDevice(deviceName);
	_captureHistory.LoseDevice(deviceName);
	FlushPendingLostLiveMidiNotes();
}

void Station::FlushPendingLostLiveMidiNotes() noexcept
{
	_captureHistory.FlushPendingReleases(_midiDelivery);
}

unsigned int Station::_CalcTakeHeight(unsigned int stationHeight, unsigned int numTakes)
{
	if (0 == numTakes)
		return 0;

	int minHeight = 5;
	int totalGap = (numTakes + 1) * _Gap.Width;
	int height = (((int)stationHeight) - totalGap) / (int)numTakes;

	if (height < minHeight)
		return minHeight;

	return height;
}

void Station::_InitReceivers()
{
	_guiRack->SetReceiver(ActionReceiver::shared_from_this());
}

void Station::_InitResources(resources::ResourceLib& resourceLib, bool forceInit)
{
	if (_stationModel) _stationModel->InitPresentationResources(resourceLib, forceInit);
	GuiElement::_InitResources(resourceLib, forceInit);
}

void Station::_ReleaseResources()
{
	if (_stationModel) _stationModel->ReleasePresentationResources();
	GuiElement::_ReleaseResources();
}

void Station::_CommitChanges(std::vector<JobAction>& jobs)
{
	if (const auto request = _firstMasterRecording.load(); request &&
		request->Timing.Version <= _firstMasterRecordingConsumed.load(std::memory_order_acquire))
	{
		const auto status = _firstMasterRecordingStatus.load(std::memory_order_relaxed);
		if (status == 1u)
		{
			_recordedMasterTake = request->Take;
			_recordedMasterClock = request->Clock;
			_recordedMasterSeedVersion = request->Timing.Version;
		}
		std::cout << "[midi-master] take=" << request->Take->Id()
			<< " status=" << (status == 1u ? "activated" : (status == 2u ? "playback-only" : "cancelled"))
			<< " origin=" << request->Timing.RecordOrigin
			<< " scene=" << _firstMasterRecordingScene.load(std::memory_order_relaxed)
			<< " logical=" << request->Timing.LengthSamps
			<< " phase=" << _firstMasterRecordingPhase.load(std::memory_order_relaxed)
			<< " version=" << request->Timing.Version << '\n';
		_firstMasterRecording.store(nullptr);
	}
	_firstMasterRecording.collect();
	// Plugin latency/controller notifications must be pumped with closed editors.
	if (const auto chain = _rackState.ActiveChain())
		chain->PollPendingChanges();

	ReleaseRetiredAudioStates();
	bool audioStateChanged = false;
	if (_flipTakeBuffer)
	{
		_flipTakeBuffer = false;
		audioStateChanged = true;

		_CommitStagedChildren(_loopTakes, _backLoopTakes);
		RefreshStereoAvailability();
	}

	if (_flipAudioBuffer)
	{
		_flipAudioBuffer = false;
		audioStateChanged = true;
		_audioBuffers = _backAudioBuffers;
		_audioMixers = _backAudioMixers;
		_mix = std::make_shared<RackMix>();
		_RefreshMix();
		_outputRoutes = _outputRoutes->BuildForMixerBank(_audioMixers, Name());

		_guiRack->SetNumInputChannels((unsigned int)_audioBuffers.size());

		for (auto& take : _loopTakes)
		{
			take->SetNumBusChannels((unsigned int)_audioBuffers.size());
		}

		_WireVuSliders();
	}
	// The rack commits metadata/chain together before Station publishes destinations.
	if (_rackState.CommitChain()) audioStateChanged = true;
	if (audioStateChanged) _automationDispatchDirty = true;

	// Drain pending unload indices — emit one JOB_UNLOADVST per entry so
	// rapid back-to-back UnloadVstPlugin() calls are not silently dropped.
	auto [pendingUnloads, pendingLoads] = _rackState.TakePendingJobs();
	for (auto& job : pendingUnloads)
	{
		job.SourceId = Name();
		job.Receiver = ActionReceiver::shared_from_this();
		jobs.push_back(std::move(job));
	}
	for (auto& job : pendingLoads)
	{
		job.SourceId = Name();
		job.Receiver = ActionReceiver::shared_from_this();
		jobs.push_back(std::move(job));
	}
}

void Station::_AfterChildrenCommit()
{
	_RefreshTakeDisplay();
	for (const auto& take : _loopTakes)
		for (auto bus : take->ConsumeRecordedStereoBuses())
			if (!StereoLayout::Member(_stereoLinks, bus) &&
				std::ranges::find(_disabledAutoLinks, bus) == _disabledAutoLinks.end())
				ToggleStereoLink(bus);
	// Child publication callbacks only mark dirty while their commit holds rack
	// metadata locks. Capture the completed hierarchy after all those commits return.
	if (!_automationDispatchDirty) return;
	_automationDispatchDirty = false;
	_PruneSharedTemplateRoutes();
	_PublishAudioState();
	RebuildAutomationDispatch();
}

const std::shared_ptr<AudioSink> Station::_InputChannel(unsigned int channel,
	Audible::AudioSourceType source)
{
	base::PublishedAudioSnapshot<const AudioState>::Lease lease;
	if (!_renderAudioState) lease = _BorrowAudioState();
	const auto* state = _renderAudioState ? _renderAudioState : lease.get();
	if (!state) return nullptr;

	switch (source)
	{
	case Audible::AUDIOSOURCE_LOOPS:
	case Audible::AUDIOSOURCE_MIXER:
		if (channel < state->AudioBuffers.size())
			return state->AudioBuffers[channel];
		break;
	}

	return nullptr;
}

bool Station::TryClaimPreparedMidiQuantisationAtAudioBoundary() noexcept
{
	std::uint8_t expected = 0u;
	if (!_promotionTopologyGate.compare_exchange_strong(expected, 1u,
		std::memory_order_seq_cst)) return false;
	_promotionAudioLease = _BorrowAudioState();
	if (!_promotionAudioLease.ReadSucceeded())
	{
		ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
		return false;
	}
	if (_promotionAudioLease)
		for (const auto& take : _promotionAudioLease->OwnedLoopTakes)
			if (take && !take->TryClaimPreparedMidiQuantisationAtAudioBoundary())
			{
				ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
				return false;
			}
	return true;
}

void Station::ReleasePreparedMidiQuantisationClaimAtAudioBoundary() noexcept
{
	if (_promotionAudioLease)
		for (const auto& take : _promotionAudioLease->OwnedLoopTakes)
			if (take) take->ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
	_promotionAudioLease.reset();
	std::uint8_t expected = 1u;
	_promotionTopologyGate.compare_exchange_strong(expected, 0u,
		std::memory_order_seq_cst);
}

void Station::ActivatePreparedMidiQuantisationAtAudioBoundary() noexcept
{
	if (_promotionAudioLease)
		for (const auto& take : _promotionAudioLease->OwnedLoopTakes)
			if (take) take->ActivatePreparedMidiQuantisationAtAudioBoundary();
}

std::optional<std::uint32_t> Station::MasterPhaseAtAudioBoundary(
	const LoopTake* targetTake, const Loop* targetLoop,
	std::uint32_t masterLength) const noexcept
{
	const auto state = _BorrowAudioState();
	if (!state) return std::nullopt;
	for (const auto& take : state->OwnedLoopTakes)
		if (take.get() == targetTake)
			return take->MasterPhaseAtAudioBoundary(targetLoop, masterLength);
	return std::nullopt;
}

std::shared_ptr<const Station::AudioState> Station::_AudioStateSnapshot() const
{
	return _audioState.load(std::memory_order_acquire);
}

bool Station::HasTimingContentAtAudioBoundary() const noexcept
{
	const auto state = _BorrowAudioState();
	return !state.ReadSucceeded() || (state && !state->LoopTakes.empty());
}

base::PublishedAudioSnapshot<const Station::AudioState>::Lease Station::_BorrowAudioState() const noexcept
{
	return _audioState.borrow();
}

std::shared_ptr<const Station::LoopTakeSnapshot> Station::_LoopTakeSnapshotState() const
{
	return _loopTakeSnapshot.load(std::memory_order_acquire);
}

void Station::_PublishLoopTakeSnapshot(bool initial)
{
	auto state = std::make_shared<LoopTakeSnapshot>();
	const auto& takes = (_HasUncommittedChanges() && _flipTakeBuffer) ?
		_backLoopTakes :
		_loopTakes;
	state->Members.reserve(takes.size());
	for (const auto& take : takes)
		state->Members.push_back(take);
	// Tag the immutable list before publication so readers can detect the
	// interval between the two stores. Structural writers are serialized.
	const auto generation = LoopTakeRevision() + (initial ? 0u : 1u);
	state->Generation = generation;
	_loopTakeSnapshot.store(std::move(state), std::memory_order_release);
	_loopTakeRevision.store(generation, std::memory_order_release);
}

bool Station::_PublishAudioState(const StationRackPublication* rack, const vst::VstChain* requiredChain,
	const LoopTake* removedTake, Removal* batch)
{
	const auto stationChain = rack ? rack->Chain :
		(_rackState.Inactive() || _rackState.LatencySuspended()) ? nullptr : _rackState.ActiveChain();
	const auto& stationRoutes = rack ? rack->Routes : _rackState.ChannelRoutes();
	const auto stationMask = rack ? rack->AllowedChannels : _allowedMidiChannelMask.load(std::memory_order_acquire);
	auto state = std::make_shared<AudioState>();
	state->Generation = _nextAudioStateGeneration++;
	state->OwnedLoopTakes = batch ? batch->Survivors : _loopTakes;
	std::erase_if(state->OwnedLoopTakes, [&](const auto& take) {
		return take.get() == removedTake || take->IsCaptureCancelled() ||
			(batch && std::ranges::find(batch->Whole, take) != batch->Whole.end());
	});
	state->LoopTakes.reserve(state->OwnedLoopTakes.size());
	for (const auto& take : state->OwnedLoopTakes)
		state->LoopTakes.push_back(take);
	state->AudioMixers = _audioMixers;
	state->OutputRoutes = _outputRoutes;
	if (!_mix)
	{
		_mix = std::make_shared<RackMix>();
		_mix->Publish({});
	}
	state->Mix = _mix;
	state->AudioBuffers = _audioBuffers;
	const auto previous = _AudioStateSnapshot();
	if (_liveRacks.ActiveRackTemplate()) state->ActiveTemplateChain = _liveRacks.ActiveRackTemplate()->Chain;
	if (previous)
	{
		state->CapturedRackDelays = previous->CapturedRackDelays;
		for (const auto& tail : previous->RackOutputTails)
			if (tail->Remaining.load(std::memory_order_acquire)) state->RackOutputTails.push_back(tail);
		// The destination continues through the same delay line as the live rack.
		// Draining it alongside fresh tail samples would sum two time coordinates.
		_liveRacks.VisitTransferredRacks([&](const auto& installed, bool mono, std::size_t ingress) {
			if (std::ranges::find(state->CapturedRackDelays, installed, &LoopTake::RackOutputDelay::Chain)
				!= state->CapturedRackDelays.end()) return;
			const auto lane = std::ranges::find(previous->TransientGroups, installed, &RackRenderLane::Chain);
			if (lane == previous->TransientGroups.end()) return;
			auto channels = lane->Compensation;
			if (mono && channels.size() > 1u)
			{
				// A Loop is mono. Only the delay that will carry new render output
				// moves to it. Other channels drain audio already rendered live.
				if (state->RackOutputTails.size() < midi::MidiDelivery::MaxRacks)
				{
					auto remaining = 0u;
					for (std::size_t index = 1u; index < channels.size(); ++index)
						remaining = std::max(remaining, channels[index]->PendingDelaySamps());
					if (remaining)
					{
						auto tail = std::make_shared<RackOutputTail>();
						tail->Compensation = channels;
						tail->Remaining.store(remaining, std::memory_order_relaxed);
						state->RackOutputTails.push_back(std::move(tail));
					}
				}
				channels.resize(1u);
			}
			state->CapturedRackDelays.push_back({installed,
				std::make_shared<const audio::PlaybackDelay::Channels>(std::move(channels)), lane->PathLatencySamps, ingress});
		});
	}
	std::vector<midi::MidiDelivery::PreparedRack> childRacks;
	std::vector<midi::MidiDelivery::SourceGroup> sources;
	const auto renderWidth = static_cast<unsigned int>(state->AudioBuffers.size());
	state->StationRack = stationChain;
	auto legacyChain = stationChain;
	if (stationChain)
	{
		for (std::size_t index = 0u; index < stationChain->NumPlugins(); ++index)
		{
			const auto& groupId = stationChain->SlotGroupId(index);
			if (groupId.empty()) continue;
			auto group = std::find_if(state->StationGroups.begin(), state->StationGroups.end(),
				[&](const auto& lane) { return lane.GroupId == groupId; });
			if (group == state->StationGroups.end())
				group = state->StationGroups.insert(group, RackRenderLane{std::make_shared<vst::VstChain>(), groupId});
			group->Chain->AddSlot(stationChain->GetPlugin(index), groupId);
		}
		if (!state->StationGroups.empty())
		{
			legacyChain = std::make_shared<vst::VstChain>();
			for (std::size_t index = 0u; index < stationChain->NumPlugins(); ++index)
				if (stationChain->SlotGroupId(index).empty()) legacyChain->AddSlot(stationChain->GetPlugin(index));
			if (!legacyChain->NumPlugins()) legacyChain.reset();
		}
	}
	std::uint16_t explicitStationRoutes = 0u;
	for (auto channel = 0u; channel < stationRoutes.size(); ++channel)
		if (!stationRoutes[channel].PluginIds.empty()) explicitStationRoutes |= static_cast<std::uint16_t>(1u << channel);
	const auto legacyLatency = legacyChain ? static_cast<unsigned int>(legacyChain->GetLatencySamples()) : 0u;
	for (auto& group : state->StationGroups)
	{
		for (std::size_t index = 0u; index < group.Chain->NumPlugins(); ++index)
			group.PathLatencySamps = std::max(group.PathLatencySamps,
				legacyLatency + static_cast<unsigned int>(group.Chain->GetLatencySamplesFrom(index)));
		childRacks.push_back({group.Chain, nullptr, nullptr, renderWidth,
			static_cast<std::uint16_t>(stationMask & explicitStationRoutes), stationRoutes, group.GroupId});
		childRacks.back().FeedsStationFx = true;
		childRacks.back().AudioCompensationPath = group.PathLatencySamps;
	}
	const auto appendLive = [&](const StationLiveRacks::LiveRackGroup& group, base::SelectDepth depth, bool activeTemplate) {
		if (!group.Chain || group.Configuration.Entries.empty()
			|| group.Configuration.Channel < 1u || group.Configuration.Channel > 16u) return true;
		if (!_LiveRackLatencyFeasible(*group.Chain, legacyLatency))
		{
			if (requiredChain == group.Chain.get()) return false;
			state->LatencySuspendedLiveGroups.push_back(group.Chain);
			return true;
		}
		const auto instrument = _liveRacks._FirstTemplateInstrument(*group.Chain);
		if (!instrument) return true;
		const auto plugin = group.Chain->GetPlugin(*instrument);
		const auto path = legacyLatency + static_cast<unsigned int>(group.Chain->GetLatencySamplesFrom(*instrument));
		const auto& id = group.Configuration.Entries.front().GroupId;
		const auto channel = group.Configuration.Channel - 1u;
		std::array<midi::MidiChannelRoute, 16> routes{};
		routes[channel].PluginIds.push_back(plugin->StateId());
		childRacks.push_back({group.Chain, nullptr, nullptr, renderWidth,
			static_cast<std::uint16_t>(1u << channel), std::move(routes), id, depth});
		childRacks.back().ActiveTemplate = activeTemplate;
		childRacks.back().FeedsStationFx = true;
		childRacks.back().AudioCompensationPath = path;
		state->TransientGroups.push_back({group.Chain, id, path});
		return true;
	};
	if (_liveRacks.ActiveRackTemplate())
	{
		const auto rackCount = childRacks.size();
		if (!appendLive(*_liveRacks.ActiveRackTemplate(), base::DEPTH_STATION, true)) return false;
		const auto reserved = _liveRacks.ActiveRackTemplate()->Configuration.Channel;
		if (reserved && childRacks.size() == rackCount)
		{
			// Keep the reservation explicit while the sound is unavailable.
			auto& rack = childRacks.emplace_back();
			rack.EnabledChannels = static_cast<std::uint16_t>(1u << (reserved - 1u));
			rack.ActiveTemplate = true;
		}
	}
	for (const auto depth : {base::DEPTH_LOOPTAKE, base::DEPTH_LOOP})
		for (const auto& group : _liveRacks.LiveRackGroups(depth))
			if (!appendLive(group, depth, false)) return false;
	const auto qualifyRecordedRack = [&](midi::MidiDelivery::PreparedRack& rack) {
		if (auto monitor = _liveRacks.TransferredMonitorFor(rack.Chain))
		{
			rack.WaitForLiveRelease = true;
			rack.AdmittedMonitor = std::move(monitor->Plugin);
			rack.MonitorChannel = monitor->Channel;
		}
	};
	for (const auto& take : state->OwnedLoopTakes)
	{
		const auto* edit = batch && batch->Partial.contains(take) ? batch->Partial.at(take) : nullptr;
		const auto render = take->PrepareRenderState(state->CapturedRackDelays, edit);
		const auto assignCapturedMidiSource = [&](midi::MidiDelivery::PreparedRack& rack, const std::string& streamId) {
			if (streamId.empty()) return;
			rack.RecordedOnly = true;
			const auto stream = std::find_if(render->MidiSources.begin(), render->MidiSources.end(),
				[&](const auto& candidate) { return candidate && candidate->Id() == streamId; });
			if (stream != render->MidiSources.end() && std::none_of(std::next(stream), render->MidiSources.end(),
				[&](const auto& candidate) { return candidate && candidate->Id() == streamId; }))
				rack.RecordedSource = stream->get();
		};
		state->TakeRenders.push_back(render);
		auto& source = sources.emplace_back(midi::MidiDelivery::SourceGroup{take, render->MidiSources, render->Audio});
		const auto& streams = edit ? edit->Streams : take->GetMidiLoops();
		const auto& channels = edit ? edit->Channels : take->MidiLoopChannels();
		for (auto index = std::size_t{0u}; index < std::min(streams.size(), channels.size()); ++index)
			if (const auto& stream = streams[index])
				if (const auto bound = _sharedTemplateRoutes.find(stream->Id()); bound != _sharedTemplateRoutes.end())
					source.SharedTemplateRoutes.push_back({stream.get(), bound->second, channels[index]});
		bool independent = (render->Audio && !render->Audio->Loops.empty()) || !render->MidiStreamLanes.empty();
		if (render->Chain)
			for (size_t i = 0; i < render->Chain->NumPlugins(); ++i)
				if (auto plugin = render->Chain->GetPlugin(i); plugin && plugin->Role() == vst::RenderRole::Instrument)
					independent = true;
		state->IndependentTakes.push_back(independent && source.SharedTemplateRoutes.empty());
		// A newly playing capture can cross its first seam before the job pump
		// installs the admitted child rack. Keep that stream off the fallback
		// route until the same publication can include its own processor.
		_liveRacks.VisitPendingStreams(*take, [&](const auto& stream) { std::erase(source.Sources, stream); });
		const auto width = render->Audio ? static_cast<unsigned int>(render->Audio->VstBlockPtrs.size()) : 0u;
		const auto takeAlignment = render->OutputDelay
			? std::optional{static_cast<std::uint64_t>(legacyLatency) + render->OutputPathLatencySamps} : std::nullopt;
		if (render->Chain && render->Chain->NumPlugins())
		{
			childRacks.push_back({render->Chain, take.get(), nullptr, width,
				take->AllowedMidiChannelMask(), take->MidiChannelRoutes()});
			childRacks.back().AudioCompensationPath = takeAlignment;
			assignCapturedMidiSource(childRacks.back(), take->CapturedMidiStreamId());
			childRacks.back().OverdubChannel = render->OverdubChannel;
			qualifyRecordedRack(childRacks.back());
		}
		for (const auto& lane : render->MidiStreamLanes)
		{
			std::array<midi::MidiChannelRoute, 16> routes{};
			routes[lane.Channel].PluginIds.push_back(lane.IngressPluginId);
			childRacks.push_back({lane.Chain, take.get(), nullptr, static_cast<unsigned int>(lane.Channels.size()),
				static_cast<std::uint16_t>(1u << lane.Channel), std::move(routes)});
			auto& rack = childRacks.back();
			qualifyRecordedRack(rack);
			rack.RecordedSource = lane.Stream.get();
			rack.MidiStreamOwner = true;
			rack.RecordedOnly = true;
			rack.AudioCompensationPath = takeAlignment;
			if (lane.OutputDelay)
				if (const auto input = _liveRacks._FirstTemplateInstrument(*lane.Chain))
					rack.AudioCompensationPath = static_cast<std::uint64_t>(legacyLatency)
						+ (render->Chain ? render->Chain->GetLatencySamples() : 0)
						+ lane.Chain->GetLatencySamplesFrom(*input);
		}
		if (render->Audio)
			for (auto index = std::size_t{0u}; index < render->Audio->Loops.size(); ++index)
			{
				const auto& loop = render->Audio->Loops[index];
				const auto& loopChain = render->LoopChains[index];
				if (loop && loopChain && loopChain->NumPlugins())
				{
					childRacks.push_back({loopChain, take.get(), loop, 1u,
						loop->AllowedMidiChannelMask(), loop->MidiChannelRoutes()});
					childRacks.back().AudioCompensationPath = takeAlignment;
					if (render->LoopOutputDelays[index])
						childRacks.back().AudioCompensationPath = static_cast<std::uint64_t>(legacyLatency)
							+ (render->Chain ? render->Chain->GetLatencySamples() : 0)
							+ render->LoopOutputPathLatencySamps[index];
					assignCapturedMidiSource(childRacks.back(), loop->CapturedMidiStreamId());
					qualifyRecordedRack(childRacks.back());
				}
			}
	}
	if (requiredChain && std::none_of(childRacks.begin(), childRacks.end(), [&](const auto& prepared) {
		return prepared.Chain.get() == requiredChain && (!prepared.RecordedOnly || prepared.RecordedSource);
	})) return false;
	state->Midi.Generation = state->Generation;
	{
		// Ordinary publications also inspect the pending MIDI release queue.
		// A removal already holds this reservation across all prepared Stations.
		auto sourcesLock = batch ? std::unique_lock<std::mutex>{} : _captureHistory.LockSources();
		if (!_midiDelivery.Prepare(state->Midi, previous ? &previous->Midi : nullptr,
			legacyChain, state->OwnedLoopTakes, stationMask, stationRoutes, renderWidth, childRacks, sources, batch != nullptr))
		{
			_midiRoutingDiagnostic = "Routing update is too large. Remove a plugin, take or MIDI route and try again. Previous routing remains active.";
			return false;
		}
	}
	_midiRoutingDiagnostic = state->LatencySuspendedLiveGroups.empty() ? "" : "A live rack is paused because it exceeds the playback latency budget.";

	// Fold only accepted live destinations into their downstream processors.
	for (auto& rack : state->Midi.Racks)
	{
		if (rack.LivePath) state->LivePath = true;
		if (!rack.Take || (!rack.Loop && !rack.MidiStreamOwner)) continue;
		for (auto& parent : state->Midi.Racks)
			if (parent.Take == rack.Take && !parent.Loop && !parent.MidiStreamOwner)
			{
				rack.Parent = parent.Chain.get();
				parent.LivePath |= rack.LivePath;
				break;
			}
	}
	state->VstRenderChannels = static_cast<unsigned int>(state->AudioBuffers.size());
	for (const auto& destination : state->Midi.MidiDestinations) state->VstRenderChannels = std::max(state->VstRenderChannels, destination->RenderChannels);
	for (const auto& destination : state->Midi.RetiredMidiDestinations) state->VstRenderChannels = std::max(state->VstRenderChannels, destination->RenderChannels);
	vst::PreparePlanarScratch(state->InstrumentScratch, state->InstrumentPtrs, state->VstRenderChannels);
	vst::PreparePlanarScratch(state->VstBlockScratch, state->VstBlockPtrs, state->VstRenderChannels);
	for (auto* lanes : {&state->StationGroups, &state->TransientGroups})
		for (auto& lane : *lanes)
		{
			auto width = renderWidth;
			for (std::size_t index = 0u; index < lane.Chain->NumPlugins(); ++index)
				if (const auto plugin = lane.Chain->GetPlugin(index)) width = std::max(width, plugin->HostedChannelCount());
			vst::PreparePlanarScratch(lane.Samples, lane.Channels, width);
			if (previous)
				for (const auto* formerLanes : {&previous->TransientGroups, &previous->StationGroups})
				{
					const auto prior = std::ranges::find(*formerLanes, lane.GroupId, &RackRenderLane::GroupId);
					if (prior != formerLanes->end())
					{
						lane.Compensation = prior->Compensation;
						break;
					}
				}
			lane.Compensation.resize(renderWidth);
			for (auto& delay : lane.Compensation)
				if (!delay) delay = std::make_shared<audio::PlaybackDelay>();
		}
	std::erase_if(state->CapturedRackDelays, [&](auto& rackDelay) {
		const auto rack = std::ranges::find(state->Midi.Racks, rackDelay.Chain, &midi::MidiDelivery::PreparedRack::Chain);
		if (rack == state->Midi.Racks.end() || !rack->AudioCompensationPath) return true;
		rackDelay.PathLatencySamps = static_cast<unsigned int>(*rack->AudioCompensationPath);
		return false;
	});
	FreezeOperation::PrepareInputs(*state);
	if (batch)
	{
		// The edited graph can play before the next compensation pump.
		// Prepare fresh sums using the delays it will actually inherit.
		if (!state->OwnedLoopTakes.empty())
			state->Sends.Prepare(std::min(state->AudioMixers.size(), state->AudioBuffers.size()), legacyLatency, legacyLatency);
		for (const auto& render : state->TakeRenders)
		{
			const auto& pad = render->OutputDelay;
			render->PrepareChildSends(pad && !pad->empty() ? pad->front()->ConfiguredDelaySamps() : 0u);
		}
		batch->Next = std::move(state);
	}
	else _CommitAudioState(state);
	return true;
}

void Station::_EstablishReopenedPrintBaselines(const AudioState& state)
{
	// Reopened baselines must only be established for a committed graph.
	for (const auto& inputs : state.Prints)
		if (const auto pass = inputs.Rack->Freeze().Current(); pass && pass->SampleRate && !pass->ReopenedInputs.load())
			inputs.Rack->Freeze().CheckInputs(inputs.Revision());
}

void Station::_CommitAudioState(const std::shared_ptr<AudioState>& state)
{
	// Restoring a template can publish its reservation before the saved takes
	// join this graph. Only the committed takes describe the print's inputs.
	if (!_flipTakeBuffer) _EstablishReopenedPrintBaselines(*state);
	std::uint8_t expected = 0u;
	while (!_promotionTopologyGate.compare_exchange_weak(expected, 2u,
		std::memory_order_seq_cst))
	{
		expected = 0u;
		std::this_thread::yield();
	}
	_liveMidiAdmissionGeneration.store(state->Generation, std::memory_order_release);
	auto retired = _audioState.exchange(std::shared_ptr<const AudioState>(state), std::memory_order_acq_rel);
	_promotionTopologyGate.store(0u, std::memory_order_seq_cst);
	if (retired)
		_retiredAudioStates.push_back({ state->Generation, std::move(retired) });
}

void Station::AcknowledgeRenderedAudioBoundary() noexcept
{
	// A failed borrow can leave an old receipt after quiescent acknowledgement.
	if (_audioRenderedStateGeneration > _audioCompletedStateGeneration.load(std::memory_order_relaxed))
		_audioCompletedStateGeneration.store(_audioRenderedStateGeneration, std::memory_order_release);
}

void Station::AcknowledgeAudioBoundary() noexcept
{
	const auto state = _BorrowAudioState();
	if (state)
		_audioCompletedStateGeneration.store(state->Generation, std::memory_order_release);
}

bool Station::HasUnacknowledgedAudioState() const noexcept
{
	const auto state = _AudioStateSnapshot();
	return state && state->Generation >
		_audioCompletedStateGeneration.load(std::memory_order_acquire);
}

void Station::ReleaseRetiredAudioStates()
{
	_audioState.collect();
	_outputRoutes->Collect();
	if (_mix) _mix->Collect();
	_automationPlayback.Collect();
	// The frame owner reclaims automation point versions even when MIDI produces
	// no further edits. These prepared states also cover takes pending retirement.
	const auto collectAutomationPoints = [](const std::shared_ptr<const AudioState>& state)
	{
		if (!state) return;
		if (state->StationRack) state->StationRack->Freeze().Collect();
		for (const auto& rack : state->Midi.Racks)
			if (rack.Chain) rack.Chain->Freeze().Collect();
		for (const auto& render : state->TakeRenders)
			if (render)
				for (const auto& loop : render->MidiSources)
					if (loop) loop->CollectAutomationPointSnapshots();
	};
	collectAutomationPoints(_AudioStateSnapshot());
	for (const auto& retired : _retiredAudioStates) collectAutomationPoints(retired.State);
	const auto completed = _audioCompletedStateGeneration.load(std::memory_order_acquire);
	auto keep = std::remove_if(_retiredAudioStates.begin(), _retiredAudioStates.end(),
		[completed](const RetiredAudioState& retired)
		{
			return retired.State && retired.ReleaseAfterGeneration <= completed;
		});
	_retiredAudioStates.erase(keep, _retiredAudioStates.end());
	// Registry pins also preserve notes delivered under an earlier route. A
	// binding with held notes survives route/index changes until cancellation.
	_midiDelivery.Collect();
	const auto current = _AudioStateSnapshot();
	if (current && (current->Midi.RetiredMidiQueueCancelled.load(std::memory_order_acquire) ||
		current->Midi.BoundaryReleasesConsumed.load(std::memory_order_acquire)))
		_PublishAudioState(); // Off callback: drop one-generation retirement pins.
}

GuiRackParams Station::_GetRackParams(utils::Size2d size)
{
	GuiRackParams rackParams;
	rackParams.EnableVstControl = true;
	rackParams.EnableStationLabel = true;
	rackParams.FxSends = GuiRackParams::Sends::Station;
	rackParams.EnableVstRack = true;
	rackParams.EnableVstRackMidiRouting = true;
	rackParams.Position = { 0, 0 };
	rackParams.Size = size;
	rackParams.MinSize = rackParams.Size;
	rackParams.NumInputChannels = NumBusChannels();
	rackParams.NumOutputChannels = 2;
	rackParams.InitLevel = 1.0;
	rackParams.InitState = gui::GuiRackParams::RACK_MASTER;
	rackParams.AllowedMidiChannels = _allowedMidiChannels;
	rackParams.OnAllowedMidiChannelsChanged =
		[this](const std::vector<int>& channels)
		{
			SetAllowedMidiChannels(channels);
		};

	return rackParams;
}

std::optional<std::shared_ptr<LoopTake>> Station::_TryGetTake(std::string id)
{
	for (auto& take : _loopTakes)
	{
		if (take->Id() == id)
			return take;
	}
	for (auto& take : _backLoopTakes)
	{
		if (take->Id() == id)
			return take;
	}

	return std::nullopt;
}

void Station::_CollapseMidiGrids()
{
	_guiRack->VstRack()->SetChannelsCollapsed(true);
	const auto& takes = (_HasUncommittedChanges() && _flipTakeBuffer) ? _backLoopTakes : _loopTakes;
	for (const auto& take : takes)
		take->GetGuiRack()->VstRack()->SetChannelsCollapsed(true);
}

void Station::_CollapseOtherTakeRouters()
{
	auto& takes = (_HasUncommittedChanges() && _flipTakeBuffer) ?
		_backLoopTakes :
		_loopTakes;

	for (auto& take : takes)
		take->CollapseRackToMaster();
}

void Station::_CollapseOtherTakeRoutersToChannels()
{
	auto& takes = (_HasUncommittedChanges() && _flipTakeBuffer) ?
		_backLoopTakes :
		_loopTakes;

	for (auto& take : takes)
		take->CollapseRouterToChannels();
}

void Station::_WireVuSliders()
{
	if (!_guiRack || !_masterMixer)
		return;

	auto masterSlider = _guiRack->GetMasterSlider();
	if (masterSlider)
		masterSlider->SetMixer(_masterMixer);

	for (auto i = 0u; i < _audioMixers.size(); i++)
	{
		auto slider = _guiRack->GetChannelSlider(i);
		if (slider)
			slider->SetMixer(_audioMixers[i]);
	}
}

bool Station::_HasCaptureTake(const std::shared_ptr<LoopTake>& take) const
{
	return take && !take->IsCaptureCancelled() && std::ranges::find(_backLoopTakes, take) != _backLoopTakes.end();
}

bool Station::_KeepCaptureForTake(const std::shared_ptr<LoopTake>& take, const std::weak_ptr<midi::MidiLoop>& sharedStream)
{
	if (_HasCaptureTake(take)) return true;
	if (const auto stream = sharedStream.lock()) _sharedTemplateRoutes.erase(stream->Id());
	return false;
}

bool Station::_CanRearmReturnedRack(const vst::VstChain& chain, std::uint64_t generation) const
{
	if (_audioCompletedStateGeneration.load(std::memory_order_acquire) < generation) return false;
	const auto state = _AudioStateSnapshot();
	return !state || std::ranges::none_of(state->Midi.RetiredMidiDestinations, [&](const auto& destination) {
		return !destination->RetirementReleased.load(std::memory_order_acquire)
			&& chain.ContainsPlugin(destination->Plugin.get());
	});
}

void Station::_FinishRackOverdub(const std::shared_ptr<LoopTake>& target, bool ditch)
{
	const auto source = target->_rackOverdubSource.lock();
	if (!source || !_HasCaptureTake(source)) return;
	const auto original = target->_rackOriginalStream.lock();
	const auto replacement = target->_rackOverdubStream.lock();
	const bool monitoring = source->_rackOverdubTarget.lock() == target;
	if (monitoring) source->_rackOverdubTarget.reset();
	_automationDispatchDirty = _changesMade = true;
	if (!original || !replacement || (ditch && monitoring)) return;

	// Ditch before completion leaves ownership alone. Ditch after completion
	// returns the same rack to its surviving original, including any edits.
	const auto& from = ditch ? target : source;
	const auto& to = ditch ? source : target;
	const auto& stream = ditch ? original : replacement;
	if (from->CapturedMidiStreamId() != (ditch ? replacement : original)->Id() ||
		!std::ranges::count(to->GetMidiLoops(), stream) ||
		!from->_vstRack.TransferCapturedRack(to->_vstRack, stream->Id())) return;
	if (RackTransferred) RackTransferred(*from, *to);
	for (auto& capture : _liveRacks._capturedRacks)
		if (capture.Take.lock() == from && capture.Installed.lock() == to->PreparedVstChain())
		{
			capture.Take = to;
			capture.Stream = stream;
			capture.OwnerRevision = to->RackRevision();
		}
	if (auto& pending = _liveRacks._takeRackReturn; pending && pending->Take.lock() == from)
	{
		pending->Take = to;
		pending->TakeRackRevision = to->RackRevision();
	}
}

void Station::_AdmitCapturedRack(const TriggerAction& action, const std::shared_ptr<LoopTake>& take,
	std::optional<std::uint32_t> triggerSample)
{
	std::optional<LiveRackSelection> route;
	std::optional<std::string> device;
	unsigned int channel = 0u;
	const bool hasDevice = action.CaptureMidiSource && action.CaptureMidiSource->DeviceIndex &&
		*action.CaptureMidiSource->DeviceIndex < action.MidiInputDevices.size();
	const auto latestNote = !hasDevice && triggerSample
		? _captureHistory.LatestNoteOn(action.MidiInputDevices, *triggerSample) : std::nullopt;
	if (action.CaptureMidiSource)
	{
		channel = action.CaptureMidiSource->EffectiveChannel;
		route = ResolveLiveRack(static_cast<std::uint8_t>(channel));
		if (hasDevice)
			device = action.MidiInputDevices[*action.CaptureMidiSource->DeviceIndex];
		else if (latestNote && latestNote->first == channel)
			device = latestNote->second;
	}
	else if (latestNote)
	{
		channel = latestNote->first;
		device = latestNote->second;
		route = ResolveLiveRack(static_cast<std::uint8_t>(channel));
	}
	else
	{
		const auto state = _AudioStateSnapshot();
		if (!state) return;
		for (auto candidate = std::uint8_t{0u}; candidate < 16u; ++candidate)
		{
			const auto rackIndex = state->Midi.LiveRackIndices[candidate];
			if (!rackIndex) continue;
			const auto& rack = state->Midi.Racks[*rackIndex];
			if (!rack.TransientDepth && rack.ChannelRoutes[candidate].PluginIds.empty()) continue;
			if (route)
			{
				_liveRacks._ReportCaptureAdmissionFailure("The recording has multiple possible MIDI rack channels.");
				return;
			}
			channel = candidate;
			route = ResolveLiveRack(candidate);
		}
	}
	if (!route || !route->Transient) return;
	if (const auto stream = _liveRacks._AdmitCapturedRack(take, route->Chain, route->Depth, channel, device, !action.InputChannels.empty()))
		_sharedTemplateRoutes.insert_or_assign(stream->Id(), _liveRacks.ActiveRackTemplate()->Configuration.Entries.front().GroupId);
}

void Station::_RetireTake(const std::shared_ptr<LoopTake>& take, TakeRemoval reason) noexcept
{
	_CancelMasterRecordingSeedOnOwner(take.get());
	FreezeOperation::WakeForMembership(*this, take.get());
	_FinishRackOverdub(take, true);
	const bool returnedRack = _liveRacks.RemoveTake(take, reason == TakeRemoval::PerformanceDitch);
	const bool flushLiveHeld = reason != TakeRemoval::SourceLoss && !returnedRack;
	if (flushLiveHeld)
		FlushLiveHeldMidiNotes();
	else if (reason == TakeRemoval::SourceLoss)
	{
		// Publish cancellation before enqueueing releases. A callback already
		// rendering this take may finish, but its delivered ownership stays on audio.
		take->CancelCapture(true);
		_midiDelivery.QueueLostPlaybackMidi(take);
	}

	// Recorded releases must retire their callback-owned binding first. A live
	// synthetic NoteOff can be suppressed while that binding still owns the
	// pitch; sampling loop-held notes here cannot replace ownership retirement.
	if (flushLiveHeld) for (const auto& midiLoop : take->GetMidiLoopSnapshot())
		if (midiLoop) midiLoop->RequestHeldFlush();
	// A retained callback snapshot may still hold this take. Cancel only its
	// logical capture; keep loop buffers and writers stable until job/UI retirement.
	take->CancelCapture();
	if (reason != TakeRemoval::SourceLoss) _midiDelivery.QueueLostPlaybackMidi(take);
	take->DetachGuiOwnershipForRetirement();
}

void Station::_DitchLoopTake(std::shared_ptr<LoopTake>& take, TakeRemoval reason) noexcept
{
	_RetireTake(take, reason);
	const auto match = std::find(_backLoopTakes.begin(), _backLoopTakes.end(), take);
	if (match != _backLoopTakes.end())
	{
		_backLoopTakes.erase(match);
		if (_backLoopTakes.empty() && (reason == TakeRemoval::PerformanceDitch || reason == TakeRemoval::ExplicitDitch))
			ResetMixerLevels();
		_flipTakeBuffer = true;
		_changesMade = true;
		_PublishLoopTakeSnapshot();
	}
	RebuildAutomationDispatch();
}

unsigned int Station::_FirstRackChannelCursor() const noexcept
{
	const auto& routes = _rackState.ChannelRoutes();
	for (auto channel = static_cast<unsigned int>(routes.size()); channel > 0u; --channel)
		if (!routes[channel - 1u].PluginIds.empty()) return channel;
	return 0u;
}

std::uint16_t Station::_OccupiedRackChannels(const LoopTake* removedTake) const
{
	std::uint16_t occupied = 0u;
	const auto occupy = [&](unsigned int channel) {
		if (channel >= 1u && channel <= 16u) occupied |= static_cast<std::uint16_t>(1u << (channel - 1u));
	};
	const auto occupyRoutes = [&](const auto& routes) {
		for (auto index = 0u; index < routes.size(); ++index)
			if (!routes[index].PluginIds.empty()) occupy(index + 1u);
	};
	occupyRoutes(_rackState.ChannelRoutes());
	for (const auto& take : _backLoopTakes)
	{
		if (!take || take.get() == removedTake) continue;
		occupyRoutes(take->MidiChannelRoutes());
		for (const auto& loop : take->GetLoops())
			if (loop) occupyRoutes(loop->MidiChannelRoutes());
		for (const auto& rack : take->MidiStreamRacks()) occupy(rack.Channel + 1u);
	}

	return occupied;
}

bool Station::_InstallStationRackGroup(const io::JamFile::VstRackGroup& group,
	const std::shared_ptr<vst::VstChain>& chain, const vst::VstChain* required)
{
	if (_rackState.LatencySuspended()) return false;
	const auto channel = group.Channel;
	auto allowed = _allowedMidiChannels;
	if (std::ranges::find(allowed, static_cast<int>(channel)) == allowed.end())
	{
		allowed.push_back(static_cast<int>(channel));
		std::ranges::sort(allowed);
	}
	const auto mask = static_cast<std::uint16_t>(_allowedMidiChannelMask.load(std::memory_order_acquire)
		| (1u << (channel - 1u)));
	const auto current = _AudioStateSnapshot();
	const auto retired = current ? current->Midi.RetiredMidiDestinations.size() : 0u;
	const auto publish = [&](const auto& replacement, const auto& routes) {
		const StationRackPublication rack{replacement, routes, mask};
		return _RackLatencyFeasible(*replacement) && _PublishAudioState(&rack, required);
	};
	if (!_rackState.StageGroup(group, chain, retired, publish)) return false;
	_rackState.CommitChain();
	_allowedMidiChannels = std::move(allowed);
	_allowedMidiChannelMask.store(mask, std::memory_order_release);
	return true;
}

bool Station::CanRestoreRackGroup(const std::vector<io::JamFile::VstEntry>& entries,
	bool requireInstrument, const std::string& ingress) const
{
	vst::RackGroupLoad load;
	load.Configuration.Entries = entries;
	load.TargetFormat = _RackGroupFormat();
	if (!load.PrepareOnUiThread() || !_RackLatencyFeasible(*load.PreparedChain)) return false;
	if (!requireInstrument) return true;
	for (std::size_t index = 0u; index < entries.size(); ++index)
	{
		if (!ingress.empty() && entries[index].Id != ingress) continue;
		const auto plugin = load.PreparedChain->GetPlugin(index);
		if (plugin && plugin->Role() == vst::RenderRole::Instrument
			&& plugin->MidiInput().Known && plugin->MidiInput().Notes) return true;
	}
	return false;
}

bool Station::RestoreStationRackGroup(std::vector<io::JamFile::VstEntry> entries, bool retainUnavailable)
{
	vst::RackGroupLoad load;
	load.Configuration.Entries = std::move(entries);
	load.TargetFormat = _RackGroupFormat();
	load.PrepareOnUiThread();
	const auto& chain = load.PreparedChain;
	if (!retainUnavailable && (!chain || !_RackLatencyFeasible(*chain))) return false;
	if (!_rackState.StageGroup(load.Configuration, chain, 0u)) return false;
	_rackState.CommitChain();
	load.Installed = !!chain;
	_PublishAudioState();
	return load.Installed;
}

void Station::_PruneSharedTemplateRoutes()
{
	if (_sharedTemplateRoutes.empty()) return;
	std::map<std::string, unsigned int> streams;
	for (const auto& take : _backLoopTakes)
		if (take && !take->IsCaptureCancelled())
			for (const auto& stream : take->GetMidiLoopSnapshot())
				if (stream && _sharedTemplateRoutes.contains(stream->Id())) ++streams[stream->Id()];
	std::erase_if(_sharedTemplateRoutes, [&](const auto& route) {
		const auto stream = streams.find(route.first);
		return stream == streams.end() || stream->second != 1u;
	});
}

bool Station::_HasSharedTemplateRecordings(const std::string& groupId) const
{
	return std::ranges::any_of(_sharedTemplateRoutes, [&](const auto& route) { return route.second == groupId; });
}

void Station::LoadVstPlugin(std::wstring path, std::vector<std::uint8_t> initialState)
{
	const auto state = _AudioStateSnapshot();
	if (_rackState.LoadVstPlugin(std::move(path), std::move(initialState), state ? state->Midi.RetiredMidiDestinations.size() : 0u)) _changesMade = true;
}

vst::VstRackSlot Station::GetVstRackSlot() const
{
	return _rackState.GetVstRackSlot();
}

bool Station::LoadManagedVstPlugin(std::wstring path)
{
	return LoadManagedVstSlot(std::move(path));
}

std::vector<vst::VstRackSlot> Station::GetVstRackSlots(std::size_t offset, std::size_t count) const
{
	return _rackState.GetVstRackSlots(offset, count);
}

bool Station::LoadManagedVstSlot(std::wstring path, const std::string& retryIdentity, bool discardOnFailure)
{
	const auto state = _AudioStateSnapshot();
	const bool accepted = _rackState.LoadManagedVstSlot(std::move(path), retryIdentity, discardOnFailure,
		state ? state->Midi.RetiredMidiDestinations.size() : 0u);
	if (accepted) _changesMade = true;
	return accepted;
}

bool Station::TakeFailedInteractiveVstLoad(const std::string& identity)
{
	return _rackState.TakeFailedInteractiveVstLoad(identity);
}

bool Station::UnloadManagedVstPlugin(const std::string& identity)
{
	const bool accepted = _rackState.UnloadManagedVstPlugin(identity);
	if (accepted) _changesMade = true;
	return accepted;
}

bool Station::SetMidiChannelRoute(unsigned int channel, midi::MidiChannelRoute route, std::uint64_t revision)
{
	if (channel >= 16u) return false;
	auto routes = _rackState.ChannelRoutes();
	routes[channel] = std::move(route);
	return SetMidiChannelRoutes(std::move(routes), revision);
}

bool Station::SetMidiChannelRoutes(std::array<midi::MidiChannelRoute, 16> routes, std::uint64_t revision)
{
	if (!_liveRacks.RoutesAvailable(_rackState.ChannelRoutes(), routes)) return false;
	auto allowed = _rackState.SetMidiChannelRoutes(std::move(routes), revision, _allowedMidiChannels);
	if (!allowed) return false;
	if (allowed->size() != _allowedMidiChannels.size()) SetAllowedMidiChannels(*allowed);
	_PublishAudioState();
	_changesMade = true;
	return true;
}

std::size_t Station::RackSlotCount() const
{
	return _rackState.RackSlotCount();
}

std::string Station::RackDiagnostic() const
{
	return _rackState.RackDiagnostic();
}

vst::RackGroupLoad::Format Station::_RackGroupFormat() const
{
	return {_sampleRate, _blockSize, NumBusChannels()};
}

vst::RackState::Format Station::_RackFormat() const
{
	std::uint64_t maxChildLatency = 0u;
	for (const auto& take : GetLoopTakes())
		if (take) maxChildLatency = std::max(maxChildLatency, static_cast<std::uint64_t>(take->RecordedPlaybackLatencySamps()));
	return {_sampleRate, _blockSize, NumBusChannels(), maxChildLatency};
}

bool Station::_RackLatencyFeasible(const vst::VstChain& chain) const noexcept
{
	return vst::RackState::LatencyFeasible(chain, _RackFormat().MaxChildLatency);
}

bool Station::_LiveRackLatencyFeasible(const vst::VstChain& chain, unsigned int legacyLatency) noexcept
{
	if (legacyLatency > audio::PlaybackDelay::MaxDelaySamps) return false;
	for (std::size_t index = 0u; index < chain.NumPlugins(); ++index)
		if (static_cast<unsigned int>(chain.GetLatencySamplesFrom(index)) > audio::PlaybackDelay::MaxDelaySamps - legacyLatency) return false;
	return true;
}

void Station::RefreshRackLatency()
{
	bool changed = false;
	if (!_rackState.Inactive())
		if (const auto chain = _rackState.ActiveChain())
		{
			const bool feasible = _RackLatencyFeasible(*chain);
			bool canResume = true;
			if (feasible && _rackState.LatencySuspended())
			{
				const auto state = _AudioStateSnapshot();
				canResume = !HasUnacknowledgedAudioState() && (!state || state->Midi.RetiredMidiDestinations.empty())
					&& !_midiDelivery.HasUnconsumedRemovedBinding();
			}
			changed = _rackState.UpdateLatencyFeasibility(feasible, canResume);
		}
	const auto state = _AudioStateSnapshot();
	if (state && !state->LatencySuspendedLiveGroups.empty())
	{
		const auto legacyLatency = state->Midi.MidiChain ? static_cast<unsigned int>(state->Midi.MidiChain->GetLatencySamples()) : 0u;
		changed |= std::any_of(state->LatencySuspendedLiveGroups.begin(), state->LatencySuspendedLiveGroups.end(),
			[&](const auto& chain) { return _LiveRackLatencyFeasible(*chain, legacyLatency); });
	}
	if (changed || (state && (midi::MidiDelivery::LatencyPathsChanged(state->Midi)
		|| midi::MidiDelivery::LiveInputAvailabilityChanged(state->Midi)))) _PublishAudioState();
}

bool Station::RemoveInactiveRackSlot(std::size_t ordinal, std::uint64_t revision)
{
	const bool accepted = _rackState.RemoveInactiveRackSlot(ordinal, revision);
	if (accepted) _changesMade = true;
	return accepted;
}

bool Station::ClearInactiveRackRoutes(std::uint64_t revision)
{
	const bool accepted = _rackState.ClearInactiveRackRoutes(revision);
	if (accepted) _changesMade = true;
	return accepted;
}

bool Station::RecoverRack(std::uint64_t revision)
{
	const auto state = _AudioStateSnapshot();
	const bool accepted = _rackState.RecoverRack(revision, state ? state->Midi.RetiredMidiDestinations.size() : 0u);
	if (accepted) { _changesMade = true; _PublishAudioState(); }
	return accepted;
}

bool Station::LoadVstPluginSynchronously(io::JamFile::VstEntry saved, bool retainUnavailable)
{
	return _rackState.LoadVstPluginSynchronously(std::move(saved), _RackFormat(), Name(),
		[this] { _PublishAudioState(); }, retainUnavailable);
}

void Station::UnloadVstPlugin(size_t index)
{
	_rackState.UnloadVstPlugin(index);
	_changesMade = true;
}

std::shared_ptr<vst::IVstPlugin> Station::GetVstPlugin(size_t index) const
{
	return _rackState.GetVstPlugin(index);
}

std::vector<io::JamFile::VstEntry> Station::VstEntries(const vst::SavedStateLookup* savedState) const
{
	return _rackState.VstEntries(savedState);
}

ActionResult Station::OnAction(JobAction action)
{
	if (MembershipRemoving()) return ActionResult::NoAction();
	if (action.JobActionType == JobAction::JOB_LOADVSTRACK)
	{
		_liveRacks._CompleteRackGroup(action.VstRackLoad);
		return ActionResult::NoAction();
	}
	const auto state = _AudioStateSnapshot();
	auto result = _rackState.OnAction(std::move(action), _RackFormat(), Name(),
		state ? state->Midi.RetiredMidiDestinations.size() : 0u);
	if (result.IsEaten) _changesMade = true;
	return result;
}

void Station::ReleaseMidiAfterAudioRemoval()
{
	if (const auto state = _AudioStateSnapshot()) midi::MidiDelivery::FinalReleaseWhileQuiescent(state->Midi);
}

bool Station::HasPendingMembershipRackWork() const
{
	if (_rackState.PendingForProject() || !_liveRacks._rackGroupLoads.empty() ||
		_liveRacks.HasPendingRackWorkForSave()) return true;
	return std::ranges::any_of(_backLoopTakes, [](const auto& take) {
		return take->PendingRackChanges() || std::ranges::any_of(take->StagedLoops(),
			[](const auto& loop) { return loop->PendingRackChanges(); });
	});
}

void Station::RetireCancelledRecording(std::shared_ptr<LoopTake> take)
{
	if (take->IsCaptureCancelled() && std::ranges::find(_backLoopTakes, take) != _backLoopTakes.end())
		_DitchLoopTake(take, TakeRemoval::SourceLoss);
}

void engine::Station::BeginMembershipRemoval()
{
	SetMembershipRemoving(true);
	_CancelMasterRecordingSeedOnOwner();
	for (const auto& take : GetLoopTakeSnapshot())
		if (take->IsArmed() || take->HasPendingTriggerCapture()) take->CancelCapture();
}

bool Station::MoveVstSlot(const vst::RackMove& move)
{
	if (!_rackState.MoveSlot(move, Id())) return false;
	_changesMade = true;
	return true;
}

std::shared_ptr<LoopTake> Station::RecordedMasterTakeOnOwner() const
{
	// An audio receipt does not mark the GUI tree dirty. Make its accepted
	// identity visible even before a later structural commit drains the receipt.
	const auto request = _firstMasterRecording.load();
	if (request && request->Timing.Version <= _firstMasterRecordingConsumed.load(std::memory_order_acquire)
		&& _firstMasterRecordingStatus.load(std::memory_order_relaxed) == 1u)
		return request->Take;
	return _recordedMasterTake.lock();
}

void Station::_CancelMasterRecordingSeedOnOwner(const LoopTake* take) noexcept
{
	if (const auto request = _firstMasterRecording.load(); request && (!take || request->Take.get() == take))
		request->Clock->CancelRecordingSeedOnOwner(request->Timing.Version);
	if (!take || _recordedMasterTake.lock().get() == take)
		if (const auto clock = _recordedMasterClock.lock())
			clock->CancelRecordingSeedOnOwner(_recordedMasterSeedVersion);
}

void Station::RestoreRackTemplates(std::optional<std::vector<io::JamFile::VstEntry>> rackTemplate,
	std::vector<io::JamFile::VstRackGroup> liveTakeRacks, std::vector<io::JamFile::VstRackGroup> liveLoopRacks,
	io::JamFile::VstRackMode mode, std::optional<io::JamFile::VstRackGroup> activeRack,
	bool adoptLegacyRack, std::map<std::string, std::string> sharedTemplateRoutes)
{
	_sharedTemplateRoutes = std::move(sharedTemplateRoutes);
	_PruneSharedTemplateRoutes();
	_liveRacks.RestoreRackTemplates(std::move(rackTemplate), std::move(liveTakeRacks), std::move(liveLoopRacks),
		mode, std::move(activeRack), adoptLegacyRack);
}


std::vector<double> Station::_ChannelLevels() const
{
	return AudioMixer::SaveBusLevels(_backAudioMixers);
}

bool Station::_CanRoute(const StereoLinks& links, const StereoRows& rows) const
{
	if (!StereoLayout::Compatible(links, rows, _guiRack->NumOutputChannels())) return false;
	return _BusLayoutValid(links, nullptr, {}, {});
}

std::string Station::_LinkError(unsigned left) const
{
	if (std::ranges::find(_stereoLinks, left, &StereoLink::Left) != _stereoLinks.end()) return {};
	auto candidate = _stereoLinks;
	if (!RackAudioRoutes::Propose(candidate, left, _ChannelLevels()))
		return "Adjacent link or unsupported channel gain";
	if (!StereoLayout::Compatible(candidate, AudioMixer::SaveOutputRoutes(_backAudioMixers), _guiRack->NumOutputChannels()))
		return "Route buses " + std::to_string(left + 1) + "/" + std::to_string(left + 2) + " to consecutive DACs in L/R order";
	if (!_BusLayoutValid(candidate, nullptr, {}, {}))
		return "A take already uses an overlapping bus pair";
	return {};
}

bool Station::ToggleStereoLink(unsigned left)
{
	if (!_LinkError(left).empty()) return false;
	auto existing = std::ranges::find(_stereoLinks, left, &StereoLink::Left);
	if (existing != _stereoLinks.end())
	{
		_stereoLinks.erase(existing);
		_disabledAutoLinks.push_back(left);
		std::ranges::sort(_disabledAutoLinks);
	}
	else
	{
		RackAudioRoutes::Propose(_stereoLinks, left, _ChannelLevels());
		std::erase(_disabledAutoLinks, left);
	}
	_RefreshMix();
	RefreshStereoAvailability();
	return true;
}

bool Station::RestoreStereoLinks(StereoLinks links, std::vector<unsigned> disabled)
{
	if (!StereoLayout::ValidLevels(links, _ChannelLevels()) ||
		!_CanRoute(links, AudioMixer::SaveOutputRoutes(_backAudioMixers))) return false;
	std::ranges::sort(disabled);
	if (std::adjacent_find(disabled.begin(), disabled.end()) != disabled.end()) return false;
	for (auto gap : disabled)
		if (gap >= io::JamFile::MaxAudioRouteChannels - 1 ||
			std::ranges::find(links, gap, &StereoLink::Left) != links.end()) return false;
	_disabledAutoLinks = std::move(disabled);
	_stereoLinks = std::move(links);
	_RefreshMix();
	RefreshStereoAvailability();
	return true;
}

bool Station::SetChannelControl(unsigned channel, double value)
{
	if (!RackAudioRoutes::Adjust(*_guiRack, _stereoLinks, _backAudioMixers, channel, value)) return false;
	if (!_stereoLinks.empty() && !_flipAudioBuffer && _mix) _mix->Publish(_ChannelLevels());
	return true;
}

void Station::_RefreshMix()
{
	const auto levels = _ChannelLevels();
	_guiRack->SetStereoLinks(_stereoLinks, levels);
	if (_flipAudioBuffer || !_mix) return;
	_mix->Publish(_stereoLinks.empty() ? std::vector<double>{} : levels);
}

bool Station::_BusLayoutValid(const StereoLinks& buses, const LoopTake* replaced,
	const StereoLinks& links, const StereoRows& rows) const
{
	std::vector<unsigned> gaps;
	for (const auto& link : buses)
		if (!StereoLayout::Reserve(gaps, link.Left)) return false;
	for (const auto& take : _backLoopTakes)
		if (take.get() != replaced && !take->ReserveStereoBuses(gaps)) return false;
	return StereoLayout::ReserveDestinations(gaps, links, rows);
}

void Station::RefreshStereoAvailability()
{
	_guiRack->RefreshStereoAvailability();
	for (const auto& take : _backLoopTakes) take->GetGuiRack()->RefreshStereoAvailability();
}

bool Station::AcceptsStereoSends(const LoopTake* replaced, const StereoLinks& links, const StereoRows& rows) const
{
	return _BusLayoutValid(_stereoLinks, replaced, links, rows);
}
