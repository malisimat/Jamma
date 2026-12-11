#include "LoopTake.h"
#include "../vst/RackState.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <thread>

#include "../graphics/MidiModel.h"
#include "../io/NativeMidiSidecar.h"
#include "../midi/MidiNote.h"
#include "../midi/MidiBlockTiming.h"
#include "../midi/MidiIndexedOutputSink.h"
#include "../ninjam/NinjamLoopAlignment.h"
#include "../ninjam/NinjamTiming.h"

bool engine::LoopTake::_HasMidiQuantisationGestureModifiers(base::Action::Modifiers modifiers) noexcept
{
	return (base::Action::MODIFIER_CTRL & modifiers);
}

unsigned long engine::LoopTake::_NormalizeLoopIndex(long long index, unsigned long loopLength) noexcept
{
	if (0ul == loopLength)
		return 0ul;

	const auto length = static_cast<long long>(loopLength);
	auto normalized = index % length;
	if (normalized < 0)
		normalized += length;
	return static_cast<unsigned long>(normalized);
}

std::uint32_t engine::LoopTake::_NormalizeMidiLoopOffset(std::uint32_t offset,
	std::uint32_t loopLength) noexcept
{
	if (0u == loopLength)
		return 0u;

	return offset % loopLength;
}

unsigned long engine::LoopTake::_InitialMidiPlayIndex(unsigned long loopLength,
	int midiQuantisationErrorSamps) noexcept
{
	return _NormalizeLoopIndex(static_cast<long long>(midiQuantisationErrorSamps), loopLength);
}

bool engine::LoopTake::_AppendMidiEvent(const midi::MidiEvent& event,
	midi::MidiEvent* outEvents,
	std::size_t outCapacity,
	std::size_t& outCount) noexcept
{
	if (!outEvents || outCount >= outCapacity)
		return false;

	outEvents[outCount++] = event;
	return true;
}

std::size_t engine::LoopTake::_BuildRebasedMidiOverdubSourceEvents(const midi::MidiOverdubLoopState& state,
	midi::MidiEvent* outEvents,
	std::size_t outCapacity) noexcept
{
	if (!outEvents || 0u == outCapacity || 0u == state.SourceLoopLengthSamps)
		return 0u;

	const auto sourceLoopLength = state.SourceLoopLengthSamps;
	const auto sourceStart = _NormalizeMidiLoopOffset(state.SourceStartSample, sourceLoopLength);
	const auto rebaseOffset = (sourceLoopLength - sourceStart) % sourceLoopLength;
	std::size_t outCount = 0u;

	for (std::size_t i = 0u; i < state.SourceEventCount; ++i)
	{
		const auto& sourceEvent = state.SourceEvents[i];
		if (sourceEvent.sampleOffset >= sourceLoopLength)
			continue;
		if (sourceEvent.IsNoteOn() || sourceEvent.IsNoteOff())
			continue;

		auto mapped = sourceEvent;
		mapped.sampleOffset = _NormalizeMidiLoopOffset(sourceEvent.sampleOffset + rebaseOffset, sourceLoopLength);
		if (!_AppendMidiEvent(mapped, outEvents, outCapacity, outCount))
			return outCount;
	}

	const auto noteSpans = midi::MidiNote::ExtractSpans(
		state.SourceEvents.data(),
		state.SourceEventCount,
		sourceLoopLength);

	for (const auto& span : noteSpans)
	{
		if (span.DurationSamples == 0u) continue;
		const auto mappedStart = static_cast<std::uint32_t>((static_cast<std::uint64_t>(span.StartSample)
			+ rebaseOffset) % sourceLoopLength);
		const auto end = static_cast<std::uint64_t>(mappedStart) + span.DurationSamples;
		const auto mappedEnd = static_cast<std::uint32_t>(end % sourceLoopLength);
		auto flags = static_cast<std::uint8_t>(span.Flags & ~midi::MidiEvent::TriggerSeamEndpoint);
		if (end >= sourceLoopLength) flags |= midi::MidiEvent::TriggerSeamEndpoint;
		if (!_AppendMidiEvent(midi::MidiEvent::MakeNoteOn(mappedStart, span.Channel, span.Note, span.Velocity).WithFlags(flags), outEvents, outCapacity, outCount))
			return outCount;
		if (!_AppendMidiEvent(midi::MidiEvent::MakeNoteOff(mappedEnd, span.Channel, span.Note).WithFlags(flags), outEvents, outCapacity, outCount))
			return outCount;
	}

	midi::MidiNote::SortMidiEvents(outEvents, outCount);
	return outCount;
}

void engine::LoopTake::_DrainVstChain(std::shared_ptr<vst::VstChain> chain)
{
	if (!chain)
		return;
	for (size_t i = 0; i < chain->NumPlugins(); ++i)
	{
		auto plugin = chain->GetPlugin(i);
		if (plugin)
			vst::QueueForUiThreadDestroy(std::move(plugin));
	}
	chain.reset();
}

using namespace engine;
using base::Action;
using base::AudioSink;
using base::AudioSource;
using base::DrawContext;
using base::Drawable;
using base::DrawableParams;
using engine::Trigger;
using resources::ResourceLib;
using actions::ActionResult;
using actions::TriggerAction;
using actions::GuiAction;
using actions::JobAction;
using audio::AudioMixer;
using audio::AudioMixerParams;
using audio::MergeMixBehaviourParams;
using audio::WireMixBehaviourParams;
using gui::GuiRackParams;
using utils::Size2d;

const Size2d LoopTake::_Gap = { 6, 6 };
const Size2d LoopTake::_ToggleSize = { 64, 32 };
const Size2d LoopTake::_ToggleGap = { 6, 6 };

LoopTake::LoopTake(LoopTakeParams params,
	AudioMixerParams mixerParams) :
	Jammable(params),
	MultiAudioSink(),
	_flipLoopBuffer(false),
	_loopsNeedUpdating(false),
	_state(STATE_INACTIVE),
	_id(params.Id.empty() ? utils::GetGuid() : params.Id),
	_sourceId(""),
	_lastBufSize(constants::MaxBlockSize),
	_fadeSamps(params.FadeSamps),
	_sourceType(SOURCE_LOOPTAKE),
	_recordedSampCount(0),
	_endRecordSampCount(0),
	_endRecordSamps(0),
	_midiVisualPlayIndex(0ul),
	_midiVisualLoopLength(0ul),
	_isPunchInActive(false),
	_isMidiPunchInActive(false),
	_guiRack(nullptr),
	_masterMixer(nullptr),
	_loops(),
	_backLoops(),
	_midiLoops(),
	_midiLoopChannels(),
	_midiLoopDevices(),
	_midiRecordHeld(),
	_midiOverdubSession(),
	_midiLoopSnapshot(),
	_midiQuantisationPacked(midi::MidiQuantisationSettings().Pack()),
	_midiInheritedPhaseOffsetSamps(0),
	_midiTransportStartSamps(0u),
	_midiQuantisationUpdatePending(false),
	_audioMixers(),
	_backAudioMixers(),
	_audioBuffers(),
	_backAudioBuffers(),
	_vstChain(),
	_midiSeamMergeWindowMs(params.MidiSeamMergeWindowMs),
	_sampleRate(params.SampleRate),
	_vstPluginPaths(),
	_vstBlockScratch(),
	_vstBlockPtrs()
{
	_masterMixer = std::make_shared<AudioMixer>(mixerParams);
	_sourceRateHistoryWindow = static_cast<std::uint64_t>(params.SampleRate) * 2u + constants::MaxLoopFadeSamps + 128u;
	_sourceRateHistory.Prepare(static_cast<std::size_t>(_sourceRateHistoryWindow + 2u));
	_guiRack = std::make_shared<gui::GuiRack>(_GetRackParams(params.Size));

	_children.push_back(_guiRack);
	_takeCore = std::make_shared<graphics::TakeCoreModel>();

	_WireVuSliders();
	_PublishMidiLoopSnapshot();
	_PublishAudioState();
}

LoopTake::~LoopTake()
{
	_ReleaseReplacementSourceMute();
	_DrainVstChain(_vstChain.load(std::memory_order_acquire));
	_DrainVstChain(_backVstChain);
	for (const auto& rack : _midiStreamRacks) _DrainVstChain(rack.Chain);
}

std::optional<std::shared_ptr<LoopTake>> LoopTake::FromFile(LoopTakeParams takeParams, io::JamFile::LoopTake takeStruct, std::wstring dir)
{
	if (!io::JamFile::ValidSavedRouting(takeStruct.VstChain, takeStruct.MidiChannelRoutes)) return std::nullopt;
	for (const auto& loop : takeStruct.Loops)
		if (!io::JamFile::ValidSavedRouting(loop.VstChain, loop.MidiChannelRoutes)) return std::nullopt;

	auto mixerParams = GetMixerParams({ 100,100 }, audio::WireMixBehaviourParams());
	auto take = std::make_shared<LoopTake>(takeParams, mixerParams);
	take->_capturedMidiStreamId = std::move(takeStruct.CapturedMidiStreamId);
	take->RestoreRecordingPlaybackRate(takeStruct.RecordingPlaybackRate);
	take->_recordingBaselinePacked.store((static_cast<std::uint64_t>(takeStruct.RecordingMasterLengthSamps) << 32u)
		| takeStruct.RecordingBeatsPerInterval, std::memory_order_release);
	midi::MidiQuantisationSettings quantisation = take->MidiQuantisation();
	quantisation.Enabled = takeStruct.MidiQuantEnabled;
	if (takeStruct.BaseIntervalSamps && takeStruct.BaseDivisions)
	{
		quantisation.BaseIntervalSamps = static_cast<std::uint32_t>(*takeStruct.BaseIntervalSamps);
		quantisation.BaseDivisions = *takeStruct.BaseDivisions;
		take->SetMidiBaseGrid(quantisation.BaseIntervalSamps, quantisation.BaseDivisions);
	}
	quantisation.Fraction = midi::MidiQuantisation::ClampFractionIndex(takeStruct.MidiQuantFraction);
	quantisation.PhaseOffsetSamps = takeStruct.TakePhaseOffsetSamps;
	take->SetMidiQuantisation(quantisation);

	LoopParams loopParams;
	loopParams.Wav = "hh";

	bool hasAudioLoop = false;
	for (auto loopStruct : takeStruct.Loops)
	{
		auto loop = Loop::FromFile(loopParams, loopStruct, dir);
		
		if (loop.has_value())
		{
			if (!io::JamFile::ValidSavedRouting(loopStruct.VstChain, loopStruct.MidiChannelRoutes)) return std::nullopt;
			for (const auto& vstEntry : loopStruct.VstChain)
			{
				if (!loop.value()->LoadVstPluginSynchronously(utils::DecodeUtf8(vstEntry.Path), vstEntry.DecodeState(), vstEntry.Bypass, vstEntry.Id, vstEntry.AudioEnabled, vstEntry.MidiEnabled))
				{
					std::cout << "Load: failed VST for audio loop " << loopStruct.Name << "; preserved recoverable slot." << std::endl;
				}
			}

			loop.value()->RestoreMidiRouting(loopStruct.AllowedMidiChannels, loopStruct.MidiChannelRoutes);
			take->AddLoop(loop.value());
			if (const auto slider = take->_guiRack->GetChannelSlider(
				static_cast<unsigned int>(take->_backLoops.size() - 1u)))
			{
				slider->SetValue(loopStruct.Level, true);
			}
			hasAudioLoop = true;
		}
		else
			std::cout << "Load: skipped audio loop " << loopStruct.Name << std::endl;
	}

	LoopTake::MidiExportState midiState;
	midiState.Quantisation = quantisation;
	midiState.QuantisationTransportStartSamps = takeStruct.MidiQuantTransportStart;
	midiState.PlayIndex = takeStruct.MidiPlayIndex;
	midiState.SourcePosition = takeStruct.MidiSourcePosition;
	midiState.LoopLengthSamps = takeStruct.MidiPlayLength;
	midiState.BaseIntervalSamps = quantisation.BaseIntervalSamps;
	midiState.BaseDivisions = quantisation.BaseDivisions;
	for (const auto& streamStruct : takeStruct.MidiStreams)
	{
		std::ifstream stream(std::filesystem::path(dir) / utils::DecodeUtf8(streamStruct.SidecarPath), std::ios::binary);
		std::string error;
		auto sidecar = stream ? io::NativeMidiSidecar::FromStream(stream, &error) : std::nullopt;
		if (!sidecar.has_value())
		{
			std::cout << "Load: skipped MIDI sidecar " << streamStruct.SidecarPath
				<< (error.empty() ? "" : ": " + error) << std::endl;
			continue;
		}
		if (sidecar->LogicalLength != streamStruct.LogicalLength
			|| sidecar->AutomationGlobalSampleOrigin != streamStruct.AutomationGlobalSampleOrigin
			|| sidecar->AutomationGlobalSampleOrigin > std::numeric_limits<std::uint32_t>::max()
			|| sidecar->LogicalLength > io::JamFile::MaxLoopLengthSamps)
		{
			std::cout << "Load: skipped inconsistent MIDI sidecar " << streamStruct.SidecarPath << std::endl;
			continue;
		}
		if (midiState.LoopLengthSamps == 0ul)
			midiState.LoopLengthSamps = sidecar->LogicalLength;
		if (midiState.PlayIndex >= midiState.LoopLengthSamps)
		{
			std::cout << "Load: skipped MIDI sidecar with invalid shared cursor " << streamStruct.SidecarPath << std::endl;
			continue;
		}

		LoopTake::MidiStreamExport restored;
		restored.Channel = streamStruct.Channel;
		restored.Device = streamStruct.Device;
		restored.Id = streamStruct.Id;
		restored.Rack = streamStruct.Rack;
		restored.Loop.LoopLengthSamps = sidecar->LogicalLength;
        restored.Loop.LoopQuantisation.Enabled = streamStruct.MidiQuantEnabled;
        if (streamStruct.MidiQuantFraction)
            restored.Loop.LoopQuantisation.Fraction = midi::MidiQuantisation::ClampFractionIndex(*streamStruct.MidiQuantFraction);
        restored.Loop.LoopQuantisation.PhaseOffsetSamps = streamStruct.PhaseOffsetSamps;
		restored.Loop.AutomationGlobalSampleOrigin = static_cast<std::uint32_t>(sidecar->AutomationGlobalSampleOrigin);
		restored.Loop.EventCount = sidecar->Events.size();
		for (std::size_t eventIndex = 0u; eventIndex < sidecar->Events.size(); ++eventIndex)
		{
			const auto& event = sidecar->Events[eventIndex];
			restored.Loop.Events[eventIndex] = { event.SampleOffset, event.Status, event.Data1, event.Data2, event.Flags };
		}
		for (std::size_t laneIndex = 0u; laneIndex < sidecar->Lanes.size(); ++laneIndex)
		{
			const auto& lane = sidecar->Lanes[laneIndex];
			auto& restoredLane = restored.Loop.AutomationLanes[laneIndex];
			restoredLane.MatchKey = lane.Mapping == io::JamFile::AutomationLane::MappingType::Editor ?
				midi::AutomationMapping::MakeEditorMatchKey() :
				midi::AutomationMapping::MakeMatchKey(lane.Channel, lane.Controller);
			restoredLane.TargetParameterIndex = lane.TargetParameterIndex;
			restoredLane.SavedTarget = {lane.TargetScope, lane.TargetPluginId,
				lane.TargetPluginIndex, lane.TargetLoopIndex};
			restoredLane.PointCount = lane.Points.size();
			for (std::size_t pointIndex = 0u; pointIndex < lane.Points.size(); ++pointIndex)
				restoredLane.Points[pointIndex] = { static_cast<float>(lane.Points[pointIndex].Fraction),
					static_cast<float>(lane.Points[pointIndex].Value) };
			take->_pendingAutomationBindings.push_back({ midiState.Streams.size(), laneIndex,
				lane.TargetScope, lane.TargetPluginIndex, lane.TargetLoopIndex });
		}
		midiState.Streams.push_back(std::move(restored));
	}
	if (!midiState.Streams.empty() && !take->RestoreMidiFromExport(midiState))
	{
		std::cout << "Load: skipped MIDI state for take " << takeStruct.Name << std::endl;
		midiState.Streams.clear();
		take->ClearPendingAutomationBindings();
	}

	if (!io::JamFile::ValidSavedRouting(takeStruct.VstChain, takeStruct.MidiChannelRoutes)) return std::nullopt;
	for (const auto& vstEntry : takeStruct.VstChain)
	{
		if (!take->LoadVstPluginSynchronously(utils::DecodeUtf8(vstEntry.Path), vstEntry.DecodeState(), vstEntry.Bypass, vstEntry.Id, vstEntry.AudioEnabled, vstEntry.MidiEnabled))
		{
			std::cout << "Load: failed VST for take " << takeStruct.Name << "; preserved recoverable slot." << std::endl;
		}
	}

	take->RestoreMidiRouting(takeStruct.AllowedMidiChannels, takeStruct.MidiChannelRoutes);
	// Preserve an intentionally empty take; retain the existing skip behavior
	// when recorded content was declared but every asset failed to restore.
	if (!hasAudioLoop && midiState.Streams.empty()
		&& (!takeStruct.Loops.empty() || !takeStruct.MidiStreams.empty()))
	{
		std::cout << "Load: skipped empty take " << takeStruct.Name << std::endl;
		return std::nullopt;
	}
	if (!take->RestoreMixerLevels(takeStruct.MasterLevel, takeStruct.BusLevels))
		return std::nullopt;
    take->_restoredCompletedMaterial=take->TimingMaterialForRestore().second>0ul;
	return take;
}

AudioMixerParams LoopTake::GetMixerParams(utils::Size2d loopSize,
	audio::BehaviourParams behaviour)
{
	AudioMixerParams mixerParams;
	mixerParams.Size = { 110, loopSize.Height };
	mixerParams.Position = { 6, 6 };
	mixerParams.Behaviour = behaviour;

	return mixerParams;
}

void LoopTake::SetSize(utils::Size2d size)
{
	auto mixerParams = GetMixerParams(size,
		WireMixBehaviourParams());

	for (auto& mixer : _audioMixers)
	{
		mixer->SetSize(mixerParams.Size);
	}

	if (_guiRack)
		_guiRack->SetSize(size);

	GuiElement::SetSize(size);

	_ArrangeChildren();
}

void LoopTake::_PrepareSceneGeometry()
{
	const auto takeVisualScale = static_cast<float>(_masterMixer ? _masterMixer->UnmutedLevel() : 1.0);

	for (size_t i = 0; i < _loops.size(); ++i)
	{
		const auto channelVisualScale = (i < _audioMixers.size() && _audioMixers[i]) ?
			static_cast<float>(_audioMixers[i]->UnmutedLevel()) :
			1.0f;
		_loops[i]->SetMasterVisualScale(takeVisualScale * channelVisualScale * _parentVisualScale);
	}

	for (size_t i = 0; i < _backLoops.size(); ++i)
	{
		const auto channelVisualScale = (i < _backAudioMixers.size() && _backAudioMixers[i]) ?
			static_cast<float>(_backAudioMixers[i]->UnmutedLevel()) :
			1.0f;
		_backLoops[i]->SetMasterVisualScale(takeVisualScale * channelVisualScale * _parentVisualScale);
	}

	// One amplitude multiplier for every audio channel in this take. This only
	// contracts a dense/loud layer enough to fit; relative channel levels survive.
	float largestHalfHeight = 0.0f;
	const auto measureAudio = [&](const auto& loops, const auto& mixers) {
		for (size_t i = 0; i < loops.size(); ++i)
			if (const auto& loop = loops[i]; loop && loop->Model())
			{
				const auto channelGain = i < mixers.size() && mixers[i] ? mixers[i]->UnmutedLevel() : 1.0;
				const auto parentGain = static_cast<float>(channelGain) * takeVisualScale * _parentVisualScale;
				largestHalfHeight = (std::max)(largestHalfHeight, loop->UnfittedVisualHalfHeight(parentGain));
			}
	};
	measureAudio(_loops, _audioMixers);
	measureAudio(_backLoops, _backAudioMixers);
	const auto bandHeight = static_cast<float>(GetSize().Height) * 0.94f;
	const auto sceneHeightScale = LoopModel::FitSceneHeight(largestHalfHeight, bandHeight);
	for (const auto& loop : _loops) if (loop && loop->Model()) loop->Model()->SetSceneHeightScale(sceneHeightScale);
	for (const auto& loop : _backLoops) if (loop && loop->Model()) loop->Model()->SetSceneHeightScale(sceneHeightScale);

	// Apply all immutable note snapshots before choosing a shared pitch mapping.
	graphics::MidiModel::PitchRange range;
	for (const auto& loop : _midiLoops)
		if (const auto model = loop ? loop->Model() : nullptr)
		{
			const auto stream = model->PrepareSceneGeometry();
			if (!stream.Empty())
			{
				range.Low = (std::min)(range.Low, stream.Low);
				range.High = (std::max)(range.High, stream.High);
			}
		}
	for (const auto& loop : _midiLoops)
		if (const auto model = loop ? loop->Model() : nullptr)
			model->SetSceneLayout(static_cast<float>(GetSize().Height) * 0.94f /
				static_cast<float>(model->ModelScale()), range);
	_UpdateMidiModelRotation();
	for (const auto& loop : _midiLoops)
		if (loop && loop->Model()) loop->Model()->SetMuted(IsMuted());
	float nearest = std::numeric_limits<float>::max();
	for (const auto& loop : _loops)
		if (loop && loop->Model())
		{
			// Use the published mesh radius, including remote-loop scaling.
			nearest = (std::min)(nearest, loop->Model()->SceneInnerRadius() * static_cast<float>(loop->ModelScale()));
		}
	for (const auto& loop : _midiLoops)
		if (const auto model = loop ? loop->Model() : nullptr)
			nearest = (std::min)(nearest, model->SceneInnerRadius());
	const auto coreRadius = graphics::TakeCoreModel::OuterRadius(
		nearest == std::numeric_limits<float>::max() ? 40.0f : nearest);
	_takeCore->SetLayout(coreRadius, (std::min)(5.0f, static_cast<float>(GetSize().Height) * 0.08f),
		CurrentSelectDepth() == base::SelectDepth::DEPTH_LOOP);
	_takeCore->SetState(GlobalId(), IsSelected(), _isPicking3d, IsMuted());
	const auto depth = CurrentSelectDepth();
	_takeCore->SetVisible((depth == base::SelectDepth::DEPTH_LOOPTAKE ||
		depth == base::SelectDepth::DEPTH_LOOP) && coreRadius > 0.0f);
}

void LoopTake::Draw3d(DrawContext& ctx,
	unsigned int numInstances,
	base::DrawPass pass)
{
	_PrepareSceneGeometry();
	if (_isVisible && pass == base::PASS_SCENE)
	{
		auto& glCtx = dynamic_cast<graphics::GlDrawContext&>(ctx);
		const auto pos = ModelPosition();
		const auto scale = static_cast<float>(ModelScale());
		glCtx.PushMvp(glm::translate(glm::mat4(1.0f), glm::vec3(pos.X, pos.Y, pos.Z)));
		glCtx.PushMvp(glm::scale(glm::mat4(1.0f), glm::vec3(scale)));
		_takeCore->Draw3d(ctx, 1u, pass);
		glCtx.PopMvp();
		glCtx.PopMvp();
	}
	base::GuiElement::Draw3d(ctx, numInstances, pass);
}

unsigned int LoopTake::NumInputChannels(Audible::AudioSourceType source) const
{
	return (_HasUncommittedChanges() && _flipLoopBuffer) ?
		(unsigned int)_backLoops.size() :
		(unsigned int)_loops.size();
}

unsigned int LoopTake::NumOutputChannels(Audible::AudioSourceType source) const
{
	switch (source)
	{
	case Audible::AUDIOSOURCE_ADC:
	case Audible::AUDIOSOURCE_MONITOR:
	case Audible::AUDIOSOURCE_BOUNCE:
		return (_HasUncommittedChanges() && _flipLoopBuffer) ?
			(unsigned int)_backLoops.size() :
			(unsigned int)_loops.size();
	case Audible::AUDIOSOURCE_LOOPS:
	case Audible::AUDIOSOURCE_MIXER:
		return NumBusChannels();
	}

	return 0u;
}

unsigned int LoopTake::NumBusChannels() const
{
	if (nullptr != _guiRack)
		return _guiRack->NumOutputChannels();

	return 0u;
}

void LoopTake::Zero(unsigned int numSamps, Audible::AudioSourceType source)
{
	ZeroPrepared(numSamps,source,nullptr);
}

void LoopTake::ZeroPrepared(unsigned int numSamps,
	Audible::AudioSourceType source, const RenderState* prepared)
{
	if (_captureCancelled.load(std::memory_order_acquire))
		return;
	base::PublishedAudioSnapshot<const AudioState>::Lease lease;
	if (!prepared) lease = _BorrowAudioState();
	const auto* state = prepared ? prepared->Audio.get() : lease.get();
	if (!state) return;

	const auto channelCount = ((Audible::AUDIOSOURCE_ADC == source)
		|| (Audible::AUDIOSOURCE_MONITOR == source)
		|| (Audible::AUDIOSOURCE_BOUNCE == source)) ?
		static_cast<unsigned int>(state->Loops.size()) :
		static_cast<unsigned int>(state->AudioBuffers.size());
	for (auto chan = 0u; chan < channelCount; chan++)
	{
		auto channel = _InputChannelFromState(*state, chan, source);
		if (channel)
			channel->Zero(numSamps);
	}

	for (const auto& loop : state->Loops)
		if (loop) loop->Zero(numSamps);
}

void LoopTake::ConfigureTriggerCapture(const TriggerCaptureTiming& timing) noexcept
{
	_triggerCaptureTiming = timing;
	_triggerCaptureConfigured = true;
	_captureBoundaryStarted = false;
	_captureTransportOriginDeferred = false;
	_audioCaptureAdmitted.store(true, std::memory_order_relaxed);
}

void LoopTake::RestoreRecordingPlaybackRate(double rate) noexcept
{
	_recordingPlaybackRate.store(audio::PlaybackRate::IsValid(rate) ? rate : 1.0, std::memory_order_release);
	_recordingPlaybackRatePending.store(false, std::memory_order_release);
}

bool LoopTake::_InitialiseCaptureRateOrigin(const audio::PlaybackRateHistory& history,
	std::uint64_t effectiveStart) noexcept
{
	const auto rawOffset = _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps;
	if (rawOffset < 0 && static_cast<std::uint64_t>(-rawOffset) > effectiveStart) return false;
	const auto rawStart = rawOffset < 0 ? effectiveStart - static_cast<std::uint64_t>(-rawOffset)
		: effectiveStart + static_cast<std::uint64_t>(rawOffset);
	const auto content = history.Query(effectiveStart);
	const auto raw = history.Query(rawStart);
	if (!content || !raw) return false;
	_captureRateOrigin = content->Coordinate;
	_captureContentPhysicalOrigin = effectiveStart;
	_captureOutputLatencyProgress.reset();
	_captureMidiRateOrigin = raw->Coordinate;
	_captureMidiPhysicalOrigin = rawStart;
	return true;
}

void LoopTake::_ApplyRecordingRate(audio::PlaybackRateBlock& block, double recordingRate) noexcept
{
	block.SourceScale = 1.0 / recordingRate;
	// Equal stored rates are exactly unity, even when reciprocal multiplication
	// would round below one. Moving trajectories retain their common recurrence.
	if (block.InitialRate == recordingRate && block.TargetRate == recordingRate)
	{
		block.InitialRate = block.TargetRate = 1.0;
		block.SourceScale = 1.0;
	}
}

bool LoopTake::_SeedSourceRateHistory(const audio::PlaybackRateHistory& history, std::uint64_t first,
	std::uint64_t end, bool sourceRuler) noexcept
{
	while (first < end)
	{
		auto segment = history.DescribeAt(first);
		if (!segment) return false;
		segment->Frames = static_cast<unsigned int>((std::min)(static_cast<std::uint64_t>(segment->Frames), end - first));
		if (!sourceRuler)
		{
			_ApplyRecordingRate(*segment, RecordingPlaybackRate());
			if (segment->RemoteIntervalLengthSamps)
			{
				segment->InitialRate = segment->TargetRate = RecordingMasterLengthSamps()
					? static_cast<double>(RecordingMasterLengthSamps()) / segment->RemoteIntervalLengthSamps : 1.0;
				segment->SourceScale = 1.0;
			}
			segment->HasSourceTransition = _sourceTrajectoryInitialised
				&& (segment->RemoteIntervalLengthSamps != 0u) != _sourceFollowingRemote;
			segment->InitialSourceVelocity = _sourceTrajectoryInitialised ? _sourceVelocity
				: segment->InitialRate * segment->SourceScale;
			segment->InitialSourcePhaseError = _sourcePhaseError;
		}
		segment->MasterLength = 0u; // Only the global history owns the master musical ruler.
		segment->MasterRecordingRate = 1.0;
		if (!_sourceRateHistory.Append(first, *segment)) return false;
		auto cursor = segment->Cursor();
		if (!segment->IsConstant())
			for (unsigned int frame = 0u; frame < segment->Frames; ++frame) cursor.Next();
		_sourceVelocity = cursor.SourceVelocity();
		_sourcePhaseError = cursor.SourcePhaseError();
		_sourceTrajectoryInitialised = true;
		_sourceFollowingRemote = segment->RemoteIntervalLengthSamps != 0u;
		first += segment->Frames;
	}
	return true;
}

bool LoopTake::CanBeginPlaybackRateBlock(const audio::PlaybackRateBlock& block, std::uint64_t deviceStart,
	bool followingRemote, double legacyRemoteRate, bool allowContinuation) noexcept
{
	if (!_sourceRateHistoryStarted) return true;
	auto candidate = block;
	candidate.MasterLength = 0u;
	candidate.MasterRecordingRate = 1.0;
	_ApplyRecordingRate(candidate, RecordingPlaybackRate());
	if (followingRemote)
	{
		candidate.InitialRate = candidate.TargetRate = RecordingMasterLengthSamps() && block.RemoteIntervalLengthSamps
			? static_cast<double>(RecordingMasterLengthSamps()) / block.RemoteIntervalLengthSamps : legacyRemoteRate;
		candidate.SourceScale = 1.0;
	}
	candidate.HasSourceTransition = _sourceTransitionActive || _sourcePhaseError != 0.0
		|| _pendingSourcePhaseCorrection != 0.0 || followingRemote != _sourceFollowingRemote;
	candidate.InitialSourceVelocity = _sourceVelocity;
	candidate.InitialSourcePhaseError = _sourcePhaseError + _pendingSourcePhaseCorrection;
	const auto cutoff = deviceStart > _sourceRateHistoryWindow ? deviceStart - _sourceRateHistoryWindow : 0u;
	_sourceRateHistory.RetainFrom(RequiredRateHistoryStart(cutoff));
	return _sourceRateHistory.CanAppend(deviceStart, candidate, allowContinuation);
}

