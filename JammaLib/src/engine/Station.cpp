#include "Station.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <thread>
#include "../midi/MidiBlockTiming.h"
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
using gui::GuiToggleParams;

unsigned int Station::_ResolveSampleRate(std::optional<io::UserConfig> cfg,
	std::optional<audio::AudioStreamParams> params)
{
	if (params.has_value() && (params.value().SampleRate > 0u))
		return params.value().SampleRate;

	if (cfg.has_value() && (cfg.value().Audio.SampleRate > 0u))
		return cfg.value().Audio.SampleRate;

	return constants::DefaultSampleRate;
}

void Station::_TrySeedClockFromFirstLoop(const std::shared_ptr<utils::Timer>& clock,
	unsigned long loopLengthSamps,
	std::optional<io::UserConfig> cfg,
	std::optional<audio::AudioStreamParams> params,
	const std::string& takeId)
{
	if (!clock)
		return;

	auto policyCfg = cfg.value_or(io::UserConfig());
	const auto sampleRate = _ResolveSampleRate(cfg, params);
	if (auto timing = policyCfg.DeduceLoopTiming(loopLengthSamps, sampleRate); timing.has_value())
	{
		const auto quantisation = policyCfg.Loop.SeedUsesPowers ? utils::Timer::QUANTISE_POWER : utils::Timer::QUANTISE_MULTIPLE;
		clock->SetQuantisation(timing->GrainSamps, quantisation);
		clock->SetSeedSourceLength(static_cast<unsigned long>(timing->GrainSamps) * timing->LoopGrains);
		// Structural recording completion runs on the job owner, never OnTick.
		if (_loggingConfig.Event == "verbose")
			std::cout << "[Quantisation] recording master established: take=" << takeId
				<< " authority=local source=default physical=" << loopLengthSamps
				<< " logical=" << clock->SeedSourceLength() << " sr=" << sampleRate
				<< " grain=" << timing->GrainSamps << " grains=" << timing->LoopGrains
				<< " bpm=" << 60.0 * sampleRate / timing->GrainSamps
				<< " policyMinMs=" << policyCfg.Loop.SeedGrainMinMs
				<< " policyMaxMs=" << policyCfg.Loop.SeedGrainTargetMaxMs
				<< " rounding=floor-grain,exact-product" << std::endl;
	}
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
	_mixerToggle(nullptr),
	_routerToggle(nullptr),
	_router(nullptr),
	_loopTakes(),
	_backLoopTakes(),
	_loopTakeSnapshot(nullptr),
	_audioMixers(),
	_backAudioMixers(),
	_audioBuffers(),
	_backAudioBuffers(),
	_allowedMidiChannels({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}),
	_allowedMidiChannelMask(0xffffu),
	_midiSeamMergeWindowMs(params.MidiSeamMergeWindowMs),
	_sampleRate(params.SampleRate),
	_blockSize(512u),
	_vstBlockScratch(),
	_vstBlockPtrs()
{
	_masterMixer = std::make_shared<AudioMixer>(mixerParams);
	_stationModel->SetParams(params.StationLevelFallRate);
	_guiRack = std::make_shared<gui::GuiRack>(_GetRackParams(params.Size));

	//_children.push_back(_masterMixer);
	_children.push_back(_guiRack);

	SetNumBusChannels(_DefaultNumBusChannels);

	_WireVuSliders();
	_PublishLoopTakeSnapshot();
	_PublishAudioState();
}

Station::~Station()
{
	_rackState.RetireChainsOnUiThread();
	if (_activeRackTemplate) vst::RackState::RetireChain(_activeRackTemplate->Chain);
	for (const auto& groups : _liveRackGroups)
		for (const auto& group : groups) vst::RackState::RetireChain(group.Chain);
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
	std::vector<std::vector<unsigned long>> routes;
	for (const auto& mixer : _audioMixers)
	{
		std::vector<unsigned long> destinations;
		if (mixer)
		{
			auto params = mixer->GetBehaviourParams();
			if (const auto* wire = std::get_if<audio::WireMixBehaviourParams>(&params))
				for (auto channel : wire->Channels) destinations.push_back(channel);
			else if (const auto* merge = std::get_if<audio::MergeMixBehaviourParams>(&params))
				for (auto channel : merge->Channels) destinations.push_back(channel);
		}
		routes.push_back(std::move(destinations));
	}
	return routes;
}

double Station::MasterLevelForExport() const
{
	return _masterMixer ? _masterMixer->UnmutedLevel() : AudioMixer::DefaultLevel;
}

std::vector<double> Station::BusLevelsForExport() const
{
	std::vector<double> levels;
	levels.reserve(_audioMixers.size());
	for (const auto& mixer : _audioMixers)
		levels.push_back(mixer ? mixer->UnmutedLevel() : AudioMixer::DefaultLevel);
	return levels;
}

bool Station::RestoreMixerLevels(double masterLevel, const std::vector<double>& busLevels)
{
	if (!std::isfinite(masterLevel) || std::any_of(busLevels.begin(), busLevels.end(),
		[](double level) { return !std::isfinite(level); }))
		return false;
	if (busLevels.size() > (std::max)(_audioMixers.size(), _backAudioMixers.size()))
		return false;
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
	return true;
}

bool Station::RestoreAudioRoutes(const std::vector<std::vector<unsigned long>>& routes)
{
	const auto inputCount = (std::max)(_audioMixers.size(), _backAudioMixers.size());
	if (routes.size() > inputCount)
		return false;

	unsigned long requiredOutputCount = 0u;
	for (const auto& destinations : routes)
		for (auto output : destinations)
		{
			if (output >= io::JamFile::MaxAudioRouteChannels)
				return false;
			requiredOutputCount = (std::max)(requiredOutputCount, output + 1u);
		}
	if (requiredOutputCount > _guiRack->NumOutputChannels())
		_guiRack->SetNumOutputChannels(static_cast<unsigned int>(requiredOutputCount));

	std::vector<std::vector<unsigned int>> validated(inputCount);
	for (std::size_t input = 0u; input < routes.size(); ++input)
		for (auto output : routes[input])
		{
			if (std::find(validated[input].begin(), validated[input].end(), output) != validated[input].end())
				return false;
			validated[input].push_back(static_cast<unsigned int>(output));
		}

	_guiRack->ClearRoutes();
	for (std::size_t input = 0u; input < validated.size(); ++input)
	{
		for (auto output : validated[input])
			_guiRack->AddRoute(static_cast<unsigned int>(input), static_cast<unsigned int>(output));
	}
	for (std::size_t input = 0u; input < _audioMixers.size(); ++input)
		_audioMixers[input]->SetChannels(validated[input]);
	for (std::size_t input = 0u; input < _backAudioMixers.size(); ++input)
		_backAudioMixers[input]->SetChannels(validated[input]);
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

bool Station::Mute()
{
	bool changed = !_retainedMute->exchange(true, std::memory_order_acq_rel);
	for (const auto& take : GetLoopTakes()) if (take) changed |= take->Mute();
	return changed;
}

bool Station::UnMute()
{
	bool changed = _retainedMute->exchange(false, std::memory_order_acq_rel);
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
	auto takeChans = 0u;
	auto maxChans = 0u;

	switch (source)
	{
	case Audible::AUDIOSOURCE_ADC:
	case Audible::AUDIOSOURCE_MONITOR:
	case Audible::AUDIOSOURCE_BOUNCE:
		for (auto& take : _loopTakes)
		{
			takeChans = take->NumInputChannels(source);
			if (takeChans > maxChans)
				maxChans = takeChans;
		}
	case Audible::AUDIOSOURCE_LOOPS:
	case Audible::AUDIOSOURCE_MIXER:
		return NumBusChannels();
	}

	return maxChans;
}

unsigned int Station::NumOutputChannels(base::Audible::AudioSourceType source) const
{
	auto takeChans = 0u;
	auto maxChans = 0u;

	switch (source)
	{
	case Audible::AUDIOSOURCE_ADC:
	case Audible::AUDIOSOURCE_MONITOR:
	case Audible::AUDIOSOURCE_BOUNCE:
		for (auto& take : _loopTakes)
		{
			takeChans = take->NumInputChannels(source);
			if (takeChans > maxChans)
				maxChans = takeChans;
		}
	case Audible::AUDIOSOURCE_LOOPS:
	case Audible::AUDIOSOURCE_MIXER:
		return NumBusChannels();
	}

	return maxChans;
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
		_DeliverMidiBlock(*state, sampsToRead, blockStartSample);
	auto stationSink = std::dynamic_pointer_cast<MultiAudioSink>(ptr);
	for (auto index = std::size_t{0u}; index < state->OwnedLoopTakes.size(); ++index)
		if (const auto& take = state->OwnedLoopTakes[index])
			take->WriteBlock(stationSink, trigger, indexOffset, numSamps, trigger ? nullptr : dac,
				state->TakeRenders[index].get());
	_PrepareVstScratch(*state, sampsToRead);
	if (!trigger)
	{
		_MixRackGroups(*state, state->TransientGroups, sampsToRead, true);
		_MixRackOutputTails(*state, sampsToRead);
	}
	_MixRackGroups(*state, state->StationGroups, sampsToRead, !trigger);
	if (vstActive)
		chain->ProcessRack(state->VstBlockPtrs.data(), state->InstrumentPtrs.data(),
			static_cast<int>(state->VstRenderChannels), sampsToRead, !trigger);

	if (!trigger) midi::MidiDelivery::RecoverSkippedBlocks(state->Midi);
	auto masterLevel = static_cast<float>(_masterMixer->Level());
	auto masterPeak = 0.0f;

	// Drive any wired parameter automation. Runs independently of vstActive so a
	// bypassed/idle chain still receives recorded parameter motion. Flat loop over
	// the pre-baked dispatch list — no weak_ptr locks, no shared_ptr chasing.
	_automationPlayback.ProcessBlock(blockStartSample, sampsToRead);

	if (channelCount == 0u)
	{
		_masterMixer->UpdateVu(0.0f, sampsToRead);
		_masterMixer->Offset(sampsToRead);
		return;
	}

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

		state->AudioMixers[i]->WriteBlock(dest, scratch, sampsToRead);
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
	return ConfigureRecordedMidiCompensation(referenceLatencySamps);
}

bool Station::ConfigureRecordedMidiCompensation(unsigned int referenceLatencySamps) noexcept
{
	const auto state = _AudioStateSnapshot();
	return !state || midi::MidiDelivery::ConfigureCompensation(state->Midi, referenceLatencySamps);
}

void Station::_PrepareVstScratch(const AudioState& state, unsigned int sampsToRead) noexcept
{
	const auto channelCount = std::min(state.AudioBuffers.size(), state.AudioMixers.size());
	for (auto channel = channelCount; channel < state.VstBlockPtrs.size(); ++channel)
		std::fill_n(state.VstBlockPtrs[channel], sampsToRead, 0.0f);
	for (auto i = 0u; i < channelCount; i++)
	{
		auto* scratch = (i < state.VstBlockPtrs.size()) ? state.VstBlockPtrs[i] : nullptr;
		if (!scratch)
			continue;

		const auto& source = state.AudioBuffers[i];
		source->Delay(sampsToRead);
		auto sourcePtr = source->PlaybackRead(scratch, sampsToRead);
		if (sourcePtr != scratch)
			std::copy(sourcePtr, sourcePtr + sampsToRead, scratch);
	}
}

void Station::_MixRackGroups(const AudioState& state, std::span<const RackRenderLane> groups,
	unsigned int sampsToRead, bool routeMidi) noexcept
{
	for (const auto& group : groups)
	{
		for (auto* channel : group.Channels) std::fill_n(channel, sampsToRead, 0.0f);
		group.Chain->ProcessRack(group.Channels.data(), state.InstrumentPtrs.data(),
			static_cast<int>(group.Channels.size()), sampsToRead, routeMidi);
		for (std::size_t channel = 0u; channel < group.Channels.size(); ++channel)
		{
			auto* samples = group.Channels[channel];
			if (channel < group.Compensation.size()) group.Compensation[channel]->Process(samples, sampsToRead);
			auto* output = state.VstBlockPtrs[channel];
			for (auto sample = 0u; sample < sampsToRead; ++sample) output[sample] += samples[sample];
		}
	}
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
	std::uint32_t blockStartSample) noexcept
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
	for (const auto& rack : state.Midi.Racks)
		if (rack.Chain)
		{
			rack.Chain->UpdateHostTime(hostTime);
			rack.Chain->BeginMidiBlock(blockStartSample, sampsToRead, _midiBlockDiscontinuity);
		}
	_midiDelivery.ProcessBlock(state.Midi, state.OwnedLoopTakes, state.InstrumentPtrs,
		true, _membershipRemoving, sampsToRead, blockStartSample, _midiBlockDiscontinuity);
	_midiBlockDiscontinuity = false;

}

void Station::RebuildAutomationDispatch()
{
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

std::int32_t Station::ResolveMidiAnchorCorrectionFor(const midi::MidiLoop* loop) const noexcept
{
	return loop ? midi::AutomationPlayback::ResolveAnchorCorrection(loop, GetLoopTakeSnapshot()) : 0;
}

std::shared_ptr<midi::MidiLoop> Station::ResolveEditorAutomationLoop(const vst::IVstPlugin* plugin) const
{
	if (!plugin) return nullptr;
	const auto state = _AudioStateSnapshot();
	const auto active = state && state->ActiveTemplateChain && state->ActiveTemplateChain->ContainsPlugin(plugin);
	return midi::AutomationPlayback::ResolveEditorLoop(plugin, GetLoopTakeSnapshot(),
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

void Station::ApplyFirstMasterRecordingAtAudioBoundary(utils::Timer& clock, std::uint32_t blockStartSample) noexcept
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
	const auto elapsed = static_cast<std::int32_t>(blockStartSample - rawOrigin);
	const auto sourcePosition = take->CaptureSourcePositionAtDeviceSample(blockStartSample);
	auto phase = (sourcePosition ? static_cast<std::int64_t>(std::floor(*sourcePosition))
		- take->CaptureTiming().DelaySamps : static_cast<std::int64_t>(elapsed)) % request->Timing.LengthSamps;
	if (phase < 0) phase += request->Timing.LengthSamps;
	if (!take->ActivateFirstMasterMidiAtAudioBoundary(static_cast<unsigned long>(phase),
		rawOrigin)) return;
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
	clock.ConsumeRecordingSeedAtAudioBoundary(request->Timing.Version);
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

std::optional<RecordedMasterReference> Station::FirstRecordedMasterReference() const noexcept
{
    const auto state = _BorrowAudioState();
    if (!state) return std::nullopt;
    for (const auto& take : state->OwnedLoopTakes)
        if (take && take->IsIndependentRecording() && take->IsCompletedRecording())
        {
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
	_captureMusicalHistory.store(history, std::memory_order_release);
	auto state = _BorrowAudioState();
	if (!state) return;
	for (const auto& take : state->OwnedLoopTakes)
		if (take) take->BeginPlaybackRateBlock(block, deviceStart, history, followingRemote, legacyRemoteRate);
}

void Station::BeginCaptureAudioBoundary(std::uint32_t blockStartSample,
    std::uint64_t sceneSample, std::uint64_t absoluteSample,
    std::optional<std::uint32_t> earliestPhysicalSample, const RemoteTransportGeometry& recordingGeometry) noexcept
{
    if (earliestPhysicalSample)
    {
        _captureEarliestPhysicalSample.store(*earliestPhysicalSample, std::memory_order_relaxed);
        _captureHistoryEpochKnown.store(true, std::memory_order_release);
    }
    if (_midiFormatEpochPending.exchange(false, std::memory_order_acq_rel))
    {
        _midiFormatEpochSample.store(blockStartSample, std::memory_order_relaxed);
        _midiFormatEpochKnown.store(true, std::memory_order_release);
    }
    _captureBoundaryRevision.fetch_add(1u, std::memory_order_seq_cst);
    _captureAbsoluteBoundary.store(absoluteSample, std::memory_order_seq_cst);
    _captureDeviceBoundary.store(blockStartSample, std::memory_order_seq_cst);
    _captureBoundaryRevision.fetch_add(1u, std::memory_order_seq_cst);
    auto state = _BorrowAudioState();
    if (!state) return;
    for (const auto& take : state->OwnedLoopTakes)
        if (take)
        {
            take->CaptureRecordingBaselineAtAudioBoundary(recordingGeometry, sceneSample);
            take->BeginCaptureAudioBoundary(blockStartSample, sceneSample, absoluteSample);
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
	else if (action.ElementType == GuiAction::ACTIONELEMENT_TOGGLE)
	{
		// Legacy direct toggle input; GuiRack handles its own toggles internally.
		if (const auto* toggle = std::get_if<GuiAction::GuiInt>(&action.Data); toggle && _router && action.Index == 2)
			_router->SetVisible(toggle->Value == static_cast<int>(GuiToggleParams::TOGGLE_ON));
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
		for (auto channel = 0u; channel < _audioMixers.size(); ++channel)
			_audioMixers[channel]->SetChannels(routes->OutputsFor(channel));
	}
	else if (const auto* level = std::get_if<gui::GuiRack::LevelChange>(&intent))
	{
		GuiAction mixerAction = action;
		mixerAction.ElementType = GuiAction::ACTIONELEMENT_SLIDER;
		mixerAction.Data = GuiAction::GuiDouble{level->Value};
		if (level->Index == 0u) _masterMixer->OnAction(mixerAction);
		else if (level->Index - 1u < _audioMixers.size()) _audioMixers[level->Index - 1u]->OnAction(mixerAction);
	}
	return res;
}

ActionResult Station::OnAction(TriggerAction action)
{
	if (MembershipRemoving()) return ActionResult::NoAction();
	// Allow completion and punch actions to finish after a station is hidden or disabled.
	const auto isStart = action.ActionType == TriggerAction::TRIGGER_REC_START ||
		action.ActionType == TriggerAction::TRIGGER_OVERDUB_START;
	if (isStart && (!_isEnabled || !_isVisible))
		return ActionResult::NoAction();

	auto resolveMidiRecordChannels = [this, &action]() {
		std::vector<unsigned int> midiChannels;
		// Station channel permissions do not supply a trigger recording source.
		if (action.MidiInputDevices.empty())
			return midiChannels;
		for (std::uint8_t channel = 0u; channel < 16u; ++channel)
		{
			midiChannels.push_back(channel);
		}
		return midiChannels;
	};

	ActionResult res;
	res.IsEaten = false;
	unsigned long completedLength = 0ul;
	long long completedErrorSamps = 0;

	auto loopTake = _TryGetTake(action.TargetId);
	const auto priorAudioLoops = loopTake ? loopTake.value()->GetLoops().size() : 0u;
	const auto priorMidiLoops = loopTake ? loopTake.value()->GetMidiLoops().size() : 0u;
	const auto pendingSeed = _clock ? _clock->PendingRecordingSeedOnOwner() : nullptr;
	// Job decisions use reserved geometry until its callback activation. This
	// avoids treating a second completion as another first master in that gap.
	auto recordingClock = _clock;
	if (pendingSeed)
	{
		recordingClock = std::make_shared<utils::Timer>();
		recordingClock->SetQuantisation(pendingSeed->GrainSamps, pendingSeed->Type);
		recordingClock->SetSeedSourceLength(pendingSeed->LengthSamps);
		recordingClock->SetMasterRecordingPlaybackRate(pendingSeed->RecordingPlaybackRate);
	}
	const auto pendingElapsed = pendingSeed ? static_cast<std::int32_t>(
		_captureDeviceBoundary.load(std::memory_order_acquire) - pendingSeed->RecordOrigin) : 0;
	const auto transportStart = static_cast<std::int64_t>(pendingSeed ?
		(static_cast<std::uint64_t>((std::max)(0, pendingElapsed))) :
		(_clock ? _clock->AbsoluteSamplePos() : 0ul))
		+ static_cast<std::int64_t>(TransportOffsetSamps());
	const auto transportStartSamps = transportStart < 0 ? 0ull :
		static_cast<std::uint64_t>(transportStart);
    auto resolveCaptureTiming = [&]() -> std::optional<TriggerCaptureTiming> {
        const auto rate = _ResolveSampleRate(action.GetUserConfig(), action.GetAudioParams());
        const auto delay = io::UserConfig::TriggerPreDelaySamples(action.PreDelayMs, rate);
        const auto capacity = io::UserConfig::TriggerHistorySamples(rate);
        if (!delay || !capacity) return std::nullopt;
        TriggerCaptureTiming timing;
        timing.TriggerSample = action.MidiSample.value_or(_captureDeviceBoundary.load(std::memory_order_acquire));
        timing.DelaySamps = *delay;
		if (pendingSeed) timing.PendingMasterDeviceOrigin = pendingSeed->RecordOrigin;
        if (_midiFormatEpochKnown.load(std::memory_order_acquire)
			&& !_captureMusicalHistory.load(std::memory_order_acquire))
        {
            bool observed = false;
            for (unsigned int attempt = 0u; attempt < 4u; ++attempt)
            {
                const auto before = _captureBoundaryRevision.load(std::memory_order_seq_cst);
                if (before & 1u) continue;
                const auto device = _captureDeviceBoundary.load(std::memory_order_seq_cst);
                const auto absolute = _captureAbsoluteBoundary.load(std::memory_order_seq_cst);
                const auto after = _captureBoundaryRevision.load(std::memory_order_seq_cst);
                if (before != after) continue;
                const auto transportAbsolute = pendingSeed
                    ? midi::MidiSampleDelta(device, pendingSeed->RecordOrigin)
                    : static_cast<std::int64_t>(absolute);
                timing.ContentTransportOrigin = transportAbsolute
                    - midi::MidiSampleDelta(device, *timing.TriggerSample) - timing.DelaySamps;
                observed = true;
                break;
            }
            if (!observed) return std::nullopt;
        }
        timing.CapacitySamps = *capacity;
        auto inputLatency = action.GetAudioParams() ? action.GetAudioParams()->InputLatency : 0u;
        if (inputLatency == 0u && action.GetUserConfig()) inputLatency = action.GetUserConfig()->Audio.LatencyIn;
        timing.SourceAgeSamps = (std::max)(inputLatency, constants::MaxLoopFadeSamps + *capacity);
        if (timing.SourceAgeSamps > static_cast<unsigned int>((std::numeric_limits<std::int32_t>::max)()))
            return std::nullopt;
        const auto guard = static_cast<std::uint32_t>((static_cast<std::uint64_t>(rate) * 10u + 999u) / 1000u);
        timing.SeamSamps = *delay > 0 ? (std::min)(*capacity, static_cast<unsigned int>(*delay) + guard) : 0u;
        const auto sourceHistoryWindow = static_cast<std::uint64_t>(rate) * 2u + constants::MaxLoopFadeSamps + 128u;
        if (static_cast<std::uint64_t>(timing.SourceAgeSamps) + timing.SeamSamps + 128u > sourceHistoryWindow)
            return std::nullopt; // Reject before creating material; the callback cannot grow history.
        if (!action.InputChannels.empty() && _captureHistoryEpochKnown.load(std::memory_order_acquire) &&
            midi::MidiSampleDelta(*timing.TriggerSample - timing.SeamSamps,
                _captureEarliestPhysicalSample.load(std::memory_order_relaxed)) < 0)
        {
            std::cout << "[Audio] Capture rejected: requested trigger history predates the active stream\n";
            return std::nullopt;
        }
        if (!action.MidiInputDevices.empty() && _midiFormatEpochKnown.load(std::memory_order_acquire) &&
            midi::MidiSampleDelta(*timing.TriggerSample - timing.SeamSamps,
                _midiFormatEpochSample.load(std::memory_order_relaxed)) < 0)
        {
            std::cout << "[MIDI] Capture rejected: requested history predates the active format\n";
            return std::nullopt;
        }
        if (!action.MidiInputDevices.empty() && _midiFormatEpochKnown.load(std::memory_order_acquire) &&
            midi::MidiSampleDelta(_captureDeviceBoundary.load(std::memory_order_acquire), *timing.TriggerSample) > static_cast<std::int64_t>(rate))
        {
            std::cout << "[MIDI] Capture rejected: trigger activation exceeded one-second grace\n";
            return std::nullopt;
        }
        return timing;
    };
	switch (action.ActionType)
	{
	case TriggerAction::TRIGGER_REC_START:
	{
		auto midiInputChannels = resolveMidiRecordChannels();
        const auto resolvedTiming = resolveCaptureTiming();
        if (!resolvedTiming) return ActionResult::NoAction();
        const auto timing = *resolvedTiming;
        const auto earliest = *timing.TriggerSample - timing.SeamSamps;
        midi::CaptureHistory::Replay replay;
        if (!midiInputChannels.empty())
        {
            auto history = _captureHistory.PrepareReplay(earliest);
            if (!history)
            {
                std::cout << "[MIDI] Capture rejected: physical history overflow\n";
                return ActionResult::NoAction();
            }
            replay = std::move(*history);
        }
        auto newLoopTake = AddTake();
        newLoopTake->ConfigureTriggerCapture(timing);
        newLoopTake->Record(action.InputChannels, Name(), midiInputChannels,
            action.MidiInputDevices, std::move(replay.Held), transportStartSamps, timing.TriggerSample);
        for (const auto& entry : replay.Events)
            newLoopTake->RecordMidiEvent(entry.Event, entry.Device, *timing.TriggerSample);
        if (!midiInputChannels.empty()) _captureHistory.TrackTarget(newLoopTake);
        _AdmitCapturedRack(action, newLoopTake, timing.TriggerSample);
		if (pendingSeed && !IsRemote())
			newLoopTake->SetTransportMidiBaseGrid(static_cast<std::uint32_t>(pendingSeed->LengthSamps),
				static_cast<std::uint32_t>(pendingSeed->LengthSamps / pendingSeed->GrainSamps), pendingSeed->RecordingPlaybackRate);
		res.SourceId = "";
		res.TargetId = newLoopTake->Id();
		res.TriggerTargetTake = newLoopTake;
		res.ResultType = actions::ActionResultType::ACTIONRESULT_ACTIVATE;
		res.IsEaten = true;
		_SetTakePresentation(*newLoopTake, LoopTake::PresentationMode::Record);
		newLoopTake->PublishCameraLayerStart();
		break;
	}
	case TriggerAction::TRIGGER_REC_END:
	{
		auto loopLength = action.SampleCount;
		std::optional<std::uint32_t> firstMasterStopSample;
		const bool clockWasSeeded = recordingClock && recordingClock->SeedSourceLength() > 0ul;
		// Every first local master uses trigger edges, excluding START handoff delay.
		// Later takes retain their existing callback/counting duration policy.
		if (!clockWasSeeded && !IsRemote() && loopTake
			&& _clock
			&& loopTake.value()->MidiRecordStartSample() && action.MidiSample)
		{
			const auto triggerElapsed = midi::MidiSampleDelta(
				*action.MidiSample, *loopTake.value()->MidiRecordStartSample());
			if (triggerElapsed > 0)
			{
				loopLength = static_cast<unsigned long>(triggerElapsed);
				firstMasterStopSample = action.MidiSample;
			}
		}

		if (loopTake && loopTake.value()->HasCaptureRateMapping())
		{
			const auto mapped = loopTake.value()->CaptureSourceLengthAtDeviceSample(action.MidiSample.value_or(
				_captureDeviceBoundary.load(std::memory_order_acquire)));
			if (!mapped) { loopTake.value()->CancelCapture(true); return ActionResult::NoAction(); }
			loopLength = *mapped;
		}
		const auto requestedLength = loopLength;
		if (0 == loopLength)
		{
			if (loopTake.has_value())
				_DitchLoopTake(loopTake.value());
			res.DitchResult = loopTake ? actions::DitchDisposition::Removed :
				actions::DitchDisposition::AlreadyAbsent;

			res.IsEaten = true;
			res.ResultType = actions::ActionResultType::ACTIONRESULT_DITCH;
		}
		else
		{
			auto errorSamps = 0;
			std::shared_ptr<const utils::Timer::RecordingSeed> firstSeed;
			std::optional<std::uint32_t> midiInitialPhase;
			const auto clockBefore = _clock ? _clock->ObserveTransport() : utils::Timer::TransportObservation{};
			const auto grainBefore = _clock ? _clock->QuantiseSamps() : 0u;
			auto cfg = action.GetUserConfig();
			auto streamParams = action.GetAudioParams();
			if (_clock)
			{
				if (clockWasSeeded)
				{
					const auto ruler = loopTake ? loopTake.value()->RecordingPlaybackRate()
						/ recordingClock->MasterRecordingPlaybackRate() : 1.0;
					auto quantised = recordingClock->QuantiseLength(static_cast<unsigned long>(std::llround(loopLength * ruler)));
					std::get<0>(quantised) = static_cast<unsigned long>(std::llround(std::get<0>(quantised) / ruler));
					std::get<1>(quantised) = static_cast<int>(static_cast<std::int64_t>(loopLength) - std::get<0>(quantised));
					if (loopTake && recordingClock->Quantisation() != utils::Timer::QUANTISE_OFF)
					{
						const auto& take = *loopTake.value();
						const auto grid = take.ResolvedMidiQuantisation();
						auto captured = take.RecordingGeometry();
						if (captured.IntervalLengthSamps == 0ul)
							captured = { grid.RemoteIntervalSamps, grid.RemoteBpi };
						if (captured.IntervalLengthSamps > 0ul && captured.Bpi > 0u)
							quantised = captured.QuantiseLength(loopLength, recordingClock->Quantisation() == utils::Timer::QUANTISE_POWER);
					}
					auto [quantisedLength, err] = quantised;
					loopLength = quantisedLength;
					errorSamps = err;
				}
				else if (firstMasterStopSample && loopTake)
				{
					// Infer off callback without touching the live Timer. Publish the
					// complete geometry and trigger origin after take completion.
					auto previewClock = std::make_shared<utils::Timer>();
					_TrySeedClockFromFirstLoop(previewClock, loopLength, cfg, streamParams, loopTake.value()->Id());
					loopLength = previewClock->SeedSourceLength();
                    if (!loopTake.value()->AdmitTriggerCaptureLength(loopLength))
                    {
                        _DitchLoopTake(loopTake.value());
                        return ActionResult::NoAction();
                    }
					firstSeed = _clock->ReserveRecordingSeedOnOwner({ 0u, previewClock->QuantiseSamps(),
						loopLength, previewClock->Quantisation(), *loopTake.value()->MidiRecordStartSample()
                            - static_cast<std::uint32_t>(loopTake.value()->CaptureTiming().DelaySamps), loopTake.value()->RecordingPlaybackRate() });
					if (firstSeed && !IsRemote())
						loopTake.value()->SetMidiBaseGrid(static_cast<std::uint32_t>(loopLength),
							static_cast<std::uint32_t>(loopLength / firstSeed->GrainSamps));
					errorSamps = static_cast<int>(static_cast<std::int64_t>(requestedLength) - loopLength);
					if (loopLength > 0ul)
					{
						const auto elapsed = static_cast<std::int32_t>(static_cast<std::uint32_t>(
							_captureDeviceBoundary.load(std::memory_order_acquire)) - *loopTake.value()->MidiRecordStartSample());
						auto phase = static_cast<std::int64_t>(elapsed) % loopLength;
						if (phase < 0) phase += loopLength;
						midiInitialPhase = static_cast<std::uint32_t>(phase);
					}
				}
				else
				{
                    auto previewClock = std::make_shared<utils::Timer>();
                    _TrySeedClockFromFirstLoop(previewClock, loopLength, cfg, streamParams,
                        loopTake.has_value() ? loopTake.value()->Id() : "none");
                    loopLength = previewClock->SeedSourceLength();
                    if (loopTake && !loopTake.value()->AdmitTriggerCaptureLength(loopLength))
                    {
                        _DitchLoopTake(loopTake.value());
                        return ActionResult::NoAction();
                    }
                    if (loopTake)
                    {
                        const auto origin = loopTake.value()->CaptureTiming().TriggerSample.value_or(
                            _captureDeviceBoundary.load(std::memory_order_acquire));
                        firstSeed = _clock->ReserveRecordingSeedOnOwner({ 0u, previewClock->QuantiseSamps(),
                            loopLength, previewClock->Quantisation(), origin
                                - static_cast<std::uint32_t>(loopTake.value()->CaptureTiming().DelaySamps), loopTake.value()->RecordingPlaybackRate() });
                        if (firstSeed && !IsRemote())
                            loopTake.value()->SetMidiBaseGrid(static_cast<std::uint32_t>(loopLength),
                                static_cast<std::uint32_t>(loopLength / firstSeed->GrainSamps));
                    }
                    else
                    {
                        _clock->SetQuantisation(previewClock->QuantiseSamps(), previewClock->Quantisation());
                        _clock->SetSeedSourceLength(loopLength);
                    }
				}
			}
			auto playPos = cfg.has_value() ?
				cfg.value().OverdubPlayPos(errorSamps, loopLength) :
				0;
			auto endRecordSamps = cfg.has_value() ?
				cfg.value().EndRecordingSamps(errorSamps) :
				0;

            if (loopTake && !loopTake.value()->AdmitTriggerCaptureLength(loopLength))
            {
                _DitchLoopTake(loopTake.value());
                return ActionResult::NoAction();
            }
			if (loopTake.has_value())
			{
                loopTake.value()->SetTriggerCaptureStop(action.MidiSample.value_or(
                    _captureDeviceBoundary.load(std::memory_order_acquire)));
                const auto midiBefore = loopTake.value()->MidiPlayIndex();
				const auto midiPlayErrorSamps = midiInitialPhase ? static_cast<int>(*midiInitialPhase) : errorSamps;
				loopTake.value()->Play(playPos, loopLength, endRecordSamps, midiPlayErrorSamps, static_cast<bool>(firstSeed));
				if (firstSeed)
					_firstMasterRecording.store(std::make_shared<const FirstMasterRecording>(
						FirstMasterRecording{ *firstSeed, loopTake.value(), _clock }));
				if (_loggingConfig.Event == "verbose")
				{
					const auto clockAfter = _clock ? _clock->ObserveTransport() : utils::Timer::TransportObservation{};
					const auto grid = loopTake.value()->ResolvedMidiQuantisation();
					std::cout << "[NINJAM][RecordEnd] station=\"" << Name() << "\" take=" << loopTake.value()->Id()
						<< " requested=" << action.SampleCount << " length=" << loopLength
						<< " recorded=" << loopTake.value()->NumRecordedSamps()
						<< " clockBefore=" << clockBefore.MasterPhaseSamps << '/' << clockBefore.MasterLengthSamps
						<< " clockAfter=" << clockAfter.MasterPhaseSamps << '/' << clockAfter.MasterLengthSamps
						<< " grainBefore=" << grainBefore << " grainAfter=" << (_clock ? _clock->QuantiseSamps() : 0u)
						<< " scene=" << clockAfter.SceneSamplePos << " midiBefore=" << midiBefore
						<< " midiAfter=" << loopTake.value()->MidiPlayIndex() << " midiError=" << midiPlayErrorSamps
						<< " endTail=" << endRecordSamps
						<< " gridEnabled=" << grid.Enabled << " gridInterval=" << grid.GridInterval()
						<< " gridDivisions=" << grid.GridDivisions() << " remoteGrid=" << grid.HasRemoteGrid()
						<< " gridOrigin=" << grid.RemoteOriginSamps
						<< " captureTransportStart=" << loopTake.value()->MidiQuantisationTransportStartSamps()
						<< " gridOffset=" << grid.PhaseOffsetSamps << '\n';
				}
			}
			completedLength = loopLength;
			completedErrorSamps = static_cast<long long>(requestedLength) - static_cast<long long>(loopLength);

			res.IsEaten = true;
			res.ResultType = actions::ActionResultType::ACTIONRESULT_ACTIVATE;

		}
		break;
	}
	case TriggerAction::TRIGGER_OVERDUB_START:
	{
		auto midiInputChannels = resolveMidiRecordChannels();
		auto sourceLoopTake = _loopTakes.empty() ? std::shared_ptr<LoopTake>() : _loopTakes.back();
		if (!action.SourceId.empty())
		{
			const auto& members = GetLoopTakes();
			const auto found = std::find_if(members.begin(), members.end(), [&action](const auto& member)
				{ return member && member->Id() == action.SourceId; });
			sourceLoopTake = found == members.end() ? nullptr : *found;
			if (!OverdubSourceRejection(sourceLoopTake).empty()) return ActionResult::NoAction();
		}
        auto sourceId = sourceLoopTake ? sourceLoopTake->Id() : "";
        if (sourceLoopTake && !midiInputChannels.empty() && !sourceLoopTake->GetMidiLoops().empty()
            && !sourceLoopTake->HasMidiDevicePhaseObservation())
        {
            std::cout << "[MIDI] Overdub rejected: source has no coherent device phase observation\n";
            return ActionResult::NoAction();
        }

        const auto timing = resolveCaptureTiming();
        if (!timing) return ActionResult::NoAction();
        auto newLoopTake = AddTake();
        newLoopTake->ConfigureTriggerCapture(*timing);
		newLoopTake->Overdub(action.InputChannels,
			Name(),
			midiInputChannels,
			action.MidiInputDevices,
			sourceLoopTake,
			transportStartSamps);
		newLoopTake->SetActiveBounce(sourceLoopTake, action.OverdubWriter);
        if (!midiInputChannels.empty()) _captureHistory.TrackTarget(newLoopTake);
        _AdmitCapturedRack(action, newLoopTake, timing->TriggerSample);

		res.SourceId = sourceId;
		res.TargetId = newLoopTake->Id();
		res.TriggerSourceTake = sourceLoopTake;
		res.TriggerTargetTake = newLoopTake;
		res.ResultType = actions::ActionResultType::ACTIONRESULT_ACTIVATE;
		res.IsEaten = true;
		_SetTakePresentation(*newLoopTake, LoopTake::PresentationMode::Overdub);
		newLoopTake->PublishCameraLayerStart();
		break;
	}
	case TriggerAction::TRIGGER_OVERDUB_END:
	{
		auto loopLength = action.SampleCount;
		if (loopTake && loopTake.value()->HasCaptureRateMapping())
		{
			const auto mapped = loopTake.value()->CaptureSourceLengthAtDeviceSample(action.MidiSample.value_or(
				_captureDeviceBoundary.load(std::memory_order_acquire)));
			if (!mapped) { loopTake.value()->CancelCapture(true); return ActionResult::NoAction(); }
			loopLength = *mapped;
		}
		const auto requestedLength = loopLength;

		if (0 == loopLength)
		{
			if (loopTake.has_value())
				_DitchLoopTake(loopTake.value());
			res.DitchResult = loopTake ? actions::DitchDisposition::Removed :
				actions::DitchDisposition::AlreadyAbsent;

			res.IsEaten = true;
			res.ResultType = actions::ActionResultType::ACTIONRESULT_DITCH;
		}
		else
		{
			auto errorSamps = 0;
			auto cfg = action.GetUserConfig();
			auto streamParams = action.GetAudioParams();

			if (_clock)
			{
				if (recordingClock->IsQuantisable())
				{
					const auto ruler = loopTake ? loopTake.value()->RecordingPlaybackRate()
						/ recordingClock->MasterRecordingPlaybackRate() : 1.0;
					const auto quantised = recordingClock->QuantiseLength(static_cast<unsigned long>(std::llround(loopLength * ruler)));
					loopLength = static_cast<unsigned long>(std::llround(std::get<0>(quantised) / ruler));
					errorSamps = static_cast<int>(static_cast<std::int64_t>(requestedLength) - loopLength);
				}
				else
				{
                    auto previewClock = std::make_shared<utils::Timer>();
                    _TrySeedClockFromFirstLoop(previewClock, loopLength, cfg, streamParams,
                        loopTake.has_value() ? loopTake.value()->Id() : "none");
                    loopLength = previewClock->SeedSourceLength();
                    if (loopTake && !loopTake.value()->AdmitTriggerCaptureLength(loopLength))
                    { _DitchLoopTake(loopTake.value()); return ActionResult::NoAction(); }
                    _clock->SetQuantisation(previewClock->QuantiseSamps(), previewClock->Quantisation());
                    _clock->SetSeedSourceLength(loopLength);
				}
			}
			auto outLatency = streamParams.has_value() ?
				streamParams.value().OutputLatency :
				0u;

			if (0u == outLatency)
			{
				outLatency = cfg.has_value() ?
					cfg.value().Audio.LatencyOut :
					0u;
			}

			auto playPos = cfg.has_value() ?
				// Keep the capture cursor in hardware time. Recorded playback plugin
				// latency is compensated at rendering, not in this source position.
				cfg.value().LoopPlayPos(errorSamps, loopLength, outLatency) :
				0;
			auto endRecordSamps = cfg.has_value() ?
				cfg.value().EndRecordingSamps(errorSamps) :
				0;

			if (loopTake.has_value())
			{
                if (!loopTake.value()->AdmitTriggerCaptureLength(loopLength))
                { _DitchLoopTake(loopTake.value()); return ActionResult::NoAction(); }
                loopTake.value()->SetTriggerCaptureStop(action.MidiSample.value_or(_captureDeviceBoundary.load(std::memory_order_acquire)));
                loopTake.value()->Play(playPos, loopLength, endRecordSamps, errorSamps, false, outLatency);
			}
			completedLength = loopLength;
			completedErrorSamps = static_cast<long long>(requestedLength) - static_cast<long long>(loopLength);

			auto sourceLoopTake = _TryGetTake(action.SourceId);
			if (sourceLoopTake.has_value() && loopTake.has_value())
				loopTake.value()->AcquireReplacementSourceMute(sourceLoopTake.value());

			res.IsEaten = true;
			res.ResultType = actions::ActionResultType::ACTIONRESULT_ACTIVATE;
		}
		break;
	}
	case TriggerAction::TRIGGER_PUNCHIN_START:
		if (action.ApplyToTargetTake && action.ApplyToTargetMidi && loopTake.has_value())
		{
			for (const auto& event : loopTake.value()->BuildMidiPunchInLiveTransitionEvents(static_cast<std::uint32_t>(action.SampleCount)))
				TryEnqueueSyntheticLiveMidi(event);
		}

		if (action.ApplyToTargetTake && loopTake.has_value())
			loopTake.value()->PunchIn(action.ApplyToTargetAudio, action.ApplyToTargetMidi, action.MidiSample);

		if (action.ApplyToSourceTake)
		{
			if (auto sourceLoopTake = _TryGetTake(action.SourceId); sourceLoopTake.has_value())
				sourceLoopTake.value()->Mute();
		}

		res.IsEaten = true;
		res.ResultType = actions::ActionResultType::ACTIONRESULT_DEFAULT;
		if (loopTake && loopTake.value()->GetPresentation().Mode == LoopTake::PresentationMode::Overdub)
			_SetTakePresentation(*loopTake.value(), LoopTake::PresentationMode::Punch);
		break;
	case TriggerAction::TRIGGER_PUNCHIN_END:
		if (action.ApplyToTargetTake && action.ApplyToTargetMidi && loopTake.has_value())
		{
			for (const auto& event : loopTake.value()->BuildMidiPunchOutLiveTransitionEvents(static_cast<std::uint32_t>(action.SampleCount)))
				TryEnqueueSyntheticLiveMidi(event);
		}

		if (action.ApplyToTargetTake && loopTake.has_value())
			loopTake.value()->PunchOut(action.ApplyToTargetAudio, action.ApplyToTargetMidi, action.MidiSample);

		if (action.ApplyToSourceTake)
		{
			if (auto sourceLoopTake = _TryGetTake(action.SourceId); sourceLoopTake.has_value())
				sourceLoopTake.value()->UnMute();
		}

		res.IsEaten = true;
		res.ResultType = actions::ActionResultType::ACTIONRESULT_DEFAULT;
		if (loopTake && loopTake.value()->GetPresentation().Mode == LoopTake::PresentationMode::Punch)
			_SetTakePresentation(*loopTake.value(), LoopTake::PresentationMode::Overdub);
		break;
	case TriggerAction::TRIGGER_DITCH:
		if (loopTake.has_value())
		{
			_DitchLoopTake(loopTake.value(), action.IsSourceLossCancellation ?
				TakeRemoval::SourceLoss : TakeRemoval::PerformanceDitch);
			res.DitchResult = actions::DitchDisposition::Removed;
		}
		else
			res.DitchResult = actions::DitchDisposition::AlreadyAbsent;

		res.IsEaten = true;
		res.ResultType = actions::ActionResultType::ACTIONRESULT_DITCH;
		break;
	case TriggerAction::TRIGGER_DITCH_UNMUTE:
		if (loopTake.has_value())
		{
			loopTake.value()->UnMute();
		}

		res.IsEaten = true;
		res.ResultType = actions::ActionResultType::ACTIONRESULT_DEFAULT;
		break;
	}
	// Applied structural outcome: publish on the serialized owner, never audio.
	if (res.IsEaten && res.ResultType == actions::ActionResultType::ACTIONRESULT_DITCH
		&& !action.IsSourceLossCancellation)
		if (auto publisher = _cameraRecordingPublisher.lock())
			publisher->ObserveDitch(std::dynamic_pointer_cast<Station>(Sharable::shared_from_this()), utils::Timer::GetTime());
	if (res.IsEaten && loopTake)
		loopTake.value()->PublishCameraCaptureObservation();
	if (res.IsEaten && _loggingConfig.Event == "verbose")
	{
		const char* actionLabel = nullptr;
		switch (action.ActionType)
		{
		case TriggerAction::TRIGGER_REC_START: actionLabel = "record-start"; break;
		case TriggerAction::TRIGGER_REC_END: actionLabel = "record-end"; break;
		case TriggerAction::TRIGGER_OVERDUB_START: actionLabel = "overdub-start"; break;
		case TriggerAction::TRIGGER_OVERDUB_END: actionLabel = "overdub-end"; break;
		case TriggerAction::TRIGGER_PUNCHIN_START: actionLabel = "punch-in"; break;
		case TriggerAction::TRIGGER_PUNCHIN_END: actionLabel = "punch-out"; break;
		case TriggerAction::TRIGGER_DITCH: actionLabel = "ditch"; break;
		case TriggerAction::TRIGGER_OVERDUB_DITCH: actionLabel = "overdub-ditch"; break;
		case TriggerAction::TRIGGER_DITCH_UNMUTE: break; // Internal restoration action; intentionally not logged.
		default: break;
		}
		if (actionLabel)
		{
			auto target = loopTake ? *loopTake : std::shared_ptr<LoopTake>();
			if (!target && !res.TargetId.empty())
			{
				if (auto created = _TryGetTake(res.TargetId); created)
					target = *created;
			}
			const auto state = GetVisualState();
			const char* stateLabel = "idle";
			switch (state)
			{
			case StationVisualState::STATIONSTATE_RECORDING: stateLabel = "recording"; break;
			case StationVisualState::STATIONSTATE_ENDRECORDING: stateLabel = "ending-recording"; break;
			case StationVisualState::STATIONSTATE_PLAYING: stateLabel = "playing"; break;
			case StationVisualState::STATIONSTATE_OVERDUBBING: stateLabel = "overdubbing"; break;
			case StationVisualState::STATIONSTATE_PUNCHIN: stateLabel = "punch-in"; break;
			default: break;
			}
			const bool isPlay = completedLength > 0ul && loopTake.has_value();
			std::cout << (isPlay ? "[Loop Play] station=\"" : "[Station] station=\"")
				<< Name() << "\" action=" << actionLabel
				<< " state=" << stateLabel
				<< " take=" << (target ? target->Id() : action.TargetId)
				<< " length=" << completedLength;
			if (isPlay)
			{
				const auto grainSamps = _clock ? _clock->QuantiseSamps() : 0u;
				std::cout << " errorSamps=" << completedErrorSamps
					<< " grainSamps=" << grainSamps;
				if (grainSamps > 0u && completedLength % grainSamps == 0ul)
					std::cout << " grains=" << completedLength / grainSamps;
				if (_clock)
				{
					const auto bpm = _clock->CurrentMusicalPosition(
						_ResolveSampleRate(action.GetUserConfig(), action.GetAudioParams()));
					if (bpm.IsValid)
						std::cout << " bpm=" << bpm.Tempo;
				}
			}
			if (target)
			{
				const bool ditched = res.ResultType == actions::ACTIONRESULT_DITCH;
				std::cout << " audioLoops=" << (ditched ? priorAudioLoops : target->GetLoops().size())
					<< " midiLoops=" << (ditched ? priorMidiLoops : target->GetMidiLoops().size());
			}
			if (!res.SourceId.empty() || !action.SourceId.empty())
				std::cout << " source=" << (res.SourceId.empty() ? action.SourceId : res.SourceId);
			std::cout << '\n';
		}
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
		for (const auto& weakTake : *snapshot)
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

void Station::OnTick(Time curTime,
	unsigned int samps,
	const std::optional<io::UserConfig>& cfg,
	const std::optional<audio::AudioStreamParams>& params)
{
}

void Station::Reset()
{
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
	_CancelRackGroupLoads(true);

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
	_loopTakeRevision.fetch_add(1u, std::memory_order_release);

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

void Station::AddTake(std::shared_ptr<LoopTake> take)
{
	take->SetStationMuteControl(_retainedMute); // Before any take/mixer membership publication.
	const std::weak_ptr<Station> weakStation = std::dynamic_pointer_cast<Station>(ActionReceiver::shared_from_this());
	take->SetAutomationTopologyChangedCallback([weakStation] {
		if (const auto station = weakStation.lock())
		{
			station->_automationDispatchDirty = true;
			station->_changesMade = true;
		}
	});
	take->SetCameraRecordingPublisher(_cameraRecordingPublisher);
	take->SetSampleRate(_sampleRate, _midiSeamMergeWindowMs);
	take->SetupBuffers(_lastBufSize);
	take->SetNumBusChannels(NumBusChannels());
	take->SetSelectDepth(CurrentSelectDepth());
	take->SetLogging(_loggingConfig);
	take->SetReceiver(ActionReceiver::shared_from_this());
	take->SetGlobalMidiQuantState(_globalMidiQuantState);
	take->SetRemoteMidiQuantisationGrid(_remoteMidiGrid, _remoteMidiGridOriginSamps, _remoteMidiSourceLength);
	take->SetInitialLocalTransportOffsetSamps(TransportOffsetSamps());
	_backLoopTakes.push_back(take);
	_QueueRestoredMidiStreamRacks(take);
	_ApplyMidiQuantisationPhaseOffset();
	_ArrangeChildren();
	_flipTakeBuffer = true;
	_changesMade = true;
	_PublishLoopTakeSnapshot();
	_loopTakeRevision.fetch_add(1u, std::memory_order_release);
}

bool Station::DitchTake(const std::shared_ptr<LoopTake>& take) noexcept
{
	if (!take) return false;
	const auto found = std::find(_backLoopTakes.begin(), _backLoopTakes.end(), take);
	if (found == _backLoopTakes.end()) return false;
	auto target = *found;
	_DitchLoopTake(target);
	return true;
}

std::vector<std::shared_ptr<LoopTake>> Station::GetLoopTakeSnapshot() const
{
	std::vector<std::shared_ptr<LoopTake>> takes;
	auto snapshot = _LoopTakeSnapshotState();
	if (!snapshot)
		return takes;

	takes.reserve(snapshot->size());
	for (const auto& weakTake : *snapshot)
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
	for (const auto& groups : _liveRackGroups)
		for (const auto& group : groups)
			if (group.Chain && !group.Chain->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	for (const auto& take : _loopTakes)
		if (take && !take->ReconfigureVstFormat(sampleRate, blockSize)) return false;
	for (const auto& take : _backLoopTakes)
		if (take && !take->ReconfigureVstFormat(sampleRate, blockSize)) return false;
	return true;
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
    if(const auto state=_AudioStateSnapshot()) midi::MidiDelivery::FinalReleaseWhileQuiescent(state->Midi);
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
	_CancelRackGroupLoads();
	if (_activeRackTemplate) vst::RackState::RetireChain(std::move(_activeRackTemplate->Chain));
	_activeRackTemplate.reset();
	_initialTemplateEntries.clear();
	_sharedTemplateRoutes.clear();
	++_activeRackTemplateRevision;
	for (auto& groups : _liveRackGroups)
	{
		for (auto& group : groups) vst::RackState::RetireChain(std::move(group.Chain));
		groups.clear();
	}
	_lastRackGroupChannels = {};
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
	_CancelRackGroupLoads();
	if (_activeRackTemplate) vst::RackState::RetireChain(std::move(_activeRackTemplate->Chain));
	_activeRackTemplate.reset();
	_initialTemplateEntries.clear();
	_sharedTemplateRoutes.clear();
	++_activeRackTemplateRevision;
	for (auto& groups : _liveRackGroups)
	{
		for (auto& group : groups) vst::RackState::RetireChain(std::move(group.Chain));
		groups.clear();
	}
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
	_backAudioBuffers.clear();
	_backAudioMixers.clear();
	_guiRack->ClearRoutes();
	_guiRack->SetNumInputChannels(chans);

	for (unsigned int i = 0; i < chans; i++)
	{
		_backAudioBuffers.push_back(std::make_shared<audio::AudioBuffer>(_lastBufSize));

		MergeMixBehaviourParams mergeParams;
		if (i < _guiRack->NumOutputChannels())
			mergeParams.Channels.push_back(i);

		auto mixerParams = LoopTake::GetMixerParams(_guiParams.Size, mergeParams);
		auto mixer = std::make_shared<audio::AudioMixer>(mixerParams);
		mixer->SetUnmutedLevel(1.0);
		_backAudioMixers.push_back(mixer);

		if (i < _guiRack->NumOutputChannels())
			_guiRack->AddRoute(i, i);
	}
	_vstBlockScratch.resize(static_cast<size_t>(chans) * constants::MaxBlockSize);
	_vstBlockPtrs.resize(chans);
	for (unsigned int i = 0; i < chans; i++)
		_vstBlockPtrs[i] = _vstBlockScratch.data() + (static_cast<size_t>(i) * constants::MaxBlockSize);

	_flipAudioBuffer = true;
	_changesMade = true;

	for (auto& take : _loopTakes)
		take->SetNumBusChannels(chans);
}

void Station::SetNumAdcChannels(unsigned int chans)
{
}

void Station::SetNumDacChannels(unsigned int chans)
{
	auto& mixers = _flipAudioBuffer && _HasUncommittedChanges() ?
		_backAudioMixers :
		_audioMixers;

	for (auto& mixer : mixers)
	{
		mixer->SetMaxChannels(chans);
	}

	_masterMixer->SetMaxChannels(chans);

	bool initRoutes = (0 == _guiRack->NumOutputChannels()) && (chans > 0);
	
	_guiRack->SetNumOutputChannels(chans);

	if (initRoutes)
	{
		auto i = 0u;
		for (auto& mixer : mixers)
		{
			mixer->SetChannels({i});
			if (i < chans)
				_guiRack->AddRoute(i, i);

			i++;
		}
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
	auto outLatency = params.has_value() ? params.value().OutputLatency : 0u;
	if (0u == outLatency)
		outLatency = config.Audio.LatencyOut;

	const auto sampleRate = params.has_value() ? params->SampleRate : config.Audio.SampleRate;
	const auto inputLatency = params.has_value() && params->InputLatency != 0u ? params->InputLatency : config.Audio.LatencyIn;
	const auto sourceAge = (std::max)(inputLatency, config.TriggerLoopAlignmentSamps(sampleRate));
	const auto sourceOffset = -static_cast<long>(sourceAge + outLatency);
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
	bool changed = false;
	const auto stationPosition = PresentationModelPosition();
	const auto stationClip = viewProjection * glm::vec4(stationPosition.X, stationPosition.Y, stationPosition.Z, 1.0f);
	if (stationClip.w <= 0.0f) return false;
	const auto stationY = static_cast<int>((stationClip.y / stationClip.w + 1.0f) * 0.5f * viewport.Height);
	for (const auto& take : GetLoopTakes())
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
	}

	// Keep the single-take size as the maximum, but use the projected spacing
	// for multiple takes instead of dividing the fixed station control height.
	int rackHeight = (std::max)(1, static_cast<int>(_CalcTakeHeight(_sizeParams.Size.Height, 1u))
		- 2 * static_cast<int>(_Gap.Height));
	if (visibleTakes.size() > 1u)
	{
		for (size_t i = 1; i < visibleTakes.size(); ++i)
			rackHeight = (std::min)(rackHeight, (std::max)(1, visibleTakes[i].second - visibleTakes[i - 1].second - padding));
	}
	for (const auto& [take, centreY] : visibleTakes)
	{
		const auto rack = take->GetGuiRack();
		const auto vstRack = rack->VstRack();
		if (vstRack && visibleTakes.size() > 1u)
			vstRack->SetAvailableExtension(static_cast<unsigned int>((std::max)(0, rackHeight - static_cast<int>(rack->ConstrainHeight(1u)))));
		else if (vstRack)
			vstRack->SetAvailableExtension((std::numeric_limits<unsigned int>::max)());
		const auto extension = vstRack ? static_cast<int>(vstRack->BottomExtension()) : 0;
		auto size = rack->GetSize();
		const auto targetHeight = rack->ConstrainHeight(visibleTakes.size() > 1u
			? static_cast<unsigned int>((std::max)(1, rackHeight - extension)) : take->GetSize().Height);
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
		if (previousTop) bottom = (std::max)(bottom, *previousTop + padding + extension);
		previousTop = bottom + height;
		auto position = rack->Position();
		position.Y = bottom - stationY - take->Position().Y;
		if (position.Y != rack->Position().Y)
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
	std::vector<int> filtered;
	filtered.reserve(channels.size());

	const auto oldMask = _allowedMidiChannelMask.load(std::memory_order_acquire);
	std::uint16_t mask = 0u;
	for (auto channel : channels)
	{
		if (channel < 1 || channel > 16)
			continue;

		const auto zeroBased = static_cast<std::uint8_t>(channel - 1);
		const auto bit = static_cast<std::uint16_t>(1u << zeroBased);
		if ((mask & bit) != 0u)
			continue;

		mask = static_cast<std::uint16_t>(mask | bit);
		filtered.push_back(channel);
	}

	const auto removedMask = static_cast<std::uint16_t>(oldMask & ~mask);

	_allowedMidiChannels = std::move(filtered);
	_allowedMidiChannelMask.store(mask, std::memory_order_release);
	_rackState.ClearChannelRoutes(removedMask);
	// Publish the enable mask and cables together, even for a mask-only edit.
	_PublishAudioState();
	_changesMade = true;

	if (_guiRack)
		_guiRack->SetAllowedMidiChannels(_allowedMidiChannels, true);
}

bool Station::TryEnqueueImmediateLiveMidi(const MidiEvent& event) noexcept
{
	if (MembershipRemoving()) return false;
	const auto state = _BorrowAudioState();
	return _midiDelivery.TryEnqueueImmediateLiveMidi(event, state ? &state->Midi : nullptr,
		state ? 0u : _liveMidiAdmissionGeneration.load(std::memory_order_acquire));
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
	const auto heldSnapshot = _captureHistory.ClearSources();
	FlushPendingLostLiveMidiNotes();
	if (heldSnapshot.Held.none()) return;

	for (std::uint8_t ch = 0u; ch < 16u; ++ch)
	{
		for (std::uint8_t note = 0u; note < 128u; ++note)
		{
			if (heldSnapshot.Held.test(MidiNote::NoteSlot(ch, note)))
				TryEnqueueSyntheticLiveMidi(MidiEvent::MakeNoteOff(0u, ch, note));
		}
	}
}

void Station::FlushLiveHeldMidiNotesForDevice(const std::string& deviceName) noexcept
{
	if (deviceName.empty()) return;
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

std::vector<JobAction> Station::_CommitChanges()
{
	if (const auto request = _firstMasterRecording.load(); request &&
		request->Timing.Version <= _firstMasterRecordingConsumed.load(std::memory_order_acquire))
	{
		const auto status = _firstMasterRecordingStatus.load(std::memory_order_relaxed);
		if (status == 1u) _recordedMasterTake = request->Take;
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

		// Remove and add any children
		// (difference between back and front LoopTake buffer)
		std::vector<std::shared_ptr<LoopTake>> toAdd;
		std::vector<std::shared_ptr<LoopTake>> toRemove;
		std::copy_if(_backLoopTakes.begin(), _backLoopTakes.end(), std::back_inserter(toAdd), [&](const std::shared_ptr<LoopTake>& take) { return (std::find(_loopTakes.begin(), _loopTakes.end(), take) == _loopTakes.end()); });
		std::copy_if(_loopTakes.begin(), _loopTakes.end(), std::back_inserter(toRemove), [&](const std::shared_ptr<LoopTake>& take) { return (std::find(_backLoopTakes.begin(), _backLoopTakes.end(), take) == _backLoopTakes.end()); });

		for (auto& take : toAdd)
		{
			take->SetParent(GuiElement::shared_from_this());
			take->Init();
			_children.push_back(take);
		}

		for (auto& take : toRemove)
		{
			auto child = std::find(_children.begin(), _children.end(), take);
			if (_children.end() != child)
				_children.erase(child);
		}

		// Re-index children so _index values are consistent with TryGetChild lookups
		for (unsigned int i = 0; i < _children.size(); i++)
			_children[i]->SetIndex(i);

		_loopTakes = _backLoopTakes; // TODO: Undo?
	}

	if (_flipAudioBuffer)
	{
		_flipAudioBuffer = false;
		audioStateChanged = true;
		_audioBuffers = _backAudioBuffers;
		_audioMixers = _backAudioMixers;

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

	// Detect pending VST load/unload requests and queue a job for them.
	std::vector<JobAction> jobs;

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

	GuiElement::_CommitChanges();
	return jobs;
}

std::vector<JobAction> Station::TakeRackGroupJobs()
{
	_FinalizeAcceptedRackCaptures();
	_ArmUnassignedTemplate();
	std::vector<JobAction> jobs;
	for (const auto& load : _rackGroupLoads)
	{
		if (load->Dispatched) continue;
		if (load->ReturnedChain)
		{
			if (_audioCompletedStateGeneration.load(std::memory_order_acquire) < _returnRackAfterGeneration) continue;
			const auto state = _AudioStateSnapshot();
			if (state && std::ranges::any_of(state->Midi.RetiredMidiDestinations, [&](const auto& destination) {
				return !destination->RetirementReleased.load(std::memory_order_acquire)
					&& load->ReturnedChain->ContainsPlugin(destination->Plugin.get());
			})) continue;
		}
		load->TargetFormat = _RackGroupFormat();
		JobAction job;
		job.JobActionType = JobAction::JOB_LOADVSTRACK;
		job.SourceId = Id();
		job.Receiver = ActionReceiver::shared_from_this();
		job.VstRackLoad = load;
		jobs.push_back(std::move(job));
		load->Dispatched = true;
	}

	return jobs;
}

std::vector<std::shared_ptr<vst::RackGroupLoadResult>> Station::TakeAutomaticRackLoadResults()
{
	return std::exchange(_automaticRackLoadResults, {});
}

void Station::_ReportAutomaticRackFailure(base::SelectDepth depth, const std::string& diagnostic)
{
	auto result = std::make_shared<vst::RackGroupLoadResult>();
	result->State = vst::RackGroupLoadResult::Status::Failed;
	result->Depth = depth;
	result->Diagnostic = diagnostic;
	result->TemplateRevision = _activeRackTemplateRevision;
	_automaticRackLoadResults.push_back(std::move(result));
}

void Station::_AfterChildrenCommit()
{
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

void Station::_PublishLoopTakeSnapshot()
{
	auto state = std::make_shared<LoopTakeSnapshot>();
	const auto& takes = (_HasUncommittedChanges() && _flipTakeBuffer) ?
		_backLoopTakes :
		_loopTakes;
	state->reserve(takes.size());
	for (const auto& take : takes)
		state->push_back(take);
	_loopTakeSnapshot.store(std::move(state), std::memory_order_release);
}

bool Station::_PublishAudioState(const StationRackPublication* rack, const vst::VstChain* requiredChain,
	const LoopTake* removedTake)
{
	const auto stationChain = rack ? rack->Chain :
		(_rackState.Inactive() || _rackState.LatencySuspended()) ? nullptr : _rackState.ActiveChain();
	const auto& stationRoutes = rack ? rack->Routes : _rackState.ChannelRoutes();
	const auto stationMask = rack ? rack->AllowedChannels : _allowedMidiChannelMask.load(std::memory_order_acquire);
	auto state = std::make_shared<AudioState>();
	state->Generation = _nextAudioStateGeneration++;
	state->OwnedLoopTakes = _loopTakes;
	std::erase_if(state->OwnedLoopTakes, [&](const auto& take) {
		return take.get() == removedTake || take->IsCaptureCancelled();
	});
	state->LoopTakes.reserve(state->OwnedLoopTakes.size());
	for (const auto& take : state->OwnedLoopTakes)
		state->LoopTakes.push_back(take);
	state->AudioMixers = _audioMixers;
	state->AudioBuffers = _audioBuffers;
	const auto previous = _AudioStateSnapshot();
	if (_activeRackTemplate) state->ActiveTemplateChain = _activeRackTemplate->Chain;
	if (previous)
	{
		state->CapturedRackDelays = previous->CapturedRackDelays;
		for (const auto& tail : previous->RackOutputTails)
			if (tail->Remaining.load(std::memory_order_acquire)) state->RackOutputTails.push_back(tail);
		// The destination continues through the same delay line as the live rack.
		// Draining it alongside fresh tail samples would sum two time coordinates.
		for (const auto& capture : _capturedRacks)
		{
			if (capture.CopyForSharedPlayback) continue;
			const auto installed = capture.Installed.lock();
			if (!installed || std::ranges::find(state->CapturedRackDelays, installed, &LoopTake::RackOutputDelay::Chain)
				!= state->CapturedRackDelays.end()) continue;
			const auto lane = std::ranges::find(previous->TransientGroups, installed, &RackRenderLane::Chain);
			if (lane == previous->TransientGroups.end()) continue;
			auto channels = lane->Compensation;
			if (capture.AudioOwner && channels.size() > 1u)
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
				std::make_shared<const audio::PlaybackDelay::Channels>(std::move(channels)), lane->PathLatencySamps, capture.IngressIndex});
		}
	}
	std::vector<midi::MidiDelivery::PreparedRack> childRacks;
	std::vector<midi::MidiDelivery::SourceGroup> sources;
	const auto renderWidth = static_cast<unsigned int>(state->AudioBuffers.size());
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
	const auto appendLive = [&](const LiveRackGroup& group, base::SelectDepth depth, bool activeTemplate) {
		if (!group.Chain || group.Configuration.Entries.empty()
			|| group.Configuration.Channel < 1u || group.Configuration.Channel > 16u) return true;
		if (!_LiveRackLatencyFeasible(*group.Chain, legacyLatency))
		{
			if (requiredChain == group.Chain.get()) return false;
			state->LatencySuspendedLiveGroups.push_back(group.Chain);
			return true;
		}
		const auto instrument = _FirstTemplateInstrument(*group.Chain);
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
	if (_activeRackTemplate)
	{
		const auto rackCount = childRacks.size();
		if (!appendLive(*_activeRackTemplate, base::DEPTH_STATION, true)) return false;
		const auto reserved = _activeRackTemplate->Configuration.Channel;
		if (reserved && childRacks.size() == rackCount)
		{
			// Keep the reservation explicit while the sound is unavailable.
			auto& rack = childRacks.emplace_back();
			rack.EnabledChannels = static_cast<std::uint16_t>(1u << (reserved - 1u));
			rack.ActiveTemplate = true;
		}
	}
	for (const auto depth : {base::DEPTH_LOOPTAKE, base::DEPTH_LOOP})
		for (const auto& group : LiveRackGroups(depth))
			if (!appendLive(group, depth, false)) return false;
	const auto qualifyRecordedRack = [&](midi::MidiDelivery::PreparedRack& rack) {
		const auto capture = std::find_if(_capturedRacks.begin(), _capturedRacks.end(),
			[&](const auto& entry) { return entry.Installed.lock() == rack.Chain; });
		if (capture == _capturedRacks.end() || capture->CopyForSharedPlayback || capture->Monitor.expired()) return;
		rack.WaitForLiveRelease = true;
		rack.AdmittedMonitor = capture->Monitor.lock();
		rack.MonitorChannel = capture->Channel;
	};
	for (const auto& take : state->OwnedLoopTakes)
	{
		const auto render = take->PrepareRenderState(state->CapturedRackDelays);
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
		const auto& streams = take->GetMidiLoops();
		const auto& channels = take->MidiLoopChannels();
		for (auto index = std::size_t{0u}; index < std::min(streams.size(), channels.size()); ++index)
			if (const auto& stream = streams[index])
				if (const auto bound = _sharedTemplateRoutes.find(stream->Id()); bound != _sharedTemplateRoutes.end())
					source.SharedTemplateRoutes.push_back({stream.get(), bound->second, channels[index]});
		// A newly playing capture can cross its first seam before the job pump
		// installs the admitted child rack. Keep that stream off the fallback
		// route until the same publication can include its own processor.
		for (const auto& capture : _capturedRacks)
			if (!capture.Retry && (capture.Source || capture.Job) && capture.Take.lock() == take && capture.Installed.expired())
				std::erase(source.Sources, capture.Stream.lock());
		const auto width = render->Audio ? static_cast<unsigned int>(render->Audio->VstBlockPtrs.size()) : 0u;
		const auto takeAlignment = render->OutputDelay
			? std::optional{static_cast<std::uint64_t>(legacyLatency) + render->OutputPathLatencySamps} : std::nullopt;
		if (render->Chain && render->Chain->NumPlugins())
		{
			childRacks.push_back({render->Chain, take.get(), nullptr, width,
				take->AllowedMidiChannelMask(), take->MidiChannelRoutes()});
			childRacks.back().AudioCompensationPath = takeAlignment;
			assignCapturedMidiSource(childRacks.back(), take->CapturedMidiStreamId());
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
				if (const auto input = _FirstTemplateInstrument(*lane.Chain))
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
	if (!_midiDelivery.Prepare(state->Midi, previous ? &previous->Midi : nullptr,
		legacyChain, state->OwnedLoopTakes, stationMask, stationRoutes, renderWidth, childRacks, sources))
		{
		_midiRoutingDiagnostic = "Routing update is too large. Remove a plugin, take or MIDI route and try again. Previous routing remains active.";
		return false;
	}
	_midiRoutingDiagnostic = state->LatencySuspendedLiveGroups.empty() ? "" : "A live rack is paused because it exceeds the playback latency budget.";

	state->VstRenderChannels = static_cast<unsigned int>(state->AudioBuffers.size());
	for (const auto& destination : state->Midi.MidiDestinations) state->VstRenderChannels = std::max(state->VstRenderChannels, destination->RenderChannels);
	for (const auto& destination : state->Midi.RetiredMidiDestinations) state->VstRenderChannels = std::max(state->VstRenderChannels, destination->RenderChannels);
	state->InstrumentScratch.resize(state->VstRenderChannels * constants::MaxBlockSize);
	state->InstrumentPtrs.resize(state->VstRenderChannels, nullptr);
	for (auto i = 0u; i < state->VstRenderChannels; ++i)
		state->InstrumentPtrs[i] = state->InstrumentScratch.data() + (static_cast<size_t>(i) * constants::MaxBlockSize);
	state->VstBlockScratch.resize(state->VstRenderChannels * constants::MaxBlockSize);
	state->VstBlockPtrs.resize(state->VstRenderChannels, nullptr);
	for (auto i = 0u; i < state->VstRenderChannels; i++)
		state->VstBlockPtrs[i] = state->VstBlockScratch.data() + (static_cast<size_t>(i) * constants::MaxBlockSize);
	const auto prepareLane = [&](RackRenderLane& lane) {
		auto width = renderWidth;
		for (std::size_t index = 0u; index < lane.Chain->NumPlugins(); ++index)
			if (const auto plugin = lane.Chain->GetPlugin(index)) width = std::max(width, plugin->HostedChannelCount());
		lane.Samples.resize(static_cast<std::size_t>(width) * constants::MaxBlockSize);
		lane.Channels.resize(width);
		for (auto channel = 0u; channel < width; ++channel)
			lane.Channels[channel] = lane.Samples.data() + static_cast<std::size_t>(channel) * constants::MaxBlockSize;
	};
	for (auto* lanes : {&state->StationGroups, &state->TransientGroups})
		for (auto& lane : *lanes)
		{
			prepareLane(lane);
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
	return true;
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
	_automationPlayback.Collect();
	// The frame owner reclaims automation point versions even when MIDI produces
	// no further edits. These prepared states also cover takes pending retirement.
	const auto collectAutomationPoints = [](const std::shared_ptr<const AudioState>& state)
	{
		if (!state) return;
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
	if (current && current->Midi.RetiredMidiQueueCancelled.load(std::memory_order_acquire))
		_PublishAudioState(); // Off callback: drop one-generation retirement pins.
}

void Station::_ArrangeChildren()
{
	auto numTakes = (unsigned int)_backLoopTakes.size();

	auto takeHeight = _CalcTakeHeight(_sizeParams.Size.Height, numTakes);
	utils::Size2d takeSize = { _sizeParams.Size.Width - (2 * _Gap.Width), static_cast<unsigned int>((std::max)(1, static_cast<int>(takeHeight) - 2 * static_cast<int>(_Gap.Height))) };

	auto takeCount = 0;
	for (auto& take : _backLoopTakes)
	{
		take->SetPosition({ 0, (int)(_Gap.Height + (takeCount * takeHeight)) });
		take->SetSize(takeSize);
		take->SetModelPosition({ 0.0f, (float)(takeCount * takeHeight), 0.0f });
		take->SetModelScale(1.0);

		takeCount++;
	}
}

GuiRackParams Station::_GetRackParams(utils::Size2d size)
{
	GuiRackParams rackParams;
	rackParams.EnableVstControl = true;
	rackParams.EnableStationLabel = true;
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

bool Station::_ReturnDitchedTakeRack(const std::shared_ptr<LoopTake>& take)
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
	if (published && _HasSharedTemplateRecordings(saved.SuccessorGroup))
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
	if (!_PublishAudioState(nullptr, nullptr, take.get()))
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
	_returnRackAfterGeneration = _AudioStateSnapshot()->Generation;
	_initialTemplateEntries = saved.InitialEntries;
	_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Return, saved.Rack));
	_activeRackLoad->ReturnedChain = chain;
	_activeRackLoad->InitialEntries = std::move(saved.InitialEntries);
	_activeRackLoad->CapturedEntries = std::move(saved.LiveEntries);
	return true;
}

void Station::_DitchLoopTake(std::shared_ptr<LoopTake>& take, TakeRemoval reason) noexcept
{
	const bool returnedRack = reason == TakeRemoval::PerformanceDitch && _ReturnDitchedTakeRack(take);
	if (_takeRackReturn && _takeRackReturn->Take.lock() == take) _takeRackReturn.reset();
	const bool flushLiveHeld = reason != TakeRemoval::SourceLoss && !returnedRack;
	std::erase_if(_capturedRacks, [&](const auto& capture) {
		if (capture.Take.lock() != take) return false;
		std::erase(_rackGroupLoads, capture.Job);
		return true;
	});
	if (const auto request = _firstMasterRecording.load(); request && request->Take == take)
		request->Clock->CancelRecordingSeedOnOwner(request->Timing.Version);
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
	const auto match = std::find(_backLoopTakes.begin(), _backLoopTakes.end(), take);
	if (match != _backLoopTakes.end())
	{
		_backLoopTakes.erase(match);
		_ArrangeChildren();
		_flipTakeBuffer = true;
		_changesMade = true;
		_PublishLoopTakeSnapshot();
		_loopTakeRevision.fetch_add(1u, std::memory_order_release);
	}
	RebuildAutomationDispatch();
}

const std::vector<Station::LiveRackGroup>& Station::LiveRackGroups(base::SelectDepth depth) const
{
	return _liveRackGroups[depth == base::DEPTH_LOOPTAKE || depth == base::DEPTH_LOOP ? depth : base::DEPTH_STATION];
}

bool Station::RemoveLiveRackGroup(base::SelectDepth depth, const std::string& groupId)
{
	if (MembershipRemoving() || (depth != base::DEPTH_LOOPTAKE && depth != base::DEPTH_LOOP)) return false;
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
	if (chain && !_PublishAudioState())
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
	_changesMade = true;
	return true;
}

std::optional<std::vector<io::JamFile::VstRackGroup>> Station::LiveRackEntriesAfterReadersStopped(base::SelectDepth depth,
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

bool Station::CaptureRackTemplate(const std::string& pluginId, std::vector<io::JamFile::VstEntry>& output) const
{
	return _rackState.CaptureTemplate(pluginId, output);
}

bool Station::SetRackTemplate(std::vector<io::JamFile::VstEntry> entries)
{
	if (MembershipRemoving() || entries.empty() || entries.size() > MaxRackPlugins) return false;
	_rackTemplate = std::move(entries);
	_rackTemplateDiagnostic.clear();
	_changesMade = true;
	return true;
}

base::SelectDepth Station::RackDepthForMode(io::JamFile::VstRackMode mode) noexcept
{
	using Mode = io::JamFile::VstRackMode;
	switch (mode)
	{
	case Mode::NewRackPerTake: return base::DEPTH_LOOPTAKE;
	case Mode::NewRackPerLoop: return base::DEPTH_LOOP;
	default: return base::DEPTH_STATION;
	}
}

bool Station::SetRackMode(io::JamFile::VstRackMode mode)
{
	if (MembershipRemoving() || mode == _rackMode) return false;
	_rackMode = mode;
	_changesMade = true;
	return true;
}

std::optional<std::size_t> Station::_FirstTemplateInstrument(const vst::VstChain& chain)
{
	for (auto index = std::size_t{0u}; index < chain.NumPlugins(); ++index)
	{
		const auto plugin = chain.GetPlugin(index);
		if (plugin && plugin->Role() == vst::RenderRole::Instrument && plugin->MidiInput().Known && plugin->MidiInput().Notes)
			return index;
	}
	return {};
}

unsigned int Station::_FirstRackChannelCursor() const noexcept
{
	const auto& routes = _rackState.ChannelRoutes();
	for (auto channel = static_cast<unsigned int>(routes.size()); channel > 0u; --channel)
		if (!routes[channel - 1u].PluginIds.empty()) return channel;
	return 0u;
}

bool Station::TemplateChannelReserved(unsigned int zeroBasedChannel) const noexcept
{
	if (zeroBasedChannel >= 16u) return false;
	const auto channel = zeroBasedChannel + 1u;
	return (_activeRackTemplate && _activeRackTemplate->Configuration.Channel == channel)
		|| (_activeRackLoad && _activeRackLoad->Configuration.Channel == channel);
}

bool Station::SetActiveRackTemplateChannel(const std::string& groupId, std::uint64_t revision, unsigned int channel)
{
	const auto reject = [&](const char* reason) {
		_rackTemplateDiagnostic = "MIDI ch " + std::to_string(channel) + ": " + reason;
		return false;
	};
	if (channel < 1u || channel > 16u || MembershipRemoving() || !_activeRackTemplate ||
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
		return !capture.SharedTemplate && capture.Source == active.Chain;
	})) return reject("the active rack is reserved by a recording or a load.");
	if (_OccupiedRackChannels() & (1u << (channel - 1u))) return reject("the channel is occupied.");

	active.Configuration.Channel = channel;
	if (!_PublishAudioState(nullptr, active.Chain.get()))
	{
		active.Configuration.Channel = previous;
		return reject("the MIDI route could not be published.");
	}
	++_activeRackTemplateRevision;
	_rackTemplateDiagnostic.clear();
	_changesMade = true;
	return true;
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
	for (const auto depth : {base::DEPTH_LOOPTAKE, base::DEPTH_LOOP})
		for (const auto& group : LiveRackGroups(depth)) occupy(group.Configuration.Channel);
	for (const auto& take : _backLoopTakes)
	{
		if (!take || take.get() == removedTake) continue;
		occupyRoutes(take->MidiChannelRoutes());
		for (const auto& loop : take->GetLoops())
			if (loop) occupyRoutes(loop->MidiChannelRoutes());
		for (const auto& rack : take->MidiStreamRacks()) occupy(rack.Channel + 1u);
	}
	if (_activeRackTemplate) occupy(_activeRackTemplate->Configuration.Channel);
	for (const auto& load : _rackGroupLoads) occupy(load->Configuration.Channel);
	return occupied;
}

std::shared_ptr<vst::RackGroupLoadResult> Station::_QueueActiveRack(ActiveRackLoad kind,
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
	_QueueRackGroup(load);
	_rackTemplateDiagnostic.clear();
	return load->Result;
}

bool Station::HasPendingRackWorkForSave() const
{
	// Active rack work includes successor publication and Ditch returns. A
	// capture handoff can still be pending after the trigger has finished.
	return _activeRackLoad || std::ranges::any_of(_capturedRacks, [](const auto& capture) {
		const auto take = capture.Take.lock();
		return capture.Source && !capture.Retry && take && !take->IsCaptureCancelled()
			&& (capture.Job || (!take->FirstMasterActivationPending() && take->HasCompletedTimingMaterial()));
	});
}

bool Station::CaptureActiveRackAfterReadersStopped(const vst::SavedStateLookup* savedState,
	std::optional<io::JamFile::VstRackGroup>& output) const
{
	output.reset();
	if (!_activeRackTemplate) return true;
	output = _activeRackTemplate->Configuration;
	return !_activeRackTemplate->Chain || vst::RackState::CaptureEntries(*_activeRackTemplate->Chain,
		output->Entries, vst::RackState::StateCapture::ReadersStopped, savedState);
}

std::shared_ptr<vst::RackGroupLoadResult> Station::EditActiveRackTemplate(std::vector<io::JamFile::VstEntry> entries)
{
	if (MembershipRemoving()) return {};
	if (_activeRackLoad || (_activeRackTemplate && _activeRackTemplate->Chain && std::ranges::any_of(_capturedRacks,
		[&](const auto& capture) { return !capture.SharedTemplate && capture.Source == _activeRackTemplate->Chain; })))
	{
		_rackTemplateDiagnostic = "The active rack is preparing a load or reserved by a recording.";
		return {};
	}
	if (entries.size() > MaxRackPlugins)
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

void Station::_ArmUnassignedTemplate()
{
	if (_activeRackLoad || !_activeRackTemplate || !_activeRackTemplate->Chain || _activeRackTemplate->Configuration.Channel)
		return;
	const auto instrument = _FirstTemplateInstrument(*_activeRackTemplate->Chain);
	if (!instrument) return;
	const auto channel = vst::RackState::NextGroupChannel(_FirstRackChannelCursor(), _OccupiedRackChannels());
	if (!channel) return;
	_activeRackTemplate->Configuration.Channel = *channel;
	if (!_PublishAudioState(nullptr, _activeRackTemplate->Chain.get()))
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

std::shared_ptr<vst::RackGroupLoadResult> Station::InstantiateRackTemplate()
{
	if (MembershipRemoving()) return {};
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
		return !capture.SharedTemplate && capture.Source == active.Chain;
	}))
	{
		_rackTemplateDiagnostic = "The active rack is reserved by a recording.";
		return {};
	}
	if (_rackState.Inactive() || _rackState.LatencySuspended()
		|| _rackState.RackSlotCount() + active.Configuration.Entries.size() > MaxRackPlugins)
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

std::shared_ptr<vst::RackGroupLoadResult> Station::_QueueLiveRackCopy(base::SelectDepth depth,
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
	_QueueRackGroup(std::move(load));
	_rackTemplateDiagnostic.clear();
	return result;
}

void Station::RestoreRackTemplates(std::optional<std::vector<io::JamFile::VstEntry>> rackTemplate,
	std::vector<io::JamFile::VstRackGroup> liveTakeRacks, std::vector<io::JamFile::VstRackGroup> liveLoopRacks,
	io::JamFile::VstRackMode mode, std::optional<io::JamFile::VstRackGroup> activeRack,
	bool adoptLegacyRack, std::map<std::string, std::string> sharedTemplateRoutes)
{
	_rackTemplate = std::move(rackTemplate);
	_rackMode = mode;
	_sharedTemplateRoutes = std::move(sharedTemplateRoutes);
	_PruneSharedTemplateRoutes();
	const auto valid = [](const auto& group) {
		return group.Channel <= 16u && !group.Entries.empty() && group.Entries.size() <= MaxRackPlugins;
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
			_QueueRackGroup(std::move(load));
		}
	};
	restore(base::DEPTH_LOOPTAKE, liveTakeRacks);
	restore(base::DEPTH_LOOP, liveLoopRacks);
	if (!activeRack && adoptLegacyRack)
	{
		_legacyTemplateDepth = RackDepthForMode(mode);
		_AdoptAvailableLegacyTemplate();
		if (!_sharedTemplateRoutes.empty()) _PublishAudioState();
		return;
	}
	if (!activeRack || !valid(*activeRack))
	{
		if (!_sharedTemplateRoutes.empty()) _PublishAudioState();
		return;
	}
	ensureIdentities(*activeRack);
	const auto occupied = _OccupiedRackChannels();
	if (activeRack->Channel && (occupied & (1u << (activeRack->Channel - 1u)))) activeRack->Channel = 0u;
	_activeRackTemplate = LiveRackGroup{*activeRack, nullptr};
	_initialTemplateEntries = activeRack->Entries;
	_PublishAudioState();
	_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Restore, std::move(*activeRack)));
}

void Station::_AdoptAvailableLegacyTemplate()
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
			selected.Configuration.Channel = vst::RackState::NextGroupChannel(_FirstRackChannelCursor(), occupied).value_or(0u);
		_activeRackTemplate = std::move(selected);
		const auto& active = *_activeRackTemplate;
		if (!_PublishAudioState(nullptr, active.Configuration.Channel ? active.Chain.get() : nullptr))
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
		RebuildAutomationDispatch();
		return;
	}
	_legacyTemplateDepth.reset();
	if (!_rackTemplate || _rackTemplate->empty() || _rackTemplate->size() > MaxRackPlugins) return;
	io::JamFile::VstRackGroup fallback{0u, *_rackTemplate};
	vst::RackState::AssignGroupIdentities(fallback.Entries);
	_activeRackTemplate = LiveRackGroup{fallback, nullptr};
	_initialTemplateEntries = fallback.Entries;
	_automaticRackLoadResults.push_back(_QueueActiveRack(ActiveRackLoad::Restore, std::move(fallback)));
}

bool Station::RestoreStationRackGroup(std::vector<io::JamFile::VstEntry> entries)
{
	vst::RackGroupLoad load;
	load.Configuration.Entries = std::move(entries);
	load.TargetFormat = _RackGroupFormat();
	load.PrepareOnUiThread();
	const auto& chain = load.PreparedChain;
	if (!_rackState.StageGroup(load.Configuration, chain, 0u)) return false;
	_rackState.CommitChain();
	load.Installed = !!chain;
	const auto& routes = _rackState.ChannelRoutes();
	for (unsigned int channel = 1u; channel <= routes.size(); ++channel)
	{
		const auto& ids = routes[channel - 1u].PluginIds;
		if (std::any_of(load.Configuration.Entries.begin(), load.Configuration.Entries.end(), [&](const auto& entry) {
			return std::find(ids.begin(), ids.end(), entry.Id) != ids.end();
		})) _lastRackGroupChannels[base::DEPTH_STATION] = channel;
	}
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

bool Station::_PromoteActiveRack(std::optional<LiveRackGroup> replacement)
{
	if (!_activeRackTemplate || !_activeRackTemplate->Chain || !_activeRackTemplate->Configuration.Channel
		|| _rackState.LatencySuspended()) return false;
	auto outgoing = std::exchange(_activeRackTemplate, std::move(replacement));
	const auto channel = outgoing->Configuration.Channel;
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
	const auto publish = [&](const auto& chain, const auto& routes) {
		const StationRackPublication rack{chain, routes, mask};
		const auto required = _activeRackTemplate && _activeRackTemplate->Configuration.Channel ? _activeRackTemplate->Chain.get() : nullptr;
		return _RackLatencyFeasible(*chain) && _PublishAudioState(&rack, required);
	};
	if (!_rackState.StageGroup(outgoing->Configuration, outgoing->Chain, retired, publish))
	{
		_activeRackTemplate = std::move(outgoing);
		return false;
	}
	_rackState.CommitChain();
	_allowedMidiChannels = std::move(allowed);
	_allowedMidiChannelMask.store(mask, std::memory_order_release);
	return true;
}

void Station::_CompleteActiveRack(const std::shared_ptr<vst::RackGroupLoad>& load)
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
	if (!removing && (load->TargetFormat != _RackGroupFormat() || !chain))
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
		active.Channel = vst::RackState::NextGroupChannel(_FirstRackChannelCursor(), _OccupiedRackChannels()).value_or(0u);
	if (!instrumentIndex) active.Channel = 0u;
	const auto required = active.Channel ? chain.get() : nullptr;
	auto prior = _activeRackTemplate;
	if (prior && prior->Chain && kind == ActiveRackLoad::Edit
		&& _HasSharedTemplateRecordings(prior->Configuration.Entries.front().GroupId))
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
		if (!_PublishAudioState(nullptr, required))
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
	_changesMade = true;
	RebuildAutomationDispatch();
}

void Station::_AdmitCapturedRack(const TriggerAction& action, const std::shared_ptr<LoopTake>& take,
	std::optional<std::uint32_t> triggerSample)
{
	if (action.MidiInputDevices.empty()) return;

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
				_rackTemplateDiagnostic = "The recording has multiple possible MIDI rack channels.";
				std::cerr << "[VST][record] " << _rackTemplateDiagnostic << '\n';
				return;
			}
			channel = candidate;
			route = ResolveLiveRack(candidate);
		}
	}
	if (!route || !route->Transient) return;
	const bool activeTemplate = _activeRackTemplate && _activeRackTemplate->Chain == route->Chain;
	const auto depth = activeTemplate ? RackDepthForMode(_rackMode) : route->Depth;
	const bool sharedTemplate = activeTemplate && depth == base::DEPTH_STATION;
	if (!activeTemplate)
	{
		const auto& groups = LiveRackGroups(depth);
		if (!std::ranges::any_of(groups, [&](const auto& group) {
			return group.Chain == route->Chain && group.Configuration.Channel == channel + 1u;
		})) return;
	}
	if (!sharedTemplate && std::ranges::any_of(_capturedRacks,
		[&](const auto& capture) { return !capture.SharedTemplate && capture.Source == route->Chain; })) return;

	auto stream = take->ResolveCapturedMidiStream(channel, device);
	auto audioLoop = depth == base::DEPTH_LOOP && !action.InputChannels.empty()
		? take->ResolveCapturedAudioLoop() : nullptr;
	if (!stream)
	{
		_rackTemplateDiagnostic = "The recording rack needs a unique MIDI capture stream.";
		std::cerr << "[VST][record] " << _rackTemplateDiagnostic << '\n';
		return;
	}
	const auto ingress = _FirstTemplateInstrument(*route->Chain);
	if (!ingress) return;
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
	capture.Monitor = route->Chain->GetPlugin(*ingress);
	capture.Source = sharedTemplate ? nullptr : route->Chain;
	capture.Depth = depth;
	capture.Channel = channel;
	capture.IngressIndex = *ingress;
	capture.AudioOwner = !!audioLoop;
	capture.ActiveTemplate = activeTemplate;
	capture.SharedTemplate = sharedTemplate;
	capture.OwnerRevision = audioLoop ? audioLoop->RackRevision() : take->RackRevision();
	if (sharedTemplate)
		_sharedTemplateRoutes.insert_or_assign(stream->Id(), _activeRackTemplate->Configuration.Entries.front().GroupId);
	_capturedRacks.push_back(std::move(capture));
}

void Station::_FinalizeAcceptedRackCaptures()
{
	std::erase_if(_capturedRacks, [&](const auto& capture) {
		const auto take = capture.Take.lock();
		if (take && !take->IsCaptureCancelled() && std::ranges::find(_backLoopTakes, take) != _backLoopTakes.end())
			return false;
		if (capture.SharedTemplate)
			if (const auto stream = capture.Stream.lock()) _sharedTemplateRoutes.erase(stream->Id());
		std::erase(_rackGroupLoads, capture.Job);
		return true;
	});
	for (auto& capture : _capturedRacks)
	{
		const auto take = capture.Take.lock();
		if (!capture.Source || capture.Job || capture.Retry || !take || take->FirstMasterActivationPending() ||
			!take->HasCompletedTimingMaterial() || (capture.ActiveTemplate && _activeRackLoad)) continue;
		if (_HandOffCapturedRack(capture)) continue;
		capture.Retry = true;
		_PublishAudioState();
		_ReportAutomaticRackFailure(capture.Depth,
			"The recording was retained with MIDI. Its live rack could not be transferred. Use Retry VST on the take.");
	}
}

bool Station::_HandOffCapturedRack(CapturedRack& capture, const vst::RackGroupLoad* capturedState)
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
		!vst::RackState::LatencyFeasible(*capture.Source, _RackFormat().MaxChildLatency)) return false;

	capture.CopyForSharedPlayback = active && _HasSharedTemplateRecordings(source.Configuration.Entries.front().GroupId);
	if (capture.CopyForSharedPlayback)
	{
		auto job = std::make_shared<vst::RackGroupLoad>();
		job->Configuration = source.Configuration;
		job->CaptureChain = capture.Source;
		job->Depth = capture.Depth;
		capture.Job = job;
		capture.Retry = false;
		_QueueRackGroup(std::move(job));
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
		_QueueRackGroup(std::move(job));
		return true;
	}

	const io::JamFile::MidiStreamRack configuration{source.Configuration.Entries,
		source.Configuration.Entries[capture.IngressIndex].Id};
	const auto publish = [&] { return _PublishAudioState(nullptr, capture.Source.get()); };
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
	RebuildAutomationDispatch();
	return true;
}

void Station::_QueueRestoredMidiStreamRacks(const std::shared_ptr<LoopTake>& take)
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
		_QueueRackGroup(std::move(job));
	}
}

bool Station::CanRetryCapturedRacks(const std::shared_ptr<LoopTake>& take) const
{
	return take && std::any_of(_capturedRacks.begin(), _capturedRacks.end(), [&](const auto& capture) {
		return capture.Retry && (capture.Source || capture.Job) && capture.Take.lock() == take;
	});
}

bool Station::RetryCapturedRacks(const std::shared_ptr<LoopTake>& take)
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
		_QueueRackGroup(std::move(job));
		queued = true;
	}
	return queued;
}