void LoopTake::BeginPlaybackRateBlock(const audio::PlaybackRateBlock& block, std::uint64_t deviceStart,
	const audio::PlaybackRateHistory* history, bool followingRemote, double legacyRemoteRate) noexcept
{
	_midiProgressFrame.reset();
	_playbackRateBlock = block;
	_playbackRateBlock.MasterLength = 0u;
	_playbackRateBlock.MasterRecordingRate = 1.0;
	_playbackRateHistory = &_sourceRateHistory;
	_masterRateHistory = history;
	_playbackDeviceStart = deviceStart;
	_hasPlaybackRateBlock = true;
	if (!_midiSourceOriginInitialised)
	{
		_midiSourceWhole = _midiVisualPlayIndex.load(std::memory_order_relaxed);
		_midiSourceOriginInitialised = true;
	}
	_captureRateDeviceAnchor.store(deviceStart, std::memory_order_release);
	_captureRateHistory.store(&_sourceRateHistory, std::memory_order_release);
	std::optional<std::uint64_t> effectiveStart;
	if (_triggerCaptureConfigured && !_captureRateOriginReady.load(std::memory_order_acquire))
	{
		const auto trigger = _triggerCaptureTiming.TriggerSample.value_or(static_cast<std::uint32_t>(deviceStart));
		const auto age = midi::MidiSampleDelta(static_cast<std::uint32_t>(deviceStart), trigger) + _triggerCaptureTiming.DelaySamps;
		if (age < 0 && static_cast<std::uint64_t>(-age) >= block.Frames) return;
		if (age > 0 && static_cast<std::uint64_t>(age) > deviceStart)
		{ _captureCancelled.store(true, std::memory_order_release); return; }
		effectiveStart = age < 0 ? deviceStart + static_cast<std::uint64_t>(-age) : deviceStart - static_cast<std::uint64_t>(age);
	}
	if (_recordingPlaybackRatePending.load(std::memory_order_acquire))
	{
		if (!_triggerCaptureConfigured) effectiveStart = deviceStart;
		const auto atStart = history && effectiveStart ? history->DescribeAt(*effectiveStart)
			: !_triggerCaptureConfigured ? std::optional<audio::PlaybackRateBlock>{ block } : std::nullopt;
		if (!atStart) { _captureCancelled.store(true, std::memory_order_release); return; }
		_recordingPlaybackRate.store(atStart->RemoteIntervalLengthSamps ? atStart->TargetRate : atStart->RateAt(0u), std::memory_order_release);
		_recordingBaselinePacked.store((atStart->RemoteIntervalLengthSamps << 32u) | atStart->RemoteBpi, std::memory_order_release);
		_recordingBaselinePending.store(false, std::memory_order_release);
		_recordingPlaybackRatePending.store(false, std::memory_order_release);
		_midiQuantisationUpdatePending.store(true, std::memory_order_release);
	}
	if (!_sourceRateHistoryStarted)
	{
		if (effectiveStart && history)
		{
			const auto before = static_cast<std::uint64_t>(_triggerCaptureTiming.SourceAgeSamps) + _triggerCaptureTiming.SeamSamps + 128u;
			const auto rawOffset = _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps;
			if (rawOffset < 0 && static_cast<std::uint64_t>(-rawOffset) > *effectiveStart)
			{ _captureCancelled.store(true, std::memory_order_release); return; }
			const auto rawStart = rawOffset < 0 ? *effectiveStart - static_cast<std::uint64_t>(-rawOffset)
				: *effectiveStart + static_cast<std::uint64_t>(rawOffset);
			const auto first = (std::min)({ *effectiveStart, rawStart, deviceStart > before ? deviceStart - before : 0u });
			const auto& seed = _captureRateParent ? _captureRateParent->_sourceRateHistory : *history;
			if (!_SeedSourceRateHistory(seed, first, deviceStart, _captureRateParent != nullptr))
			{ _captureCancelled.store(true, std::memory_order_release); return; }
		}
		_sourceRateHistoryStarted = true;
	}
	_playbackRateBaseline = RecordingPlaybackRate();
	_ApplyRecordingRate(_playbackRateBlock, _playbackRateBaseline);
	if (followingRemote)
	{
		const auto rate = RecordingMasterLengthSamps() && block.RemoteIntervalLengthSamps
			? static_cast<double>(RecordingMasterLengthSamps()) / block.RemoteIntervalLengthSamps
			: _recordingPhaseMap.IsActive()
			? static_cast<double>(_recordingPhaseMap.SourceLengthSamps) / _recordingPhaseMap.RemoteLengthSamps
			: legacyRemoteRate;
		_playbackRateBlock.InitialRate = _playbackRateBlock.TargetRate = rate;
		_playbackRateBlock.SourceScale = 1.0;
		if (_sourceTrajectoryInitialised && rate != _previousRemoteSourceRate) _sourceTransitionActive = true;
		_previousRemoteSourceRate = rate;
	}
	_playbackRateBaseline = 1.0;
	if (_sourceTrajectoryInitialised && followingRemote != _sourceFollowingRemote) _sourceTransitionActive = true;
	_sourceFollowingRemote = followingRemote;
	if (!_sourceTrajectoryInitialised)
	{
		_sourceVelocity = _playbackRateBlock.InitialRate * _playbackRateBlock.SourceScale;
		_sourceTrajectoryInitialised = true;
	}
	const auto sharedOffset = _desiredSharedPlaybackOffset.load(std::memory_order_acquire);
	const bool firstTrajectory = !_sharedPlaybackTrajectoryActive.exchange(true, std::memory_order_acq_rel);
	if (firstTrajectory) _midiSourceWhole -= sharedOffset;
	const auto desiredPhaseError = _sourcePhaseError + _pendingSourcePhaseCorrection
		- (firstTrajectory ? 0.0 : static_cast<double>(static_cast<std::int64_t>(sharedOffset) - _appliedSharedPlaybackOffset));
	_playbackRateBlock.HasSourceTransition = _sourceTransitionActive || desiredPhaseError != 0.0;
	_playbackRateBlock.InitialSourceVelocity = _sourceVelocity;
	_playbackRateBlock.InitialSourcePhaseError = desiredPhaseError;
	const auto cutoff = deviceStart > _sourceRateHistoryWindow ? deviceStart - _sourceRateHistoryWindow : 0u;
	_sourceRateHistory.RetainFrom(RequiredRateHistoryStart(cutoff));
	if (_sourceRateHistory.CanAppend(deviceStart, _playbackRateBlock))
	{
		_pendingSourcePhaseCorrection = 0.0;
		_appliedSharedPlaybackOffset = sharedOffset;
	}
	else
	{
		// Keep the newest absolute shared target pending. Existing accepted
		// audible motion continues until its retained history can admit it.
		_playbackRateBlock.InitialSourcePhaseError = _sourcePhaseError;
		_playbackRateBlock.HasSourceTransition = _sourceTransitionActive || _sourcePhaseError != 0.0;
	}
	if (!_sourceRateHistory.Append(deviceStart, _playbackRateBlock))
	{
		// A capture consumer exceeded its prepared physical history window. Retire
		// that capture before releasing its pin; playback must retain continuity.
		_captureCancelled.store(true, std::memory_order_release);
		_sourceRateHistory.RetainFrom(cutoff);
		if (!_sourceRateHistory.Append(deviceStart, _playbackRateBlock))
		{
			_sourceRateHistory.Clear();
			_sourceRateHistory.Append(deviceStart, _playbackRateBlock);
		}
	}
	if (effectiveStart)
	{
		if (!_InitialiseCaptureRateOrigin(_sourceRateHistory, *effectiveStart))
		{ _captureCancelled.store(true, std::memory_order_release); return; }
		_captureRateOriginReady.store(true, std::memory_order_release);
	}
	auto state = _BorrowAudioState();
	if (!state) return;
	for (const auto& loop : state->Loops)
		if (loop)
		{
			if (firstTrajectory) loop->AdoptInheritedPlaybackOffsetAtAudioBoundary();
			loop->SetInheritedPlaybackOffsetSamps(0);
			loop->SetPlaybackRateBlockAtAudioBoundary(_playbackRateBlock, _playbackRateBaseline);
		}
}

void LoopTake::ResetPlaybackRateHistoryForDevice(unsigned int sampleRate)
{
	if (IsArmed()) CancelCapture(true);
	_triggerCaptureConfigured = false;
	_sourceRateHistoryWindow = static_cast<std::uint64_t>(sampleRate) * 2u + constants::MaxLoopFadeSamps + 128u;
	_sourceRateHistory.Prepare(static_cast<std::size_t>(_sourceRateHistoryWindow + 2u));
	_sourceRateHistoryStarted = false;
	_playbackRateHistory = nullptr;
	_masterRateHistory = nullptr;
	_captureRateHistory.store(nullptr, std::memory_order_release);
	_captureRateOriginReady.store(false, std::memory_order_release);
	_captureRateDeviceAnchor.store(0u, std::memory_order_release);
	_midiRateHistoryConsumedThrough.store(0u, std::memory_order_release);
	_hasPlaybackRateBlock = false;
	_captureUsesRateMapping = false;
}

void LoopTake::CancelRateCaptureBefore(std::uint64_t earliest) noexcept
{
	if (RequiredRateHistoryStart(earliest) >= earliest) return;
	_sourceLossCancelled.store(true, std::memory_order_release);
	_captureCancelled.store(true, std::memory_order_release);
	_audioCaptureAdmitted.store(false, std::memory_order_release);
	const auto loops = _BorrowMidiLoopSnapshot();
	if (loops) for (const auto& loop : *loops) if (loop) loop->RequestHeldFlush();
}

std::uint64_t LoopTake::RequiredRateHistoryStart(std::uint64_t fallback) const noexcept
{
	if (!_triggerCaptureConfigured || _captureCancelled.load(std::memory_order_acquire)) return fallback;
	const auto requiredAge = static_cast<std::uint64_t>(_triggerCaptureTiming.SourceAgeSamps) + 128u;
	const auto physical = _playbackDeviceStart >= requiredAge ? _playbackDeviceStart - requiredAge : 0u;
	const auto state = _state.load(std::memory_order_acquire);
	if (state == STATE_RECORDING || state == STATE_OVERDUBBING || state == STATE_PUNCHEDIN
		|| state == STATE_PLAYINGRECORDING || state == STATE_OVERDUBBINGRECORDING)
		fallback = (std::min)(fallback, physical);
	if (_midiTriggerCapturePending.load(std::memory_order_acquire))
	{
		const auto consumed = _midiRateHistoryConsumedThrough.load(std::memory_order_acquire);
		fallback = (std::min)(fallback, consumed ? consumed : _captureMidiPhysicalOrigin);
	}
	return fallback;
}

double LoopTake::_MidiSourceProgressAtFrame(unsigned int frame) const noexcept
{
	if (!_hasPlaybackRateBlock) return frame;
	frame = (std::min)(frame, _playbackRateBlock.Frames);
	if (!_midiProgressFrame || *_midiProgressFrame != frame)
	{
		_midiProgress = _playbackRateBlock.Advance(frame, _playbackRateBaseline);
		_midiProgressFrame = frame;
	}
	return _midiProgress;
}

double LoopTake::MidiSourcePositionAtFrame(unsigned int frame) const noexcept
{
	return static_cast<double>(_midiSourceOriginInitialised ? _midiSourceWhole : _midiVisualPlayIndex.load(std::memory_order_relaxed)) + _midiSourceFraction
		+ _MidiSourceProgressAtFrame(frame);
}

double LoopTake::MidiSourcePhaseAtFrame(unsigned int frame, unsigned long length) const noexcept
{
	if (!length) return 0.0;
	const auto whole = _midiSourceOriginInitialised ? _midiSourceWhole : _midiVisualPlayIndex.load(std::memory_order_relaxed);
	const auto start = ninjam::PositiveModulo(whole, length);
	return std::fmod(static_cast<double>(start) + _midiSourceFraction
		+ _MidiSourceProgressAtFrame(frame), static_cast<double>(length));
}

void LoopTake::SetCaptureInputHistoryAtAudioBoundary(const audio::InputHistoryView& history) noexcept
{
	auto state = _BorrowAudioState();
	if (!state) return;
	for (std::size_t i = 0u; i < state->Loops.size(); ++i)
		if (state->Loops[i] && i < state->RecordInputChannels.size())
			state->Loops[i]->SetCaptureInputHistoryAtAudioBoundary(history, state->RecordInputChannels[i]);
}

void LoopTake::BeginCaptureAudioBoundary(std::uint64_t deviceSample,
	std::uint64_t sceneSample, std::uint64_t absoluteSample, const utils::Timer* localClock) noexcept
{
	_captureBoundarySample.store(static_cast<std::uint32_t>(deviceSample), std::memory_order_release);
    const auto publishPhase = [&]() noexcept {
        _midiDevicePhaseObservation.store((static_cast<std::uint64_t>(static_cast<std::uint32_t>(deviceSample)) << 32u)
            | static_cast<std::uint32_t>(_midiVisualPlayIndex.load(std::memory_order_relaxed)), std::memory_order_release);
        _hasMidiDevicePhaseObservation.store(true, std::memory_order_release);
    };
    if (!_triggerCaptureConfigured || _captureCancelled.load(std::memory_order_acquire)) { publishPhase(); return; }
	auto state = _BorrowAudioState();
	if (!state) return;
	const auto sample = static_cast<std::uint32_t>(deviceSample);
	const auto firstBoundary = !_captureBoundaryStarted;
	if (firstBoundary)
	{
		_captureFallbackOrigin = sample;
		_captureBoundaryStarted = true;
	}
	const auto origin = _triggerCaptureTiming.TriggerSample.value_or(_captureFallbackOrigin);
	const auto elapsed = midi::MidiSampleDelta(sample, origin);
    if (firstBoundary)
    {
        // A negative predelay can place content zero in a later block. Keep
        // first-boundary accounting tied to the trigger while the grid waits.
        _captureTransportOriginDeferred = _independentRecording && _triggerCaptureTiming.DelaySamps < 0
            && _masterRateHistory
            && !_captureRateOriginReady.load(std::memory_order_acquire);
    }
    const auto resolveDeferred = _captureTransportOriginDeferred
        && _captureRateOriginReady.load(std::memory_order_acquire);
    if (firstBoundary || resolveDeferred)
    {
        if (resolveDeferred) _captureTransportOriginDeferred = false;
        // A take can finalize before its first topology publication. Its baked
        // grid origin is already canonical and must survive that late boundary.
        const auto playbackPrepared = _capturePlaybackPrepared.load(std::memory_order_acquire);
        const auto ingressPending = playbackPrepared && _midiTriggerCapturePending.load(std::memory_order_acquire);
        if (!playbackPrepared || (firstBoundary && _masterRateHistory) || (resolveDeferred && ingressPending))
        {
            auto contentOrigin = _triggerCaptureTiming.ContentTransportOrigin.value_or(
                static_cast<std::int64_t>(absoluteSample) - elapsed - _triggerCaptureTiming.DelaySamps);
            bool publishOrigin = true;
			if (_masterRateHistory && _captureRateOriginReady.load(std::memory_order_acquire))
			{
				const auto effective = _captureContentPhysicalOrigin;
				if (const auto master = _masterRateHistory->QueryMusicalPosition(effective))
				{
					const auto description = _masterRateHistory->DescribeAt(effective);
					const auto scale = description && description->RemoteIntervalLengthSamps
						? (RecordingMasterLengthSamps() ? static_cast<double>(RecordingMasterLengthSamps()) / master->MasterLength : 1.0)
						: master->RecordingRate / RecordingPlaybackRate();
					// Grid phase repeats at the master interval. Reduce before converting
					// rulers so long sessions never multiply an ever-growing double clock.
					contentOrigin = static_cast<std::int64_t>(std::llround((static_cast<double>(ninjam::PositiveModulo(
						master->Coordinate.Whole, master->MasterLength)) + master->Coordinate.Fraction) * scale));
				}
				else if (resolveDeferred)
					publishOrigin = false; // Keep the earlier provisional origin without a seeded position at this edge.
				else if (_triggerCaptureTiming.PendingMasterDeviceOrigin)
				{
					const auto age = midi::MidiSampleDelta(static_cast<std::uint32_t>(deviceSample), *_triggerCaptureTiming.PendingMasterDeviceOrigin);
					const auto pending = age >= 0 && static_cast<std::uint64_t>(age) <= deviceSample
						? std::optional<std::uint64_t>{deviceSample - age} : std::nullopt;
					if (!pending) { _captureCancelled.store(true, std::memory_order_release); return; }
					const auto end = effective;
					auto frame = (std::min)(*pending, end);
					const auto through = (std::max)(*pending, end);
					double progress = 0.0;
					while (frame < through)
					{
						auto segment = _masterRateHistory->DescribeAt(frame);
						if (!segment || !segment->Frames) { _captureCancelled.store(true, std::memory_order_release); return; }
						const auto frames = static_cast<unsigned int>((std::min)(through - frame,
							static_cast<std::uint64_t>(segment->Frames)));
						// A pending remote master advances in the remote physical ruler;
						// the retained local rate does not govern that source interval.
						progress += segment->RemoteIntervalLengthSamps
							? frames * (RecordingMasterLengthSamps() ? static_cast<double>(RecordingMasterLengthSamps())
								/ segment->RemoteIntervalLengthSamps : 1.0)
							: segment->Advance(frames, RecordingPlaybackRate());
						frame += frames;
					}
					contentOrigin = static_cast<std::int64_t>(std::llround(end < *pending ? -progress : progress));
				}
				else
				{
					contentOrigin = 0;
					// The first master may have been accepted after this retained
					// content edge. Express its phase and the signed history
					// displacement in the take's recording ruler.
					const auto anchor = localClock && (!playbackPrepared || ingressPending)
						? localClock->RecordingSeedAnchorAtAudioBoundary() : std::nullopt;
					if (anchor && effective >= anchor->EpochStartDeviceSample && effective < anchor->DeviceSample)
					{
						if (const auto accepted = _masterRateHistory->QueryMusicalPosition(anchor->DeviceSample))
							if (const auto progress = _masterRateHistory->QueryDifference(
								effective, anchor->DeviceSample, RecordingPlaybackRate()))
							{
								const auto masterPhase = ninjam::PositiveModulo(accepted->Coordinate.Whole, accepted->MasterLength)
									+ accepted->Coordinate.Fraction;
								contentOrigin = static_cast<std::int64_t>(std::llround(
									masterPhase * accepted->RecordingRate / RecordingPlaybackRate() - *progress));
							}
					}
				}
			}
            if (publishOrigin)
            {
                _midiCaptureTransportOrigin.store(contentOrigin, std::memory_order_release);
                // MIDI ingress owns the baked grid. A late deferred lookup must
                // never overwrite the published grid after ingress has closed.
                if (!resolveDeferred)
                {
                    const auto interval = ResolvedMidiQuantisation().GridInterval();
                    const auto gridOrigin = contentOrigin < 0 && interval > 0u
                        ? _NormalizeLoopIndex(contentOrigin, interval) : (std::max)(std::int64_t{0}, contentOrigin);
                    CaptureMidiTransportStartAtAudioBoundary(static_cast<std::uint64_t>(gridOrigin));
                }
            }
        }
    }
    if (firstBoundary) CaptureFirstRecordBlockSceneAtAudioBoundary(sceneSample);
	auto cursor = static_cast<std::int64_t>(constants::MaxLoopFadeSamps) + elapsed
		- _triggerCaptureTiming.SourceAgeSamps + _triggerCaptureTiming.DelaySamps;
	const auto physicalInputStart = deviceSample >= _triggerCaptureTiming.SourceAgeSamps
		? deviceSample - _triggerCaptureTiming.SourceAgeSamps : 0u;
	if (_captureRateOriginReady.load(std::memory_order_acquire) && _playbackRateHistory)
	{
		// Independent recording keeps physical input samples unchanged. Overdub
		// and punch still write into their inherited source ruler.
		_captureUsesRateMapping = !_independentRecording;
		if (_captureUsesRateMapping && deviceSample >= _triggerCaptureTiming.SourceAgeSamps)
		{
			const auto point = _playbackRateHistory->Query(physicalInputStart);
			if (!point)
			{
				_captureCancelled.store(true, std::memory_order_release);
				return;
			}
			cursor = constants::MaxLoopFadeSamps + static_cast<std::int64_t>(std::floor(
				point->Coordinate.Difference(_captureRateOrigin)));
		}
	}
	for (const auto& loop : state->Loops)
		if (loop) loop->SetCaptureRateHistoryAtAudioBoundary(_captureUsesRateMapping ? _playbackRateHistory : nullptr,
			physicalInputStart, _captureRateOrigin, 1.0);
	const auto begin = static_cast<std::int64_t>(constants::MaxLoopFadeSamps)
		+ _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps;
	if (!state->Loops.empty() && (begin < 0 || (_recordedSampCount.load(std::memory_order_relaxed) == 0 && cursor > begin)))
		_audioCaptureAdmitted.store(false, std::memory_order_release);
	const auto preparation = _capturePlaybackPrepared.load(std::memory_order_acquire)
		? _capturePlaybackPending.exchange(CapturePlaybackPreparation::None, std::memory_order_acq_rel)
		: CapturePlaybackPreparation::None;
	const auto sourcePosition = CaptureSourcePositionAtDeviceSample(static_cast<std::uint32_t>(deviceSample));
	const auto contentPosition = sourcePosition ? static_cast<long long>(std::floor(*sourcePosition))
		: static_cast<long long>(elapsed) + _triggerCaptureTiming.DelaySamps;
	const auto midiLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (preparation == CapturePlaybackPreparation::AudioAndMidi && midiLength > 0)
	{
		_midiSourceWhole = contentPosition;
		_midiSourceFraction = sourcePosition ? *sourcePosition - std::floor(*sourcePosition) : 0.0;
		_midiVisualPlayIndex.store(_NormalizeLoopIndex(contentPosition, midiLength), std::memory_order_relaxed);
	}
	for (const auto& loop : state->Loops)
		if (loop)
		{
			loop->SetTriggerCaptureCursor(cursor);
			if (preparation != CapturePlaybackPreparation::None && loop->LoopLength() > 0)
				loop->SetBodyPlayIndex(_NormalizeLoopIndex(contentPosition
					+ _captureOutputAdvance.load(std::memory_order_relaxed), loop->LoopLength()));
		}
    publishPhase();
}

bool LoopTake::AudioCaptureReady(unsigned int count, int offset, const AudioState* preparedAudio) const noexcept
{
	if (!_audioCaptureAdmitted.load(std::memory_order_acquire)) return false;
	base::PublishedAudioSnapshot<const AudioState>::Lease lease;
	if (!preparedAudio) lease = _BorrowAudioState();
	const auto* state = preparedAudio ? preparedAudio : lease.get();
	if (!state) return false;
	for (const auto& loop : state->Loops)
		if (loop && !loop->TriggerCaptureReady(_NormalizeLoopIndex(
            static_cast<long long>(loop->BodyPlayIndex()) + offset, loop->LoopLength()), count)) return false;
	return true;
}

void LoopTake::OnBlockWriteChannel(unsigned int channel,
	const base::AudioWriteRequest& request,
	int writeOffset)
{
	// A new topology can become visible between pre-write observation and routing.
	// Defer it to the next coherent boundary instead of writing at default index 0.
	if (_captureCancelled.load(std::memory_order_acquire)
		|| (_triggerCaptureConfigured && !_captureBoundaryStarted)) return;
	base::PublishedAudioSnapshot<const AudioState>::Lease lease;
	if (!_renderAudioState) lease = _BorrowAudioState();
	const auto* state = _renderAudioState ? _renderAudioState : lease.get();
	if (!state) return;

	auto destination = _InputChannelFromState(*state, channel, request.source);
	if (destination)
		destination->OnBlockWrite(request, writeOffset);
}

// Only called when outputting to DAC
void LoopTake::PollPlaybackPluginChanges(const RenderState* prepared) const noexcept
{
	const auto chain = prepared ? prepared->Chain : _vstChain.load(std::memory_order_acquire);
	if (chain) chain->PollPendingChanges();
	if (prepared)
		for (const auto& lane : prepared->MidiStreamLanes) lane.Chain->PollPendingChanges();
	const auto state = prepared ? prepared->Audio : _AudioStateSnapshot();
	if (!state) return;
	for (auto index=std::size_t{0u};index<state->Loops.size();++index)
		if (prepared)
		{
			if (const auto& leaf=prepared->LoopChains[index]) leaf->PollPendingChanges();
		}
		else if (const auto& loop=state->Loops[index]) loop->PollPlaybackPluginChanges();
}

unsigned int LoopTake::RecordedPlaybackLatencySamps(const RenderState* prepared) const noexcept
{
	const auto chain = prepared ? prepared->Chain : _vstChain.load();
	const auto own = static_cast<unsigned int>(chain ? std::max(0,chain->GetLatencySamples()) : 0);
	const auto state = prepared ? prepared->Audio : _AudioStateSnapshot();
	if (!state) return own;
	auto longest = static_cast<std::uint64_t>(own);
	if (prepared)
		for (const auto& lane : prepared->MidiStreamLanes)
			longest = std::max(longest, static_cast<std::uint64_t>(own)
				+ static_cast<unsigned int>(std::max(0, lane.Chain->GetLatencySamples())));
	for (auto index=std::size_t{0u};index<state->Loops.size();++index)
		if (const auto& loop=state->Loops[index])
		{
			const auto leaf = prepared ? (prepared->LoopChains[index] ? prepared->LoopChains[index]->GetLatencySamples() : 0)
				: loop->CurrentVstLatencySamps();
			longest=std::max(longest,static_cast<std::uint64_t>(own)+static_cast<unsigned int>(std::max(0,leaf)));
		}
	return static_cast<unsigned int>(std::min(longest,
		static_cast<std::uint64_t>((std::numeric_limits<unsigned int>::max)())));
}

std::optional<unsigned int> LoopTake::_RecordedMaterialDelay(unsigned int referenceLatencySamps,
	unsigned int stationLatencySamps, unsigned int takeLatencySamps, unsigned int leafLatencySamps,
	const RenderState* prepared, std::size_t leafIndex) noexcept
{
	const auto basePath = static_cast<std::uint64_t>(stationLatencySamps) + takeLatencySamps;
	const auto dryPath = basePath + leafLatencySamps;
	auto alignment = static_cast<std::uint64_t>(referenceLatencySamps);
	// The inherited rack delay applies to both recorded audio and generated
	// output. Compensate dry material only up to that shared mix point.
	if (prepared && prepared->OutputDelay)
		alignment = static_cast<std::uint64_t>(stationLatencySamps) + prepared->OutputPathLatencySamps;
	else if (prepared && prepared->LoopOutputDelays[leafIndex])
		alignment = basePath + prepared->LoopOutputPathLatencySamps[leafIndex];
	if (dryPath > alignment || alignment > referenceLatencySamps ||
		alignment - dryPath > audio::PlaybackDelay::MaxDelaySamps) return {};
	return static_cast<unsigned int>(alignment - dryPath);
}

bool LoopTake::CanConfigureRecordedPlaybackCompensation(
	unsigned int referenceLatencySamps, unsigned int stationLatencySamps, const RenderState* prepared) const noexcept
{
	const auto chain = prepared ? prepared->Chain : _vstChain.load();
	const auto own = static_cast<unsigned int>(chain ? std::max(0,chain->GetLatencySamples()) : 0);
	const auto state = prepared ? prepared->Audio : _AudioStateSnapshot();
	if (!state) return true;
	for (auto index=std::size_t{0u};index<state->Loops.size();++index)
	{
		const auto& loop=state->Loops[index];
		if (!loop) continue;
		const auto leaf = prepared ? (prepared->LoopChains[index] ? prepared->LoopChains[index]->GetLatencySamples() : 0)
			: loop->CurrentVstLatencySamps();
		const auto delay = _RecordedMaterialDelay(referenceLatencySamps, stationLatencySamps, own,
			static_cast<unsigned int>(std::max(0, leaf)), prepared, index);
		if (!delay || !loop->CanConfigureRecordedPlaybackDelay(*delay)) return false;
	}
	return true;
}

bool LoopTake::ConfigureRecordedPlaybackCompensation(
	unsigned int referenceLatencySamps, unsigned int stationLatencySamps, const RenderState* prepared)
{
	if (!CanConfigureRecordedPlaybackCompensation(referenceLatencySamps,stationLatencySamps,prepared)) return false;
	const auto chain = prepared ? prepared->Chain : _vstChain.load();
	const auto own = static_cast<unsigned int>(chain ? std::max(0,chain->GetLatencySamples()) : 0);
	const auto state = prepared ? prepared->Audio : _AudioStateSnapshot();
	if (!state) return true;
	for (auto index=std::size_t{0u};index<state->Loops.size();++index)
	{
		const auto& loop=state->Loops[index];
		if (!loop) continue;
		const auto leaf = prepared ? (prepared->LoopChains[index] ? prepared->LoopChains[index]->GetLatencySamples() : 0)
			: loop->CurrentVstLatencySamps();
		const auto delay = _RecordedMaterialDelay(referenceLatencySamps, stationLatencySamps, own,
			static_cast<unsigned int>(std::max(0, leaf)), prepared, index);
		if (!delay || !loop->ConfigureRecordedPlaybackDelay(*delay)) return false;
	}
	return true;
}

void LoopTake::WriteBlock(const std::shared_ptr<MultiAudioSink> dest,
	const std::shared_ptr<base::BounceWriter> bounceWriter,
	int indexOffset,
	unsigned int numSamps, const audio::DacRenderContext* dac, const RenderState* prepared)
{
	if (_captureCancelled.load(std::memory_order_acquire))
	{
		auto state = _BorrowAudioState();
		if (state)
			for (const auto& loop : state->Loops)
				if (loop) loop->ClearRecordedPlaybackDelay();
		return;
	}
    if (!bounceWriter && (MidiTriggerCapturePending() || FirstMasterActivationPending() ||
        (_triggerCaptureConfigured && !_capturePlaybackPrepared.load(std::memory_order_acquire)))) return;

	if (nullptr == dest)
		return;
	
	if (!dest->IsArmed())
		return;

	auto ptr = Sharable::shared_from_this();
	auto loopDest = bounceWriter == nullptr ?
		std::dynamic_pointer_cast<MultiAudioSink>(ptr) :
		dest;
	base::PublishedAudioSnapshot<const AudioState>::Lease lease;
	if (!prepared) lease = _BorrowAudioState();
	const auto* state = prepared ? prepared->Audio.get() : lease.get();
	if (!state) return;
	struct RoutingScope
	{
		const AudioState*& Active;
		const AudioState* Previous;
		~RoutingScope() { Active = Previous; }
	} scope{_renderAudioState, _renderAudioState};
	_renderAudioState = state;

    const bool captureReady = bounceWriter || AudioCaptureReady(numSamps, indexOffset, state);
    const bool provisional = !captureReady && dac && state->OrdinaryAudioCapture
        && (_state.load(std::memory_order_acquire) == STATE_PLAYINGRECORDING
            || _state.load(std::memory_order_acquire) == STATE_PLAYING)
        && _audioCaptureAdmitted.load(std::memory_order_acquire)
        && !_isPunchInActive.load(std::memory_order_acquire)
        && !_isMidiPunchInActive.load(std::memory_order_acquire)
        && state->RecordInputChannels.size() == state->Loops.size()
        && std::all_of(state->Loops.begin(), state->Loops.end(),
            [indexOffset, numSamps](const auto& loop) {
                return loop && loop->CanUseTemporaryPlayback(_NormalizeLoopIndex(
                    static_cast<long long>(loop->BodyPlayIndex()) + indexOffset, loop->LoopLength()), numSamps);
            })
        && _triggerCaptureTiming.TriggerSample.has_value()
        && dac->History.ContainsOrigin(*_triggerCaptureTiming.TriggerSample);
    if (!captureReady && !provisional) return;
    for (auto i = 0u; i < state->Loops.size(); ++i)
        if (const auto& loop = state->Loops[i])
            loop->WriteBlock(loopDest, bounceWriter, indexOffset, numSamps, provisional ? dac : nullptr,
                _triggerCaptureTiming.TriggerSample.value_or(0u), _triggerCaptureTiming.DelaySamps,
                provisional ? state->RecordInputChannels[i] : 0u,
				prepared ? prepared->LoopChains[i].get() : nullptr, prepared != nullptr, nullptr,
				prepared && prepared->LoopOutputDelays[i] && !prepared->LoopOutputDelays[i]->empty()
					? prepared->LoopOutputDelays[i]->front().get() : nullptr);
	if (IsMuted())
		for (const auto& loop : state->Loops)
			if (loop) loop->ClearRecordedPlaybackDelay();

	if (nullptr != bounceWriter)
		return;

	auto sampsToRead = (numSamps <= constants::MaxBlockSize) ? numSamps : constants::MaxBlockSize;
	// Generated audio can persist without a material leaf. Apply Take-local mute
	// and replacement/source intent to its existing master fade at this boundary.
	const bool muted = IsUserOrSourceMuted();
	const bool mixerMuted = (_masterMixer->GetTweakState() & TWEAKSTATE_MUTED) != 0;
	if (muted != mixerMuted)
	{
		if (muted) _masterMixer->Mute();
		else _masterMixer->UnMute();
	}
	auto masterLevel = static_cast<float>(_masterMixer->Level());
	auto masterPeak = 0.0f;
	base::PublishedAudioSnapshot<vst::VstChain>::Lease chainLease;
	if (!prepared) chainLease = _vstChain.borrow();
	auto* chain = prepared ? prepared->Chain.get() : chainLease.get();
	// Keep output routing prepared, but do not scan/mix known silence for a
	// MIDI-only take. Any local rack must still run for generators and tails.
	const bool hasStreamLanes = prepared && !prepared->MidiStreamLanes.empty();
	const auto channelCount = state->AudioBuffers.empty() && (!chain || chain->NumPlugins() == 0u) && !hasStreamLanes
		? 0u : state->OutputMixers.size();
	if (channelCount == 0u)
	{
		_masterMixer->UpdateVu(0.0f, sampsToRead);
		_masterMixer->Offset(sampsToRead);
		return;
	}

	for (auto channel=channelCount;channel<state->VstBlockPtrs.size();++channel)
		std::fill_n(state->VstBlockPtrs[channel],sampsToRead,0.0f);
	for (auto i = 0u; i < channelCount; i++)
	{
		auto* scratch = (i < state->VstBlockPtrs.size()) ? state->VstBlockPtrs[i] : nullptr;
		if (!scratch)
			continue;

		if (i >= state->AudioBuffers.size())
		{
			std::fill_n(scratch, sampsToRead, 0.0f);
			continue;
		}
		auto& buf = state->AudioBuffers[i];
		buf->Delay(sampsToRead);
		auto srcPtr = buf->PlaybackRead(scratch, sampsToRead);

		// When PlaybackRead returns a direct pointer into the ring buffer
		// (no wrap-around), we must copy into scratch before processing.
		if (srcPtr != scratch)
			std::copy(srcPtr, srcPtr + sampsToRead, scratch);
	}

	if (hasStreamLanes)
		for (const auto& lane : prepared->MidiStreamLanes)
		{
			for (auto* channel : lane.Channels) std::fill_n(channel, sampsToRead, 0.0f);
			lane.Chain->ProcessRack(lane.Channels.data(), lane.InstrumentChannels.data(),
				static_cast<int>(lane.Channels.size()), sampsToRead);
			for (std::size_t i = 0u; i < std::min(channelCount, lane.Channels.size()); ++i)
			{
				if (lane.OutputDelay && i < lane.OutputDelay->size()) (*lane.OutputDelay)[i]->Process(lane.Channels[i], sampsToRead);
				for (auto sample = 0u; sample < sampsToRead; ++sample)
					state->VstBlockPtrs[i][sample] += lane.Channels[i][sample];
			}
		}

	if (chain && chain->IsActive() && state->VstBlockPtrs.size() >= channelCount
		&& state->InstrumentPtrs.size() >= channelCount)
		chain->ProcessRack(state->VstBlockPtrs.data(), state->InstrumentPtrs.data(), static_cast<int>(state->VstBlockPtrs.size()), sampsToRead);

	for (auto i = 0u; i < channelCount; i++)
	{
		auto* scratch = state->VstBlockPtrs[i];
		if (!scratch)
			continue;
		if (prepared && prepared->OutputDelay && i < prepared->OutputDelay->size())
			(*prepared->OutputDelay)[i]->Process(scratch, sampsToRead);

		// Track max peak across all channels for the master VU.
		for (auto samp = 0u; samp < sampsToRead; samp++)
		{
			scratch[samp] *= masterLevel;
			auto absSamp = std::abs(scratch[samp]);
			if (absSamp > masterPeak)
				masterPeak = absSamp;
		}

		state->OutputMixers[i]->WriteBlock(dest, scratch, sampsToRead);
	}

	_masterMixer->UpdateVu(masterPeak, sampsToRead);
	_masterMixer->Offset(sampsToRead);
}

void LoopTake::SetActiveBounce(std::shared_ptr<LoopTake> sourceTake,
	std::shared_ptr<base::BounceWriter> writer) noexcept
{
	_activeBounceSource = std::move(sourceTake);
	_activeBounceWriter = std::move(writer);
}

void LoopTake::ProcessActiveBounce(int sourceOffset, unsigned int numSamps)
{
	if (!_activeBounceWriter || _captureCancelled.load(std::memory_order_acquire))
		return;

	const auto state = _state.load(std::memory_order_relaxed);
	if ((STATE_OVERDUBBING != state) &&
		(STATE_PUNCHEDIN != state) &&
		(STATE_OVERDUBBINGRECORDING != state))
		return;

	auto sourceTake = _activeBounceSource.lock();
	if (!sourceTake || sourceTake->_captureCancelled.load(std::memory_order_acquire))
		return;

	auto target = MultiAudioSink::shared_from_this();
	auto destinationState = _BorrowAudioState();
	auto sourceState = sourceTake->_BorrowAudioState();
	if (!destinationState || !sourceState) return;
	std::array<double, constants::MaxBlockSize> sourcePositions;
	double progress = 0.0;
	if (_captureUsesRateMapping)
	{
		if (numSamps > sourcePositions.size() || _triggerCaptureTiming.SourceAgeSamps > _playbackDeviceStart)
		{ _captureCancelled.store(true, std::memory_order_release); return; }
		const auto outputLatency = (std::max)(std::int64_t{0}, -static_cast<std::int64_t>(sourceOffset)
			- _triggerCaptureTiming.SourceAgeSamps);
		if (!_captureOutputLatencyProgress)
		{
			if (static_cast<std::uint64_t>(outputLatency) > _captureContentPhysicalOrigin)
			{ _captureCancelled.store(true, std::memory_order_release); return; }
			// Anchor output latency at capture admission. Re-evaluating it at each
			// callback head moves the dry origin during a ramp and depends on block size.
			_captureOutputLatencyProgress = sourceTake->_sourceRateHistory.QueryDifference(
				_captureContentPhysicalOrigin - outputLatency, _captureContentPhysicalOrigin);
			if (!_captureOutputLatencyProgress) { _captureCancelled.store(true, std::memory_order_release); return; }
		}
		const auto current = _sourceRateHistory.Query(_playbackDeviceStart);
		if (!current) { _captureCancelled.store(true, std::memory_order_release); return; }
		progress = current->Coordinate.Difference(_captureRateOrigin) + *_captureOutputLatencyProgress;
		// Render the same source ruler that reconstructs the dry body. A device
		// latency offset passed to ReadBlock would instead be treated as source samples.
		auto physical = _playbackDeviceStart - _triggerCaptureTiming.SourceAgeSamps;
		const auto first = _sourceRateHistory.Query(physical);
		if (!first) { _captureCancelled.store(true, std::memory_order_release); return; }
		auto position = first->Coordinate.Difference(_captureRateOrigin);
		unsigned int frame = 0u;
		while (frame < numSamps)
		{
			const auto segment = _sourceRateHistory.DescribeAt(physical);
			if (!segment) { _captureCancelled.store(true, std::memory_order_release); return; }
			auto cursor = segment->Cursor();
			const auto count = (std::min)(segment->Frames, numSamps - frame);
			const auto constantIncrement = segment->InitialRate * segment->SourceScale;
			for (unsigned int i = 0u; i < count; ++i)
			{
				sourcePositions[frame++] = position;
				position += segment->IsConstant() ? constantIncrement : cursor.Next();
			}
			physical += count;
		}
	}
	_activeBounceWriter->BeginCaptureBlock(numSamps);
	if (_captureUsesRateMapping)
	{
		for (std::size_t i = 0u; i < destinationState->Loops.size() && i < sourceState->Loops.size(); ++i)
			if (destinationState->Loops[i] && sourceState->Loops[i])
			{
				const auto& source = sourceState->Loops[i];
				const Loop::SourceReadTrajectory trajectory{ { sourcePositions.data(), numSamps },
					source->FractionalBodyPlayIndex() - progress };
				destinationState->Loops[i]->SetCaptureSourceAtAudioBoundary(source.get(), trajectory.BodyOrigin);
				source->WriteBlock(target, _activeBounceWriter, 0, numSamps, nullptr, 0u, 0, 0u,
					nullptr, false, &trajectory);
			}
	}
	else sourceTake->WriteBlock(target, _activeBounceWriter, sourceOffset, numSamps);
	_activeBounceWriter->EndCaptureBlock(numSamps);
	for (const auto& loop : destinationState->Loops)
		if (loop) loop->SetCaptureSourceAtAudioBoundary(nullptr, 0.0);
}

void LoopTake::EndMultiPlay(unsigned int numSamps)
{
	if (_captureCancelled.load(std::memory_order_acquire))
		return;
	auto state = _BorrowAudioState();
	if (!state)
		return;

	for (const auto& loop : state->Loops)
		if (loop) loop->EndMultiPlay(numSamps);
	if (_hasPlaybackRateBlock)
	{
		auto cursor = _playbackRateBlock.Cursor();
		if (!_playbackRateBlock.IsConstant())
			for (auto frame = 0u; frame < numSamps; ++frame) cursor.Next();
		_sourceVelocity = cursor.SourceVelocity();
		_sourcePhaseError = cursor.SourcePhaseError();
		_sourceTransitionActive = _sourcePhaseError != 0.0
			|| std::abs(_sourceVelocity - cursor.Current() * _playbackRateBlock.SourceScale) > audio::PlaybackRateCursor::SettleTolerance;
	}

	// Queue-based take-only phase shift (transport offset / global phase offset).
	// NINJAM connected corrections do NOT use this path; they arrive through the
	// neutral audio-boundary correction applied at the top of
	// the callback block alongside the Timer.
	const auto correction = _pendingTimingCorrectionSamps.exchange(0, std::memory_order_acq_rel);
	const auto generation = _timingCorrectionGeneration.load(std::memory_order_acquire);
	const auto validCorrection = generation != 0u ? correction : 0;
	const auto hasCorrection = correction != 0;
	const auto hasPlayableLoop = std::any_of(state->Loops.begin(), state->Loops.end(),
		[](const std::shared_ptr<Loop>& loop)
		{
			return loop && loop->LoopLength() > 0ul;
		});
	if (hasCorrection && !hasPlayableLoop)
	{
		if (validCorrection != 0)
			_pendingTimingCorrectionSamps.fetch_add(validCorrection, std::memory_order_release);
	}
	const auto applyCorrection = hasCorrection && hasPlayableLoop;
	if (applyCorrection)
	{
		if (validCorrection != 0)
			_consumedTimingCorrectionCount.fetch_add(1u, std::memory_order_relaxed);
		if (_hasPlaybackRateBlock)
		{
			_pendingSourcePhaseCorrection += static_cast<double>(validCorrection);
			_sourceTransitionActive = true;
		}
		else
			for (const auto& loop : state->Loops)
				if (loop) loop->ShiftPlayIndex(correction);
	}

	for (auto& buffer : state->AudioBuffers)
	{
		buffer->EndWrite(numSamps, true);
		buffer->EndPlay(numSamps);
	}

	const auto midiLoopLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (midiLoopLength > 0ul && !_firstMasterActivationPending.load(std::memory_order_acquire))
	{
		const auto advance = _hasPlaybackRateBlock
			? _playbackRateBlock.Advance(numSamps, _playbackRateBaseline) : static_cast<double>(numSamps);
		const auto complete = std::floor(_midiSourceFraction + advance);
		_midiSourceFraction += advance - complete;
		if (_midiSourceOriginInitialised)
		{
			if (_midiSourceWhole > (std::numeric_limits<std::int64_t>::max)() - static_cast<std::int64_t>(complete))
			{ _captureCancelled.store(true, std::memory_order_release); return; }
			_midiSourceWhole += static_cast<std::int64_t>(complete);
		}
		auto midiPlayIndex = _midiSourceOriginInitialised
			? static_cast<unsigned long>(ninjam::PositiveModulo(_midiSourceWhole, midiLoopLength))
			: _midiVisualPlayIndex.load(std::memory_order_relaxed) + static_cast<unsigned long>(complete);
		while (midiPlayIndex >= midiLoopLength)
			midiPlayIndex -= midiLoopLength;
		if (applyCorrection && !_hasPlaybackRateBlock)
		{
			const auto length = static_cast<long long>(midiLoopLength);
			auto shifted = (static_cast<long long>(midiPlayIndex) + (correction % length)) % length;
			if (shifted < 0)
				shifted += length;
			midiPlayIndex = static_cast<unsigned long>(shifted);
			_MoveMidiVisualCursor(midiPlayIndex, correction);
		}
		else
			_midiVisualPlayIndex.store(midiPlayIndex, std::memory_order_relaxed);
	}

	_TryApplyLocalTransportOffset();
}

void LoopTake::ApplyAcceptedTimingCorrection(long long deltaSamps,
	std::uint64_t generation, bool relocateMidi) noexcept
{
	if (generation == 0u || generation <= _audioTimingGeneration)
		return;
	_audioTimingGeneration = generation;
	if (deltaSamps == 0)
		return;
	if (_hasPlaybackRateBlock)
	{
		_pendingSourcePhaseCorrection += static_cast<double>(deltaSamps);
		_sourceTransitionActive = true;
		_consumedTimingCorrectionCount.fetch_add(1u, std::memory_order_relaxed);
		return;
	}

	if (_ShiftDirectPlaybackCursors(deltaSamps))
	{
		if (relocateMidi) _ClearRelocatedRecordedPlaybackDelay(deltaSamps);
		if (relocateMidi && _midiVisualLoopLength.load(std::memory_order_relaxed) > 0ul
			&& deltaSamps % static_cast<long long>(_midiVisualLoopLength.load(std::memory_order_relaxed)) != 0)
			_RequestMidiRelocationChase();
		_consumedTimingCorrectionCount.fetch_add(1u, std::memory_order_relaxed);
	}
}

void LoopTake::CaptureRecordingBaselineAtAudioBoundary(const RemoteTransportGeometry& geometry,
	std::uint64_t sceneSample) noexcept
{
	if (_captureCancelled.load(std::memory_order_acquire)) return;
	if (_recordingBaselinePending.exchange(false, std::memory_order_acq_rel))
	{
		_recordingPhaseMap = {};
		if (geometry.IntervalLengthSamps > 0ul && geometry.Bpi > 0u)
			_recordingBaselinePacked.store((static_cast<std::uint64_t>(geometry.IntervalLengthSamps) << 32u)
				| geometry.Bpi, std::memory_order_release);
	}
	const auto sourceLength = RecordingMasterLengthSamps();
	// Loaded/overdubbed takes may enter an already-following session between
	// timing publications. Establish their inherited ruler at this same boundary.
	if (sourceLength == 0ul || geometry.IntervalLengthSamps == 0ul || _recordingPhaseMap.IsActive()) return;
	_recordingPhaseMap.SourceLengthSamps = sourceLength;
	_recordingPhaseMap.RemoteLengthSamps = geometry.IntervalLengthSamps;
	_recordingPhaseMap.Rebase(sceneSample, ninjam::SourcePhaseAtRemotePhase(geometry.PhaseSamps,
		sourceLength, geometry.IntervalLengthSamps));
}

void LoopTake::ApplyRemoteTiming(const ninjam::RemoteLoopTiming& timing) noexcept
{
	const auto sourceLength = RecordingMasterLengthSamps();
	if (sourceLength == 0ul)
	{
		ApplyAcceptedTimingCorrection(timing.LegacySourceCorrection, timing.Generation, timing.RelocateMidi);
		return;
	}
	if (timing.Generation == 0u || timing.Generation <= _audioTimingGeneration || timing.RemoteLength == 0ul) return;
	const auto sourceBefore = _recordingPhaseMap.IsActive()
		? _recordingPhaseMap.SourceCoordinateAt(timing.SceneSample)
		: static_cast<std::int64_t>(ninjam::SourcePhaseAtRemotePhase(timing.PreviousMasterPhase,
			sourceLength, timing.PreviousMasterLength));
	const auto correction = ninjam::SourceCorrectionAtRemotePhase(sourceBefore, sourceLength,
		timing.RemotePhase, timing.RemoteLength);
	ApplyAcceptedTimingCorrection(correction, timing.Generation, timing.RelocateMidi);
	_recordingPhaseMap.SourceLengthSamps = sourceLength;
	_recordingPhaseMap.RemoteLengthSamps = timing.RemoteLength;
	_recordingPhaseMap.Rebase(timing.SceneSample, sourceBefore + correction);
}

bool LoopTake::_ShiftDirectPlaybackCursors(long long deltaSamps) noexcept
{
	auto state = _BorrowAudioState();
	bool moved = false;
	if (state)
	{
		for (const auto& loop : state->Loops)
		{
			if (loop && loop->LoopLength() > 0ul)
			{
				loop->ShiftPlayIndex(deltaSamps);
				moved = true;
			}
		}
	}

	const auto midiLoopLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (midiLoopLength > 0ul)
	{
		const auto length = static_cast<long long>(midiLoopLength);
		auto shifted = (static_cast<long long>(_midiVisualPlayIndex.load(std::memory_order_relaxed))
			+ (deltaSamps % length)) % length;
		if (shifted < 0)
			shifted += length;
		_MoveMidiVisualCursor(static_cast<unsigned long>(shifted), deltaSamps);
		moved = true;
	}
	return moved;
}

void LoopTake::_ClearRelocatedRecordedPlaybackDelay(long long deltaSamps) noexcept
{
	auto state = _BorrowAudioState();
	if (!state) return;
	for (const auto& loop : state->Loops)
		if (loop && loop->LoopLength() > 0ul
			&& deltaSamps % static_cast<long long>(loop->LoopLength()) != 0)
			loop->ClearRecordedPlaybackDelay();
}

void LoopTake::_RequestMidiRelocationChase() noexcept
{
	auto loops = _BorrowMidiLoopSnapshot();
	if (!loops) return;
	for (const auto& loop : *loops)
		if (loop) loop->RequestRelocationChase();
}

void LoopTake::CaptureSceneAnchors(std::uint64_t sceneCoordinateSamps) noexcept
{
	auto state = _BorrowAudioState();
	if (state)
	{
		for (const auto& loop : state->Loops)
		{
			if (loop && loop->LoopLength() > 0ul && !loop->HasSceneAnchor())
			{
				loop->SetSceneAnchor(static_cast<unsigned long>(ninjam::CaptureSceneAnchor(
					sceneCoordinateSamps, loop->BodyPlayIndex(), loop->LoopLength())));
			}
		}
	}

	const auto midiLoopLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (midiLoopLength > 0ul && !_hasMidiSceneAnchor.load(std::memory_order_acquire))
	{
		_midiSceneAnchor.store(static_cast<unsigned long>(ninjam::CaptureSceneAnchor(sceneCoordinateSamps,
			_midiVisualPlayIndex.load(std::memory_order_relaxed), midiLoopLength)), std::memory_order_relaxed);
		_hasMidiSceneAnchor.store(true, std::memory_order_release);
	}
}

void LoopTake::InvalidateSceneAnchors() noexcept
{
	auto state = _BorrowAudioState();
	if (state)
	{
		for (const auto& loop : state->Loops)
			if (loop) loop->InvalidateSceneAnchor();
	}
	_hasMidiSceneAnchor.store(false, std::memory_order_release);
}

void LoopTake::CaptureMappedSourceAnchors(std::int64_t sourceCoordinateSamps, std::uint64_t sceneSample) noexcept
{
	// Configured capture publishes its final cursor at the activation boundary.
	if (_triggerCaptureConfigured && (!_capturePlaybackPrepared.load(std::memory_order_acquire)
		|| _capturePlaybackPending.load(std::memory_order_acquire) != CapturePlaybackPreparation::None))
		return;

	if (RecordingMasterLengthSamps() > 0ul)
	{
		if (!_recordingPhaseMap.IsActive()) return;
		sourceCoordinateSamps = _recordingPhaseMap.SourceCoordinateAt(sceneSample);
	}
	auto state = _BorrowAudioState();
	if (state)
		for (const auto& loop : state->Loops)
			if (loop && loop->LoopLength() > 0ul)
				loop->SetSceneAnchor(static_cast<unsigned long>(ninjam::PositiveModulo(
					sourceCoordinateSamps
					- static_cast<long long>(loop->BodyPlayIndex()), loop->LoopLength())));
	const auto midiLoopLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (midiLoopLength > 0ul)
	{
		_midiSceneAnchor.store(static_cast<unsigned long>(ninjam::PositiveModulo(
			sourceCoordinateSamps
			- static_cast<long long>(_midiVisualPlayIndex.load(std::memory_order_relaxed)), midiLoopLength)),
			std::memory_order_relaxed);
		_hasMidiSceneAnchor.store(true, std::memory_order_release);
	}
}

void LoopTake::ResetTimingEpoch() noexcept
{
	_recordingPhaseMap = {};
	_audioTimingGeneration = 0u;
	InvalidateSceneAnchors();
}

void LoopTake::RestoreMappedSourceCoordinate(std::int64_t sourceCoordinateSamps, std::uint64_t sceneSample) noexcept
{
	// Continuous playback owns its fractional cursor. Accepted remote corrections
	// retarget the take trajectory in ApplyRemoteTiming; restoring here would
	// discard the remaining audible alignment error on every callback.
	if (_hasPlaybackRateBlock) return;
	// Configured capture publishes its final cursor at the activation boundary.
	if (_triggerCaptureConfigured && (!_capturePlaybackPrepared.load(std::memory_order_acquire)
		|| _capturePlaybackPending.load(std::memory_order_acquire) != CapturePlaybackPreparation::None))
		return;

	if (RecordingMasterLengthSamps() > 0ul)
	{
		if (!_recordingPhaseMap.IsActive()) return;
		sourceCoordinateSamps = _recordingPhaseMap.SourceCoordinateAt(sceneSample);
	}
	auto state = _BorrowAudioState();
	if (state)
		for (const auto& loop : state->Loops)
			if (loop && loop->LoopLength() > 0ul)
			{
				const auto length = loop->LoopLength();
				if (!loop->HasSceneAnchor())
				{
					loop->SetSceneAnchor(static_cast<unsigned long>(ninjam::PositiveModulo(
						sourceCoordinateSamps - static_cast<long long>(loop->BodyPlayIndex()), length)));
				}
				loop->SetBodyPlayIndex(static_cast<unsigned long>(ninjam::PositiveModulo(
					sourceCoordinateSamps - static_cast<long long>(loop->SceneAnchor()), length)));
			}
	const auto midiLoopLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (midiLoopLength > 0ul)
	{
		if (!_hasMidiSceneAnchor.load(std::memory_order_acquire))
		{
			_midiSceneAnchor.store(static_cast<unsigned long>(ninjam::PositiveModulo(
				sourceCoordinateSamps - static_cast<long long>(_midiVisualPlayIndex.load(std::memory_order_relaxed)), midiLoopLength)),
				std::memory_order_relaxed);
			_hasMidiSceneAnchor.store(true, std::memory_order_release);
		}
		const auto before = _midiVisualPlayIndex.load(std::memory_order_relaxed);
		const auto target = static_cast<unsigned long>(ninjam::PositiveModulo(
			sourceCoordinateSamps
			- static_cast<long long>(_midiSceneAnchor.load(std::memory_order_relaxed)), midiLoopLength));
		// Capture bounded diagnostic work, never format/log on the callback.
		_mappedMidiRestorePair.store((static_cast<std::uint64_t>(before) << 32u) | target,
			std::memory_order_relaxed);
		_mappedMidiRestoreCount.fetch_add(1u, std::memory_order_relaxed);
		const auto circularMove = ninjam::SignedCircularDifference(before, target, midiLoopLength);
		if (circularMove != 0)
			_mappedMidiRestoreChangedCount.fetch_add(1u, std::memory_order_relaxed);
		if (circularMove < 0)
		{
			const auto backstep = static_cast<unsigned int>(-circularMove);
			if (backstep > _mappedMidiLargestBackstepSamps.load(std::memory_order_relaxed))
				_mappedMidiLargestBackstepSamps.store(backstep, std::memory_order_relaxed);
		}
		_MoveMidiVisualCursor(target, static_cast<long long>(target) - static_cast<long long>(before));
	}
}

void LoopTake::_MoveMidiVisualCursor(unsigned long target, long long translationSamps) noexcept
{
	const auto length = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (length == 0ul)
		return;
	_midiVisualPlayIndex.store(target % length, std::memory_order_relaxed);
	_midiAnchorCorrection.fetch_sub(static_cast<std::int32_t>(translationSamps),
		std::memory_order_relaxed);
}

void LoopTake::SetInitialLocalTransportOffsetSamps(long long targetSamps) noexcept
{
	_desiredLocalTransportOffsetSamps.store(targetSamps, std::memory_order_release);
}

void LoopTake::SetLocalTransportOffsetSamps(long long targetSamps, double masterRecordingRate,
    unsigned long remoteLength, unsigned long legacySourceLength) noexcept
{
    const auto sourceLength = RecordingMasterLengthSamps() ? RecordingMasterLengthSamps() : legacySourceLength;
    const auto scale = remoteLength ? (sourceLength ? static_cast<double>(sourceLength) / remoteLength : 1.0)
        : masterRecordingRate / RecordingPlaybackRate();
    targetSamps = static_cast<long long>(std::llround(static_cast<double>(targetSamps) * scale));
	_desiredLocalTransportOffsetSamps.store(targetSamps, std::memory_order_release);
	_TryApplyLocalTransportOffset();
}

long long LoopTake::_OffsetDelta(long long targetSamps, long long appliedSamps) noexcept
{
	if (targetSamps >= 0 && appliedSamps < 0
		&& targetSamps > (std::numeric_limits<long long>::max)() + appliedSamps)
		return (std::numeric_limits<long long>::max)();
	if (targetSamps < 0 && appliedSamps > 0
		&& targetSamps < (std::numeric_limits<long long>::min)() + appliedSamps)
		return (std::numeric_limits<long long>::min)();
	return targetSamps - appliedSamps;
}

void LoopTake::_TryApplyLocalTransportOffset() noexcept
{
	const auto targetSamps = _desiredLocalTransportOffsetSamps.load(std::memory_order_acquire);
	const auto deltaSamps = _OffsetDelta(targetSamps, _appliedLocalTransportOffsetSamps);
	if (deltaSamps == 0)
		return;
	if (_hasPlaybackRateBlock)
	{
		_pendingSourcePhaseCorrection += static_cast<double>(deltaSamps);
		_sourceTransitionActive = true;
		_appliedLocalTransportOffsetSamps = targetSamps;
		return;
	}

	if (_ShiftDirectPlaybackCursors(deltaSamps))
	{
		_ClearRelocatedRecordedPlaybackDelay(deltaSamps);
		const auto midiLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
		if (midiLength > 0ul && deltaSamps % static_cast<long long>(midiLength) != 0)
			_RequestMidiRelocationChase();
		_appliedLocalTransportOffsetSamps = targetSamps;
	}
}

void LoopTake::QueueTimingCorrection(long long deltaSamps,
	std::uint64_t generation,
	TimingCorrectionReason reason) noexcept
{
	if (reason == TimingCorrectionReason::Invalidation)
	{
		InvalidateTimingCorrections();
		return;
	}
	if (generation == 0u || deltaSamps == 0)
		return;

	const auto previousGeneration = _timingCorrectionGeneration.load(std::memory_order_relaxed);
	if (previousGeneration != generation)
	{
		_pendingTimingCorrectionSamps.store(0, std::memory_order_release);
		_timingCorrectionGeneration.store(generation, std::memory_order_release);
	}
	_pendingTimingCorrectionSamps.fetch_add(deltaSamps, std::memory_order_release);
	_queuedTimingCorrectionCount.fetch_add(1u, std::memory_order_relaxed);
}

void LoopTake::InvalidateTimingCorrections() noexcept
{
	_pendingTimingCorrectionSamps.store(0, std::memory_order_release);
	_timingCorrectionGeneration.store(0u, std::memory_order_release);
}

bool LoopTake::IsArmed() const
{
	auto state = _state.load(std::memory_order_acquire);
	if (_captureCancelled.load(std::memory_order_acquire))
		return false;
	return (STATE_RECORDING == state) ||
		(STATE_PLAYINGRECORDING == state) ||
		(STATE_OVERDUBBING == state) ||
		(STATE_PUNCHEDIN == state) ||
		(STATE_OVERDUBBINGRECORDING == state) ||
		_isPunchInActive.load(std::memory_order_acquire);
}

void LoopTake::EndMultiWrite(unsigned int numSamps,
	bool updateIndex,
	Audible::AudioSourceType source)
{
	if (_triggerCaptureConfigured && !_captureBoundaryStarted) return;

	// Retired Station snapshots may still route here until the audio reader acknowledges.
	const auto captureGeneration = _captureGeneration.load(std::memory_order_acquire);
	if (_captureCancelled.load(std::memory_order_acquire))
		return;
	auto audioState = _BorrowAudioState();
	if (!audioState)
		return;

	for (const auto& loop : audioState->Loops)
		if (loop)
		{
			loop->EndWrite(numSamps, updateIndex);
			if (_triggerCaptureConfigured && !loop->TriggerCaptureCoverageValid())
				_audioCaptureAdmitted.store(false, std::memory_order_release);
		}

	auto isRecording = IsArmed();
	auto takeState = _state.load(std::memory_order_acquire);
	auto isEndRecording = (STATE_PLAYINGRECORDING == takeState) ||
		(STATE_OVERDUBBINGRECORDING == takeState);

	if (isEndRecording)
	{
		_endRecordSampCount += numSamps;
		bool covered = _endRecordSampCount >= _endRecordSamps;
		if (_triggerCaptureConfigured)
		{
			covered = _audioCaptureAdmitted.load(std::memory_order_acquire);
			for (const auto& loop : audioState->Loops)
				if (loop && !loop->TriggerCaptureComplete()) covered = false;
		}
		if (covered && !_isPunchInActive.load(std::memory_order_acquire))
			_PublishRecordingCompletion(captureGeneration);
	}

	if (isRecording)
	{
		const auto sourceEnd = CaptureSourcePositionAtDeviceSample(CaptureBoundarySample() + numSamps);
		if (sourceEnd && *sourceEnd >= 0.0 && *sourceEnd <= (std::numeric_limits<unsigned long>::max)())
			_recordedSampCount.store(static_cast<unsigned long>(std::floor(*sourceEnd)), std::memory_order_relaxed);
		else _recordedSampCount.fetch_add(numSamps, std::memory_order_relaxed);
		_loopsNeedUpdating = true;
		_changesMade = true;
	}
}

void LoopTake::SetSelectDepth(base::SelectDepth depth)
{
	Jammable::SetSelectDepth(depth);
	if (_guiRack)
		_guiRack->SetVisible(depth == base::SelectDepth::DEPTH_LOOPTAKE || depth == base::SelectDepth::DEPTH_LOOP);
}

ActionResult LoopTake::OnAction(actions::TouchAction action)
{
	if (!_isEnabled || !_isVisible)
		return ActionResult::NoAction();

	if (_IsGestureActive(GestureKind::MidiQuantisation))
	{
		if (actions::TouchAction::TOUCH_UP == action.State)
		{
			const auto quantisation = MidiQuantisation();
			if (!_GestureState().Moved)
				_ApplyMidiQuantisationGesture(midi::MidiQuantisationGesture::Toggle, quantisation.Fraction, "click-toggle");

			_EndGesture();
			return { true, "", "", actions::ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<base::GuiElement>() };
		}

		return { true, "", "", actions::ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<base::GuiElement>() };
	}

	return Jammable::OnAction(action);
}

ActionResult LoopTake::BeginMidiQuantisationGesture(actions::TouchAction action)
{
	if (!_isEnabled || !_isVisible)
		return ActionResult::NoAction();

	if ((actions::TouchAction::TOUCH_DOWN != action.State)
		|| (0 != action.Index)
		|| !_HasMidiQuantisationGestureModifiers(action.Modifiers))
		return ActionResult::NoAction();

	action = GlobalToLocal(action);

	const auto quantisation = MidiQuantisation();
	_BeginGesture(GestureKind::MidiQuantisation,
		action.Position,
		midi::MidiQuantisation::FractionIndex(quantisation.Fraction));

	ActionResult res;
	res.IsEaten = true;
	res.ResultType = actions::ACTIONRESULT_ACTIVEELEMENT;
	res.ActiveElement = GuiElement::shared_from_this();
	return res;
}

ActionResult LoopTake::OnAction(actions::TouchMoveAction action)
{
	if (!_isEnabled || !_isVisible)
		return ActionResult::NoAction();

	if (!_IsGestureActive(GestureKind::MidiQuantisation))
		return Jammable::OnAction(action);

	_MarkGestureMoved();

	action = GlobalToLocal(action);
	const auto delta = action.Position - _GestureState().StartPosition;
	const auto startFraction = midi::MidiQuantisation::ClampFractionIndex(_GestureState().StartValue);
	const auto fraction = midi::MidiQuantisation::ResolveDragFraction(startFraction, delta.Y);

	_ApplyMidiQuantisationGesture(midi::MidiQuantisationGesture::DragFraction, fraction, "drag-fraction");
	return { true, "", "", actions::ACTIONRESULT_DEFAULT, nullptr, std::weak_ptr<base::GuiElement>() };
}

ActionResult LoopTake::OnAction(GuiAction action)
{
	auto res = GuiElement::OnAction(action);

	if (!_isEnabled || !_isVisible)
		return res;

	if (res.IsEaten)
		return res;

	if (auto chans = std::get_if<GuiAction::GuiConnections>(&action.Data))
	{
		for (auto chan = 0u; chan < _audioMixers.size(); chan++)
		{
			std::vector<std::pair<unsigned int, unsigned int>> chanConnections;
			std::copy_if(chans->Connections.begin(), chans->Connections.end(), std::back_inserter(chanConnections),
				[chan](const std::pair<unsigned int, unsigned int>& pair) {
					return pair.first == chan;
				});

			std::vector<unsigned int> secondElements;
			std::transform(chanConnections.begin(), chanConnections.end(), std::back_inserter(secondElements),
				[](const std::pair<unsigned int, unsigned int>& pair) {
					return pair.second;
				});
			_audioMixers[chan]->SetChannels(secondElements);
		}
	}
	else if (auto d = std::get_if<GuiAction::GuiDouble>(&action.Data))
	{
		if (0 == action.Index)
		{
			GuiAction mixerAction = action;
			mixerAction.ElementType = GuiAction::ACTIONELEMENT_SLIDER;
			_masterMixer->OnAction(mixerAction);
		}
		else if ((action.Index > 0) && ((action.Index - 1) < _loops.size()))
		{
			_loops[action.Index - 1]->SetMixerLevel(d->Value);
		}
	}
	else if (std::get_if<GuiAction::GuiInt>(&action.Data))
	{
		// Rack state pre-notification from _guiRack — forward to parent receiver (Station).
		if (_receiver)
			_receiver->OnAction(action);
	}
	else if (auto arr = std::get_if<GuiAction::GuiIntArray>(&action.Data))
	{
		if (GuiAction::ACTIONELEMENT_MIDIQUANTISATION == action.ElementType)
		{
			const auto previous = MidiQuantisation();
			const auto updated = midi::MidiQuantisation::ApplyGuiPayload(previous,
				arr->Values.data(),
				arr->Values.size());
			if (_loggingConfig.Ui == "verbose" && previous.Fraction != updated.Fraction)
				_LogMidiQuantisationFractionChange(previous.Fraction, updated.Fraction, "gui-action");
			SetMidiQuantisationFromUserEdit(updated);
		}
	}

	return res;
}

ActionResult LoopTake::OnAction(JobAction action)
{
	switch (action.JobActionType)
	{
	case JobAction::JOB_LOADVST:
	{
		auto plugin = action.PreInitPlugin ? action.PreInitPlugin : vst::MakePluginForPath(action.VstPath);
		auto hostChannels = NumInputChannels(Audible::AUDIOSOURCE_LOOPS);
		if (hostChannels == 0u) hostChannels = std::max(2u, NumBusChannels());
		const bool loaded = plugin->Load(action.VstPath, _sampleRate, _lastBufSize, hostChannels, vst::HostedLayoutMode::Exact);
		if (action.VstIdentity.empty()) action.VstIdentity = plugin->StateId();
		plugin->SetStateId(action.VstIdentity);
		if (loaded && !action.VstInitialState.empty()) plugin->SetState(action.VstInitialState);
		if (!loaded) { vst::QueueForUiThreadDestroy(std::move(plugin)); plugin.reset(); }
		{
			std::lock_guard<std::mutex> lock(_vstPathsMutex);
			// Multiple serialized jobs can complete before the UI publishes. Compose
			// against the latest delivered chain so no earlier edit is discarded.
			const auto chain = _flipVstChain.load(std::memory_order_acquire) ? _backVstChain : _vstChain.load(std::memory_order_acquire);
			auto replacement = std::make_shared<vst::VstChain>();
			if (chain) for (size_t i = 0u; i < chain->NumPlugins(); ++i) replacement->AddSlot(chain->GetPlugin(i));
			io::JamFile::VstEntry saved;
			saved.Id = action.VstIdentity;
			saved.Path = utils::EncodeUtf8(action.VstPath);
			saved.State = io::JamFile::VstEntry::EncodeState(action.VstInitialState);
			auto retry = std::find_if(_vstSavedEntries.begin(), _vstSavedEntries.end(), [&](const auto& entry) { return entry.Id == action.VstIdentity; });
			// Legacy single-slot requests choose a replacement identity; row requests retain their exact ID.
			if (action.VstManaged && retry == _vstSavedEntries.end() && !_vstSavedEntries.empty() && !replacement->GetPlugin(0u)) retry = _vstSavedEntries.begin();
			if (action.VstManaged && retry != _vstSavedEntries.end())
			{
				saved.AudioEnabled = retry->AudioEnabled;
				saved.MidiEnabled = retry->MidiEnabled;
				if (plugin)
				{
					plugin->SetAudioEnabled(saved.AudioEnabled);
					plugin->SetMidiEnabled(saved.MidiEnabled);
				}
				const auto index = static_cast<std::size_t>(retry - _vstSavedEntries.begin());
				replacement->ReplaceSlot(index, std::move(plugin));
				_vstPluginPaths[index] = action.VstPath;
				*retry = std::move(saved);
			}
			else
			{
				replacement->AddSlot(std::move(plugin));
				_vstPluginPaths.push_back(action.VstPath);
				_vstSavedEntries.push_back(std::move(saved));
			}
			_backVstChain = std::move(replacement);
			++_rackRevision;
			_flipVstChain.store(true, std::memory_order_release);
		}
		if (_vstJobsPending.load(std::memory_order_acquire) != 0u) _vstJobsPending.fetch_sub(1u, std::memory_order_release);
		_changesMade = true;
		ActionResult res;
		res.IsEaten = true;
		res.ResultType = actions::ACTIONRESULT_DEFAULT;
		return res;
	}
	case JobAction::JOB_UNLOADVST:
	{
		{
			std::lock_guard<std::mutex> lock(_vstPathsMutex);
			const auto chain = _flipVstChain.load(std::memory_order_acquire) ? _backVstChain : _vstChain.load(std::memory_order_acquire);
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
					else replacement->AddSlot(std::move(existing));
				}
				_vstPluginPaths.erase(_vstPluginPaths.begin() + static_cast<std::ptrdiff_t>(removeIndex));
				_pendingDeletedVstRouteIds.push_back(_vstSavedEntries[removeIndex].Id);
				_vstSavedEntries.erase(_vstSavedEntries.begin() + static_cast<std::ptrdiff_t>(removeIndex));
				_backVstChain = std::move(replacement);
			++_rackRevision;
				_flipVstChain.store(true, std::memory_order_release);
			}
		}
		if (_vstJobsPending.load(std::memory_order_acquire) != 0u) _vstJobsPending.fetch_sub(1u, std::memory_order_release);
		_changesMade = true;
		ActionResult res;
		res.IsEaten = true;
		res.ResultType = actions::ACTIONRESULT_DEFAULT;
		return res;
	}
	case JobAction::JOB_UPDATELOOPS:
	{
		if (action.CaptureGeneration != 0u &&
			(action.CaptureGeneration != _captureGeneration.load(std::memory_order_acquire) ||
			 _captureCancelled.load(std::memory_order_acquire)))
			return {};
		_UpdateLoops();

		ActionResult res;
		res.IsEaten = true;
		res.ResultType = actions::ACTIONRESULT_DEFAULT;

		return res;
	}
	break;
	case JobAction::JOB_UPDATEMIDIQUANTISATION:
	{
		if (_localMasterQuantisationPrepared.load(std::memory_order_acquire))
		{
			_midiQuantisationUpdatePending.store(true, std::memory_order_release);
			return {};
		}
		std::scoped_lock midiLock(_midiCaptureMutex);
		const auto settings = ResolvedMidiQuantisation();
		bool retry = false;
		for (auto& midiLoop : action.MidiLoops)
		{
			if (midiLoop)
				retry |= !midiLoop->SetQuantisation(settings, MidiQuantisationTransportStartSamps(), _ForcedMidiQuantisationEnabled());
		}
		if (retry)
			_midiQuantisationUpdatePending.store(true, std::memory_order_release);

		const auto displayLength = static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
		for (auto& midiLoop : action.MidiLoops)
		{
			if (midiLoop)
				midiLoop->QueueModelUpdateFromEvents(displayLength, true);
		}

		ActionResult res;
		res.IsEaten = true;
		res.ResultType = actions::ACTIONRESULT_DEFAULT;
		return res;
	}
	break;
	case JobAction::JOB_ENDRECORDING:
	{
		if (action.CaptureGeneration != _captureGeneration.load(std::memory_order_acquire))
			return {};
		const auto state = _state.load(std::memory_order_acquire);
		if (state != STATE_PLAYINGRECORDING && state != STATE_OVERDUBBINGRECORDING)
			return {};
		EndRecording();
		_UpdateLoops();
		_UpdateMidiModels(true);

		ActionResult res;
		res.IsEaten = true;
		res.ResultType = actions::ACTIONRESULT_DEFAULT;

		return res;
	}
	break;
	}

	return ActionResult::NoAction();
}