void Station::_CompleteCapturedRack(CapturedRack& capture, const std::shared_ptr<vst::VstChain>& chain,
	const std::shared_ptr<vst::IVstPlugin>& instrument)
{
	const auto take = capture.Take.lock();
	const auto stream = capture.Stream.lock();
	const auto loop = capture.AudioLoop.lock();
	const auto load = capture.Job;
	if (!take || !stream || take->IsCaptureCancelled() ||
		std::ranges::find(_backLoopTakes, take) == _backLoopTakes.end())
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
		if (!capture.CopyForSharedPlayback) return _PublishAudioState(nullptr, chain.get());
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
		|| !vst::RackState::LatencyFeasible(*chain, _RackFormat().MaxChildLatency) || !install())
	{
		capture.Installed.reset();
		capture.Retry = true;
		if (capture.CopyForSharedPlayback) capture.Job.reset();
		_PublishAudioState();
		_rackTemplateDiagnostic = "The recorded VST rack is unavailable. The capture was retained. Use Retry VST on the recorded take.";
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
	RebuildAutomationDispatch();
}

void Station::_QueueRackGroup(std::shared_ptr<vst::RackGroupLoad> load)
{
	load->StationId = Id();
	load->JamGeneration = _rackJamGeneration;
	_rackGroupLoads.push_back(std::move(load));
}