std::string LoopTake::Id() const
{
	return _id;
}

std::string LoopTake::SourceId() const
{
	return _sourceId;
}

LoopTake::LoopTakeSource LoopTake::TakeSourceType() const
{
	return _sourceType;
}

LoopTake::LoopTakeState LoopTake::TakeState() const
{
	return _state.load(std::memory_order_relaxed);
}

unsigned long LoopTake::NumRecordedSamps() const
{
	return _recordedSampCount.load(std::memory_order_relaxed);
}

unsigned long LoopTake::VisualLoopLengthSamps() const noexcept
{
	auto length = 0ul;
	for (const auto& loop : _loops)
	{
		if (loop)
			length = std::max(length, loop->LoopLength());
	}

	if (length > 0ul)
		return length;

	return _midiVisualLoopLength.load(std::memory_order_relaxed);
}

double LoopTake::LoopIndexFrac() const noexcept
{
	const auto state = _state.load(std::memory_order_relaxed);
	const auto isRecording = (STATE_RECORDING == state) ||
		(STATE_OVERDUBBING == state) ||
		(STATE_PUNCHEDIN == state);

	if (isRecording)
		return 0.0;

	std::shared_ptr<Loop> representativeLoop;
	for (const auto& loop : _loops)
	{
		if (!loop)
			continue;

		if (!representativeLoop || (loop->LoopLength() > representativeLoop->LoopLength()))
			representativeLoop = loop;
	}

	if (representativeLoop)
		return representativeLoop->LoopIndexFrac();

	const auto midiLoopLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (midiLoopLength > 0ul)
	{
		return 1.0 - std::max(0.0, std::min(1.0,
			((double)(_midiVisualPlayIndex.load(std::memory_order_relaxed) % midiLoopLength)) / ((double)midiLoopLength)));
	}

	return 0.0;
}

void LoopTake::CompleteLocalMasterQuantisationOnOwner() noexcept
{
	std::scoped_lock lock(_midiCaptureMutex);
	for (const auto& loop : _midiLoops)
		if (loop) loop->CompletePreparedQuantisationOnOwner();
}

void LoopTake::CancelLocalMasterQuantisationOnOwner() noexcept
{
	std::scoped_lock lock(_midiCaptureMutex);
	std::uint8_t expected = 0u;
	while (!_promotionTopologyGate.compare_exchange_weak(expected, 2u,
		std::memory_order_seq_cst))
	{
		expected = 0u;
		std::this_thread::yield();
	}
	for (const auto& loop : _midiLoops)
		if (loop) loop->CancelPreparedQuantisationOnOwner();
	_preparedMasterTapLengthSamps.store(0ul, std::memory_order_release);
	_localMasterQuantisationPrepared.store(false, std::memory_order_release);
	_midiQuantisationUpdatePending.store(true, std::memory_order_release);
	_promotionTopologyGate.store(0u, std::memory_order_seq_cst);
}

bool LoopTake::PrepareLocalMasterQuantisation(unsigned int grainSamps,
	std::uint64_t rebasedTransportStartSamps,
	unsigned int masterTapLengthSamps, unsigned int masterTapDivisions) noexcept
{
	std::scoped_lock lock(_midiCaptureMutex);
	// Serialize the complete prepared value with callback claims, including
	// audio-only takes that have no MidiLoop publication gate of their own.
	std::uint8_t expected = 0u;
	while (!_promotionTopologyGate.compare_exchange_weak(expected, 2u,
		std::memory_order_seq_cst))
	{
		expected = 0u;
		std::this_thread::yield();
	}
	struct OwnerClaim
	{
		std::atomic<std::uint8_t>& Gate;
		~OwnerClaim() { Gate.store(0u, std::memory_order_seq_cst); }
	} ownerClaim{ _promotionTopologyGate };

	auto settings = MidiQuantisation();
	settings.GrainSamps = grainSamps;
	auto resolved = _ResolvedMidiQuantisation(settings);
	// A promoted local master replaces the former first-master base grid.
	// Keep remote authority intact and publish the local reset with activation.
	if (!resolved.HasRemoteGrid())
	{
		resolved.BaseIntervalSamps = 0u;
		resolved.BaseDivisions = 0u;
	}
	if (masterTapLengthSamps > 0u)
	{
		if (masterTapDivisions == 0u) return false;
		for (const auto& loop : GetLoops())
			if (loop && !loop->CanSetLogicalLengthAtAudioBoundary(masterTapLengthSamps)) return false;
		resolved.BaseIntervalSamps = masterTapLengthSamps;
		resolved.BaseDivisions = masterTapDivisions;
	}
	_preparedMasterTapLengthSamps.store(masterTapLengthSamps, std::memory_order_release);
	_preparedLocalMasterBaseGridPacked.store(
		(static_cast<std::uint64_t>(resolved.BaseIntervalSamps) << 32u) | resolved.BaseDivisions,
		std::memory_order_release);
	_preparedLocalMasterQuantisationPacked.store(settings.Pack(), std::memory_order_release);
	_preparedLocalMasterTransportStart.store(rebasedTransportStartSamps, std::memory_order_release);
	_localMasterQuantisationPrepared.store(true, std::memory_order_release);
	for (const auto& loop : _midiLoops)
		if (loop && !loop->PrepareQuantisation(resolved, rebasedTransportStartSamps,
			_ForcedMidiQuantisationEnabled())) return false;
	return true;
}

bool LoopTake::TryClaimPreparedMidiQuantisationAtAudioBoundary() noexcept
{
	std::uint8_t expected = 0u;
	if (!_promotionTopologyGate.compare_exchange_strong(expected, 1u,
		std::memory_order_seq_cst)) return false;
	const auto masterTapLength = _preparedMasterTapLengthSamps.load(std::memory_order_acquire);
	if (masterTapLength > 0ul)
	{
		_promotionAudioLoopLease = _BorrowAudioState();
		if (!_promotionAudioLoopLease.ReadSucceeded())
		{
			ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
			return false;
		}
		if (_promotionAudioLoopLease)
			for (const auto& loop : _promotionAudioLoopLease->Loops)
				if (loop && !loop->CanSetLogicalLengthAtAudioBoundary(masterTapLength))
				{
					ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
					return false;
				}
	}
	_promotionMidiLoopLease = _BorrowMidiLoopSnapshot();
	if (!_promotionMidiLoopLease.ReadSucceeded())
	{
		ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
		return false;
	}
	if (_promotionMidiLoopLease)
		for (const auto& loop : *_promotionMidiLoopLease)
			if (loop && !loop->TryClaimPreparedQuantisationAtAudioBoundary())
			{
				ReleasePreparedMidiQuantisationClaimAtAudioBoundary();
				return false;
			}
	return true;
}

void LoopTake::ReleasePreparedMidiQuantisationClaimAtAudioBoundary() noexcept
{
	if (_promotionMidiLoopLease)
		for (const auto& loop : *_promotionMidiLoopLease)
			if (loop) loop->ReleasePreparedQuantisationClaimAtAudioBoundary();
	_promotionMidiLoopLease.reset();
	_promotionAudioLoopLease.reset();
	std::uint8_t expected = 1u;
	_promotionTopologyGate.compare_exchange_strong(expected, 0u,
		std::memory_order_seq_cst);
}

void LoopTake::ActivatePreparedMidiQuantisationAtAudioBoundary() noexcept
{
	if (!_localMasterQuantisationPrepared.load(std::memory_order_acquire)) return;
	const auto masterTapLength = _preparedMasterTapLengthSamps.load(std::memory_order_acquire);
	if (masterTapLength > 0ul && RecordingMasterLengthSamps() > 0ul)
	{
		_recordingBaselinePacked.store((static_cast<std::uint64_t>(masterTapLength) << 32u)
			| static_cast<unsigned int>(_preparedLocalMasterBaseGridPacked.load(std::memory_order_acquire)),
			std::memory_order_release);
		_recordingPhaseMap = {};
	}
	if (masterTapLength > 0ul && _promotionAudioLoopLease)
		for (const auto& loop : _promotionAudioLoopLease->Loops)
			if (loop) loop->SetLogicalLengthAtAudioBoundary(masterTapLength);
	_preparedMasterTapLengthSamps.store(0ul, std::memory_order_release);
	_midiBaseGridPacked.store(_preparedLocalMasterBaseGridPacked.load(std::memory_order_acquire),
		std::memory_order_release);
	_midiQuantisationPacked.store(
		_preparedLocalMasterQuantisationPacked.load(std::memory_order_acquire),
		std::memory_order_release);
	_midiTransportStartSamps.store(
		_preparedLocalMasterTransportStart.load(std::memory_order_acquire),
		std::memory_order_release);
	if (_promotionMidiLoopLease)
		for (const auto& loop : *_promotionMidiLoopLease)
			if (loop) loop->ActivatePreparedQuantisationAtAudioBoundary();
	_localMasterQuantisationPrepared.store(false, std::memory_order_release);
}

std::optional<std::uint32_t> LoopTake::MasterPhaseAtAudioBoundary(
	const Loop* targetLoop, std::uint32_t masterLength) const noexcept
{
	if (masterLength == 0u) return std::nullopt;
	const auto state = _BorrowAudioState();
	if (!state) return std::nullopt;
	const Loop* representative = nullptr;
	for (const auto& loop : state->Loops)
	{
		if (!loop) continue;
		if (targetLoop)
		{
			if (loop.get() == targetLoop) { representative = loop.get(); break; }
		}
		else if (!representative || loop->LoopLength() > representative->LoopLength())
			representative = loop.get();
	}
	if (representative)
	{
		const auto phaseFraction = representative->LoopLength() == 0ul ? 0.0
			: static_cast<double>(representative->PlaybackBodyIndex()) / representative->LoopLength();
		return static_cast<std::uint32_t>(phaseFraction * masterLength + 0.5) % masterLength;
	}
	if (targetLoop) return std::nullopt;
	const auto midiLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (midiLength == 0ul) return std::nullopt;
	const auto midiPhase = _midiVisualPlayIndex.load(std::memory_order_relaxed) % midiLength;
	return static_cast<std::uint32_t>((static_cast<std::uint64_t>(midiPhase) * masterLength
		+ midiLength / 2u) / midiLength) % masterLength;
}

bool LoopTake::HasCameraContent() const
{
	if (_captureCancelled.load(std::memory_order_acquire)) return false;
	if (IsArmed()) return true;
	const auto hasAudio = [](const auto& loops) {
		return std::any_of(loops.begin(), loops.end(), [](const auto& loop) {
			return loop && loop->LoopLength() > 0ul;
		});
	};
	if (hasAudio(_loops) || hasAudio(_backLoops)) return true;
	// EventCount can read the MIDI-writer buffer before first publication.
	std::scoped_lock midiLock(_midiCaptureMutex);
	std::pair<float, float> point;
	for (const auto& loop : _midiLoops)
	{
		if (!loop) continue;
		if (loop->EventCount() > 0u) return true;
		for (size_t lane = 0u; lane < midi::MidiLoop::MaxAutomationLanes; ++lane)
			if (loop->IsAutomationLaneActive(lane) &&
				loop->SnapshotAutomationLanePoints(lane, &point, 1u) > 0u) return true;
	}
	return false;
}

graphics::CameraBounds LoopTake::CameraBoundsInParent(float parentVisualScale) const
{
	graphics::CameraBounds bounds;
	const auto takeVisualScale = static_cast<float>(_masterMixer ? _masterMixer->UnmutedLevel() : 1.0);
	const auto includeAudio = [&](const auto& loops, const auto& mixers) {
		for (size_t index = 0u; index < loops.size(); ++index)
		{
			if (!loops[index] || !loops[index]->IsVisible()) continue;
			const auto channelScale = index < mixers.size() && mixers[index]
				? static_cast<float>(mixers[index]->UnmutedLevel()) : 1.0f;
			bounds.Include(loops[index]->CameraBoundsInParent(takeVisualScale * channelScale * parentVisualScale));
		}
	};
	includeAudio(_loops, _audioMixers);
	includeAudio(_backLoops, _backAudioMixers);
	for (const auto& loop : _midiLoops)
		if (const auto model = loop ? loop->Model() : nullptr; model && model->IsVisible())
			bounds.Include(model->CameraLocalBounds().Transformed(model->ModelPosition(),
				static_cast<float>(model->ModelScale())));
	if (_takeCore && _takeCore->IsVisible()) bounds.Include(_takeCore->CameraLocalBounds());
	return bounds.Transformed(ModelPosition(), static_cast<float>(ModelScale()));
}

float LoopTake::VisualRadius() const noexcept
{
	return static_cast<float>(Loop::CalcDrawRadius(VisualLoopLengthSamps()));
}

std::optional<engine::QuantisationLoopTakeVisual> LoopTake::QuantisationVisual() const noexcept
{
	const auto midiSnapshot = _MidiLoopSnapshotState();
	const auto midiLengthSamps = _midiVisualLoopLength.load(std::memory_order_relaxed);
	const auto hasMidi = midiSnapshot && !midiSnapshot->empty() && midiLengthSamps > 0ul;
	const auto loopLengthSamps = hasMidi ? midiLengthSamps : VisualLoopLengthSamps();
	if (loopLengthSamps == 0ul)
		return std::nullopt;
	const auto loopIndexFrac = hasMidi ? _MidiLoopIndexFrac() : LoopIndexFrac();

	const auto resolvedQuantisation = ResolvedMidiQuantisation();
	const auto grainSamps = resolvedQuantisation.GrainSamps;
	// Fractional remote cells need not divide a locally recorded loop. Keep the
	// overlay visible and let its boundary source determine the final positions.
	const auto loopGrains = grainSamps > 0u ? static_cast<std::uint32_t>(
		(loopLengthSamps + grainSamps - 1u) / grainSamps) : 0u;

	const auto takeSize = GetSize();
	const auto takePos = ModelPosition();
	return QuantisationLoopTakeVisual{
		loopLengthSamps,
		grainSamps,
		loopGrains,
		loopIndexFrac,
		takePos.Y,
		std::max(8.0f, static_cast<float>(takeSize.Height) * 0.45f),
		VisualRadius(),
		MidiQuantisation().Fraction,
		resolvedQuantisation.PhaseOffsetSamps,
		MidiQuantisationTransportStartSamps(),
		true,
		static_cast<std::uint32_t>(resolvedQuantisation.GridInterval()),
		static_cast<std::uint32_t>(resolvedQuantisation.GridDivisions() / midi::MidiQuantisation::Divisor(resolvedQuantisation.Fraction)),
		resolvedQuantisation.HasRemoteGrid() ? resolvedQuantisation.RemoteOriginSamps : 0,
		0,
		midiSnapshot && !midiSnapshot->empty()
	};
}

std::vector<engine::QuantisationLoopTakeVisual> LoopTake::QuantisationVisualsFor(
	const std::vector<std::shared_ptr<LoopTake>>& takes)
{
	std::vector<engine::QuantisationLoopTakeVisual> visuals;
	visuals.reserve(takes.size());

	for (const auto& take : takes)
	{
		if (!take)
			continue;

        auto visual = take->QuantisationVisual();
        if (!visual) continue;
        const auto& midiLoops = take->GetMidiLoops();
        if (midiLoops.empty())
        {
            visuals.push_back(*visual);
            continue;
        }
        // Loop-local overrides draw their own grids without changing siblings.
        for (const auto& loop : midiLoops)
        {
            if (!loop || !loop->Model()) continue;
            auto streamVisual = *visual;
            const auto settings = take->SnapshotMidiLoopQuantisation(loop);
            streamVisual.LoopLengthSamps = loop->LoopLengthSamps();
            streamVisual.GrainSamps = settings.GrainSamps;
            streamVisual.Fraction = settings.Fraction;
            streamVisual.PhaseOffsetSamps = settings.PhaseOffsetSamps;
            streamVisual.GridIntervalSamps = static_cast<std::uint32_t>(settings.GridInterval());
            streamVisual.GridBaseDivisions = static_cast<std::uint32_t>(settings.GridDivisions() / midi::MidiQuantisation::Divisor(settings.Fraction));
            streamVisual.GridOriginSamps = settings.HasRemoteGrid() ? settings.RemoteOriginSamps : 0;
            // Grids are station-local: keep the take's picker-ring center and
            // 90% height instead of the MIDI child's take-local geometry.
            visuals.push_back(streamVisual);
        }
	}

	return visuals;
}

std::shared_ptr<Loop> LoopTake::AddLoop(unsigned int chan, std::string stationName)
{
	auto newNumLoops = (unsigned int)_loops.size() + 1;
	const auto loopSlot = static_cast<unsigned int>(_backLoops.size());
	(void)chan;

	auto loopHeight = _CalcLoopHeight(_sizeParams.Size.Height, newNumLoops);

	audio::WireMixBehaviourParams wire;
	wire.Channels = { loopSlot };
	auto mixerParams = Loop::GetMixerParams({ 110, loopHeight }, wire);
	
	LoopParams loopParams;
	loopParams.Wav = stationName;
	loopParams.Id = stationName + "-" + utils::GetGuid();
	loopParams.TakeId = _id;
	loopParams.Channel = loopSlot;
	loopParams.FadeSamps = _fadeSamps;
	auto loop = std::make_shared<Loop>(loopParams, mixerParams);
	AddLoop(loop);

	return loop;
}

void LoopTake::SetStationMuteControl(const std::shared_ptr<const std::atomic<bool>>& control)
{
	_stationMuteControl = control;
	for (const auto& mixer : _audioMixers) mixer->SetStationMuteControl(control);
	for (const auto& mixer : _backAudioMixers) mixer->SetStationMuteControl(control);
	for (const auto& mixer : _generatorMixers) mixer->SetStationMuteControl(control);
	for (const auto& loop : _loops) loop->SetStationMuteControl(control);
	for (const auto& loop : _backLoops) loop->SetStationMuteControl(control);
}

void LoopTake::AddLoop(std::shared_ptr<Loop> loop)
{
	loop->SetSampleRate(_sampleRate);
	loop->SetInheritedPlaybackOffsetSamps(ResolvedMidiQuantisation().PhaseOffsetSamps);
	loop->SetAutomationTopologyChangedCallback(_automationTopologyChanged);
	loop->SetCaptureSourceMuteControl(_captureSourceMuteControl);
	loop->SetStationMuteControl(_stationMuteControl);
	_backLoops.push_back(loop);
	_backAudioBuffers.push_back(std::make_shared<audio::AudioBuffer>(_lastBufSize));
	
	MergeMixBehaviourParams mergeParams;
	if (_backAudioBuffers.size() <= NumBusChannels())
		mergeParams.Channels.push_back((unsigned int)(_backAudioBuffers.size() - 1));

	auto mixerParams = LoopTake::GetMixerParams(_guiParams.Size, mergeParams);
	auto mixer = std::make_shared<audio::AudioMixer>(mixerParams);
	mixer->SetStationMuteControl(_stationMuteControl);
	mixer->SetUnmutedLevel(1.0);
	_backAudioMixers.push_back(mixer);

	Init();

	_ArrangeChildren();

	_flipLoopBuffer = true;
	_changesMade = true;

	_guiRack->SetNumInputChannels((unsigned int)_backLoops.size());
	_guiRack->AddRoute((unsigned int)_backLoops.size() - 1, (unsigned int)_backLoops.size() - 1);
}

void LoopTake::SetMixerLevel(unsigned int chan, double level)
{
	if (chan < _audioMixers.size())
		_audioMixers[chan]->SetUnmutedLevel(level);
}

void LoopTake::SetupBuffers(unsigned int bufSize)
{
	_lastBufSize = bufSize;

	for (auto& loop : _loops)
		loop->SetBlockSize(bufSize);
	for (auto& loop : _backLoops)
		loop->SetBlockSize(bufSize);

	auto& buffers = (_flipLoopBuffer && _HasUncommittedChanges()) ?
		_backAudioBuffers :
		_audioBuffers;

	for (auto& buf : buffers)
	{
		buf->SetSize(bufSize);
		buf->Reset();
	}
}

void LoopTake::SetNumBusChannels(unsigned int chans)
{
	for (auto& mixer : _audioMixers)
		mixer->SetMaxChannels(chans);
	for (auto& mixer : _backAudioMixers)
		mixer->SetMaxChannels(chans);

	_masterMixer->SetMaxChannels(chans);
	// Resize first: GuiRouter removes routes invalidated by a shrink, while
	// preserving one-to-one defaults staged before the bus count was known.
	_guiRack->SetNumOutputChannels(chans);

	std::vector<std::vector<unsigned long>> routes(
		(std::max)(_audioMixers.size(), _backAudioMixers.size()));
	for (const auto& route : _guiRack->Routes())
		if (route.first < routes.size())
			routes[route.first].push_back(route.second);
	RestoreAudioRoutes(routes);
	if (_loops.empty() && _backLoops.empty()) _PublishAudioState();
}

void LoopTake::Record(std::vector<unsigned int> channels,
	std::string stationName,
	std::vector<unsigned int> midiChannels,
	std::vector<std::string> midiDevices,
	std::vector<std::pair<std::string, midi::MidiNoteSnapshot>> heldAtStart,
	std::uint64_t transportStartSamps,
	std::optional<std::uint32_t> midiRecordStartSample)
{
	if (STATE_INACTIVE != _state.load(std::memory_order_relaxed))
		return;

	std::scoped_lock midiLock(_midiCaptureMutex);
	_independentRecording = true;
	_recordingBaselinePacked.store(0u, std::memory_order_release);
	_recordingBaselinePending.store(true, std::memory_order_release);
	_recordingPlaybackRatePending.store(true, std::memory_order_release);
    _midiRecordStartSample = midiRecordStartSample;
    _midiCaptureCloseRequested = false;
    _midiTriggerCapturePending.store(_triggerCaptureConfigured && !midiChannels.empty(), std::memory_order_release);
	_captureCancelled.store(false, std::memory_order_release);

    if (_triggerCaptureConfigured && _triggerCaptureTiming.ContentTransportOrigin)
    {
        const auto origin = *_triggerCaptureTiming.ContentTransportOrigin;
        _midiCaptureTransportOrigin.store(origin, std::memory_order_release);
        const auto interval = ResolvedMidiQuantisation().GridInterval();
        if (origin >= 0) transportStartSamps = static_cast<std::uint64_t>(origin);
        else if (interval > 0u) transportStartSamps = _NormalizeLoopIndex(origin, interval);
    }
	_midiTransportStartSamps.store(transportStartSamps, std::memory_order_release);
	_firstRecordBlockSceneSamps.store(0u, std::memory_order_relaxed);
	_midiTransportStartFromAudio.store(false, std::memory_order_release);
	_recordedSampCount = 0;

	_InvalidateRecordingCompletion();
	_endRecordSampCount = 0;
	_endRecordSamps = 0;
	_midiVisualPlayIndex.store(0ul, std::memory_order_relaxed);
	_midiVisualLoopLength.store(0ul, std::memory_order_relaxed);
	_midiAnchorCorrection.store(0, std::memory_order_relaxed);
	_appliedLocalTransportOffsetSamps = 0;
	_isPunchInActive.store(false, std::memory_order_relaxed);
	_isMidiPunchInActive.store(false, std::memory_order_relaxed);
	_firstMasterActivationPending.store(false, std::memory_order_release);
	_midiRecordHeld.clear();
	_midiRecordSeededHeld.clear();
	_backLoops.clear();
	_recordInputChannels = channels;
    _ordinaryAudioCapture = midiChannels.empty();
	_RemoveMidiModelChildren();
	_ResetMidiOverdubSession();

	for (auto chan : channels)
	{
		auto loop = AddLoop(chan, stationName);
		loop->Record();
		if (_triggerCaptureConfigured)
			loop->ConfigureTriggerCapture(static_cast<std::int64_t>(constants::MaxLoopFadeSamps)
				+ _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps, true, false);
	}

	_midiLoops.clear();
	_midiLoopChannels.clear();
	_midiLoopDevices.clear();
	if (midiDevices.empty() && !midiChannels.empty())
		midiDevices.push_back("");

	for (const auto& midiDevice : midiDevices)
	{
		for (auto midiChan : midiChannels)
		{
			auto midiLoop = std::make_shared<midi::MidiLoop>(_sampleRate, _midiSeamMergeWindowMs);
			midiLoop->UseTakePhaseTrajectory();
			midiLoop->SetGroupId(utils::GetGuid());
			graphics::MidiModelParams modelParams;
			modelParams.ModelScale = 1.0f;
			modelParams.DrawSelectionRing = _midiLoops.empty();
			auto midiModel = std::make_shared<graphics::MidiModel>(modelParams);
			midiLoop->AttachModel(midiModel);
			midiLoop->StartRecord();
			midiLoop->SetQuantisation(ResolvedMidiQuantisation(), MidiQuantisationTransportStartSamps(), _ForcedMidiQuantisationEnabled());
			_midiLoops.push_back(midiLoop);
			_midiLoopChannels.push_back(midiChan);
			_midiLoopDevices.push_back(midiDevice);
			midiModel->SetParent(GuiElement::shared_from_this());
			_children.push_back(midiModel);
		}
	}
	_midiRecordHeld.assign(_midiLoops.size(), midi::MidiNoteSnapshot{});
	_midiRecordSeededHeld.assign(_midiLoops.size(), {});

	for (std::size_t i = 0u; i < _midiLoops.size(); ++i)
	{
		const auto midiChan = static_cast<std::uint8_t>(_midiLoopChannels[i] & midi::MidiEvent::ChannelMask);
		const auto& dev = _midiLoopDevices[i];
		auto it = std::find_if(heldAtStart.begin(), heldAtStart.end(),
			[&dev](const auto& p) { return p.first == dev; });
		if (it == heldAtStart.end())
			continue;
		const auto& snap = it->second;
		for (std::uint8_t note = 0u; note < 128u; ++note)
		{
			const auto slot = midi::MidiNote::NoteSlot(midiChan, note);
			if (snap.Held.test(slot) && snap.Velocity[slot] > 0u
				&& _RecordMidiEventUnlocked(midi::MidiEvent::MakeNoteOn(_triggerCaptureConfigured && _midiRecordStartSample ? *_midiRecordStartSample - _triggerCaptureTiming.SeamSamps : 0u, midiChan, note, snap.Velocity[slot]), dev, 0u))
				_midiRecordSeededHeld[i].set(slot);
		}
	}
	_PublishMidiLoopSnapshot();

	if (!midiChannels.empty())
	{
		Init();
		_ArrangeChildren();
	}

	//_flipLoopBuffer = true;
	_loopsNeedUpdating = true;
	_changesMade = true;
	_SetPresentationMode(PresentationMode::Record);
	_state.store(STATE_RECORDING, std::memory_order_release);
}

bool LoopTake::RecordMidiEvent(const midi::MidiEvent& ev, std::uint32_t globalSampleNow) noexcept
{
	return RecordMidiEvent(ev, "", globalSampleNow);
}

bool LoopTake::RecordMidiEvent(const midi::MidiEvent& ev,
	const std::string& device,
	std::uint32_t globalSampleNow) noexcept
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	return _RecordMidiEventUnlocked(ev, device, globalSampleNow);
}

bool LoopTake::_RecordMidiEventUnlocked(const midi::MidiEvent& ev,
	const std::string& device,
	std::uint32_t globalSampleNow) noexcept
{
    if (_midiLoops.empty()) return false;
	if (!_MapPendingMidiCaptureRate()) { CancelCapture(true); return false; }
	const auto mappedCaptureSample = _midiCaptureRateMapped ? _MappedMidiCaptureOffset(ev.sampleOffset)
		: std::optional<std::uint32_t>{};
	if (_midiCaptureRateMapped && !mappedCaptureSample) { CancelCapture(true); return false; }
    if (_triggerCaptureConfigured && _midiRecordStartSample)
    {
        const auto physical = static_cast<std::int64_t>(midi::MidiSampleDelta(ev.sampleOffset, *_midiRecordStartSample))
            + _triggerCaptureTiming.SeamSamps;
        if (physical < 0 || (_midiCaptureCloseRequested
			&& (mappedCaptureSample ? *mappedCaptureSample : physical) >= _midiCaptureFinalLength)) return false;
    }

    const auto midiChan = ev.Channel();
	const auto noteSlot = midi::MidiLoop::NoteSlot(midiChan, ev.data1);
	bool recorded = false;
	const auto recordedNow = static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
	const auto isOverdubCapture = _midiOverdubSession.Active;
	const auto punchActive = _isMidiPunchInActive.load(std::memory_order_relaxed);

	for (auto i = 0u; i < _midiLoops.size(); ++i)
	{
		if (_midiLoopChannels[i] != midiChan)
			continue;

		if (!_midiLoopDevices[i].empty() && (_midiLoopDevices[i] != device))
			continue;

		if (_midiLoops[i]->State() != midi::MidiLoopState::Recording)
			continue;

		if (isOverdubCapture)
		{
			if (i < _midiOverdubSession.Loops.size())
			{
				auto& overdub = _midiOverdubSession.Loops[i];
				if (ev.IsNoteOn())
					overdub.LiveHeld.Velocity[noteSlot] = ev.data2;
				else if (ev.IsNoteOff())
					overdub.LiveHeld.Velocity[noteSlot] = 0u;

				if (ev.IsNoteOn())
					overdub.LiveHeld.Held.set(noteSlot);
				else if (ev.IsNoteOff())
					overdub.LiveHeld.Held.reset(noteSlot);

				if (!punchActive)
					continue;

				midi::MidiEvent stamped = ev;
				stamped.sampleOffset = _triggerCaptureConfigured && _midiRecordStartSample
                    ? _MidiPhysicalCaptureOffset(ev.sampleOffset)
                    : ResolveMidiRecordSample(ev.sampleOffset, globalSampleNow, recordedNow);
                if (stamped.sampleOffset < overdub.ActivePunchStart)
                {
                    if (_triggerCaptureConfigured) continue;
                    stamped.sampleOffset = overdub.ActivePunchStart;
                }

				recorded = _AppendMidiOverdubLiveEvent(i, stamped) || recorded;
			}

			continue;
		}

		midi::MidiEvent stamped = ev;
        if (_triggerCaptureConfigured && _midiRecordStartSample)
        {
            const auto physical = static_cast<std::int64_t>(midi::MidiSampleDelta(ev.sampleOffset,
                *_midiRecordStartSample)) + _triggerCaptureTiming.SeamSamps;
            if (physical < 0 || physical > std::numeric_limits<std::int32_t>::max()) continue;
            if (_midiCaptureCloseRequested
				&& mappedCaptureSample.value_or(static_cast<std::uint32_t>(physical)) >= _midiCaptureFinalLength) continue;
            stamped.sampleOffset = mappedCaptureSample.value_or(static_cast<std::uint32_t>(physical));
        }
        else
            stamped.sampleOffset = _midiRecordStartSample
                ? ResolveMidiRecordSampleFromTrigger(ev.sampleOffset, *_midiRecordStartSample)
                : ResolveMidiRecordSample(ev.sampleOffset, globalSampleNow, recordedNow);
		if (i < _midiRecordHeld.size())
		{
			auto& held = _midiRecordHeld[i];
			if (ev.IsNoteOn())
				held.Set(midiChan, ev.data1, ev.data2);
			else if (ev.IsNoteOff())
				held.Clear(midiChan, ev.data1);
		}
        if (!_midiLoops[i]->RecordEvent(stamped))
        {
            if (_triggerCaptureConfigured)
            {
                std::cout << "[MIDI] Capture cancelled: event storage overflow\n";
                CancelCapture(true);
            }
            continue;
        }

		// Drive visual updates directly from MIDI ingress so note rendering does
		// not depend on audio-loop update cadence.
		const auto displayLength = (stamped.sampleOffset < std::numeric_limits<std::uint32_t>::max())
			? std::max(recordedNow, stamped.sampleOffset + 1u)
			: std::max(recordedNow, stamped.sampleOffset);
		_midiLoops[i]->QueueModelUpdateFromEvents(displayLength, false);
		recorded = true;
	}

	return recorded;
}

std::vector<midi::MidiEvent> LoopTake::BuildMidiPunchInLiveTransitionEvents(std::uint32_t punchSample) const
{
	return _BuildMidiLiveTransitionEvents(punchSample, true);
}

std::vector<midi::MidiEvent> LoopTake::BuildMidiPunchOutLiveTransitionEvents(std::uint32_t punchSample) const
{
	return _BuildMidiLiveTransitionEvents(punchSample, false);
}

std::vector<midi::MidiEvent> LoopTake::_BuildMidiLiveTransitionEvents(std::uint32_t punchSample,
	bool isPunchInTransition) const
{
	midi::MidiNoteSnapshot sourceSnapshot;
	midi::MidiNoteSnapshot liveSnapshot;
	_SnapshotPunchBoundaryMidi(punchSample, sourceSnapshot, liveSnapshot);

	std::vector<midi::MidiEvent> events;
	for (std::uint8_t channel = 0u; channel < 16u; ++channel)
	{
		for (std::uint8_t note = 0u; note < 128u; ++note)
		{
			const auto slot = midi::MidiNote::NoteSlot(channel, note);
			if (isPunchInTransition)
			{
				if (sourceSnapshot.Held.test(slot) && !liveSnapshot.Held.test(slot))
					events.push_back(midi::MidiEvent::MakeNoteOff(punchSample, channel, note));
				continue;
			}

			if (liveSnapshot.Held.test(slot))
				events.push_back(midi::MidiEvent::MakeNoteOff(punchSample, channel, note));
		}
	}

	if (isPunchInTransition)
		return events;

	for (std::uint8_t channel = 0u; channel < 16u; ++channel)
	{
		for (std::uint8_t note = 0u; note < 128u; ++note)
		{
			const auto slot = midi::MidiNote::NoteSlot(channel, note);
			if (sourceSnapshot.Held.test(slot))
				events.push_back(midi::MidiEvent::MakeNoteOn(punchSample, channel, note, sourceSnapshot.Velocity[slot]));
		}
	}

	return events;
}

unsigned int LoopTake::ReadMidiBlock(std::uint32_t globalSample,
	std::uint32_t numSamples, midi::IMidiOutputSink& sink, unsigned int firstOutputIndex) noexcept
{
	auto sources = _BorrowMidiLoopSnapshot();
	if (!sources) return 0u;
	return ReadPreparedMidiBlock(*sources, globalSample, numSamples, sink, firstOutputIndex, false);
}

unsigned int LoopTake::ReadPreparedMidiBlock(std::span<const std::shared_ptr<midi::MidiLoop>> sources,
	std::uint32_t globalSample,
	std::uint32_t numSamples,
	midi::IMidiOutputSink& sink,
	unsigned int firstOutputIndex, bool rawVelocity, const AudioState* preparedAudio) noexcept
{

	const bool cancelled = _captureCancelled.load(std::memory_order_acquire);
	const bool flushOnly = cancelled || IsMuted();

	const auto midiBlockStart = static_cast<std::uint32_t>(
		_midiVisualPlayIndex.load(std::memory_order_relaxed));
    if (!flushOnly && (MidiTriggerCapturePending() ||
        (_triggerCaptureConfigured && !_capturePlaybackPrepared.load(std::memory_order_acquire)) || !AudioCaptureReady(numSamples, 0, preparedAudio)))
        return static_cast<unsigned int>(sources.size());
	if (_firstMasterActivationPending.load(std::memory_order_acquire) && !flushOnly)
		return static_cast<unsigned int>(sources.size());

	for (auto i = 0u; i < sources.size(); ++i)
	{
		const auto& midiLoop = sources[i];
		if (!midiLoop)
			continue;

		const auto masterVelocityScale = rawVelocity ? 1.0f : RecordedMidiVelocityScale();
		const auto streamStart = midiLoop->LoopLengthSamps()
			? static_cast<std::uint32_t>(ninjam::PositiveModulo(_hasPlaybackRateBlock ? _midiSourceWhole
				: static_cast<std::int64_t>(midiBlockStart) - ResolvedMidiQuantisation().PhaseOffsetSamps, midiLoop->LoopLengthSamps())) : midiBlockStart;
		midi::MidiIndexedOutputSink indexedSink(sink,
			firstOutputIndex + i,
			streamStart,
			globalSample,
			masterVelocityScale);
		if (flushOnly)
			midiLoop->FlushPlaybackHeldNotes(streamStart, indexedSink);
		else if (_hasPlaybackRateBlock)
		{
			indexedSink.SetPlaybackRate(_playbackRateBlock, _playbackRateBaseline, _midiSourceFraction);
			const auto first = static_cast<std::uint32_t>(std::ceil(_midiSourceFraction));
			const auto end = static_cast<std::uint32_t>(std::ceil(_midiSourceFraction
				+ _playbackRateBlock.Advance(numSamples, _playbackRateBaseline)));
			midiLoop->ReadBlock(streamStart + first, end - first, indexedSink);
		}
		else
			midiLoop->ReadBlock(streamStart, numSamples, indexedSink);
	}

	return static_cast<unsigned int>(sources.size());
}

std::uint32_t LoopTake::ResolveMidiRecordSample(std::uint32_t eventGlobalSample,
	std::uint32_t globalSampleNow,
	std::uint32_t recordedSampleCount) noexcept
{
	if (0u == recordedSampleCount)
		return 0u;

	const auto samplesAgo = static_cast<std::int32_t>(globalSampleNow - eventGlobalSample);

	if (samplesAgo <= 0)
		return recordedSampleCount;

	const auto delta = static_cast<std::uint32_t>(samplesAgo);
	if (delta >= recordedSampleCount)
		return 0u;

	return recordedSampleCount - delta;
}

std::uint32_t LoopTake::ResolveMidiRecordSampleFromTrigger(
	std::uint32_t eventGlobalSample,
	std::uint32_t triggerSample) noexcept
{
	// Both timestamps use the MIDI router's wrapping device-sample ruler.
	const auto elapsed = static_cast<std::int32_t>(eventGlobalSample - triggerSample);
	return elapsed > 0 ? static_cast<std::uint32_t>(elapsed) : 0u;
}

void LoopTake::Play(unsigned long index,
	unsigned long loopLength,
	unsigned int endRecordSamps,
	int midiQuantisationErrorSamps, bool deferFirstMasterActivation, unsigned int outputAdvanceSamps)
{
	std::scoped_lock midiLock(_midiCaptureMutex);

	auto state = _state.load(std::memory_order_relaxed);
	if ((STATE_RECORDING != state) &&
		(STATE_OVERDUBBING != state) &&
		(STATE_PUNCHEDIN != state))
		return;

    _capturePlaybackPrepared.store(false, std::memory_order_release);
	_firstMasterActivationPending.store(deferFirstMasterActivation, std::memory_order_release);
	_endRecordSampCount = 0;
	_endRecordSamps = endRecordSamps;
	if (_triggerCaptureConfigured && !_backLoops.empty())
	{
		const auto& timing = _triggerCaptureTiming;
		const auto magnitude = timing.DelaySamps < 0 ? -timing.DelaySamps : timing.DelaySamps;
		bool admitted = _audioCaptureAdmitted.load(std::memory_order_acquire)
			&& loopLength > (std::max)(static_cast<std::int64_t>(timing.SeamSamps), magnitude);
		for (const auto& loop : _backLoops)
			if (loop && !loop->SetTriggerCaptureLength(loopLength)) admitted = false;
		if (!admitted)
		{
			_captureCancelled.store(true, std::memory_order_release);
			return;
		}
		const auto now = CaptureBoundarySample();
		const auto origin = timing.TriggerSample.value_or(now);
		const auto elapsed = midi::MidiSampleDelta(now, origin);
		const auto remaining = (std::max)(std::int64_t{0}, static_cast<std::int64_t>(loopLength)
			- timing.SeamSamps + timing.SourceAgeSamps - elapsed);
		endRecordSamps = static_cast<unsigned int>(remaining);
		_endRecordSamps.store(endRecordSamps, std::memory_order_relaxed);
		_captureOutputAdvance.store(outputAdvanceSamps, std::memory_order_relaxed);

		index = constants::MaxLoopFadeSamps + _NormalizeLoopIndex(
			static_cast<long long>(elapsed) + timing.DelaySamps + outputAdvanceSamps, loopLength);
	}

	_midiVisualLoopLength.store(loopLength, std::memory_order_relaxed);
	_midiAnchorCorrection.store(0, std::memory_order_relaxed);

	const auto midiPlayIndex = _midiTransportStartFromAudio.load(std::memory_order_acquire)
		? _NormalizeLoopIndex(static_cast<long long>(_recordedSampCount.load(std::memory_order_acquire)), loopLength)
		: _InitialMidiPlayIndex(loopLength, midiQuantisationErrorSamps);
	_midiVisualPlayIndex.store(midiPlayIndex, std::memory_order_relaxed);
	_appliedLocalTransportOffsetSamps = 0;
	// MIDI is finalized at this trigger; only audio needs the delayed-input tail.
	// The structural owner may process END before the first UI publication.
	// Prepared loops are authoritative here; callback readers keep their snapshot.
	auto continueCapture = (!_backLoops.empty() && (_triggerCaptureConfigured || endRecordSamps > 0)) ||
		_isPunchInActive.load(std::memory_order_relaxed);

	for (auto& loop : _backLoops)
	{
		loop->Play(index, loopLength, continueCapture);
	}

#ifndef NDEBUG
	{
		auto shared = 0ul;
		bool shareLength = true;
		for (const auto& loop : _backLoops)
		{
			if (!loop)
				continue;
			const auto length = loop->LoopLength();
			if (length == 0ul)
				continue;
			if (shared == 0ul)
				shared = length;
			else if (length != shared)
			{
				shareLength = false;
				break;
			}
		}
		if (!shareLength)
			std::cout << "[LoopTake] WARN: single-length invariant violated: take=" << _id << '\n';
	}
#endif

    if (_triggerCaptureConfigured && !_midiLoops.empty())
    {
        _midiCaptureCloseRequested = true;
        _midiCaptureFinalLength = loopLength;
        _midiCaptureFinalIndex = index;
        _midiCaptureFinalState = state;
    }
    else
        _FinalizeMidiCapture(loopLength, index, state);

	auto isOverdubbing = (STATE_OVERDUBBING == state) || (STATE_PUNCHEDIN == state);
	if (_isPunchInActive.load(std::memory_order_relaxed))
		isOverdubbing = true;
	auto recordState = isOverdubbing ? STATE_OVERDUBBINGRECORDING : STATE_PLAYINGRECORDING;
	auto playState = continueCapture ? recordState : STATE_PLAYING;
	_state.store(loopLength > 0 ? playState : STATE_INACTIVE, std::memory_order_release);
	_SetPresentationMode(loopLength > 0 && continueCapture ? PresentationMode::Tail : PresentationMode::Inactive);
	if (_triggerCaptureConfigured)
		_capturePlaybackPending.store(CapturePlaybackPreparation::AudioAndMidi, std::memory_order_relaxed);
    _capturePlaybackPrepared.store(true, std::memory_order_release);

}

LoopTake::SourceEventMapping LoopTake::MapSourceDeltaToDeviceSample(std::uint32_t origin, double delta) const noexcept
{
    if (!_hasPlaybackRateBlock)
        return {SourceEventMapStatus::Mapped, origin + static_cast<std::uint32_t>(static_cast<std::int64_t>(delta))};
    const auto age = midi::MidiSampleDelta(static_cast<std::uint32_t>(_playbackDeviceStart), origin);
    if (age < 0 || static_cast<std::uint64_t>(age) > _playbackDeviceStart)
        return {SourceEventMapStatus::Missing};
    const auto first = _sourceRateHistory.Query(_playbackDeviceStart - age);
    if (!first) return {SourceEventMapStatus::Missing};
    auto target = first->Coordinate;
    if (!target.Advance(delta)) return {SourceEventMapStatus::Missing};
    const auto endSample = _playbackDeviceStart + _playbackRateBlock.Frames;
    const auto end = _sourceRateHistory.Query(endSample);
    if (!end) return {SourceEventMapStatus::Missing};
    if (target.Difference(end->Coordinate) >= 0.0)
        return {SourceEventMapStatus::Future, static_cast<std::uint32_t>(endSample)};
    auto low = _playbackDeviceStart > _sourceRateHistoryWindow ? _playbackDeviceStart - _sourceRateHistoryWindow : 0u;
    auto high = endSample;
    // Missing older points precede the retained history. Never extrapolate a
    // revised endpoint using the latest rate or move its physical compensation.
    while (low < high)
    {
        const auto middle = low + (high - low) / 2u;
        const auto point = _sourceRateHistory.Query(middle);
        if (!point || point->Coordinate.Difference(target) < -1e-9) low = middle + 1u;
        else high = middle;
    }
    const auto mapped = _sourceRateHistory.Query(low);
    if (!mapped) return {SourceEventMapStatus::Missing};
    if (low > 0u)
    {
        const auto previous = _sourceRateHistory.Query(low - 1u);
        if (mapped->Coordinate.Difference(target) > 1e-9)
        {
            if (!previous) return {SourceEventMapStatus::Missing};
            --low; // The frame owns [source edge, next source edge).
        }
    }
    return {SourceEventMapStatus::Mapped, static_cast<std::uint32_t>(low)};
}

std::optional<unsigned long> LoopTake::_MidiPhaseAtDeviceSample(std::uint32_t sample, unsigned long length) const noexcept
{
    const auto observation = _midiDevicePhaseObservation.load(std::memory_order_acquire);
	const auto anchor = _captureRateDeviceAnchor.load(std::memory_order_acquire);
	const auto observationSample = static_cast<std::uint32_t>(observation >> 32u);
	const auto observationAge = midi::MidiSampleDelta(static_cast<std::uint32_t>(anchor), observationSample);
	const auto requestedAge = midi::MidiSampleDelta(static_cast<std::uint32_t>(anchor), sample);
	if (_captureRateHistory.load(std::memory_order_acquire))
	{
		if (observationAge < 0 || requestedAge < 0 || static_cast<std::uint64_t>(observationAge) > anchor
			|| static_cast<std::uint64_t>(requestedAge) > anchor) return std::nullopt;
		const auto progress = _sourceRateHistory.QueryDifference(anchor - observationAge, anchor - requestedAge);
		if (!progress) return std::nullopt;
		return _NormalizeLoopIndex(static_cast<std::int64_t>(static_cast<std::uint32_t>(observation))
			+ static_cast<std::int64_t>(std::llround(*progress)), length);
	}
    return _NormalizeLoopIndex(static_cast<std::int64_t>(static_cast<std::uint32_t>(observation))
        + midi::MidiSampleDelta(sample, static_cast<std::uint32_t>(observation >> 32u)), length);
}

std::optional<std::uint32_t> LoopTake::_MappedMidiCaptureOffset(std::uint32_t sample) const noexcept
{
	if (!_captureRateOriginReady.load(std::memory_order_acquire)) return std::nullopt;
	const auto* history = _captureRateHistory.load(std::memory_order_acquire);
	if (!history) return std::nullopt;
	const auto anchor = _captureRateDeviceAnchor.load(std::memory_order_acquire);
	const auto delta = midi::MidiSampleDelta(sample, static_cast<std::uint32_t>(anchor));
	if (delta < 0 && static_cast<std::uint64_t>(-static_cast<std::int64_t>(delta)) > anchor) return std::nullopt;
	const auto physical = delta < 0 ? anchor - static_cast<std::uint64_t>(-static_cast<std::int64_t>(delta))
		: anchor + static_cast<std::uint64_t>(delta);
	const auto point = history->Query(physical);
	if (!point) return std::nullopt;
	const auto position = point->Coordinate.Difference(_captureMidiRateOrigin);
	if (position < 0.0 || !std::isfinite(position)
		|| position > (std::numeric_limits<std::uint32_t>::max)()) return std::nullopt;
	return static_cast<std::uint32_t>(std::llround(position));
}

std::optional<double> LoopTake::CaptureSourcePositionAtDeviceSample(std::uint32_t sample) const noexcept
{
	if (!_captureRateOriginReady.load(std::memory_order_acquire)) return std::nullopt;
	const auto anchor = _captureRateDeviceAnchor.load(std::memory_order_acquire);
	const auto delta = midi::MidiSampleDelta(sample, static_cast<std::uint32_t>(anchor));
	if (delta < 0 && static_cast<std::uint64_t>(-static_cast<std::int64_t>(delta)) > anchor) return std::nullopt;
	const auto physical = delta < 0 ? anchor - static_cast<std::uint64_t>(-static_cast<std::int64_t>(delta))
		: anchor + static_cast<std::uint64_t>(delta);
	if (_independentRecording)
	{
		const auto fromRawStart = physical >= _captureMidiPhysicalOrigin
			? static_cast<double>(physical - _captureMidiPhysicalOrigin)
			: -static_cast<double>(_captureMidiPhysicalOrigin - physical);
		return fromRawStart + static_cast<double>(_triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps);
	}
	const auto point = _sourceRateHistory.Query(physical);
	if (!point) return std::nullopt;
	return point->Coordinate.Difference(_captureRateOrigin);
}

std::optional<unsigned long> LoopTake::CaptureSourceLengthAtDeviceSample(std::uint32_t sample) const noexcept
{
	const auto position = CaptureSourcePositionAtDeviceSample(sample - static_cast<std::uint32_t>(_triggerCaptureTiming.DelaySamps));
	if (!position || *position <= 0.0 || *position > (std::numeric_limits<unsigned long>::max)()) return std::nullopt;
	return static_cast<unsigned long>(std::llround(*position));
}

bool LoopTake::_MapPendingMidiCaptureRate() noexcept
{
	if (_independentRecording || _midiCaptureRateMapped || !_captureRateOriginReady.load(std::memory_order_acquire)) return true;
	const auto* history = _captureRateHistory.load(std::memory_order_acquire);
	if (!history) return false;
	for (const auto& loop : _midiLoops)
		if (loop && loop->State() == midi::MidiLoopState::Recording
			&& !loop->MapRecordedCaptureSamples(*history, _captureMidiPhysicalOrigin,
				_captureMidiRateOrigin, 1.0)) return false;
	for (auto& loop : _midiOverdubSession.Loops)
	{
		const auto mapOffset = [&](std::uint32_t& offset) {
			const auto mapped = _MappedMidiCaptureOffset(static_cast<std::uint32_t>(_captureMidiPhysicalOrigin) + offset);
			if (!mapped) return false;
			offset = *mapped;
			return true;
		};
		for (std::size_t i = 0u; i < loop.PunchWindowCount; ++i)
			if (!mapOffset(loop.PunchWindows[i].StartSample) || !mapOffset(loop.PunchWindows[i].EndSample)) return false;
		if (loop.ActivePunchStart != (std::numeric_limits<std::uint32_t>::max)()
			&& !mapOffset(loop.ActivePunchStart)) return false;
		for (std::size_t i = 0u; i < loop.LiveEventCount; ++i)
		{
			const auto sample = static_cast<std::uint32_t>(_captureMidiPhysicalOrigin) + loop.LiveEvents[i].sampleOffset;
			const auto mapped = _MappedMidiCaptureOffset(sample);
			if (!mapped) return false;
			loop.LiveEvents[i].sampleOffset = *mapped;
		}
	}
	_midiCaptureRateMapped = true;
	return true;
}

std::uint32_t LoopTake::_MidiPhysicalCaptureOffset(std::uint32_t sample) const noexcept
{
	if (_midiCaptureRateMapped) return _MappedMidiCaptureOffset(sample).value_or(0u);
    const auto relative = static_cast<std::int64_t>(midi::MidiSampleDelta(sample,
        _midiRecordStartSample.value_or(sample))) + _triggerCaptureTiming.SeamSamps;
    return static_cast<std::uint32_t>((std::max)(std::int64_t{0}, relative));
}

bool LoopTake::AdmitTriggerCaptureLength(unsigned long length) const noexcept
{
    if (!_triggerCaptureConfigured) return length > 0ul;
    const auto magnitude = _triggerCaptureTiming.DelaySamps < 0 ? -_triggerCaptureTiming.DelaySamps : _triggerCaptureTiming.DelaySamps;
    return static_cast<std::int64_t>(length) > (std::max)(magnitude,
        static_cast<std::int64_t>(_triggerCaptureTiming.SeamSamps));
}

void LoopTake::_FinalizeMidiCapture(unsigned long loopLength, unsigned long index, LoopTakeState& state)
{
	const auto midiLoopLength = static_cast<std::uint32_t>(loopLength);
	std::vector<midi::MidiNoteSnapshot> heldThroughout;
	if (_midiOverdubSession.Active)
	{
		if (_isMidiPunchInActive.load(std::memory_order_relaxed))
		{
			_CloseMidiPunchWindow(midiLoopLength, true);
			_isMidiPunchInActive.store(false, std::memory_order_relaxed);
			if (STATE_PUNCHEDIN == state)
				state = STATE_OVERDUBBING;
		}

		for (std::size_t i = 0u; i < _midiLoops.size(); ++i)
			_FinalizeMidiOverdubLoop(i, midiLoopLength);

		_ResetMidiOverdubSession();
	}
	else
	{
		heldThroughout.resize(_midiLoops.size());
		for (std::size_t i = 0u; i < _midiLoops.size(); ++i)
		{
			auto midiLoop = _midiLoops[i];
			if (!midiLoop || midiLoop->State() != midi::MidiLoopState::Recording)
				continue;
			if (i >= _midiRecordHeld.size())
				continue;

			const auto channel = static_cast<std::uint8_t>(
				(i < _midiLoopChannels.size()) ?
				(_midiLoopChannels[i] & midi::MidiEvent::ChannelMask) :
				0u);
			midi::MidiNoteSnapshot held;
			std::bitset<midi::MidiNote::TotalNoteSlots> released;
			std::vector<midi::MidiEvent> eligible;
			for (std::size_t e = 0u; e < midiLoop->EventCount(); ++e)
			{
				midi::MidiEvent event;
				if (midiLoop->TryGetEvent(e, event) && event.sampleOffset < midiLoopLength) eligible.push_back(event);
			}
			midi::MidiNote::SortMidiEvents(eligible.data(), eligible.size());
			for (const auto& event : eligible)
			{
				if (event.IsNoteOn()) held.Set(event.Channel(), event.data1, event.data2);
				else if (event.IsNoteOff())
				{
					held.Clear(event.Channel(), event.data1);
					released.set(midi::MidiNote::NoteSlot(event.Channel(), event.data1));
				}
			}
			if (i < _midiRecordSeededHeld.size())
			{
				heldThroughout[i] = held;
				heldThroughout[i].Held &= _midiRecordSeededHeld[i] & ~released;
			}

			const auto heldNoteOffSample = (midiLoopLength > 0u) ? (midiLoopLength - 1u) : 0u;
			for (std::uint8_t note = 0u; note < 128u; ++note)
			{
				const auto slot = midi::MidiNote::NoteSlot(channel, note);
				if (!held.Held.test(slot))
					continue;
				// A note held throughout capture is clamped after rotation.
				if (heldThroughout[i].Held.test(slot)) continue;
				// A released/replayed first-master note can merge with its head
				// next repeat; an artificial release would split that articulation.
				if (!_triggerCaptureConfigured && _midiRecordStartSample && i < _midiRecordSeededHeld.size()
					&& _midiRecordSeededHeld[i].test(slot))
					continue;

				midiLoop->RecordEvent(midi::MidiEvent::MakeNoteOff(heldNoteOffSample, channel, note)
					.WithFlags(midi::MidiEvent::BoundaryHeld));
			}
		}
	}

	// Resolve one origin for every recording lane, including if a delayed
	// capture boundary publishes its raw transport origin during finalisation.
	const auto originFromAudio = _midiTransportStartFromAudio.load(std::memory_order_acquire);
	auto gridOrigin = MidiQuantisationTransportStartSamps();
	// The first take defines the transport grid at its baked content zero.
	if (FirstMasterActivationPending())
		gridOrigin = 0u;
	else if (_triggerCaptureConfigured && originFromAudio)
	{
		const auto signedOrigin = _midiCaptureTransportOrigin.load(std::memory_order_acquire);
		const auto interval = ResolvedMidiQuantisation().GridInterval();
		gridOrigin = signedOrigin < 0 && interval > 0u
			? _NormalizeLoopIndex(signedOrigin, interval) : (std::max)(std::int64_t{0}, signedOrigin);
	}
	if (std::any_of(_midiLoops.begin(), _midiLoops.end(),
		[](const auto& loop) { return loop->State() == midi::MidiLoopState::Recording; }))
		_midiTransportStartSamps.store(gridOrigin, std::memory_order_release);

	for (std::size_t i = 0u; i < _midiLoops.size(); ++i)
	{
		auto& midiLoop = _midiLoops[i];
		if (midiLoop->State() == midi::MidiLoopState::Recording)
		{
            if (_triggerCaptureConfigured)
                midiLoop->NormalizeTriggerCapture(midiLoopLength,
                    _midiCaptureRateMapped ? static_cast<std::int64_t>(std::llround(
						_captureMidiRateOrigin.Difference(_captureRateOrigin)))
						: _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps);
			if (i < heldThroughout.size())
				midiLoop->ClampFullLoopCaptureNotes(midiLoopLength, heldThroughout[i]);
			// Compute the global sample that corresponds to loop-relative position 0 so
			// automation frac calculations stay in phase with _midiVisualPlayIndex.
			// _midiVisualPlayIndex was just set to P0 = InitialMidiPlayIndex(...) above.
			// At global sample `index`, the play cursor is at P0, so position 0 maps to
			// global sample (index - P0). uint32_t wraps correctly.
			const auto automationGlobalSampleOrigin = _triggerCaptureConfigured && _midiRecordStartSample
                ? *_midiRecordStartSample
                : static_cast<std::uint32_t>(index) - static_cast<std::uint32_t>(_midiVisualPlayIndex.load(std::memory_order_relaxed));
            midiLoop->SetQuantisation(ResolvedMidiQuantisation(), gridOrigin, _ForcedMidiQuantisationEnabled());
            midiLoop->EndRecord(midiLoopLength, automationGlobalSampleOrigin);
			midiLoop->QueueModelUpdateFromEvents(midiLoopLength, true);
		}
	}

	_midiRecordHeld.clear();
	_midiRecordSeededHeld.clear();

}

void LoopTake::CompleteMidiIngressPump(std::uint32_t deviceSample)
{
    std::scoped_lock lock(_midiCaptureMutex);
	if (!_MapPendingMidiCaptureRate()) { CancelCapture(true); return; }
	const auto anchor = _captureRateDeviceAnchor.load(std::memory_order_acquire);
	const auto behind = midi::MidiSampleDelta(static_cast<std::uint32_t>(anchor), deviceSample);
	const auto graceSamples = static_cast<std::uint64_t>(_sampleRate);
	if (behind >= 0 && anchor >= static_cast<std::uint64_t>(behind) + graceSamples)
		_midiRateHistoryConsumedThrough.store(anchor - static_cast<std::uint64_t>(behind) - graceSamples,
			std::memory_order_release);
    if (!_midiCaptureCloseRequested || !_midiTriggerCapturePending.load(std::memory_order_relaxed)) return;
    const auto origin = _midiRecordStartSample.value_or(deviceSample);
    const auto end = origin + static_cast<std::uint32_t>(_midiCaptureFinalLength) - _triggerCaptureTiming.SeamSamps;
    // All endpoint queues have been drained by this pump. Admit driver delivery
    // through a bounded 100ms grace after the physical end, independently of ADC.
    const auto grace = _triggerCaptureTiming.CapacitySamps / 2u;
	if (_midiCaptureRateMapped)
	{
		const auto through = _MappedMidiCaptureOffset(deviceSample - grace);
		if (!through || *through < _midiCaptureFinalLength) return;
	}
	else if (midi::MidiSampleDelta(deviceSample, end) < static_cast<std::int64_t>(grace)) return;
    _FinalizeMidiCapture(_midiCaptureFinalLength, _midiCaptureFinalIndex, _midiCaptureFinalState);
    _midiTriggerCapturePending.store(false, std::memory_order_release);
}

bool LoopTake::ActivateFirstMasterMidiAtAudioBoundary(std::int64_t triggerPositionSamps, std::uint32_t recordOrigin) noexcept
{
	if (_triggerCaptureConfigured && !_capturePlaybackPrepared.load(std::memory_order_acquire)) return false;
	auto loops = _BorrowMidiLoopSnapshot();
	if (!loops.ReadSucceeded()) return false;
	// All streams were completed together at the same initial cursor. Keep
	// automation on the actual trigger ruler when publication was delayed.
	if (loops) for (const auto& loop : *loops)
		if (loop)
		{
			_midiAnchorCorrection.store(static_cast<std::int32_t>(
				recordOrigin - loop->AutomationGlobalSampleOrigin()), std::memory_order_relaxed);
			break;
		}
	if (MidiTriggerCapturePending()) return false;
	const auto contentPosition = triggerPositionSamps + (_triggerCaptureConfigured ? _triggerCaptureTiming.DelaySamps : 0);
	const auto midiLength = _midiVisualLoopLength.load(std::memory_order_relaxed);
	// First-master activation and the clock use the same whole content sample.
	_midiSourceWhole = contentPosition - _appliedSharedPlaybackOffset;
	_midiSourceFraction = 0.0;
	_midiSourceOriginInitialised = true;
	_midiVisualPlayIndex.store(_NormalizeLoopIndex(contentPosition, midiLength), std::memory_order_relaxed);
	// The same callback can still prepare the audio tail, but MIDI is ready now.
	auto preparation = CapturePlaybackPreparation::AudioAndMidi;
	_capturePlaybackPending.compare_exchange_strong(preparation, CapturePlaybackPreparation::AudioOnly,
		std::memory_order_relaxed);
	_firstMasterActivationPending.store(false, std::memory_order_release);
	return true;
}

bool LoopTake::Select()
{
	auto isNewState = GuiElement::Select();

	if (isNewState)
	{
		for (auto& loop : _loops)
		{
			loop->Select();
		}
	}

	return isNewState;
}

bool LoopTake::DeSelect()
{
	auto isNewState = GuiElement::DeSelect();

	if (isNewState)
	{
		for (auto& loop : _loops)
		{
			loop->DeSelect();
		}
	}

	return isNewState;
}

bool LoopTake::Mute()
{
	auto isNewState = Tweakable::Mute();

	if (isNewState)
	{
		for (auto& loop : _loops)
		{
			loop->Mute();
		}
	}

	return isNewState;
}

bool LoopTake::AllowReplacementPlayback() noexcept
{
	return _captureSourceMuteControl->AllowReplacementPlayback();
}

bool LoopTake::UnMute()
{
	auto isNewState = Tweakable::UnMute();
	const bool replacementChanged = _captureSourceMuteControl->AllowReplacementPlayback();

	if (isNewState || replacementChanged)
	{
		for (auto& loop : _loops)
		{
			loop->UnMute();
		}
	}

	return isNewState || replacementChanged;
}

void LoopTake::SetPickingFromState(EditMode mode, bool flipState)
{
	switch (mode)
	{
	case EDIT_SELECT:
		_isPicking3d = flipState ?
			!_isSelected :
			_isSelected;
		break;
	case EDIT_MUTE:
	{
		const bool muted = IsMuted();
		_isPicking3d = flipState ? 
			!muted : muted;
		break;
	}
	}

	GuiElement::SetPicking3d(_isPicking3d);
}

void LoopTake::SetStateFromPicking(EditMode mode, bool flipState)
{
	bool isPicking = flipState ?
		!_isPicking3d :
		_isPicking3d;

	switch (mode)
	{
	case EDIT_SELECT:
		if (isPicking)
			Select();
		else
			DeSelect();
		break;
	case EDIT_MUTE:
		if (isPicking)
			Mute();
		else
			UnMute();
		break;
	}
}

void LoopTake::EndRecording()
{
	auto state = _state.load(std::memory_order_relaxed);
	if ((STATE_PLAYINGRECORDING != state) &&
		(STATE_OVERDUBBINGRECORDING != state))
		return;

	if (_isPunchInActive.load(std::memory_order_relaxed))
		return;

	_state.store(STATE_PLAYING, std::memory_order_release);
	_SetPresentationMode(PresentationMode::Inactive);

	for (auto& loop : _backLoops)
	{
		loop->EndRecording();
	}
}

void LoopTake::AcquireReplacementSourceMute(const std::shared_ptr<LoopTake>& source) noexcept
{
	const auto control = source ? source->_captureSourceMuteControl : nullptr;
	if (_replacementSourceMuteControl == control)
		return;
	_ReleaseReplacementSourceMute();
	_replacementSourceMuteControl = control;
	if (_replacementSourceMuteControl)
		_replacementSourceMuteControl->AcquireReplacement();
}

void LoopTake::_ReleaseReplacementSourceMute() noexcept
{
	if (_replacementSourceMuteControl)
	{
		_replacementSourceMuteControl->ReleaseReplacement();
		_replacementSourceMuteControl.reset();
	}
}

void LoopTake::CancelCapture(bool sourceLoss) noexcept
{
	if (sourceLoss) _sourceLossCancelled.store(true, std::memory_order_release);
	_captureCancelled.store(true, std::memory_order_release);
	_state.store(STATE_INACTIVE, std::memory_order_release);
	_ReleaseReplacementSourceMute();
	_isPunchInActive.store(false, std::memory_order_release);
	_isMidiPunchInActive.store(false, std::memory_order_release);
	const auto midiSnapshot = _MidiLoopSnapshotState();
	if (midiSnapshot)
		for (const auto& loop : *midiSnapshot)
			if (loop) loop->RequestHeldFlush();
	_SetPresentationMode(PresentationMode::Inactive);
	_InvalidateRecordingCompletion();
	_loopsNeedUpdating.store(false, std::memory_order_release);
}

void LoopTake::Ditch()
{
	CancelCapture();
	std::scoped_lock midiLock(_midiCaptureMutex);

	_recordedSampCount = 0;
	_InvalidateRecordingCompletion();
	_endRecordSampCount = 0;
	_endRecordSamps = 0;
	_midiVisualPlayIndex.store(0ul, std::memory_order_relaxed);
	_midiVisualLoopLength.store(0ul, std::memory_order_relaxed);
	_midiAnchorCorrection.store(0, std::memory_order_relaxed);
	_appliedLocalTransportOffsetSamps = 0;
	_isPunchInActive.store(false, std::memory_order_relaxed);
	_isMidiPunchInActive.store(false, std::memory_order_relaxed);
	_midiRecordHeld.clear();
	_midiRecordSeededHeld.clear();
	_midiTransportStartSamps.store(0u, std::memory_order_release);
	_ResetMidiOverdubSession();
	for (auto& loop : _loops)
	{
		loop->Ditch();

		auto child = std::find(_children.begin(), _children.end(), loop);
		if (child != _children.end())
			_children.erase(child);
	}

	Zero(_lastBufSize, Audible::AUDIOSOURCE_LOOPS);

	_loops.clear();

	for (auto& midiLoop : _midiLoops)
		midiLoop->Reset();
	_RemoveMidiModelChildren();
	_midiLoops.clear();
	_midiLoopChannels.clear();
	_midiLoopDevices.clear();
	_midiRecordHeld.clear();
	_midiRecordSeededHeld.clear();
	_PublishMidiLoopSnapshot();
}