void Station::_CompleteRackGroup(const std::shared_ptr<vst::RackGroupLoad>& load)
{
	if (!load || load->JamGeneration != _rackJamGeneration || load->StationId != Id() ||
		std::find(_rackGroupLoads.begin(), _rackGroupLoads.end(), load) == _rackGroupLoads.end()) return;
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
		if (!_HandOffCapturedRack(*capture, load.get()))
		{
			capture->Retry = true;
			_PublishAudioState();
			_ReportAutomaticRackFailure(capture->Depth,
				"The recording was retained with MIDI. Its live rack could not be transferred. Use Retry VST on the take.");
		}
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
	const bool formatMatches = load->TargetFormat == _RackGroupFormat();
	auto prepared = std::move(load->PreparedChain);
	const auto chain = formatMatches ? prepared : nullptr;
	const auto fail = [&](std::string diagnostic) {
		_rackTemplateDiagnostic = std::move(diagnostic);
		std::cerr << "[VST][rack] Station '" << Name() << "' channel " << load->Configuration.Channel
			<< ": " << _rackTemplateDiagnostic << std::endl;
		if (load->Result)
		{
			load->Result->Diagnostic = _rackTemplateDiagnostic;
			load->Result->State = vst::RackGroupLoadResult::Status::Failed;
		}
		std::erase(_rackGroupLoads, load);
		if (load->Restoring) _AdoptAvailableLegacyTemplate();
	};
	std::shared_ptr<vst::IVstPlugin> firstInstrument;
	if (chain)
		for (std::size_t index = 0u; index < chain->NumPlugins(); ++index)
		{
			auto plugin = chain->GetPlugin(index);
			if (plugin->Role() != vst::RenderRole::Instrument) continue;
			const auto midi = plugin->MidiInput();
			if (!midi.Known || !midi.Notes) continue;
			firstInstrument = std::move(plugin);
			break;
		}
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
		const auto current = _AudioStateSnapshot();
		const auto retired = current ? current->Midi.RetiredMidiDestinations.size() : 0u;
		const auto channel = load->Configuration.Channel;
		auto allowed = _allowedMidiChannels;
		if (std::find(allowed.begin(), allowed.end(), static_cast<int>(channel)) == allowed.end())
		{
			allowed.push_back(static_cast<int>(channel));
			std::sort(allowed.begin(), allowed.end());
		}
		const auto mask = static_cast<std::uint16_t>(_allowedMidiChannelMask.load(std::memory_order_acquire)
			| (1u << (channel - 1u)));
		const auto publish = [&](const auto& replacement, const auto& routes) {
			const StationRackPublication rack{replacement, routes, mask};
			return _RackLatencyFeasible(*replacement) && _PublishAudioState(&rack);
		};
		if (_rackState.LatencySuspended() || !_rackState.StageGroup(load->Configuration, chain, retired, publish))
		{
			fail("The Station rack could not publish the reserved MIDI channel.");
			return;
		}
		_rackState.CommitChain();
		_allowedMidiChannels = std::move(allowed);
		_allowedMidiChannelMask.store(mask, std::memory_order_release);
		RebuildAutomationDispatch();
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
		if (!_PublishAudioState(nullptr, chain.get()))
		{
			if (load->Restoring) found->Chain.reset();
			else groups.erase(found);
			fail("The live rack could not publish its MIDI route.");
			return;
		}
	}
	load->Installed = true;
	if (!load->Restoring) _lastRackGroupChannels[load->Depth] = load->Configuration.Channel;
	if (load->Result)
	{
		load->Result->FirstInstrument = firstInstrument;
		load->Result->State = vst::RackGroupLoadResult::Status::Ready;
	}
	_rackTemplateDiagnostic.clear();
	std::erase(_rackGroupLoads, load);
	if (load->Restoring) _AdoptAvailableLegacyTemplate();
}