void LoopTake::Overdub(std::vector<unsigned int> channels,
	std::string stationName,
	std::vector<unsigned int> midiChannels,
	std::vector<std::string> midiDevices,
	std::shared_ptr<LoopTake> sourceTake,
	std::uint64_t transportStartSamps)
{
	if (STATE_INACTIVE != _state.load(std::memory_order_relaxed))
		return;

	std::scoped_lock midiLock(_midiCaptureMutex);
	_independentRecording = false;
	_recordingBaselinePending.store(false, std::memory_order_release);
	RestoreRecordingPlaybackRate(sourceTake ? sourceTake->RecordingPlaybackRate() : 1.0);
	_captureRateParent = sourceTake;
	_recordingBaselinePacked.store(sourceTake
		? sourceTake->_recordingBaselinePacked.load(std::memory_order_acquire) : 0u, std::memory_order_release);
    _midiRecordStartSample = _triggerCaptureConfigured ? _triggerCaptureTiming.TriggerSample : std::nullopt;
    _midiCaptureCloseRequested = false;
    _midiTriggerCapturePending.store(_triggerCaptureConfigured && !midiChannels.empty(), std::memory_order_release);
	_captureCancelled.store(false, std::memory_order_release);

    if (_triggerCaptureConfigured && _triggerCaptureTiming.ContentTransportOrigin)
    {
        const auto origin = *_triggerCaptureTiming.ContentTransportOrigin;
        _midiCaptureTransportOrigin.store(origin, std::memory_order_release);
        const auto interval = ResolvedMidiQuantisation().GridInterval();
        if (origin >= 0) transportStartSamps = static_cast<std::uint64_t>(origin);
        else if (interval > 0u) transportStartSamps = _NormalizeLoopIndex(origin, interval);
    }
	_midiTransportStartSamps.store(transportStartSamps, std::memory_order_release);
	_firstRecordBlockSceneSamps.store(0u, std::memory_order_relaxed);
	_midiTransportStartFromAudio.store(false, std::memory_order_release);
	_recordedSampCount = 0;

	_InvalidateRecordingCompletion();
	_endRecordSampCount = 0;
	_endRecordSamps = 0;
	_midiVisualPlayIndex.store(0ul, std::memory_order_relaxed);
	_midiVisualLoopLength.store(0ul, std::memory_order_relaxed);
	_midiAnchorCorrection.store(0, std::memory_order_relaxed);
	_appliedLocalTransportOffsetSamps = 0;
	_isPunchInActive.store(false, std::memory_order_relaxed);
	_isMidiPunchInActive.store(false, std::memory_order_relaxed);
	_firstMasterActivationPending.store(false, std::memory_order_release);
	_midiRecordHeld.clear();
	_midiRecordSeededHeld.clear();
	_backLoops.clear();
	_recordInputChannels = channels;
    _ordinaryAudioCapture = false;
	_RemoveMidiModelChildren();

	// Bounce addresses source loop slots. Preserve those slots when the current
	// capture route has fewer inputs than the source take.
	const auto sourceLoopCount = sourceTake ? sourceTake->_backLoops.size() : 0u;
	const auto targetLoopCount = (std::max)(channels.size(), sourceLoopCount);
	_recordInputChannels.resize(targetLoopCount, (std::numeric_limits<unsigned int>::max)());
	for (size_t loopSlot = 0u; loopSlot < targetLoopCount; ++loopSlot)
	{
		auto loop = AddLoop(static_cast<unsigned int>(loopSlot), stationName);
		loop->Overdub();
		if (_triggerCaptureConfigured)
			loop->ConfigureTriggerCapture(static_cast<std::int64_t>(constants::MaxLoopFadeSamps)
				+ _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps, false, loopSlot < sourceLoopCount, loopSlot < channels.size());
	}

	_midiLoops.clear();
	_midiLoopChannels.clear();
	_midiLoopDevices.clear();
	if (midiDevices.empty() && !midiChannels.empty())
		midiDevices.push_back("");

	for (const auto& midiDevice : midiDevices)
	{
		for (auto midiChan : midiChannels)
		{
			auto midiLoop = std::make_shared<midi::MidiLoop>(_sampleRate, _midiSeamMergeWindowMs);
			midiLoop->UseTakePhaseTrajectory();
			graphics::MidiModelParams modelParams;
			midiLoop->SetGroupId(utils::GetGuid());
			modelParams.ModelScale = 1.0f;
			modelParams.DrawSelectionRing = _midiLoops.empty();
			auto midiModel = std::make_shared<graphics::MidiModel>(modelParams);
			midiLoop->AttachModel(midiModel);
			midiLoop->StartRecord();
			midiLoop->SetQuantisation(ResolvedMidiQuantisation(), MidiQuantisationTransportStartSamps(), _ForcedMidiQuantisationEnabled());
			_midiLoops.push_back(midiLoop);
			_midiLoopChannels.push_back(midiChan);
			_midiLoopDevices.push_back(midiDevice);
			midiModel->SetParent(GuiElement::shared_from_this());
			_children.push_back(midiModel);
		}
	}

	_InitMidiOverdubSession(sourceTake);
	_PublishMidiLoopSnapshot();

	if (!midiChannels.empty())
	{
		Init();
		_ArrangeChildren();
	}

	_loopsNeedUpdating = true;
	_changesMade = true;
	_SetPresentationMode(PresentationMode::Overdub);
	_state.store(STATE_OVERDUBBING, std::memory_order_release);
}

void LoopTake::PunchIn(bool applyAudio, bool applyMidi, std::optional<std::uint32_t> edgeSample)
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	if (!_MapPendingMidiCaptureRate() || (_midiCaptureRateMapped
		&& !_MappedMidiCaptureOffset(edgeSample.value_or(CaptureBoundarySample()))))
	{ CancelCapture(true); return; }

	auto state = _state.load(std::memory_order_relaxed);
	const auto canPunchAudio = (STATE_OVERDUBBING == state) ||
		(STATE_OVERDUBBINGRECORDING == state) ||
		(STATE_PLAYING == state);
	const auto canPunchMidi = applyMidi && _midiOverdubSession.Active;
	if (!canPunchAudio && !canPunchMidi)
		return;

	if (applyMidi && canPunchMidi && !_isMidiPunchInActive.load(std::memory_order_relaxed))
	{
		_isMidiPunchInActive.store(true, std::memory_order_release);
		const auto punchSample = _triggerCaptureConfigured && _midiRecordStartSample
            ? _MidiPhysicalCaptureOffset(edgeSample.value_or(CaptureBoundarySample()))
            : static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
		_OpenMidiPunchWindow(punchSample);
	}

	if (!applyAudio || !canPunchAudio)
		return;

	_isPunchInActive.store(true, std::memory_order_release);
	if (STATE_OVERDUBBING == state)
	{
		auto expected = STATE_OVERDUBBING;
		if (!_state.compare_exchange_strong(expected, STATE_PUNCHEDIN, std::memory_order_acq_rel))
		{
			_isPunchInActive.store(false, std::memory_order_release);
			return;
		}
	}

	for (auto& loop : _loops)
	{
		loop->PunchIn();
	}
}

void LoopTake::PunchOut(bool applyAudio, bool applyMidi, std::optional<std::uint32_t> edgeSample)
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	if (!_MapPendingMidiCaptureRate() || (_midiCaptureRateMapped
		&& !_MappedMidiCaptureOffset(edgeSample.value_or(CaptureBoundarySample()))))
	{ CancelCapture(true); return; }

	const auto captureGeneration = _captureGeneration.load(std::memory_order_acquire);
	auto state = _state.load(std::memory_order_relaxed);
	const auto hasAudioPunch = _isPunchInActive.load(std::memory_order_relaxed) || (STATE_PUNCHEDIN == state);
	const auto hasMidiPunch = _isMidiPunchInActive.load(std::memory_order_relaxed);
	if ((!applyAudio || !hasAudioPunch) && (!applyMidi || !hasMidiPunch))
		return;

	if (applyMidi && hasMidiPunch)
	{
		_isMidiPunchInActive.store(false, std::memory_order_release);
		if (_midiOverdubSession.Active)
		{
		const auto punchSample = _triggerCaptureConfigured && _midiRecordStartSample
            ? _MidiPhysicalCaptureOffset(edgeSample.value_or(CaptureBoundarySample()))
            : static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
		_CloseMidiPunchWindow(punchSample, true);
		}
	}

	if (!applyAudio || !hasAudioPunch)
		return;

	_isPunchInActive.store(false, std::memory_order_release);
	if (STATE_PUNCHEDIN == state)
	{
		auto expected = STATE_PUNCHEDIN;
		_state.compare_exchange_strong(expected, STATE_OVERDUBBING, std::memory_order_acq_rel);
	}

	for (auto& loop : _loops)
	{
		loop->PunchOut();
	}

	auto nextState = _state.load(std::memory_order_relaxed);
	auto canFinishRecording = ((STATE_PLAYINGRECORDING == nextState) ||
		(STATE_OVERDUBBINGRECORDING == nextState)) &&
		(_endRecordSampCount >= _endRecordSamps);
	if (canFinishRecording && _triggerCaptureConfigured)
	{
		for (const auto& loop : _backLoops)
			if (loop && (!loop->TriggerCaptureComplete() || !loop->TriggerCaptureCoverageValid())) canFinishRecording = false;
	}
	if (canFinishRecording)
		_PublishRecordingCompletion(captureGeneration);
}

void LoopTake::TriggerPunchInAudio() noexcept
{
	const auto state = _state.load(std::memory_order_relaxed);
	if ((STATE_OVERDUBBING != state) &&
		(STATE_OVERDUBBINGRECORDING != state) &&
		(STATE_PLAYING != state))
		return;
	_cameraAudioPunchRevision.fetch_add(1u, std::memory_order_acq_rel);
	_isPunchInActive.store(true, std::memory_order_release);
	if (STATE_OVERDUBBING == state)
	{
		auto expected = STATE_OVERDUBBING;
		if (!_state.compare_exchange_strong(expected, STATE_PUNCHEDIN, std::memory_order_acq_rel))
		{
			_isPunchInActive.store(false, std::memory_order_release);
			_cameraAudioPunchRevision.fetch_add(1u, std::memory_order_release);
			return;
		}
	}
	const auto audioState = _BorrowAudioState();
	if (audioState)
		for (const auto& loop : audioState->Loops)
			if (loop) loop->PunchIn();
	_cameraAudioPunchRevision.fetch_add(1u, std::memory_order_release);
}

void LoopTake::TriggerPunchOutAudio() noexcept
{
	const auto state = _state.load(std::memory_order_relaxed);
	if (_captureCancelled.load(std::memory_order_acquire))
		return;
	if (!_isPunchInActive.load(std::memory_order_relaxed) && STATE_PUNCHEDIN != state)
		return;
	_cameraAudioPunchRevision.fetch_add(1u, std::memory_order_acq_rel);
	_isPunchInActive.store(false, std::memory_order_release);
	if (STATE_PUNCHEDIN == state)
	{
		auto expected = STATE_PUNCHEDIN;
		_state.compare_exchange_strong(expected, STATE_OVERDUBBING, std::memory_order_acq_rel);
	}
	const auto audioState = _BorrowAudioState();
	if (audioState)
		for (const auto& loop : audioState->Loops)
			if (loop) loop->PunchOut();
	_cameraAudioPunchRevision.fetch_add(1u, std::memory_order_release);
}

void LoopTake::SetTriggerSourceMutedAudio(bool muted) noexcept
{
	if (muted)
		Tweakable::Mute();
	else
		Tweakable::UnMute();
	const auto audioState = _BorrowAudioState();
	if (audioState)
		for (const auto& loop : audioState->Loops)
			if (loop)
			{
				if (muted) loop->Mute();
				else loop->UnMute();
			}
}

void LoopTake::SetRackVisibility(bool visible)
{
	// Set the visibility of the LoopTake rack
	_guiRack->SetVisible(visible);
}

gui::GuiRackParams::RackState LoopTake::GetRackState() const
{
	return _guiRack ? _guiRack->GetRackState() : gui::GuiRackParams::RACK_MASTER;
}

void LoopTake::CollapseRackToMaster()
{
	if (_guiRack && _guiRack->GetRackState() != gui::GuiRackParams::RACK_MASTER)
		_guiRack->SetRackState(gui::GuiRackParams::RACK_MASTER, true);
}

void LoopTake::CollapseRouterToChannels()
{
	if (_guiRack && _guiRack->GetRackState() == gui::GuiRackParams::RACK_ROUTER)
		_guiRack->SetRackState(gui::GuiRackParams::RACK_CHANNELS, true);
}

unsigned int LoopTake::_CalcLoopHeight(unsigned int takeHeight, unsigned int numLoops)
{
	if (0 == numLoops)
		return 0;

	auto minHeight = 5;
	int totalGap = (numLoops + 1) * (int)_Gap.Width;
	int height = (((int)takeHeight) - totalGap) / (int)numLoops;

	if (height < minHeight)
		return minHeight;

	return height;
}

std::int32_t LoopTake::_ClampPhaseOffset(std::int64_t offsetSamps) noexcept
{
	if (offsetSamps > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()))
		return std::numeric_limits<std::int32_t>::max();
	if (offsetSamps < static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()))
		return std::numeric_limits<std::int32_t>::min();
	return static_cast<std::int32_t>(offsetSamps);
}

void LoopTake::_InitReceivers()
{
	_guiRack->SetReceiver(ActionReceiver::shared_from_this());
}

void LoopTake::InitResources(ResourceLib& resourceLib, bool forceInit)
{
	GuiElement::InitResources(resourceLib, forceInit);
	// The decorative surface stays outside the interactive child/index hierarchy.
	_takeCore->InitResources(resourceLib, forceInit);
}

void LoopTake::_ReleaseResources()
{
	GuiElement::_ReleaseResources();
	_takeCore->ReleaseResources();
}

void LoopTake::_InitResources(ResourceLib& resourceLib, bool forceInit)
{
	GuiElement::_InitResources(resourceLib, forceInit);
	
	_ArrangeChildren();
}

std::vector<JobAction> LoopTake::_CommitChanges()
{
	if (_triggerCaptureConfigured && !_audioCaptureAdmitted.load(std::memory_order_acquire)
		&& !_captureCancelled.load(std::memory_order_acquire))
	{
		std::cout << "[TriggerCapture] Audio capture rejected: unavailable source history or missing input block\n";
		CancelCapture();
	}

	// Plugin latency/controller notifications must be pumped with closed editors.
	if (const auto chain = _vstChain.load(std::memory_order_acquire))
		chain->PollPendingChanges();

	// Callbacks release their leases independently; periodic collection reclaims
	// the retired snapshots once the last callback has left them.
	{
		std::scoped_lock midiLock(_midiCaptureMutex);
		_midiLoopSnapshot.collect();
	}
	_audioState.collect();
	_vstChain.collect();

	bool audioStateChanged = false;
	if (_flipLoopBuffer)
	{
		_flipLoopBuffer = false;
		audioStateChanged = true;

		// Remove and add any children
		// (difference between back and front LoopTake buffer)
		std::vector<std::shared_ptr<Loop>> toAdd;
		std::vector<std::shared_ptr<Loop>> toRemove;
		std::copy_if(_backLoops.begin(), _backLoops.end(), std::back_inserter(toAdd), [&](const std::shared_ptr<Loop>& loop) { return (std::find(_loops.begin(), _loops.end(), loop) == _loops.end()); });
		std::copy_if(_loops.begin(), _loops.end(), std::back_inserter(toRemove), [&](const std::shared_ptr<Loop>& loop) { return (std::find(_backLoops.begin(), _backLoops.end(), loop) == _backLoops.end()); });

		for (auto& loop : toAdd)
		{
			loop->SetParent(GuiElement::shared_from_this());
			loop->Init();
			_children.push_back(loop);
		}

		for (auto& loop : toRemove)
		{
			auto child = std::find(_children.begin(), _children.end(), loop);
			if (_children.end() != child)
				_children.erase(child);
		}

		// Re-index children so _index values are consistent with TryGetChild lookups
		for (unsigned int i = 0; i < _children.size(); i++)
			_children[i]->SetIndex(i);

		_loops = _backLoops; // TODO: Undo?
		_audioBuffers = _backAudioBuffers;
		_audioMixers = _backAudioMixers;
		_ResizeVstScratch((unsigned int)_audioBuffers.size());

		_guiRack->SetNumInputChannels((unsigned int)_loops.size());

		_WireVuSliders();
	}
	if (audioStateChanged)
		_PublishAudioState();

	bool vstTopologyChanged = false;
	// Swap in the VST chain when the job thread has delivered a new one.
	if (_flipVstChain.load(std::memory_order_acquire))
	{
		std::lock_guard<std::mutex> lock(_vstPathsMutex);
		_flipVstChain.store(false, std::memory_order_release);
		for (auto& route : _midiChannelRoutes)
			for (const auto& identity : _pendingDeletedVstRouteIds) std::erase(route.PluginIds, identity);
		_pendingDeletedVstRouteIds.clear();
		_vstChain.store(_backVstChain, std::memory_order_release);
		vstTopologyChanged = true;
	}
	// Notify after releasing _vstPathsMutex. Station captures the completed
	// hierarchy in its after-children commit hook.
	if (vstTopologyChanged) _PublishAudioState();

	std::vector<JobAction> jobs;

	if (_loopsNeedUpdating.exchange(false, std::memory_order_acq_rel))
	{

		JobAction job;
		job.JobActionType = JobAction::JOB_UPDATELOOPS;
		job.CaptureGeneration = _captureGeneration.load(std::memory_order_acquire);
		job.SourceId = Id();
		job.Receiver = ActionReceiver::shared_from_this();
		jobs.push_back(job);
	}

	const auto completionGeneration = _pendingCompletionGeneration.exchange(0u, std::memory_order_acq_rel);
	if (completionGeneration != 0u)
	{

		JobAction job;
		job.JobActionType = JobAction::JOB_ENDRECORDING;
		job.CaptureGeneration = completionGeneration;
		job.SourceId = Id();
		job.Receiver = ActionReceiver::shared_from_this();
		jobs.push_back(job);
	}

	if (_midiQuantisationUpdatePending.exchange(false, std::memory_order_acq_rel))
	{
		JobAction job;
		job.JobActionType = JobAction::JOB_UPDATEMIDIQUANTISATION;
		job.SourceId = Id();
		job.Receiver = ActionReceiver::shared_from_this();
		job.MidiLoops = _midiLoops;
		jobs.push_back(job);
	}

	// Drain pending unload indices — emit one JOB_UNLOADVST per entry so
	// rapid back-to-back UnloadVstPlugin() calls are not silently dropped.
	auto pendingUnloads = std::move(_pendingVstUnloads);
	auto pendingLoads = std::move(_pendingVstLoads);
	for (auto& job : pendingUnloads)
	{
		job.SourceId = Id();
		job.Receiver = ActionReceiver::shared_from_this();
		jobs.push_back(std::move(job));
	}
	for (auto& job : pendingLoads)
	{
		job.SourceId = Id();
		job.Receiver = ActionReceiver::shared_from_this();
		jobs.push_back(std::move(job));
	}

	GuiElement::_CommitChanges();

	return jobs;
}

const std::shared_ptr<AudioSink> LoopTake::_InputChannel(unsigned int channel,
	Audible::AudioSourceType source)
{
	auto state = _BorrowAudioState();
	if (!state)
		return nullptr;
	return _InputChannelFromState(*state, channel, source);
}

const std::shared_ptr<AudioSink> LoopTake::_InputChannelFromState(const AudioState& state,
	unsigned int channel,
	base::AudioSource::AudioSourceType source) const
{
	if ((source == Audible::AUDIOSOURCE_ADC || source == Audible::AUDIOSOURCE_MONITOR ||
		source == Audible::AUDIOSOURCE_BOUNCE) &&
		_captureCancelled.load(std::memory_order_acquire))
		return nullptr;

	const auto& loops = state.Loops;
	const auto& audioBuffers = state.AudioBuffers;

	switch (source)
	{
	case Audible::AUDIOSOURCE_ADC:
	case Audible::AUDIOSOURCE_MONITOR:
		if (!state.RecordInputChannels.empty())
		{
			for (size_t loopIndex = 0u; loopIndex < state.RecordInputChannels.size(); ++loopIndex)
				if ((state.RecordInputChannels[loopIndex] == channel) && (loopIndex < loops.size()))
					return loops[loopIndex];
			return nullptr;
		}
		if (channel < loops.size())
			return loops[channel];

		break;
	case Audible::AUDIOSOURCE_BOUNCE:
		if (channel < loops.size())
			return loops[channel];

		break;
	case Audible::AUDIOSOURCE_LOOPS:
		if (channel < audioBuffers.size())
			return audioBuffers[channel];

		break;
	case Audible::AUDIOSOURCE_MIXER:
		if (channel < audioBuffers.size())
			return audioBuffers[channel];

		break;
	}

	return nullptr;
}

std::shared_ptr<const LoopTake::AudioState> LoopTake::_AudioStateSnapshot() const
{
	return _audioState.load(std::memory_order_acquire);
}

base::PublishedAudioSnapshot<const LoopTake::AudioState>::Lease LoopTake::_BorrowAudioState() const noexcept
{
	return _audioState.borrow();
}

std::shared_ptr<const LoopTake::MidiLoopSnapshot> LoopTake::_MidiLoopSnapshotState() const
{
	return _midiLoopSnapshot.load(std::memory_order_acquire);
}

base::PublishedAudioSnapshot<const LoopTake::MidiLoopSnapshot>::Lease LoopTake::_BorrowMidiLoopSnapshot() const noexcept
{
	return _midiLoopSnapshot.borrow();
}

std::vector<std::shared_ptr<midi::MidiLoop>> LoopTake::GetMidiLoopSnapshot() const
{
	std::vector<std::shared_ptr<midi::MidiLoop>> loops;
	auto snapshot = _MidiLoopSnapshotState();
	if (!snapshot)
		return loops;

	loops.reserve(snapshot->size());
	for (const auto& loop : *snapshot)
	{
		if (loop)
			loops.push_back(loop);
	}

	return loops;
}

std::vector<std::vector<unsigned long>> LoopTake::SnapshotAudioRoutesForExport() const
{
	std::vector<std::vector<unsigned long>> routes;
	for (const auto& mixer : _audioMixers)
	{
		std::vector<unsigned long> destinations;
		if (mixer)
		{
			auto params = mixer->GetBehaviourParams();
			if (const auto* wire = std::get_if<WireMixBehaviourParams>(&params))
				for (auto channel : wire->Channels) destinations.push_back(channel);
			else if (const auto* merge = std::get_if<MergeMixBehaviourParams>(&params))
				for (auto channel : merge->Channels) destinations.push_back(channel);
		}
		routes.push_back(std::move(destinations));
	}
	return routes;
}

double LoopTake::MasterLevelForExport() const
{
	return _masterMixer ? _masterMixer->UnmutedLevel() : AudioMixer::DefaultLevel;
}

std::vector<double> LoopTake::BusLevelsForExport() const
{
	std::vector<double> levels;
	const auto state = _AudioStateSnapshot();
	const auto& mixers = _audioMixers.empty() && state ? state->OutputMixers : _audioMixers;
	levels.reserve(mixers.size());
	for (const auto& mixer : mixers)
		levels.push_back(mixer ? mixer->UnmutedLevel() : AudioMixer::DefaultLevel);
	return levels;
}

bool LoopTake::RestoreMixerLevels(double masterLevel, const std::vector<double>& busLevels)
{
	if (!std::isfinite(masterLevel) || std::any_of(busLevels.begin(), busLevels.end(),
		[](double level) { return !std::isfinite(level); }))
		return false;
	const bool pureMidi = _loops.empty() && _backLoops.empty();
	const auto output = _AudioStateSnapshot();
	if (pureMidi && (!output || busLevels.size() > output->OutputMixers.size()))
		SetNumBusChannels(static_cast<unsigned int>(busLevels.size()));

	if (busLevels.size() > (pureMidi ? _generatorMixers.size() : (std::max)(_audioMixers.size(), _backAudioMixers.size())))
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
		if (_audioMixers.empty() && index < _generatorMixers.size()) _generatorMixers[index]->SetUnmutedLevel(busLevels[index]);
		if (index < _audioMixers.size() && _audioMixers[index]) _audioMixers[index]->SetUnmutedLevel(busLevels[index]);
		if (index < _backAudioMixers.size() && _backAudioMixers[index]) _backAudioMixers[index]->SetUnmutedLevel(busLevels[index]);
	}
	return true;
}

bool LoopTake::RestoreAudioRoutes(const std::vector<std::vector<unsigned long>>& routes)
{
	const auto inputCount = (std::max)(_audioMixers.size(), _backAudioMixers.size());
	if (routes.size() > inputCount)
		return false;

	std::vector<std::vector<unsigned int>> validated(inputCount);
	for (std::size_t input = 0u; input < routes.size(); ++input)
	{
		for (auto output : routes[input])
		{
			if (output >= _guiRack->NumOutputChannels()
				|| std::find(validated[input].begin(), validated[input].end(), output) != validated[input].end())
				return false;
			validated[input].push_back(static_cast<unsigned int>(output));
		}
	}

	// Validate the complete map before changing either presentation or audio.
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

bool LoopTake::PublishMidiEdit(const std::shared_ptr<midi::MidiLoop>& loop,
	const midi::MidiLoop::EditState& edit,
	std::uint64_t* acceptedRevision, midi::MidiLoop::EditState* accepted)
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	if (!loop || _state.load(std::memory_order_acquire) != STATE_PLAYING
		|| std::find(_midiLoops.begin(), _midiLoops.end(), loop) == _midiLoops.end()
		|| edit.Quantisation != loop->Quantisation()
		|| edit.Quantisation != ResolvedMidiQuantisationFor(loop)
		|| edit.QuantisationTransportStartSamps != MidiQuantisationTransportStartSamps()
		|| !loop->PublishEdit(edit, accepted, acceptedRevision))
		return false;
	loop->QueueModelUpdateFromEvents(edit.LoopLengthSamps, true);
	_changesMade = true;
	return true;
}

std::shared_ptr<midi::MidiLoop> LoopTake::ResolveCapturedMidiStream(unsigned int channel,
	const std::optional<std::string>& device) const
{
	std::scoped_lock lock(_midiCaptureMutex);
	std::shared_ptr<midi::MidiLoop> stream;
	for (std::size_t i = 0u; i < _midiLoops.size(); ++i)
	{
		if (!_midiLoops[i] || _midiLoopChannels[i] != channel || (device && _midiLoopDevices[i] != *device))
			continue;
		if (stream) return {};
		stream = _midiLoops[i];
	}
	return stream;
}

std::shared_ptr<Loop> LoopTake::ResolveCapturedAudioLoop() const
{
	const auto& loops = _backLoops.empty() ? _loops : _backLoops;
	return loops.size() == 1u ? loops.front() : nullptr;
}

bool LoopTake::SetMidiStreamRack(MidiStreamRack rack, const std::function<bool()>& publish)
{
	if (!rack.Stream || !rack.Configuration.Valid() || rack.Channel >= 16u) return false;
	std::unique_lock lock(_midiCaptureMutex);
	const auto stream = std::find(_midiLoops.begin(), _midiLoops.end(), rack.Stream);
	if (stream == _midiLoops.end() || rack.Channel != _midiLoopChannels[stream - _midiLoops.begin()]) return false;
	const auto existing = std::find_if(_midiStreamRacks.begin(), _midiStreamRacks.end(),
		[&](const auto& candidate) { return candidate.Stream == rack.Stream; });
	const bool append = existing == _midiStreamRacks.end();
	if (append) _midiStreamRacks.push_back(std::move(rack));
	else std::swap(*existing, rack);
	lock.unlock();
	if (publish()) return true;
	lock.lock();
	if (append) _midiStreamRacks.pop_back();
	else *existing = std::move(rack);
	return false;
}

bool LoopTake::SnapshotMidiForExport(MidiExportState& state, const vst::SavedStateLookup* savedState) const
{
	// The paused scene boundary excludes audio callbacks, but the MIDI ingress
	// thread owns capture storage under this mutex.  Keep the complete transfer
	// behind the same contract so it cannot observe a partially appended event.
	std::scoped_lock midiLock(_midiCaptureMutex);
	if (_midiLoops.size() != _midiLoopChannels.size()
		|| _midiLoops.size() != _midiLoopDevices.size()
		|| _midiLoops.size() > MaxMidiStreamsForRestore)
		return false;

	MidiExportState exported;
	exported.PlayIndex = _midiVisualPlayIndex.load(std::memory_order_acquire);
	exported.LoopLengthSamps = _midiVisualLoopLength.load(std::memory_order_acquire);
	if (_midiSourceOriginInitialised && exported.LoopLengthSamps)
	{
		const auto offset = SavedSharedPlaybackOffset();
		if ((offset > 0 && _midiSourceWhole > (std::numeric_limits<std::int64_t>::max)() - offset)
			|| (offset < 0 && _midiSourceWhole < (std::numeric_limits<std::int64_t>::min)() - offset)) return false;
		exported.SourcePosition = _midiSourceWhole + offset;
		exported.PlayIndex = static_cast<unsigned long>(ninjam::PositiveModulo(*exported.SourcePosition, exported.LoopLengthSamps));
	}
	exported.Quantisation = MidiQuantisation();
	const auto resolved = _ResolvedMidiQuantisation(exported.Quantisation);
	exported.BaseIntervalSamps = resolved.BaseIntervalSamps;
	exported.BaseDivisions = resolved.BaseDivisions;
	// A saved session starts locally; remote beat geometry belongs to the live
	// authority lifetime rather than the portable local tap grid.
	if (resolved.HasRemoteGrid())
	{
		exported.BaseIntervalSamps = 0u;
		exported.BaseDivisions = 0u;
	}
	exported.QuantisationTransportStartSamps = MidiQuantisationTransportStartSamps();
	exported.Streams.reserve(_midiLoops.size());
	const auto anchorCorrection = _midiAnchorCorrection.load(std::memory_order_acquire);

	for (std::size_t i = 0u; i < _midiLoops.size(); ++i)
	{
		if (!_midiLoops[i] || _midiLoopChannels[i] >= 16u)
			return false;
		MidiStreamExport stream;
		stream.Channel = _midiLoopChannels[i];
		stream.Device = _midiLoopDevices[i];
		stream.Id = _midiLoops[i]->Id();
		if (!_midiLoops[i]->SnapshotForExport(stream.Loop, anchorCorrection))
			return false;
		const auto rack = std::find_if(_midiStreamRacks.begin(), _midiStreamRacks.end(),
			[&](const auto& candidate) { return candidate.Stream == _midiLoops[i]; });
		if (rack != _midiStreamRacks.end() && IsCompletedRecording())
		{
			stream.Rack = rack->Configuration;
			if (rack->Chain && !vst::RackState::CaptureEntries(*rack->Chain, stream.Rack->Entries,
				vst::RackState::StateCapture::ReadersStopped, savedState))
				return false;
		}
		exported.Streams.push_back(std::move(stream));
	}

	state = std::move(exported);
	return true;
}

bool LoopTake::RestoreMidiFromExport(const MidiExportState& state)
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	if (state.Streams.size() > MaxMidiStreamsForRestore)
		return false;
	if (state.Streams.empty()
		&& (state.LoopLengthSamps != 0ul || state.PlayIndex != 0ul))
		return false;
	if (!state.Streams.empty()
		&& (state.LoopLengthSamps == 0ul || state.PlayIndex >= state.LoopLengthSamps))
		return false;

	std::vector<std::shared_ptr<midi::MidiLoop>> restoredLoops;
	std::vector<unsigned int> restoredChannels;
	std::vector<std::string> restoredDevices;
	std::vector<MidiStreamRack> restoredRacks;
	restoredLoops.reserve(state.Streams.size());
	restoredChannels.reserve(state.Streams.size());
	restoredDevices.reserve(state.Streams.size());

	for (const auto& stream : state.Streams)
	{
		if (stream.Channel >= 16u || stream.Loop.LoopLengthSamps == 0u
			|| stream.Loop.LoopLengthSamps > io::JamFile::MaxLoopLengthSamps)
			return false;

		auto loop = std::make_shared<midi::MidiLoop>(_sampleRate, _midiSeamMergeWindowMs);
		loop->UseTakePhaseTrajectory();
		loop->SetGroupId(stream.Id.empty() ? utils::GetGuid() : stream.Id);
		if (!loop->RestoreFromExport(stream.Loop))
			return false;

		graphics::MidiModelParams modelParams;
		modelParams.Size = { 12, 14 };
		modelParams.ModelScale = 1.0f;
		modelParams.DrawSelectionRing = restoredLoops.empty();
		modelParams.ModelTextures = { "probe_chrome", "probe_pearl" };
		auto model = std::make_shared<graphics::MidiModel>(modelParams);
		loop->AttachModel(model);
		loop->QueueModelUpdateFromEvents(static_cast<std::uint32_t>(state.LoopLengthSamps), true);
		if (stream.Rack && stream.Rack->Valid())
			restoredRacks.push_back({loop, stream.Channel, *stream.Rack});
		restoredLoops.push_back(std::move(loop));
		restoredChannels.push_back(stream.Channel);
		restoredDevices.push_back(stream.Device);
	}

	_RemoveMidiModelChildren();
	_midiLoops = std::move(restoredLoops);
	for (const auto& rack : _midiStreamRacks) _DrainVstChain(rack.Chain);
	_midiStreamRacks = std::move(restoredRacks);
	_midiLoopChannels = std::move(restoredChannels);
	_midiLoopDevices = std::move(restoredDevices);
	_midiRecordHeld.clear();
	_midiRecordSeededHeld.clear();
	_ResetMidiOverdubSession();
	_firstMasterActivationPending.store(false, std::memory_order_release);
	_midiVisualLoopLength.store(state.LoopLengthSamps, std::memory_order_release);
	_midiVisualPlayIndex.store(state.PlayIndex, std::memory_order_release);
	_midiSourceWhole = state.SourcePosition.value_or(static_cast<std::int64_t>(state.PlayIndex));
	_midiSourceFraction = 0.0;
	_midiSourceOriginInitialised = state.SourcePosition.has_value();
	_midiAnchorCorrection.store(0, std::memory_order_release);
	_midiTransportStartSamps.store(state.QuantisationTransportStartSamps, std::memory_order_release);
	_midiQuantisationPacked.store(state.Quantisation.Pack(), std::memory_order_release);
	_ApplyAudioPhaseOffset();
	_midiBaseGridPacked.store((static_cast<std::uint64_t>(state.BaseIntervalSamps) << 32u) | state.BaseDivisions, std::memory_order_release);
	for (const auto& loop : _midiLoops)
		loop->SetQuantisation(ResolvedMidiQuantisation(), state.QuantisationTransportStartSamps, _ForcedMidiQuantisationEnabled());
	for (const auto& loop : _midiLoops)
		if (loop && loop->Model())
		{
			loop->Model()->SetParent(GuiElement::shared_from_this());
			_children.push_back(loop->Model());
		}
	_PublishMidiLoopSnapshot();
	_ArrangeChildren();
	return true;
}

void LoopTake::_PublishMidiLoopSnapshot()
{
	auto state = std::make_shared<MidiLoopSnapshot>();
	state->reserve(_midiLoops.size());
	for (const auto& midiLoop : _midiLoops)
		state->push_back(midiLoop);
	std::uint8_t expected = 0u;
	while (!_promotionTopologyGate.compare_exchange_weak(expected, 2u,
		std::memory_order_seq_cst))
	{
		expected = 0u;
		std::this_thread::yield();
	}
	// A loop added after a promotion inherits the grid visible at publication.
	const auto settings = ResolvedMidiQuantisation();
	const auto transportStart = MidiQuantisationTransportStartSamps();
	for (const auto& loop : *state)
		if (loop)
			while (!loop->SetQuantisation(settings, transportStart,
				_ForcedMidiQuantisationEnabled()))
				std::this_thread::yield();
	_midiLoopSnapshot.store(std::move(state), std::memory_order_release);
	_promotionTopologyGate.store(0u, std::memory_order_seq_cst);
	if (_automationTopologyChanged) _automationTopologyChanged();
}

void LoopTake::_PublishAudioState()
{
	auto state = std::make_shared<AudioState>();
	state->Loops.reserve(_loops.size());
	for (const auto& loop : _loops)
		state->Loops.push_back(loop);
	state->RecordInputChannels = _recordInputChannels;
    state->OrdinaryAudioCapture = _ordinaryAudioCapture && _triggerCaptureConfigured && _midiLoops.empty();
	state->AudioMixers = _audioMixers;
	state->AudioBuffers = _audioBuffers;
	const auto width = state->AudioBuffers.empty() ? std::max(2u, NumBusChannels())
		: static_cast<unsigned int>(state->AudioBuffers.size());
	state->OutputMixers = state->AudioMixers;
	if (state->AudioBuffers.empty())
	{
		while (_generatorMixers.size() < width)
		{
			audio::MergeMixBehaviourParams merge;
			merge.Channels.push_back(static_cast<unsigned int>(_generatorMixers.size()));
			auto mixer = std::make_shared<audio::AudioMixer>(GetMixerParams(_sizeParams.Size, merge));
			mixer->SetStationMuteControl(_stationMuteControl);
			mixer->SetUnmutedLevel(1.0);
			_generatorMixers.push_back(std::move(mixer));
		}
		state->OutputMixers.assign(_generatorMixers.begin(), _generatorMixers.begin() + width);
	}
	auto renderWidth = width;
	if (const auto chain = _vstChain.load())
		for (std::size_t index=0u;index<chain->NumPlugins();++index)
			if (const auto plugin=chain->GetPlugin(index)) renderWidth=std::max(renderWidth,plugin->HostedChannelCount());
	state->VstBlockScratch.resize(renderWidth * constants::MaxBlockSize);
	state->VstBlockPtrs.resize(renderWidth, nullptr);
	state->InstrumentScratch.resize(renderWidth * constants::MaxBlockSize);
	state->InstrumentPtrs.resize(renderWidth, nullptr);
	for (auto i = 0u; i < renderWidth; ++i)
	{
		state->VstBlockPtrs[i] = state->VstBlockScratch.data() + static_cast<size_t>(i) * constants::MaxBlockSize;
		state->InstrumentPtrs[i] = state->InstrumentScratch.data() + static_cast<size_t>(i) * constants::MaxBlockSize;
	}

	_audioState.store(state, std::memory_order_release);
	if (_automationTopologyChanged) _automationTopologyChanged();
}

void LoopTake::_ArrangeChildren()
{
	auto numLoops = (unsigned int)_backLoops.size();
	auto numMidiLoops = 0u;
	for (auto& midiLoop : _midiLoops)
	{
		if (midiLoop && midiLoop->Model())
			numMidiLoops++;
	}
	// MIDI streams in one take share a single visual ring, regardless of channel.
	auto numVisualRings = numLoops + (numMidiLoops > 0u ? 1u : 0u);

	if (0 == numVisualRings)
		return;

	utils::Size2d loopSize = { static_cast<unsigned int>((std::max)(1, static_cast<int>(_sizeParams.Size.Width) - 2 * static_cast<int>(_Gap.Width))),
		static_cast<unsigned int>((std::max)(1, static_cast<int>(_sizeParams.Size.Height) - 2 * static_cast<int>(_Gap.Height))) };

	auto loopCount = 0u;
	auto dScale = 0.1;
	auto dTotalScale = 0.4 / ((double)numVisualRings);

	for (auto& loop : _backLoops)
	{
		loop->SetPosition({ (int)_Gap.Width + ((int)loopSize.Width * (int)loop->LoopChannel()), (int)_Gap.Height });
		loop->SetSize(loopSize);
		loop->SetModelPosition({ 0.0f, 0.0f, 0.0f });
		loop->SetModelScale(1.0 + (loopCount * dScale) - (dTotalScale * 0.5));
		loop->SetPickerLayoutHeight(static_cast<float>(loopSize.Height));

		loopCount++;
	}

	for (auto midiLoopIndex = 0u; midiLoopIndex < _midiLoops.size(); ++midiLoopIndex)
	{
		auto& midiLoop = _midiLoops[midiLoopIndex];
		if (!midiLoop)
			continue;

		auto midiModel = midiLoop->Model();
		if (!midiModel)
			continue;

		midiModel->SetModelPosition({ 0.0f, 0.0f, 0.0f });
		midiModel->SetModelScale(1.0 + (loopCount * dScale) - (dTotalScale * 0.5));
		midiModel->SetSceneLayout(static_cast<float>(GetSize().Height) * 0.94f /
			static_cast<float>(midiModel->ModelScale()), {});

	}
}

GuiRackParams LoopTake::_GetRackParams(utils::Size2d size)
{
	GuiRackParams rackParams;
	rackParams.EnableVstControl = true;
	rackParams.EnableVstRack = true;
	rackParams.EnableVstRackMidiRouting = true;
	rackParams.Position = { 0, 0 };
	rackParams.Size = size;
	rackParams.MinSize = rackParams.Size;
	rackParams.NumInputChannels = NumInputChannels(Audible::AUDIOSOURCE_LOOPS);
	rackParams.NumOutputChannels = NumOutputChannels(Audible::AUDIOSOURCE_LOOPS);
	rackParams.InitLevel = 1.0;
	rackParams.InitState = gui::GuiRackParams::RACK_MASTER;

	return rackParams;
}

void LoopTake::_UpdateLoops()
{
	for (auto& loop : _loops)
	{
		loop->UpdateCapacity();
		loop->RefreshVisualModel();
	}

	_UpdateMidiModels(false);
}

void LoopTake::_UpdateMidiModels(bool force)
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	const auto displayLength = static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
	if (_midiOverdubSession.Active)
		_RefreshMidiOverdubPreview(displayLength);

	auto snapshot = _MidiLoopSnapshotState();
	if (!snapshot)
		return;

	for (const auto& midiLoop : *snapshot)
	{
		if (midiLoop)
			midiLoop->QueueModelUpdateFromEvents(displayLength, force);
	}
}

void LoopTake::_UpdateMidiModelRotation()
{
	const auto loopIndexFrac = _midiVisualLoopLength.load(std::memory_order_relaxed) > 0ul
		? _MidiLoopIndexFrac() : LoopIndexFrac();
	auto snapshot = _MidiLoopSnapshotState();
	if (!snapshot)
		return;

	for (const auto& midiLoop : *snapshot)
	{
		if (!midiLoop)
			continue;

		auto midiModel = midiLoop->Model();
		if (midiModel)
			midiModel->SetLoopIndexFrac(loopIndexFrac);
	}
}

void LoopTake::_ApplyAudioPhaseOffset() noexcept
{
	const auto offset = ResolvedMidiQuantisation().PhaseOffsetSamps;
	_desiredSharedPlaybackOffset.store(offset, std::memory_order_release);
	const auto loopOffset = _sharedPlaybackTrajectoryActive.load(std::memory_order_acquire) ? 0 : offset;
	for (const auto& loop : _loops)
		if (loop) loop->SetInheritedPlaybackOffsetSamps(loopOffset);
	for (const auto& loop : _backLoops)
		if (loop) loop->SetInheritedPlaybackOffsetSamps(loopOffset);
}

void LoopTake::SetMidiQuantisation(const midi::MidiQuantisationSettings& settings) noexcept
{
	const auto previous = MidiQuantisation();
	_midiQuantisationPacked.store(settings.Pack(), std::memory_order_release);
	_ApplyAudioPhaseOffset();

	if (previous != settings)
	{
		_midiQuantisationUpdatePending = true;
		_changesMade = true;
	}
}

void LoopTake::SetMidiQuantisationFromUserEdit(const midi::MidiQuantisationSettings& settings) noexcept
{
	SetMidiQuantisation(settings);

	if (_receiver)
	{
		actions::GuiAction action;
		action.Index = _index;
		action.ElementType = actions::GuiAction::ACTIONELEMENT_MIDIQUANTISATION;
		action.Data = actions::GuiAction::GuiInt{ 1 };
		_receiver->OnAction(action);
	}
}

midi::MidiQuantisationSettings LoopTake::MidiQuantisation() const noexcept
{
	return midi::MidiQuantisationSettings::Unpack(
		_midiQuantisationPacked.load(std::memory_order_acquire));
}

std::optional<bool> LoopTake::_ForcedMidiQuantisationEnabled() const noexcept
{
    const auto state = static_cast<io::JamFile::GlobalMidiQuantState>(_globalMidiQuantStatePacked.load(std::memory_order_acquire));
    if (state == io::JamFile::GlobalMidiQuantState::Off) return false;
    if (state == io::JamFile::GlobalMidiQuantState::All) return true;
    return std::nullopt;
}

midi::MidiQuantisationSettings LoopTake::ResolvedMidiQuantisation() const noexcept
{
	return _ResolvedMidiQuantisation(MidiQuantisation());
}

midi::MidiQuantisationSettings LoopTake::_ResolvedMidiQuantisation(
	midi::MidiQuantisationSettings settings) const noexcept
{
	const auto base = _midiBaseGridPacked.load(std::memory_order_acquire);
	settings.BaseIntervalSamps = static_cast<std::uint32_t>(base >> 32u);
	settings.BaseDivisions = static_cast<std::uint32_t>(base);
	const auto baseRate = _midiBaseGridRecordingRate.load(std::memory_order_acquire);
	if (baseRate > 0.0 && settings.BaseIntervalSamps)
		settings.BaseIntervalSamps = static_cast<std::uint32_t>(std::clamp(std::llround(
			settings.BaseIntervalSamps * baseRate / RecordingPlaybackRate()), 1ll, 4294967295ll));
	const auto globalState = static_cast<io::JamFile::GlobalMidiQuantState>(
		_globalMidiQuantStatePacked.load(std::memory_order_acquire));
	switch (globalState)
	{
	case io::JamFile::GlobalMidiQuantState::Off:
		settings.Enabled = false;
		break;
	case io::JamFile::GlobalMidiQuantState::All:
		settings.Enabled = true;
		break;
	case io::JamFile::GlobalMidiQuantState::Mixed:
	default:
		break;
	}

	for (unsigned int attempt = 0u; attempt < 4u; ++attempt)
	{
		const auto before = _remoteMidiGridSequence.load(std::memory_order_acquire);
		if ((before & 1u) != 0u)
			continue;
		settings.RemoteIntervalSamps = _remoteMidiIntervalSamps.load(std::memory_order_relaxed);
		settings.RemoteBpi = _remoteMidiBpi.load(std::memory_order_relaxed);
		settings.RemoteOriginSamps = _remoteMidiOriginSamps.load(std::memory_order_relaxed);
		if (before == _remoteMidiGridSequence.load(std::memory_order_acquire))
			break;
	}
	if (settings.RemoteIntervalSamps)
	{
		const auto source = RecordingMasterLengthSamps() ? RecordingMasterLengthSamps()
			: _remoteMidiSourceIntervalSamps.load(std::memory_order_acquire);
		if (source)
		{
			settings.RemoteOriginSamps = static_cast<std::int64_t>(std::llround(
				static_cast<double>(ninjam::PositiveModulo(settings.RemoteOriginSamps, settings.RemoteIntervalSamps))
				* source / settings.RemoteIntervalSamps));
			settings.RemoteIntervalSamps = source;
		}
	}
	// Both local and remote MIDI boundaries are evaluated in take source samples.
	// This offset contains only intentional user, station, and global movement.
	auto combined = static_cast<std::int64_t>(settings.PhaseOffsetSamps)
		+ static_cast<std::int64_t>(_midiInheritedPhaseOffsetSamps.load(std::memory_order_acquire));
	settings.PhaseOffsetSamps = _ClampPhaseOffset(combined);
	return settings;
}

midi::MidiQuantisationSettings LoopTake::ResolvedMidiQuantisationFor(const std::shared_ptr<midi::MidiLoop>& loop) const noexcept
{
    auto settings = ResolvedMidiQuantisation();
    if (loop) settings = midi::MidiLoop::ResolveQuantisation(settings, loop->GetLoopQuantisationOverride());
    if (const auto forced = _ForcedMidiQuantisationEnabled()) settings.Enabled = *forced;
    return settings;
}

midi::MidiQuantisationSettings LoopTake::SnapshotMidiLoopQuantisation(const std::shared_ptr<midi::MidiLoop>& loop) const
{
	std::scoped_lock lock(_midiCaptureMutex);
	return loop->Quantisation();
}

void LoopTake::SetGlobalMidiQuantState(io::JamFile::GlobalMidiQuantState state) noexcept
{
    const auto previous = _globalMidiQuantStatePacked.exchange(static_cast<std::uint8_t>(state), std::memory_order_acq_rel);
    if (previous != static_cast<std::uint8_t>(state))
    {
        _midiQuantisationUpdatePending = true;
        _changesMade = true;
    }
}

void LoopTake::SetMidiQuantisationInheritedPhaseOffset(std::int32_t offsetSamps) noexcept
{
	const auto previous = ResolvedMidiQuantisation();
	_midiInheritedPhaseOffsetSamps.store(offsetSamps, std::memory_order_release);
	_ApplyAudioPhaseOffset();
	const auto updated = ResolvedMidiQuantisation();

	if (previous != updated)
	{
		_midiQuantisationUpdatePending = true;
		_changesMade = true;
	}
}

void LoopTake::SetMidiQuantisationTransportStartSamps(std::uint64_t startSamps) noexcept
{
	const auto previous = _midiTransportStartSamps.exchange(startSamps, std::memory_order_acq_rel);
	if (previous != startSamps)
	{
		_midiQuantisationUpdatePending = true;
		_changesMade = true;
	}
}

double LoopTake::_MidiLoopIndexFrac() const noexcept
{
	const auto length = _midiVisualLoopLength.load(std::memory_order_relaxed);
	if (length == 0ul)
		return 0.0;
	return 1.0 - static_cast<double>(_midiVisualPlayIndex.load(std::memory_order_relaxed) % length)
		/ static_cast<double>(length);
}

void LoopTake::CaptureMidiTransportStartAtAudioBoundary(std::uint64_t startSamps) noexcept
{
	if (_recordedSampCount.load(std::memory_order_relaxed) != 0ul)
		return;

	_midiTransportStartSamps.store(startSamps, std::memory_order_relaxed);
	_midiTransportStartFromAudio.store(true, std::memory_order_release);
}

std::uint64_t LoopTake::MidiQuantisationTransportStartSamps() const noexcept
{
	return _midiTransportStartSamps.load(std::memory_order_acquire);
}

void LoopTake::CaptureFirstRecordBlockSceneAtAudioBoundary(std::uint64_t sceneSamps) noexcept
{
	if (_recordedSampCount.load(std::memory_order_relaxed) == 0ul)
		_firstRecordBlockSceneSamps.store(sceneSamps, std::memory_order_release);
}

std::uint64_t LoopTake::FirstRecordBlockSceneSamps() const noexcept
{
	return _firstRecordBlockSceneSamps.load(std::memory_order_acquire);
}

bool LoopTake::IsCompletedRecording() const noexcept
{
    return _state.load(std::memory_order_acquire) == STATE_PLAYING && VisualLoopLengthSamps() > 0ul;
}

bool LoopTake::SetMidiLoopQuantisationOverride(const std::shared_ptr<midi::MidiLoop>& loop,
    const midi::MidiLoop::QuantisationOverride& value)
{
    std::scoped_lock midiLock(_midiCaptureMutex);
    if (std::find(_midiLoops.begin(), _midiLoops.end(), loop) == _midiLoops.end() || !loop) return false;
    const auto result = loop->SetLoopQuantisationOverride(value);
    if (result) _changesMade = true;
    return result;
}

void LoopTake::SetMidiBaseGrid(std::uint32_t interval, std::uint32_t divisions) noexcept
{
	_midiBaseGridRecordingRate.store(0.0, std::memory_order_release);
    const auto packed = (static_cast<std::uint64_t>(interval) << 32u) | divisions;
    if (_midiBaseGridPacked.exchange(packed, std::memory_order_acq_rel) != packed)
    {
        _midiQuantisationUpdatePending = true;
        _changesMade = true;
    }
}

void LoopTake::SetTransportMidiBaseGrid(std::uint32_t interval, std::uint32_t divisions, double masterRecordingRate) noexcept
{
	SetMidiBaseGrid(interval, divisions);
	_midiBaseGridRecordingRate.store(masterRecordingRate, std::memory_order_release);
	_midiQuantisationUpdatePending = true;
}

void LoopTake::SetRemoteMidiQuantisationGrid(const RemoteTransportGeometry& geometry,
	std::int64_t originSamps, unsigned long legacySourceLength) noexcept
{
	const auto writing = _remoteMidiGridSequence.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	_remoteMidiIntervalSamps.store(static_cast<std::uint32_t>(geometry.IntervalLengthSamps), std::memory_order_relaxed);
	_remoteMidiSourceIntervalSamps.store(legacySourceLength, std::memory_order_relaxed);
	_remoteMidiBpi.store(geometry.Bpi, std::memory_order_relaxed);
	_remoteMidiOriginSamps.store(originSamps, std::memory_order_relaxed);
	_remoteMidiGridSequence.store(writing + 1u, std::memory_order_release);
	_midiQuantisationUpdatePending = true;
}

midi::MidiQuantisationGrainCandidates LoopTake::_MidiQuantisationGrainCandidates() const noexcept
{
	midi::MidiQuantisationGrainCandidates candidates;
	candidates.ResolvedTakeGrainSamps = ResolvedMidiQuantisation().GrainSamps;
	candidates.PublishedSceneGrainSamps = MidiQuantisation().GrainSamps;

	std::uint32_t representativeLoopLength = 0u;

	for (const auto& midiLoop : _midiLoops)
	{
		if (!midiLoop)
			continue;

		const auto loopLength = midiLoop->LoopLengthSamps();
		if (loopLength > 0u)
		{
			representativeLoopLength = loopLength;
			break;
		}
	}

	for (const auto& loop : _loops)
	{
		if (!loop)
			continue;

		const auto loopLength = static_cast<std::uint32_t>(loop->LoopLength());
		if (loopLength > 0u)
		{
			if (0u == representativeLoopLength)
				representativeLoopLength = loopLength;
			break;
		}
	}

	if ((representativeLoopLength > 0u)
		&& (candidates.ResolvedTakeGrainSamps > 0u)
		&& (representativeLoopLength == candidates.ResolvedTakeGrainSamps))
	{
		candidates.SingleGrainLoopSamps = representativeLoopLength;
	}

	candidates.RecordedSamps = static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
	return candidates;
}

midi::MidiNoteSnapshot LoopTake::_SnapshotSourceMidiAtSample(std::size_t loopIndex,
	std::uint32_t targetSample) const noexcept
{
	midi::MidiNoteSnapshot stateSnapshot;
	if (!_midiOverdubSession.Active || loopIndex >= _midiOverdubSession.Loops.size())
		return stateSnapshot;

	const auto& loopState = _midiOverdubSession.Loops[loopIndex];
	if (0u == loopState.SourceLoopLengthSamps)
		return stateSnapshot;

	const auto sourceSample = _NormalizeMidiLoopOffset(
		static_cast<std::uint32_t>(loopState.SourceStartSample + targetSample),
		loopState.SourceLoopLengthSamps);

	for (std::size_t eventIndex = 0u; eventIndex < loopState.SourceEventCount; ++eventIndex)
	{
		const auto& event = loopState.SourceEvents[eventIndex];
		if (event.sampleOffset >= loopState.SourceLoopLengthSamps || event.sampleOffset >= sourceSample)
			continue;

		if (event.IsNoteOn())
			stateSnapshot.Set(event.Channel(), event.data1, event.data2);
		else if (event.IsNoteOff())
			stateSnapshot.Clear(event.Channel(), event.data1);
	}

	return stateSnapshot;
}

midi::MidiNoteSnapshot LoopTake::_SnapshotLiveMidiState(std::size_t loopIndex) const noexcept
{
	midi::MidiNoteSnapshot stateSnapshot;
	if (!_midiOverdubSession.Active || loopIndex >= _midiOverdubSession.Loops.size())
		return stateSnapshot;

	const auto& loopState = _midiOverdubSession.Loops[loopIndex];
	return loopState.LiveHeld;
}

void LoopTake::_SnapshotPunchBoundaryMidi(std::uint32_t punchSample,
	midi::MidiNoteSnapshot& sourceSnapshot,
	midi::MidiNoteSnapshot& liveSnapshot) const noexcept
{
	for (std::size_t loopIndex = 0u; loopIndex < _midiOverdubSession.Loops.size(); ++loopIndex)
	{
		const auto sourceLoopSnapshot = _SnapshotSourceMidiAtSample(loopIndex, punchSample);
		const auto liveLoopSnapshot = _SnapshotLiveMidiState(loopIndex);
		for (std::size_t slot = 0u; slot < midi::MidiNote::TotalNoteSlots; ++slot)
		{
			if (sourceLoopSnapshot.Held.test(slot))
			{
				sourceSnapshot.Held.set(slot);
				if (0u == sourceSnapshot.Velocity[slot])
					sourceSnapshot.Velocity[slot] = sourceLoopSnapshot.Velocity[slot];
			}

			if (liveLoopSnapshot.Held.test(slot))
			{
				liveSnapshot.Held.set(slot);
				if (0u == liveSnapshot.Velocity[slot])
					liveSnapshot.Velocity[slot] = liveLoopSnapshot.Velocity[slot];
			}
		}
	}
}

std::size_t LoopTake::_PruneSharedPunchStartTransitions(std::size_t loopIndex,
	const std::array<midi::MidiPunchWindow, 128u>& windows,
	std::size_t windowCount,
	std::uint32_t targetLoopLength,
	midi::MidiEvent* events,
	std::size_t eventCount) const noexcept
{
	if (!_midiOverdubSession.Active || loopIndex >= _midiOverdubSession.Loops.size() || !events || 0u == targetLoopLength)
		return eventCount;

	const auto& loopState = _midiOverdubSession.Loops[loopIndex];
	for (std::size_t windowIndex = 0u; windowIndex < windowCount && windowIndex < loopState.SharedHeldAtPunchStart.size(); ++windowIndex)
	{
		const auto& sharedHeld = loopState.SharedHeldAtPunchStart[windowIndex];
		if (sharedHeld.Held.none())
			continue;

		const auto boundarySample = _NormalizeMidiLoopOffset(windows[windowIndex].StartSample, targetLoopLength);
		std::bitset<midi::MidiNote::TotalNoteSlots> removed;
		std::size_t writeIndex = 0u;
		for (std::size_t readIndex = 0u; readIndex < eventCount; ++readIndex)
		{
			const auto& event = events[readIndex];
			if ((event.sampleOffset == boundarySample) && event.IsNoteOff())
			{
				const auto slot = midi::MidiNote::NoteSlot(event.Channel(), event.data1);
				if (sharedHeld.Held.test(slot) && !removed.test(slot))
				{
					removed.set(slot);
					continue;
				}
			}

			events[writeIndex++] = event;
		}

		eventCount = writeIndex;
	}

	return eventCount;
}

void LoopTake::_ResetMidiOverdubSession() noexcept
{
	_midiOverdubSession.Active = false;
	_midiOverdubSession.Loops.clear();
}

void LoopTake::_InitMidiOverdubSession(std::shared_ptr<LoopTake> sourceTake)
{
	_midiOverdubSession.Active = !_midiLoops.empty();
	_midiOverdubSession.Loops.clear();
	if (!_midiOverdubSession.Active)
		return;

	_midiOverdubSession.Loops.resize(_midiLoops.size());

	if (!sourceTake)
		return;

	const auto& sourceLoops = sourceTake->GetMidiLoops();
	const auto& sourceChannels = sourceTake->MidiLoopChannels();
	const auto& sourceDevices = sourceTake->MidiLoopDevices();

	for (std::size_t targetIndex = 0u; targetIndex < _midiLoops.size(); ++targetIndex)
	{
		const auto targetChannel = (targetIndex < _midiLoopChannels.size()) ? _midiLoopChannels[targetIndex] : 0u;
		const auto targetDevice = (targetIndex < _midiLoopDevices.size()) ? _midiLoopDevices[targetIndex] : std::string();

		std::optional<std::size_t> sourceIndex;
		for (std::size_t sourceIdx = 0u; sourceIdx < sourceLoops.size(); ++sourceIdx)
		{
			if (sourceIdx >= sourceChannels.size() || sourceChannels[sourceIdx] != targetChannel)
				continue;

			if (sourceIdx < sourceDevices.size() && sourceDevices[sourceIdx] == targetDevice)
			{
				sourceIndex = sourceIdx;
				break;
			}
		}

		if (!sourceIndex.has_value())
		{
			for (std::size_t sourceIdx = 0u; sourceIdx < sourceLoops.size(); ++sourceIdx)
			{
				if (sourceIdx >= sourceChannels.size() || sourceChannels[sourceIdx] != targetChannel)
					continue;

				if ((targetDevice.empty() && sourceIdx < sourceDevices.size() && sourceDevices[sourceIdx].empty()) ||
					(!targetDevice.empty() && sourceIdx < sourceDevices.size() && sourceDevices[sourceIdx].empty()))
				{
					sourceIndex = sourceIdx;
					break;
				}
			}
		}

		if (!sourceIndex.has_value())
		{
			for (std::size_t sourceIdx = 0u; sourceIdx < sourceLoops.size(); ++sourceIdx)
			{
				if (sourceIdx < sourceChannels.size() && sourceChannels[sourceIdx] == targetChannel)
				{
					sourceIndex = sourceIdx;
					break;
				}
			}
		}

		if (!sourceIndex.has_value())
			continue;

		auto sourceLoop = sourceLoops[sourceIndex.value()];
		if (!sourceLoop)
			continue;

		auto& state = _midiOverdubSession.Loops[targetIndex];
		state.SourceLoopLengthSamps = sourceLoop->LoopLengthSamps();
		if (0u == state.SourceLoopLengthSamps)
			state.SourceLoopLengthSamps = static_cast<std::uint32_t>(sourceTake->VisualLoopLengthSamps());
		const auto sourceStart = _triggerCaptureConfigured && _midiRecordStartSample
            ? sourceTake->_MidiPhaseAtDeviceSample(*_midiRecordStartSample - _triggerCaptureTiming.SeamSamps, state.SourceLoopLengthSamps)
            : std::optional<unsigned long>{ _NormalizeMidiLoopOffset(static_cast<std::uint32_t>(sourceTake->_midiVisualPlayIndex.load(std::memory_order_relaxed)), state.SourceLoopLengthSamps) };
		if (!sourceStart) { CancelCapture(true); return; }
		state.SourceStartSample = *sourceStart;
		
		for (std::size_t eventIndex = 0u; eventIndex < state.SourceEvents.size(); ++eventIndex)
		{
			midi::MidiEvent event{};
			if (!sourceLoop->TryGetEvent(eventIndex, event))
				break;

			state.SourceEvents[state.SourceEventCount++] = event;
		}
	}
}

std::size_t LoopTake::_BuildMidiOverdubMergedEvents(std::size_t loopIndex,
	std::uint32_t targetLoopLength,
	bool includeOpenPunchWindow) noexcept
{
	if (!_midiOverdubSession.Active ||
		loopIndex >= _midiOverdubSession.Loops.size() ||
		0u == targetLoopLength)
	{
		return 0u;
	}

	auto& state = _midiOverdubSession.Loops[loopIndex];
	std::array<midi::MidiPunchWindow, 128u> localWindows{};
	auto localWindowCount = state.PunchWindowCount;
	for (std::size_t i = 0u; i < localWindowCount && i < localWindows.size(); ++i)
		localWindows[i] = state.PunchWindows[i];

	const auto invalidSample = (std::numeric_limits<std::uint32_t>::max)();
	if (includeOpenPunchWindow && state.ActivePunchStart != invalidSample)
	{
		bool updatedActiveWindow = false;
		if (localWindowCount > 0u)
		{
			auto& lastWindow = localWindows[localWindowCount - 1u];
			if (lastWindow.StartSample == state.ActivePunchStart && lastWindow.EndSample <= lastWindow.StartSample)
			{
				lastWindow.EndSample = (targetLoopLength > lastWindow.StartSample) ?
					targetLoopLength :
					lastWindow.StartSample;
				updatedActiveWindow = true;
			}
		}

		if (!updatedActiveWindow && localWindowCount < localWindows.size())
			localWindows[localWindowCount++] = midi::MidiPunchWindow{ state.ActivePunchStart, targetLoopLength };
	}

	std::array<midi::MidiPunchWindow, 128u> renderWindows{};
	std::size_t renderWindowCount = 0u;
	for (std::size_t i = 0u; i < localWindowCount; ++i)
	{
		auto start = localWindows[i].StartSample;
		auto end = localWindows[i].EndSample;
		if (end <= start)
			continue;

		if (start >= targetLoopLength)
			continue;

		if (end > targetLoopLength)
			end = targetLoopLength;

		if (end <= start || renderWindowCount >= renderWindows.size())
			continue;

		renderWindows[renderWindowCount++] = midi::MidiPunchWindow{ start, end };
	}

	std::array<midi::MidiEvent, midi::MidiLoop::DefaultCapacity> rebasedSourceEvents{};
	const auto rebasedSourceCount = _BuildRebasedMidiOverdubSourceEvents(state,
		rebasedSourceEvents.data(),
		rebasedSourceEvents.size());

	midi::MidiOverdubRenderParams renderParams;
	renderParams.SourceEvents = rebasedSourceEvents.data();
	renderParams.SourceEventCount = rebasedSourceCount;
	renderParams.SourceLoopLengthSamps = state.SourceLoopLengthSamps;
	renderParams.TargetLoopLengthSamps = targetLoopLength;
	renderParams.PunchWindows = (renderWindowCount > 0u) ? renderWindows.data() : nullptr;
	renderParams.PunchWindowCount = renderWindowCount;

	auto mergedCount = BuildMidiOverdubBaseEvents(renderParams,
		_midiOverdubSession.BuildScratch.data(),
		_midiOverdubSession.BuildScratch.size());
	mergedCount = _PruneSharedPunchStartTransitions(loopIndex,
		localWindows,
		localWindowCount,
		targetLoopLength,
		_midiOverdubSession.BuildScratch.data(),
		mergedCount);

	for (std::size_t i = 0u; i < mergedCount && i < _midiOverdubSession.MergeScratch.size(); ++i)
		_midiOverdubSession.MergeScratch[i] = _midiOverdubSession.BuildScratch[i];

	for (std::size_t liveIndex = 0u; liveIndex < state.LiveEventCount; ++liveIndex)
	{
		if (mergedCount >= _midiOverdubSession.MergeScratch.size())
			break;

		auto event = state.LiveEvents[liveIndex];
		if (event.sampleOffset >= targetLoopLength)
		{
			if (event.IsNoteOff())
				event.sampleOffset = targetLoopLength - 1u;
			else
				continue;
		}

		_midiOverdubSession.MergeScratch[mergedCount++] = event;
	}

	midi::MidiNote::SortMidiEvents(_midiOverdubSession.MergeScratch.data(), mergedCount);

	if (_loggingConfig.Ui == "verbose")
	{
		std::uint32_t sourceBefore = 0u;
		std::uint32_t sourceAfter = 0u;
		bool haveSourceExample = false;
		for (std::size_t i = 0u; i < state.SourceEventCount; ++i)
		{
			const auto& event = state.SourceEvents[i];
			if (event.sampleOffset >= state.SourceLoopLengthSamps)
				continue;

			sourceBefore = event.sampleOffset;
			sourceAfter = _NormalizeMidiLoopOffset(
				event.sampleOffset + state.SourceLoopLengthSamps - _NormalizeMidiLoopOffset(state.SourceStartSample, state.SourceLoopLengthSamps),
				state.SourceLoopLengthSamps);
			haveSourceExample = true;
			break;
		}

		std::cout << "MIDI overdub merge: take=" << _id
			<< " loopIndex=" << loopIndex
			<< " sourceStart=" << _NormalizeMidiLoopOffset(state.SourceStartSample, state.SourceLoopLengthSamps)
			<< " sourceEvents=" << state.SourceEventCount
			<< " rebasedSourceEvents=" << rebasedSourceCount
			<< " liveEvents=" << state.LiveEventCount
			<< " merged=" << mergedCount;

		if (haveSourceExample)
			std::cout << " sourceSample=" << sourceBefore << "->" << sourceAfter;

		if (state.LiveEventCount > 0u)
			std::cout << " liveSample=" << state.LiveEvents[0].sampleOffset;

		std::cout << '\n';
	}

	return mergedCount;
}