void Station::_CancelRackGroupLoads(bool preserveActiveLoad)
{
	const auto keep = preserveActiveLoad ? _activeRackLoad : nullptr;
	if (!keep) ++_rackJamGeneration;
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

std::optional<std::wstring> Station::TakeFailedInteractiveVstLoad(const std::string& identity)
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
	_rackTemplateDiagnostic.clear();
	const auto& current = _rackState.ChannelRoutes();
	for (auto channel = 0u; channel < routes.size(); ++channel)
		if (TemplateChannelReserved(channel) && current[channel].PluginIds != routes[channel].PluginIds
			&& !routes[channel].PluginIds.empty())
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
		if (current[channel].PluginIds.empty() && !routes[channel].PluginIds.empty())
		{
			_rackTemplateDiagnostic = "A VST rack load has reserved this MIDI channel.";
			return false;
		}
	}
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

bool Station::LoadVstPluginSynchronously(const std::wstring& path,
	const std::vector<std::uint8_t>& initialState,
	bool bypass, const std::string& stateId, bool audioEnabled, bool midiEnabled)
{
	return _rackState.LoadVstPluginSynchronously(path, initialState, bypass, stateId, _RackFormat(), Name(),
		[this] { _PublishAudioState(); }, audioEnabled, midiEnabled);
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

bool Station::TryGroupVstEntries(std::vector<io::JamFile::VstEntry>& output) const
{
	return _rackState.TryGroupVstEntries(output);
}

bool Station::TryRestoreGroupVstEntry(const io::JamFile::VstEntry& entry)
{
	return _rackState.TryRestoreGroupVstEntry(entry);
}

ActionResult Station::OnAction(JobAction action)
{
	if (MembershipRemoving()) return ActionResult::NoAction();
	if (action.JobActionType == JobAction::JOB_LOADVSTRACK)
	{
		_CompleteRackGroup(action.VstRackLoad);
		return ActionResult::NoAction();
	}
	const auto state = _AudioStateSnapshot();
	auto result = _rackState.OnAction(std::move(action), _RackFormat(), Name(),
		state ? state->Midi.RetiredMidiDestinations.size() : 0u);
	if (result.IsEaten) _changesMade = true;
	return result;
}

void engine::Station::BeginMembershipRemoval()
{
	SetMembershipRemoving(true);
	_CancelRackGroupLoads();
	if (const auto request = _firstMasterRecording.load())
		request->Clock->CancelRecordingSeedOnOwner(request->Timing.Version);
	for (const auto& take : GetLoopTakeSnapshot()) take->CancelCapture();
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