void LoopTake::_RefreshMidiOverdubPreview(std::uint32_t displayLength) noexcept
{
	if (!_midiOverdubSession.Active)
		return;

	for (std::size_t loopIndex = 0u; loopIndex < _midiLoops.size(); ++loopIndex)
	{
		auto midiLoop = _midiLoops[loopIndex];
		if (!midiLoop)
			continue;

		midiLoop->StartRecord();
		const auto mergedCount = _BuildMidiOverdubMergedEvents(loopIndex, displayLength, true);
		for (std::size_t eventIndex = 0u; eventIndex < mergedCount; ++eventIndex)
			midiLoop->AppendEventForBuild(_midiOverdubSession.MergeScratch[eventIndex]);
	}
}

void LoopTake::_OpenMidiPunchWindow(std::uint32_t punchSample) noexcept
{
	if (!_midiOverdubSession.Active)
		return;

	const auto invalidSample = (std::numeric_limits<std::uint32_t>::max)();
	for (std::size_t loopIndex = 0u; loopIndex < _midiOverdubSession.Loops.size(); ++loopIndex)
	{
		auto& state = _midiOverdubSession.Loops[loopIndex];
		if (state.ActivePunchStart != invalidSample)
			continue;

		const auto sourceSnapshot = _SnapshotSourceMidiAtSample(loopIndex, punchSample);
		const auto liveSnapshot = _SnapshotLiveMidiState(loopIndex);

		if (state.PunchWindowCount < state.PunchWindows.size())
		{
			state.PunchWindows[state.PunchWindowCount] = midi::MidiPunchWindow{ punchSample, punchSample };
			state.SharedHeldAtPunchStart[state.PunchWindowCount].Held = sourceSnapshot.Held & liveSnapshot.Held;
			state.PunchWindowCount++;
		}

		state.ActivePunchStart = punchSample;
		state.ActivePunchLiveEventStart = state.LiveEventCount;

		for (std::size_t slot = 0u; slot < state.LiveHeld.Velocity.size(); ++slot)
		{
			const auto velocity = state.LiveHeld.Velocity[slot];
			if (velocity == 0u || sourceSnapshot.Held.test(slot))
				continue;

			const auto channel = static_cast<std::uint8_t>((slot >> 7) & midi::MidiEvent::ChannelMask);
			const auto note = static_cast<std::uint8_t>(slot & 0x7Fu);
			_AppendMidiOverdubLiveEvent(loopIndex, midi::MidiEvent::MakeNoteOn(punchSample, channel, note, velocity));
		}
	}
}

void LoopTake::_CloseMidiPunchWindow(std::uint32_t punchSample, bool synthNoteOffs) noexcept
{
	if (!_midiOverdubSession.Active)
		return;

	const auto invalidSample = (std::numeric_limits<std::uint32_t>::max)();
	for (std::size_t loopIndex = 0u; loopIndex < _midiOverdubSession.Loops.size(); ++loopIndex)
	{
		auto& state = _midiOverdubSession.Loops[loopIndex];
		if (state.ActivePunchStart == invalidSample)
			continue;

		if (state.PunchWindowCount > 0u)
		{
			auto& window = state.PunchWindows[state.PunchWindowCount - 1u];
			window.EndSample = (punchSample > window.StartSample) ? punchSample : window.StartSample;

			if (window.EndSample <= window.StartSample)
			{
				state.LiveEventCount = state.ActivePunchLiveEventStart;
				state.ActivePunchStart = invalidSample;
				continue;
			}
		}

		state.ActivePunchStart = invalidSample;

		if (!synthNoteOffs)
			continue;

		for (std::size_t slot = 0u; slot < state.LiveHeld.Velocity.size(); ++slot)
		{
			if (state.LiveHeld.Velocity[slot] == 0u)
				continue;

			const auto channel = static_cast<std::uint8_t>((slot >> 7) & midi::MidiEvent::ChannelMask);
			const auto note = static_cast<std::uint8_t>(slot & 0x7Fu);
			_AppendMidiOverdubLiveEvent(loopIndex, midi::MidiEvent::MakeNoteOff(punchSample, channel, note));
		}
	}
}

bool LoopTake::_AppendMidiOverdubLiveEvent(std::size_t loopIndex, const midi::MidiEvent& ev) noexcept
{
	if (!_midiOverdubSession.Active || loopIndex >= _midiOverdubSession.Loops.size())
		return false;

	auto& state = _midiOverdubSession.Loops[loopIndex];
	if (state.LiveEventCount >= state.LiveEvents.size())
	{
		state.LiveDropped++;
		return false;
	}

	state.LiveEvents[state.LiveEventCount++] = ev;
	return true;
}

void LoopTake::_FinalizeMidiOverdubLoop(std::size_t loopIndex, std::uint32_t targetLoopLength)
{
	if (!_midiOverdubSession.Active || loopIndex >= _midiOverdubSession.Loops.size() || loopIndex >= _midiLoops.size())
		return;

	auto midiLoop = _midiLoops[loopIndex];
	if (!midiLoop)
		return;

	const auto mergedCount = _BuildMidiOverdubMergedEvents(loopIndex, targetLoopLength, false);
	if (_triggerCaptureConfigured)
    {
        midiLoop->StartRecord();
        for (std::size_t e = 0u; e < mergedCount; ++e) midiLoop->AppendEventForBuild(_midiOverdubSession.MergeScratch[e]);
        midiLoop->NormalizeTriggerCapture(targetLoopLength, _midiCaptureRateMapped
			? static_cast<std::int64_t>(std::llround(_captureMidiRateOrigin.Difference(_captureRateOrigin)))
			: _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps);
        midiLoop->EndRecord(targetLoopLength, _midiRecordStartSample.value_or(0u));
    }
    else
        midiLoop->ReplaceRecordedEvents(_midiOverdubSession.MergeScratch.data(), mergedCount, targetLoopLength);
	midiLoop->QueueModelUpdateFromEvents(targetLoopLength, true);
}

void LoopTake::_ApplyMidiQuantisationGesture(midi::MidiQuantisationGesture gesture,
	midi::MidiQuantisationFraction fraction,
	const char* source) noexcept
{
	const auto previous = MidiQuantisation();
	auto resolvedGrain = ResolvedMidiQuantisation().GrainSamps;
	if (0u == resolvedGrain)
		resolvedGrain = midi::MidiQuantisation::ResolveGestureGrain(_MidiQuantisationGrainCandidates());

	const auto updated = midi::MidiQuantisation::ApplyGesture(previous,
		gesture,
		fraction,
		resolvedGrain);

	if (_loggingConfig.Ui == "verbose" && previous.Fraction != updated.Fraction)
		_LogMidiQuantisationFractionChange(previous.Fraction, updated.Fraction, source);

	SetMidiQuantisationFromUserEdit(updated);
}

void LoopTake::_LogMidiQuantisationFractionChange(midi::MidiQuantisationFraction previous,
	midi::MidiQuantisationFraction updated,
	const char* source) const
{
	std::cout << "MIDI quantisation fraction: take=" << _id
		<< " source=" << source
		<< " " << midi::MidiQuantisation::FractionLabel(previous)
		<< " -> " << midi::MidiQuantisation::FractionLabel(updated) << '\n';
}

void LoopTake::_RemoveMidiModelChildren()
{
	for (auto& midiLoop : _midiLoops)
	{
		if (!midiLoop)
			continue;

		auto midiModel = midiLoop->Model();
		if (!midiModel)
			continue;

		midiModel->SetParent(nullptr);
		auto child = std::find(_children.begin(), _children.end(), midiModel);
		if (_children.end() != child)
			_children.erase(child);
	}

	for (auto i = 0u; i < _children.size(); i++)
		_children[i]->SetIndex(i);
}

void LoopTake::_WireVuSliders()
{
	if (!_guiRack || !_masterMixer)
		return;

	auto masterSlider = _guiRack->GetMasterSlider();
	if (masterSlider)
		// This meters the take's audio output after its master gain. MIDI-only
		// takes scale note velocity; their shared instrument audio belongs to Station.
		masterSlider->SetMixer(_masterMixer);

	for (auto i = 0u; i < _guiRack->NumInputChannels(); i++)
	{
		auto slider = _guiRack->GetChannelSlider(i);
		if (slider)
			// Channel controls change Loop gain in OnAction, before the take bus.
			slider->SetMixer(i < _loops.size() && _loops[i] ? _loops[i]->Mixer() : nullptr);
	}
}

void LoopTake::_ResizeVstScratch(unsigned int channelCount)
{
	_vstBlockScratch.resize(static_cast<size_t>(channelCount) * constants::MaxBlockSize);
	_vstBlockPtrs.resize(channelCount);
	for (unsigned int i = 0; i < channelCount; i++)
		_vstBlockPtrs[i] = _vstBlockScratch.data() + (static_cast<size_t>(i) * constants::MaxBlockSize);
}

bool LoopTake::ReconfigureVstFormat(float sampleRate, unsigned int blockSize)
{
	const auto chain = _vstChain.load();
	if (chain && !chain->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	if (_backVstChain && _backVstChain != chain && !_backVstChain->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	for (const auto& rack : _midiStreamRacks)
		if (rack.Chain && !rack.Chain->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	for (const auto& loop : _loops)
		if (loop && !loop->ReconfigureVstFormat(sampleRate, blockSize)) return false;
	for (const auto& loop : _backLoops)
		if (loop && !loop->ReconfigureVstFormat(sampleRate, blockSize)) return false;
	return true;
}

void LoopTake::SetSampleRate(float sampleRate, std::optional<unsigned int> midiSeamMergeWindowMs)
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	if (midiSeamMergeWindowMs)
		_midiSeamMergeWindowMs = *midiSeamMergeWindowMs;
	// Only the stopped-callback format transition may mutate audio-loop rate state.
	if (_sampleRate != sampleRate)
	{
		_sampleRate = sampleRate;
		// Material sample counts are retained by the existing format transition;
		// retain recording geometry in the same units and discard only active follow.
		_recordingPhaseMap = {};
		_audioTimingGeneration = 0u;
		for (auto& loop : _loops)
			loop->SetSampleRate(sampleRate);
		for (auto& loop : _backLoops)
			loop->SetSampleRate(sampleRate);
	}
	for (auto& midiLoop : _midiLoops)
		if (midiLoop) midiLoop->SetSampleRate(sampleRate, _midiSeamMergeWindowMs);
}

void LoopTake::SetParentVisualScale(float scale) noexcept
{
	_parentVisualScale = std::max(0.0f, scale);
	for (auto& loop : _loops)
	{
		if (loop)
			loop->SetMasterVisualScale(_parentVisualScale);
	}
}

void LoopTake::ForceUnloadAllVstPlugins()
{
	auto chain = _vstChain.exchange(nullptr, std::memory_order_acq_rel);
	_DrainVstChain(std::move(chain));
	_DrainVstChain(std::move(_backVstChain));
	for (auto& rack : _midiStreamRacks) _DrainVstChain(std::move(rack.Chain));
	_midiStreamRacks.clear();
	_flipVstChain.store(false, std::memory_order_release);
	_pendingVstLoads.clear();
	_pendingVstUnloads.clear();
	{
		std::lock_guard<std::mutex> lock(_vstPathsMutex);
		_vstPluginPaths.clear();
		_vstSavedEntries.clear();
		_vstJobsPending.store(0u, std::memory_order_release);
	}
	for (auto& loop : _loops)
	{
		if (loop)
			loop->ForceUnloadAllVstPlugins();
	}
	for (auto& loop : _backLoops)
	{
		if (loop)
			loop->ForceUnloadAllVstPlugins();
	}
}

std::string LoopTake::LoadVstPlugin(std::wstring path,
	std::vector<std::uint8_t> initialState)
{
	{
		std::lock_guard<std::mutex> lock(_vstPathsMutex);
		if (_vstSavedEntries.size() + _vstJobsPending.load(std::memory_order_acquire) >= 32u) return {};
	}
	JobAction job;
	job.JobActionType = JobAction::JOB_LOADVST;
	job.VstPath = std::move(path);
	job.VstInitialState = std::move(initialState);
	job.VstIdentity = utils::GetGuid();
	_pendingVstLoads.push_back(std::move(job));
	_vstJobsPending.fetch_add(1u, std::memory_order_release);
	++_rackRevision;
	_changesMade = true;
	return _pendingVstLoads.back().VstIdentity;
}

vst::VstRackSlot LoopTake::GetVstRackSlot() const
{
	vst::VstRackSlot slot;
	std::lock_guard<std::mutex> lock(_vstPathsMutex);
	slot.Pending = _vstJobsPending.load(std::memory_order_acquire) != 0u
		|| _flipVstChain.load(std::memory_order_acquire);
	if (_vstSavedEntries.empty()) return slot;
	const auto& entry = _vstSavedEntries.front();
	slot.Path = utils::DecodeUtf8(entry.Path);
	slot.Identity = entry.Id;
	const auto chain = _vstChain.load(std::memory_order_acquire);
	slot.Plugin = chain ? chain->GetPlugin(0u) : nullptr;
	slot.Failed = !slot.Plugin;
	return slot;
}

bool LoopTake::LoadManagedVstPlugin(std::wstring path, const std::string& identity)
{
	auto slots = GetVstRackSlots();
	const auto found = identity.empty() ? slots.begin() : std::find_if(slots.begin(), slots.end(), [&](const auto& slot) { return slot.Identity == identity; });
	if (path.empty() || (!identity.empty() && found == slots.end())) return false;
	if (found != slots.end() && (found->Pending || found->Plugin)) return false;
	if (LoadVstPlugin(std::move(path)).empty()) return false;
	_pendingVstLoads.back().VstManaged = found != slots.end();
	if (found != slots.end() && !identity.empty()) _pendingVstLoads.back().VstIdentity = found->Identity;
	return true;
}

bool LoopTake::UnloadManagedVstPlugin(const std::string& identity)
{
	const auto slot = GetVstRackSlot();
	if (slot.Pending || identity.empty() || slot.Identity != identity) return false;
	UnloadVstPlugin(0u);
	return true;
}

bool LoopTake::LoadVstPluginSynchronously(const std::wstring& path,
	const std::vector<std::uint8_t>& initialState,
	bool bypass, const std::string& stateId, bool audioEnabled, bool midiEnabled)
{
	// This is only valid while startup owns the take and before it is published
	// to an audio snapshot.
	auto plugin = vst::MakePluginForPath(path);
	auto hostChannels = NumInputChannels(Audible::AUDIOSOURCE_LOOPS);
	if (hostChannels == 0u)
		hostChannels = std::max(2u, NumBusChannels());
	const bool loaded = plugin->PreInit(path)
		&& plugin->Load(path, _sampleRate, _lastBufSize, hostChannels, vst::HostedLayoutMode::Exact);

	plugin->SetStateId(stateId);
	if (loaded && !initialState.empty())
		plugin->SetState(initialState);
	plugin->SetBypassed(bypass);
	plugin->SetAudioEnabled(audioEnabled);
	plugin->SetMidiEnabled(midiEnabled);
	const auto identity = plugin->StateId();
	if (!loaded) { vst::QueueForUiThreadDestroy(std::move(plugin)); plugin.reset(); }

	auto chain = _vstChain.load(std::memory_order_acquire);
	auto replacement = std::make_shared<vst::VstChain>();
	if (chain)
	{
		for (std::size_t index = 0u; index < chain->NumPlugins(); ++index)
			replacement->AddSlot(chain->GetPlugin(index));
	}
	replacement->AddSlot(std::move(plugin));
	_vstChain.store(std::move(replacement), std::memory_order_release);
	// Startup still exclusively owns this take.
	_vstPluginPaths.push_back(path);
	io::JamFile::VstEntry saved;
	saved.Path = utils::EncodeUtf8(path);
	saved.Id = identity;
	saved.Bypass = bypass;
	saved.AudioEnabled = audioEnabled;
	saved.MidiEnabled = midiEnabled;
	saved.State = io::JamFile::VstEntry::EncodeState(initialState);
	_vstSavedEntries.push_back(std::move(saved));
	++_rackRevision;
	return loaded;
}

void LoopTake::UnloadVstPlugin(size_t index)
{
	JobAction job;
	job.JobActionType = JobAction::JOB_UNLOADVST;
	job.VstRequestId = utils::GetGuid();
	job.VstIndex = index;
	{
		std::lock_guard<std::mutex> lock(_vstPathsMutex);
		if (index < _vstSavedEntries.size()) job.VstIdentity = _vstSavedEntries[index].Id;
	}
	_pendingVstUnloads.push_back(std::move(job));
	_vstJobsPending.fetch_add(1u, std::memory_order_release);
	++_rackRevision;
	_changesMade = true;
}

void LoopTake::SetAutomationTopologyChangedCallback(std::function<void()> changed)
{
	_automationTopologyChanged = std::move(changed);
	for (const auto& loop : _loops) if (loop) loop->SetAutomationTopologyChangedCallback(_automationTopologyChanged);
	for (const auto& loop : _backLoops) if (loop) loop->SetAutomationTopologyChangedCallback(_automationTopologyChanged);
}

std::shared_ptr<vst::IVstPlugin> LoopTake::GetVstPlugin(size_t index) const
{
	auto chain = _vstChain.load(std::memory_order_acquire);
	if (!chain)
		return nullptr;

	return chain->GetPlugin(index);
}

std::vector<io::JamFile::VstEntry> LoopTake::VstEntries(const vst::SavedStateLookup* savedState) const
{
	std::vector<io::JamFile::VstEntry> entries;

	auto chain = _vstChain.load(std::memory_order_acquire);
	std::vector<std::wstring> paths;
	std::vector<io::JamFile::VstEntry> savedEntries;
	{
		std::lock_guard<std::mutex> lock(_vstPathsMutex);
		paths = _vstPluginPaths;
		savedEntries = _vstSavedEntries;
		chain = _flipVstChain.load(std::memory_order_acquire) ? _backVstChain : _vstChain.load(std::memory_order_acquire);
	}
	// Plugin state calls may pump native messages and reenter this owner.
	entries.reserve(paths.size());

	for (size_t i = 0; i < paths.size(); ++i)
	{
		io::JamFile::VstEntry entry = savedEntries[i];

		if (chain && i < chain->NumPlugins())
		{
			auto plugin = chain->GetPlugin(i);
			if (plugin)
			{
				entry.Id = plugin->StateId();
				entry.Bypass = plugin->IsBypassed();
				entry.AudioEnabled = plugin->AudioEnabled();
				entry.MidiEnabled = plugin->MidiEnabled();
				auto blob = savedState ? (*savedState)(*plugin) : plugin->GetState();
				if (!blob.empty())
					entry.State = io::JamFile::VstEntry::EncodeState(blob);
			}
		}

		entries.push_back(std::move(entry));
	}

	return entries;
}

bool LoopTake::TryGroupVstEntries(std::vector<io::JamFile::VstEntry>& output) const
{
	auto chain = _vstChain.load(std::memory_order_acquire);
	std::vector<std::wstring> paths;
	std::vector<io::JamFile::VstEntry> savedEntries;
	{
		std::lock_guard<std::mutex> lock(_vstPathsMutex);
		paths = _vstPluginPaths;
		savedEntries = _vstSavedEntries;
		chain = _flipVstChain.load(std::memory_order_acquire) ? _backVstChain : _vstChain.load(std::memory_order_acquire);
	}
	// Plugin state calls may pump native messages and reenter this owner.
	std::vector<io::JamFile::VstEntry> entries;
	if (chain)
	{
		if (chain->NumPlugins() != paths.size()) return false;
		entries.reserve(chain->NumPlugins());
		for (size_t i = 0; i < chain->NumPlugins(); ++i)
		{
			auto plugin = chain->GetPlugin(i);
			if (!plugin) { entries.push_back(savedEntries[i]); continue; }
			std::vector<std::uint8_t> blob;
			if (!plugin->TryCaptureLiveState(blob)) return false;
			io::JamFile::VstEntry entry;
			entry.Id = plugin->StateId();
			entry.Path = utils::EncodeUtf8(paths[i]);
			entry.Bypass = plugin->IsBypassed();
			entry.AudioEnabled = plugin->AudioEnabled();
			entry.MidiEnabled = plugin->MidiEnabled();
			entry.State = io::JamFile::VstEntry::EncodeState(blob);
			entries.push_back(std::move(entry));
		}
	}
	output = std::move(entries);
	return true;
}

bool LoopTake::TryRestoreGroupVstEntry(const io::JamFile::VstEntry& entry)
{
	auto chain = _vstChain.load(std::memory_order_acquire);
	if (!chain || entry.Id.empty()) return true;
	for (size_t i = 0; i < chain->NumPlugins(); ++i)
	{
		auto plugin = chain->GetPlugin(i);
		if (!plugin || plugin->StateId() != entry.Id) continue;
		const auto blob = entry.DecodeState();
		if (!entry.State.empty() && blob.empty()) return true;
		if (!plugin->TryRestoreLiveState(blob)) return false;
		plugin->SetBypassed(entry.Bypass);
		plugin->SetAudioEnabled(entry.AudioEnabled);
		plugin->SetMidiEnabled(entry.MidiEnabled);
		return true;
	}
	return true; // Deleted plugins never match a replacement's position.
}

LoopTake::Presentation LoopTake::GetPresentation() const noexcept
{
	const auto value = _presentation.load(std::memory_order_acquire);
	return { static_cast<PresentationMode>(value & 7u), value >> 3u };
}
void LoopTake::SetPresentation(PresentationMode mode, std::uint64_t serial) noexcept
{
	_presentation.store((serial << 3u) | static_cast<std::uint64_t>(mode), std::memory_order_release);
	_PublishCameraCapture();
}
void LoopTake::_SetPresentationMode(PresentationMode mode) noexcept
{
	// All presentation writers are job/UI owners serialized by Scene::_sceneMutex.
	const auto value = _presentation.load(std::memory_order_acquire);
	_presentation.store((value & ~std::uint64_t{7u}) | static_cast<std::uint64_t>(mode),
		std::memory_order_release);
	_PublishCameraCapture();
}
void LoopTake::PublishCameraLayerStart()
{
	_PublishCameraCapture(true);
}

void LoopTake::_PublishCameraCapture(bool newLayer)
{
	const auto publisher = _cameraRecordingPublisher.lock();
	if (!publisher) return;
	const auto audioRevision = _cameraAudioPunchRevision.load(std::memory_order_acquire);
	if ((audioRevision & 1u) != 0u) return;
	using Mode = CameraRecordingObservation::Mode;
	Mode mode = Mode::Inactive;
	switch (GetPresentation().Mode)
	{
	case PresentationMode::Record: mode = Mode::Record; break;
	case PresentationMode::Overdub: mode = Mode::Overdub; break;
	case PresentationMode::Punch: mode = Mode::Punch; break;
	case PresentationMode::Tail: mode = Mode::Tail; break;
	case PresentationMode::Inactive: break;
	}
	const auto take = std::static_pointer_cast<LoopTake>(ActionReceiver::shared_from_this());
	const bool punched = _isPunchInActive.load(std::memory_order_acquire)
		|| _isMidiPunchInActive.load(std::memory_order_acquire);
	if (punched) mode = Mode::Punch;
	const bool active = IsArmed() || punched;
	if (audioRevision != _cameraAudioPunchRevision.load(std::memory_order_acquire)) return;
	_cameraLayerStartOrder = publisher->Observe(take, mode, active, utils::Timer::GetTime(), newLayer,
		_cameraRecordingGeneration, _cameraLayerStartOrder,
		audioRevision != _cameraObservedAudioPunchRevision);
	_cameraObservedAudioPunchRevision = audioRevision;
}

void LoopTake::_InvalidateRecordingCompletion() noexcept
{
	_captureGeneration.fetch_add(1u, std::memory_order_acq_rel);
	_pendingCompletionGeneration.store(0u, std::memory_order_release);
}
void LoopTake::_PublishRecordingCompletion(std::uint64_t generation) noexcept
{
	if (generation != _captureGeneration.load(std::memory_order_acquire))
		return;
	const auto state = _state.load(std::memory_order_acquire);
	if (state != STATE_PLAYINGRECORDING && state != STATE_OVERDUBBINGRECORDING)
		return;
	auto previous = _completionPublishedGeneration.load(std::memory_order_relaxed);
	if (previous == generation || !_completionPublishedGeneration.compare_exchange_strong(
		previous, generation, std::memory_order_acq_rel))
		return;
	_pendingCompletionGeneration.store(generation, std::memory_order_release);
	_changesMade.store(true, std::memory_order_release);
}

std::vector<vst::VstRackSlot> LoopTake::GetVstRackSlots(std::size_t offset) const
{
	std::lock_guard<std::mutex> lock(_vstPathsMutex);
	const auto chain = _flipVstChain.load(std::memory_order_acquire) ? _backVstChain : _vstChain.load(std::memory_order_acquire);
	std::vector<vst::VstRackSlot> result;
	for (auto i = std::min(offset, _vstSavedEntries.size()); i < _vstSavedEntries.size() && result.size() < 32u; ++i)
	{
		vst::VstRackSlot slot;
		slot.Identity = _vstSavedEntries[i].Id;
		slot.Path = utils::DecodeUtf8(_vstSavedEntries[i].Path);
		slot.Plugin = chain ? chain->GetPlugin(i) : nullptr;
		slot.Pending = _vstJobsPending.load(std::memory_order_acquire) != 0u || _flipVstChain.load(std::memory_order_acquire);
		slot.Failed = !slot.Plugin && !slot.Pending;
		result.push_back(std::move(slot));
	}
	return result;
}

bool LoopTake::MoveVstSlot(const vst::RackMove& move)
{
	std::lock_guard<std::mutex> lock(_vstPathsMutex);
	if (_vstJobsPending.load(std::memory_order_acquire) != 0u
		|| !move.Valid(vst::RackMove::Scope::Take, Id(), RackRevision(), _vstSavedEntries)) return false;
	const auto chain = _flipVstChain.load(std::memory_order_acquire) ? _backVstChain : _vstChain.load(std::memory_order_acquire);
	auto replacement = move.Stage(chain, _vstSavedEntries, _vstPluginPaths);
	if (!replacement) return false;
	_backVstChain = std::move(replacement);
	++_rackRevision;
	_flipVstChain.store(true, std::memory_order_release);
	_changesMade = true;
	return true;
}

bool engine::LoopTake::HasCompletedTimingMaterial() const
{
    const auto state=TakeState();
    return (state==STATE_PLAYING || (state==STATE_INACTIVE && _restoredCompletedMaterial)) &&
        !IsCaptureCancelled() && !HasPendingTriggerCapture() && TimingMaterialForRestore().second>0ul;
}

std::pair<std::shared_ptr<engine::Loop>,unsigned long> engine::LoopTake::TimingMaterialForRestore() const
{
    std::shared_ptr<Loop> representative;
    auto length=_midiVisualLoopLength.load(std::memory_order_relaxed);
    for(const auto& loop:_backLoops) if(loop && loop->CanUseAsTimingReference())
    {
        if(!representative) representative=loop;
        length=std::max(length,loop->LoopLength());
    }
    return {representative,length};
}

std::shared_ptr<engine::Loop> engine::LoopTake::FindStagedAudioLoopById(const std::string& id) const
{
    std::shared_ptr<Loop> found;
    for(const auto& loop:_backLoops) if(loop && loop->Id()==id)
    {
        if(found) return nullptr; // Scoped imported references must be unambiguous.
        found=loop;
    }
    return found;
}

bool LoopTake::InstallCapturedRack(const io::JamFile::MidiStreamRack& rack, unsigned int channel,
	std::string streamId, const std::shared_ptr<vst::VstChain>& chain, const std::function<bool()>& publish)
{
	if (channel >= 16u || streamId.empty() || !rack.Valid() || !chain || chain->NumPlugins() != rack.Entries.size()) return false;
	std::lock_guard lock(_vstPathsMutex);
	if (!_vstSavedEntries.empty() || _vstJobsPending.load(std::memory_order_acquire) || _vstChain.load()) return false;
	auto savedChannels = _allowedMidiChannels;
	auto savedRoutes = _midiChannelRoutes;
	const auto savedMask = _allowedMidiChannelMask;
	std::vector<std::wstring> paths;
	for (const auto& entry : rack.Entries) paths.push_back(utils::DecodeUtf8(entry.Path));
	_vstSavedEntries = rack.Entries;
	_vstPluginPaths = std::move(paths);
	_allowedMidiChannels = {static_cast<int>(channel + 1u)};
	_allowedMidiChannelMask = static_cast<std::uint16_t>(1u << channel);
	_midiChannelRoutes = {};
	_midiChannelRoutes[channel].PluginIds = {rack.IngressPluginId};
	std::swap(_capturedMidiStreamId, streamId);
	_vstChain.store(chain, std::memory_order_release);
	if (publish())
	{
		++_rackRevision;
		_changesMade = true;
		return true;
	}
	_vstChain.store(nullptr, std::memory_order_release);
	_vstSavedEntries.clear();
	_vstPluginPaths.clear();
	_allowedMidiChannels = std::move(savedChannels);
	_allowedMidiChannelMask = savedMask;
	_midiChannelRoutes = std::move(savedRoutes);
	_capturedMidiStreamId = std::move(streamId);
	return false;
}

void LoopTake::ReleaseReturnedRack(const std::shared_ptr<vst::VstChain>& chain)
{
	std::lock_guard lock(_vstPathsMutex);
	if (_vstChain.load() == chain) _vstChain.store(nullptr, std::memory_order_release);
	if (_backVstChain == chain) _backVstChain.reset();
}

void LoopTake::SetAllowedMidiChannels(const std::vector<int>& channels)
{
	std::vector<int> filtered;
	std::uint16_t mask = 0u;
	for (auto channel : channels)
		if (channel >= 1 && channel <= 16 && !(mask & (1u << (channel - 1))))
		{
			mask |= static_cast<std::uint16_t>(1u << (channel - 1));
			filtered.push_back(channel);
		}
	const auto removed = static_cast<std::uint16_t>(_allowedMidiChannelMask & ~mask);
	for (auto channel = 0u; channel < 16u; ++channel)
		if (removed & (1u << channel)) _midiChannelRoutes[channel] = {};
	_allowedMidiChannels = std::move(filtered);
	_allowedMidiChannelMask = mask;
	++_rackRevision;
	_changesMade = true;
	if (_automationTopologyChanged) _automationTopologyChanged();
}

bool LoopTake::SetMidiChannelRoutes(std::array<midi::MidiChannelRoute,16> routes, std::uint64_t revision)
{
	if (revision != RackRevision()) return false;
	std::string diagnostic;
	auto allowed = vst::RackState::ValidateChannelRoutes(routes, _midiChannelRoutes,
		GetVstRackSlots(), _allowedMidiChannels, diagnostic);
	if (!allowed) return false;
	SetAllowedMidiChannels(*allowed);
	_midiChannelRoutes = std::move(routes);
	if (_automationTopologyChanged) _automationTopologyChanged();
	return true;
}

bool LoopTake::RestoreMidiRouting(const std::vector<int>& channels, std::array<midi::MidiChannelRoute,16> routes)
{
	if (!io::JamFile::ValidSavedRouting(_vstSavedEntries, routes)) return false;
	SetAllowedMidiChannels(channels);
	_midiChannelRoutes = std::move(routes);
	if (_automationTopologyChanged) _automationTopologyChanged();
	return true;
}

std::shared_ptr<const LoopTake::RenderState> LoopTake::PrepareRenderState(std::span<const RackOutputDelay> outputDelays) const
{
	auto state = std::make_shared<RenderState>();
	state->Audio = _AudioStateSnapshot();
	state->Chain = _vstChain.load();
	const auto delayFor = [&](const auto& chain) -> const RackOutputDelay* {
		const auto delay = std::ranges::find(outputDelays, chain, &RackOutputDelay::Chain);
		return delay != outputDelays.end() ? &*delay : nullptr;
	};
	const auto outputPath = [](const RackOutputDelay* delay) {
		return delay ? static_cast<unsigned int>(std::max(delay->Chain->GetLatencySamples(),
			delay->Chain->GetLatencySamplesFrom(delay->IngressIndex))) : 0u;
	};
	const auto takeDelay = delayFor(state->Chain);
	if (takeDelay)
	{
		state->OutputDelay = takeDelay->Compensation;
		state->OutputPathLatencySamps = outputPath(takeDelay);
	}
	const auto takeDryPath = static_cast<unsigned int>(state->Chain ? state->Chain->GetLatencySamples() : 0);
	const auto includeChildPath = [&](const vst::VstChain& chain) {
		for (auto index = std::size_t{0u}; index < chain.NumPlugins(); ++index)
			state->OutputPathLatencySamps = std::max(state->OutputPathLatencySamps,
				takeDryPath + static_cast<unsigned int>(chain.GetLatencySamplesFrom(index)));
	};
	if (state->Audio)
		for (const auto& loop : state->Audio->Loops)
		{
			state->LoopChains.push_back(loop ? loop->PreparedVstChain() : nullptr);
			const auto leafDelay = delayFor(state->LoopChains.back());
			state->LoopOutputDelays.push_back(leafDelay ? leafDelay->Compensation : nullptr);
			state->LoopOutputPathLatencySamps.push_back(outputPath(leafDelay));
			if (takeDelay && state->LoopChains.back()) includeChildPath(*state->LoopChains.back());
		}
	state->MidiSources = GetMidiLoopSnapshot();
	if (state->Audio)
		for (const auto& rack : _midiStreamRacks)
		{
			if (!rack.Chain || std::find(state->MidiSources.begin(), state->MidiSources.end(), rack.Stream) == state->MidiSources.end())
				continue;
			auto& lane = state->MidiStreamLanes.emplace_back();
			lane.Stream = rack.Stream;
			lane.Chain = rack.Chain;
			if (const auto delay = delayFor(rack.Chain)) lane.OutputDelay = delay->Compensation;
			if (takeDelay) includeChildPath(*rack.Chain);
			lane.Channel = rack.Channel;
			lane.IngressPluginId = rack.Configuration.IngressPluginId;
			auto width = state->Audio->VstBlockPtrs.size();
			for (std::size_t index = 0u; index < rack.Chain->NumPlugins(); ++index)
				if (const auto plugin = rack.Chain->GetPlugin(index))
					width = std::max(width, static_cast<std::size_t>(plugin->HostedChannelCount()));
			lane.Samples.resize(width * constants::MaxBlockSize);
			lane.InstrumentSamples.resize(width * constants::MaxBlockSize);
			for (std::size_t channel = 0u; channel < width; ++channel)
			{
				const auto offset = channel * constants::MaxBlockSize;
				lane.Channels.push_back(lane.Samples.data() + offset);
				lane.InstrumentChannels.push_back(lane.InstrumentSamples.data() + offset);
			}
		}
	return state;
}
