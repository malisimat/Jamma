#include "LoopTake.h"
#include "../io/FreezeFile.h"
#include "Station.h"
#include "RackAudioRoutes.h"
#include "../vst/RackState.h"
#include "../vst/RackFreeze.h"
#include "../vst/VstAudioBuffers.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <thread>
#include <set>

#include "../graphics/MidiModel.h"
#include "../io/NativeMidiSidecar.h"
#include "../midi/MidiNote.h"
#include "../midi/MidiBlockTiming.h"
#include "../midi/MidiIndexedOutputSink.h"
#include "../ninjam/NinjamLoopAlignment.h"
#include "../ninjam/NinjamTiming.h"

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

unsigned long engine::LoopTake::_InitialMidiPlayIndex(unsigned long loopLength,
	int midiQuantisationErrorSamps) noexcept
{
	return _NormalizeLoopIndex(static_cast<long long>(midiQuantisationErrorSamps), loopLength);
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
using actions::GuiAction;
using actions::JobAction;
using audio::StereoLink;
using audio::StereoLinks;
using audio::StereoRows;
using audio::StereoLayout;
using audio::AudioMixer;
using audio::AudioMixerParams;
using audio::MergeMixBehaviourParams;
using audio::WireMixBehaviourParams;
using gui::GuiRackParams;

LoopTake::LoopTake(LoopTakeParams params,
	AudioMixerParams mixerParams) :
	Jammable(params),
	MultiAudioSink(),
	_flipLoopBuffer(false),
	_loopsNeedUpdating(false),
	_state(STATE_INACTIVE),
	_id(params.Id.empty() ? utils::GetGuid() : params.Id),
	_lastBufSize(constants::MaxBlockSize),
	_fadeSamps(params.FadeSamps),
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
	_midiSeamMergeWindowMs(params.MidiSeamMergeWindowMs),
	_sampleRate(params.SampleRate)
{
	_masterMixer = std::make_shared<AudioMixer>(mixerParams);
	_sourceRateHistoryWindow = static_cast<std::uint64_t>(params.SampleRate) * 2u + constants::MaxLoopFadeSamps + 128u;
	_sourceRateHistory.Prepare(static_cast<std::size_t>(_sourceRateHistoryWindow + 2u));
	_guiRack = std::make_shared<gui::GuiRack>(_GetRackParams(params.Size));
	_guiRack->Stereo.LinkError = [this](unsigned left) { return _LinkError(left); };
	_guiRack->Stereo.ToggleLink = [this](unsigned left) { ToggleStereoLink(left); };
	_guiRack->Stereo.CanRoute = [this](const audio::StereoRows& rows) { return _CanRoute(_stereoLinks, rows); };

	_children.push_back(_guiRack);

	_WireVuSliders();
	_PublishMidiLoopSnapshot();
	_PublishAudioState();
}

LoopTake::~LoopTake()
{
	_guiRack->Stereo = {};
	_ReleaseReplacementSourceMute();
	_vstRack.RetireChains();
	for (const auto& rack : _midiStreamRacks) vst::RackState::RetireChain(rack.Chain);
}

std::optional<io::NativeMidiSidecar::Stream> LoopTake::ReadSavedMidi(
	const io::JamFile::MidiStream& descriptor, const std::wstring& filename,
	std::stop_token stop, const std::function<void(std::size_t)>& reserveBytes)
{
	if (stop.stop_requested()) return std::nullopt;
	if (descriptor.SidecarPath.empty())
	{
		// An explicitly empty stream still owns its channel, rack and timing.
		if (!descriptor.LogicalLength || descriptor.LogicalLength > io::JamFile::MaxLoopLengthSamps
			|| descriptor.AutomationGlobalSampleOrigin > std::numeric_limits<std::uint32_t>::max())
			return std::nullopt;
		return io::NativeMidiSidecar::Stream{descriptor.LogicalLength, descriptor.AutomationGlobalSampleOrigin};
	}
	std::ifstream stream(std::filesystem::path(filename), std::ios::binary);
	std::string error;
	auto sidecar = stream ? io::NativeMidiSidecar::FromStream(stream, &error, stop, reserveBytes) : std::nullopt;
	if (stop.stop_requested()) return std::nullopt;
	if (!sidecar)
	{
		std::cout << "Load: skipped MIDI sidecar " << descriptor.SidecarPath
			<< (error.empty() ? "" : ": " + error) << std::endl;
		return std::nullopt;
	}
	if (sidecar->LogicalLength != descriptor.LogicalLength
		|| sidecar->AutomationGlobalSampleOrigin != descriptor.AutomationGlobalSampleOrigin
		|| sidecar->AutomationGlobalSampleOrigin > std::numeric_limits<std::uint32_t>::max()
		|| sidecar->LogicalLength > io::JamFile::MaxLoopLengthSamps)
	{
		std::cout << "Load: skipped inconsistent MIDI sidecar " << descriptor.SidecarPath << std::endl;
		return std::nullopt;
	}
	return sidecar;
}

std::optional<std::shared_ptr<LoopTake>> LoopTake::FromFile(LoopTakeParams takeParams,
	io::JamFile::LoopTake takeStruct, std::wstring dir, PreparedMedia* prepared,
	RestoredCounts* restored, const VstRestorer& restoreVst, std::vector<unsigned>* emittedLoopIndices)
{
	if (prepared && (prepared->Audio.size() != takeStruct.Loops.size()
		|| prepared->Midi.size() != takeStruct.MidiStreams.size()
		|| prepared->AudioRecovered.size() != prepared->Audio.size()
		|| prepared->MidiRecovered.size() != prepared->Midi.size()))
		return std::nullopt;
	if (emittedLoopIndices)
		emittedLoopIndices->assign(takeStruct.Loops.size(), (std::numeric_limits<unsigned>::max)());
	if (!io::JamFile::ValidSavedRouting(takeStruct.VstChain, takeStruct.MidiChannelRoutes)) return std::nullopt;
	for (const auto& loop : takeStruct.Loops)
		if (!io::JamFile::ValidSavedRouting(loop.VstChain, loop.MidiChannelRoutes)) return std::nullopt;

	auto mixerParams = GetMixerParams({ 100,100 }, audio::WireMixBehaviourParams());
	auto take = std::make_shared<LoopTake>(takeParams, mixerParams);
	take->SetGroupMutedAudio(takeStruct.Muted); // Restore only this owner, without child fanout.
	take->_vstRack.RestoreCapturedMidiStreamId(std::move(takeStruct.CapturedMidiStreamId));
	take->FxSend.SeedAfterDrain(takeStruct.FxSend);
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

	std::vector<double> survivingBusLevels;
	RestoredCounts counts;
	for (std::size_t index = 0u; index < takeStruct.Loops.size(); ++index)
	{
		auto loopStruct = takeStruct.Loops[index];
		if ((!prepared || prepared->Audio[index]) && !takeStruct.StereoLinks.empty() && !loopStruct.RemapLocalSlot(
			static_cast<unsigned>(index), static_cast<unsigned>(take->_backLoops.size())))
		{
			std::cout << "Load: cannot compact custom Loop wiring in take " << takeStruct.Name << std::endl;
			return std::nullopt;
		}
		auto* samples = prepared ? &prepared->Audio[index] : nullptr;
		const auto loop = samples && !*samples ? std::nullopt
			: Loop::FromFile(loopParams, loopStruct, dir, samples ? &**samples : nullptr);
		// The Loop owns its copied body now. Keep the engaged slot for saved routes.
		if (samples && *samples) std::vector<float>().swap(**samples);

		if (loop.has_value())
		{
			if (!io::JamFile::ValidSavedRouting(loopStruct.VstChain, loopStruct.MidiChannelRoutes)) return std::nullopt;
			if (io::FreezeFile::Present(loopStruct.VstChain))
			{
				auto rack = io::FreezeFile::Read(loopStruct.VstChain, loopStruct.Id, dir,
					io::FreezeFile::Routes(loopStruct.MidiChannelRoutes, loopStruct.AllowedMidiChannels), takeParams.SampleRate);
				if (!rack) return std::nullopt;
				const auto layout = rack->Freeze().Layout();
				if (layout.Bus || layout.Channels != 1u || layout.Length != loopStruct.Length) return std::nullopt;
				loop.value()->RestoreFrozen(loopStruct.VstChain, std::move(rack));
				counts.VstPlugins += loopStruct.VstChain.size();
			}
			else for (const auto& vstEntry : loopStruct.VstChain)
			{
				const auto load = [&](io::JamFile::VstEntry entry, bool retain) {
					return loop.value()->LoadVstPluginSynchronously(std::move(entry), retain);
				};
				if (!(restoreVst ? restoreVst(vstEntry, takeStruct.Name + " / " + loopStruct.Name, load)
					: load(vstEntry, true)))
				{
					std::cout << "Load: failed VST for audio loop " << loopStruct.Name << "; preserved recoverable slot." << std::endl;
				}
				else ++counts.VstPlugins;
			}

			loop.value()->RestoreMidiRouting(loopStruct.AllowedMidiChannels, loopStruct.MidiChannelRoutes);
			take->AddLoop(loop.value());
			if (emittedLoopIndices)
				(*emittedLoopIndices)[index] = static_cast<unsigned>(take->_backLoops.size() - 1u);
			if (const auto slider = take->_guiRack->GetChannelSlider(
				static_cast<unsigned int>(take->_backLoops.size() - 1u)))
			{
				slider->SetValue(loopStruct.Level, true);
			}
			if (index < takeStruct.BusLevels.size())
				survivingBusLevels.push_back(takeStruct.BusLevels[index]);
			++counts.AudioLoops;
		}
		else
		{
			if (prepared) prepared->AudioRecovered[index] = false;
			std::cout << "Load: skipped audio loop " << loopStruct.Name << std::endl;
		}
	}

	LoopTake::MidiExportState midiState;
	midiState.Quantisation = quantisation;
	midiState.QuantisationTransportStartSamps = takeStruct.MidiQuantTransportStart;
	midiState.PlayIndex = takeStruct.MidiPlayIndex;
	midiState.SourcePosition = takeStruct.MidiSourcePosition;
	midiState.LoopLengthSamps = takeStruct.MidiPlayLength;
	midiState.BaseIntervalSamps = quantisation.BaseIntervalSamps;
	midiState.BaseDivisions = quantisation.BaseDivisions;
	for (std::size_t index = 0u; index < takeStruct.MidiStreams.size(); ++index)
	{
		const auto& streamStruct = takeStruct.MidiStreams[index];
		const bool recovered = prepared && prepared->MidiRecovered[index];
		if (prepared) prepared->MidiRecovered[index] = false;
		const auto decoded = prepared ? std::nullopt : ReadSavedMidi(streamStruct,
			(std::filesystem::path(dir) / utils::DecodeUtf8(streamStruct.SidecarPath)).make_preferred().wstring());
		const auto& sidecar = prepared ? prepared->Midi[index] : decoded;
		if (!sidecar) continue;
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
		restored.Arp = streamStruct.Arp;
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
				lane.TargetPluginIndex, lane.TargetLoopIndex, lane.ParameterClass, lane.ParameterName, lane.NativeParameter};
			restoredLane.PointCount = lane.Points.size();
			for (std::size_t pointIndex = 0u; pointIndex < lane.Points.size(); ++pointIndex)
				restoredLane.Points[pointIndex] = { static_cast<float>(lane.Points[pointIndex].Fraction),
					static_cast<float>(lane.Points[pointIndex].Value) };
		}
		midiState.Streams.push_back(std::move(restored));
		if (prepared) prepared->MidiRecovered[index] = recovered;
	}
	if (!midiState.Streams.empty() && !take->RestoreMidiFromExport(midiState))
	{
		std::cout << "Load: skipped MIDI state for take " << takeStruct.Name << std::endl;
		midiState.Streams.clear();
		if (prepared) std::fill(prepared->MidiRecovered.begin(), prepared->MidiRecovered.end(), false);
	}

	if (!io::JamFile::ValidSavedRouting(takeStruct.VstChain, takeStruct.MidiChannelRoutes)) return std::nullopt;
	for (auto& lane : take->_midiStreamRacks)
		if (io::FreezeFile::Present(lane.Configuration.Entries))
		{
			lane.Chain = io::FreezeFile::Read(lane.Configuration.Entries, lane.Stream->Id(), dir, {}, takeParams.SampleRate);
			if (!lane.Chain || lane.Chain->Freeze().Layout().Length != lane.Stream->LoopLengthSamps()) return std::nullopt;
		}
	if (io::FreezeFile::Present(takeStruct.VstChain))
	{
		auto rack = io::FreezeFile::Read(takeStruct.VstChain, takeStruct.Id, dir, io::FreezeFile::Children(takeStruct),
			takeParams.SampleRate, io::FreezeFile::Children(takeStruct, true));
		if (!rack) return std::nullopt;
		if (!io::FreezeFile::ValidAnchor(rack->Freeze().Layout(), takeStruct) ||
			take->_backLoops.size() != takeStruct.Loops.size() || take->_midiLoops.size() != takeStruct.MidiStreams.size())
			rack->Freeze().Current()->Incomplete = true;
		take->_vstRack.RestoreFrozen(takeStruct.VstChain, std::move(rack));
		counts.VstPlugins += takeStruct.VstChain.size();
	}
	else for (const auto& vstEntry : takeStruct.VstChain)
	{
		const auto load = [&](io::JamFile::VstEntry entry, bool retain) {
			return take->LoadVstPluginSynchronously(std::move(entry), retain);
		};
		if (!(restoreVst ? restoreVst(vstEntry, takeStruct.Name, load) : load(vstEntry, true)))
		{
			std::cout << "Load: failed VST for take " << takeStruct.Name << "; preserved recoverable slot." << std::endl;
		}
		else ++counts.VstPlugins;
	}

	take->RestoreMidiRouting(takeStruct.AllowedMidiChannels, takeStruct.MidiChannelRoutes);
	// Keep empty takes and interactive take racks even if every recorded asset was skipped.
	if (!(restoreVst && !takeStruct.VstChain.empty()) && counts.AudioLoops == 0u && midiState.Streams.empty()
		&& (!takeStruct.Loops.empty() || !takeStruct.MidiStreams.empty()))
	{
		std::cout << "Load: skipped empty take " << takeStruct.Name << std::endl;
		return std::nullopt;
	}
	const bool compactAudioLevels = !takeStruct.Loops.empty() && take->_backLoops.size() != takeStruct.Loops.size()
		&& takeStruct.BusLevels.size() <= takeStruct.Loops.size();
	const auto& busLevels = compactAudioLevels ? survivingBusLevels : takeStruct.BusLevels;
	if (!take->RestoreMixerLevels(takeStruct.MasterLevel, busLevels))
		return std::nullopt;
    take->_restoredCompletedMaterial=take->TimingMaterialForRestore().second>0ul;
	counts.MidiStreams = midiState.Streams.size();
	if (restored) *restored = counts;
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

graphics::TakePresentation::Material LoopTake::_PresentationMaterial() const noexcept
{
	return {
		{graphics::TakePresentation::AudioLayer{_loops, _audioMixers},
			graphics::TakePresentation::AudioLayer{_backLoops, _backAudioMixers}},
		_midiLoops,
		static_cast<float>(_masterMixer ? _masterMixer->UnmutedLevel() : 1.0)
	};
}

void LoopTake::Draw3d(DrawContext& ctx, unsigned int numInstances, base::DrawPass pass)
{
	const auto material = _PresentationMaterial();
	const auto height = GetSize().Height;
	_takeVisuals.PrepareSceneGeometry(material, height);
	const auto phase = _midiVisualLoopLength.load(std::memory_order_relaxed) > 0ul
		? _MidiLoopIndexFrac() : LoopIndexFrac();
	if (const auto snapshot = _MidiLoopSnapshotState())
		graphics::TakePresentation::RotateMidiModels(*snapshot, phase);
	_takeVisuals.DrawCore(ctx, pass, material, {
		ModelPosition(), static_cast<float>(ModelScale()), height, CurrentSelectDepth(),
		GlobalId(), IsSelected(), _isPicking3d, IsMuted(), _isVisible
	});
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
		return LoopTake::NumInputChannels(source);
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

void LoopTake::_ApplySourceRate(audio::PlaybackRateBlock& block, bool followingRemote, double remoteFallback,
	const ninjam::SyncPhaseMap* fallbackMap) const noexcept
{
	const auto recordingRate = RecordingPlaybackRate();
	if (followingRemote)
	{
		const auto recordingLength = RecordingMasterLengthSamps();
		auto rate = remoteFallback;
		if (recordingLength && block.RemoteIntervalLengthSamps)
			rate = static_cast<double>(recordingLength) / block.RemoteIntervalLengthSamps;
		else if (fallbackMap && fallbackMap->IsActive())
			rate = static_cast<double>(fallbackMap->SourceLengthSamps) / fallbackMap->RemoteLengthSamps;
		block.InitialRate = block.TargetRate = rate;
		block.SourceScale = 1.0;
		return;
	}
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
			const bool followingRemote = segment->RemoteIntervalLengthSamps != 0u;
			_ApplySourceRate(*segment, followingRemote, 1.0);
			segment->HasSourceTransition = _sourceTrajectoryInitialised && followingRemote != _sourceFollowingRemote;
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
	_ApplySourceRate(candidate, followingRemote, legacyRemoteRate);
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
		_RequestMidiQuantisationUpdate();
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
	_ApplySourceRate(_playbackRateBlock, followingRemote, legacyRemoteRate, &_recordingPhaseMap);
	if (followingRemote)
	{
		const auto rate = _playbackRateBlock.InitialRate;
		if (_sourceTrajectoryInitialised && rate != _previousRemoteSourceRate) _sourceTransitionActive = true;
		_previousRemoteSourceRate = rate;
	}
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
	if (_playbackRateBlock.IsConstant())
		_settledSourceStep.store(_playbackRateBlock.InitialRate * _playbackRateBlock.SourceScale, std::memory_order_relaxed);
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
			loop->SetPlaybackRateBlockAtAudioBoundary(_playbackRateBlock, 1.0);
		}
}

void LoopTake::ResetPlaybackRateHistoryForDevice(unsigned int sampleRate)
{
	if (IsArmed()) CancelCapture(true);
	_triggerCaptureConfigured = false;
	_sourceRateHistoryWindow = static_cast<std::uint64_t>(sampleRate) * 2u + constants::MaxLoopFadeSamps + 128u;
	_sourceRateHistory.Prepare(static_cast<std::size_t>(_sourceRateHistoryWindow + 2u));
	_sourceRateHistoryStarted = false;
	_midiProgressFrame.reset();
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
	if (_playbackRateBlock.IsConstant()) return _playbackRateBlock.Advance(frame);
	// Continue the same recurrence for successive automation edges. A
	// different reader may rewind within this block, so restart on demand.
	if (!_midiProgressFrame || frame < *_midiProgressFrame)
	{
		_midiProgressCursor.emplace(_playbackRateBlock.Cursor());
		_midiProgressFrame = 0;
		_midiProgress = 0.0;
	}
	while (*_midiProgressFrame < frame)
	{
		_midiProgress += _midiProgressCursor->Next();
		++*_midiProgressFrame;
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
	std::uint64_t /*sceneSample*/, std::uint64_t absoluteSample, const utils::Timer* localClock) noexcept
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
	auto cursor = static_cast<std::int64_t>(constants::MaxLoopFadeSamps) + elapsed
		- _triggerCaptureTiming.SourceAgeSamps + _triggerCaptureTiming.DelaySamps;
	const auto physicalInputStart = deviceSample >= _triggerCaptureTiming.SourceAgeSamps
		? deviceSample - _triggerCaptureTiming.SourceAgeSamps : 0u;
	const auto* rateHistory = _hasPlaybackRateBlock ? &_sourceRateHistory : nullptr;
	if (_captureRateOriginReady.load(std::memory_order_acquire) && rateHistory)
	{
		// Independent recording keeps physical input samples unchanged. Overdub
		// and punch still write into their inherited source ruler.
		_captureUsesRateMapping = !_independentRecording;
		if (_captureUsesRateMapping && deviceSample >= _triggerCaptureTiming.SourceAgeSamps)
		{
			const auto point = rateHistory->Query(physicalInputStart);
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
		if (loop) loop->SetCaptureRateHistoryAtAudioBoundary(_captureUsesRateMapping ? rateHistory : nullptr,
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
			{
				const auto advance = _captureOutputAdvance.load(std::memory_order_relaxed);
				// Bounce measured the heard interval on the source ruler at
				// admission. Preserve that anchor through rate changes and ramps.
				if (_captureUsesRateMapping && _captureOutputLatencyProgress && sourcePosition)
				{
					const auto position = *sourcePosition + *_captureOutputLatencyProgress;
					const auto whole = std::floor(position);
					loop->SetBodyPlayIndex(_NormalizeLoopIndex(static_cast<long long>(whole), loop->LoopLength()),
						position - whole);
				}
				else loop->SetBodyPlayIndex(_NormalizeLoopIndex(contentPosition + advance, loop->LoopLength()));
			}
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
	const auto chain = prepared ? prepared->Chain : _vstRack.ActiveChain();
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
	const auto chain = prepared ? prepared->Chain : _vstRack.ActiveChain();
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

void LoopTake::RenderState::PrepareChildSends(unsigned pad) const
{
	if (!Audio || Audio->Loops.empty()) return;
	const auto own = Chain ? static_cast<unsigned>(std::max(0, Chain->GetLatencySamples())) : 0u;
	Sends.Prepare(Audio->AudioBuffers.size(), own + pad, own);
}

bool LoopTake::CanConfigureRecordedPlaybackCompensation(
	unsigned int referenceLatencySamps, unsigned int stationLatencySamps, const RenderState* prepared) const noexcept
{
	const auto chain = prepared ? prepared->Chain : _vstRack.ActiveChain();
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
	const auto chain = prepared ? prepared->Chain : _vstRack.ActiveChain();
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
	if (prepared && !state->Loops.empty())
	{
		// Loop output already passed its material and inherited leaf delay.
		// Reproduce only the skipped Take chain and inherited Take output pad.
		const auto pad = prepared->OutputDelay ?
			referenceLatencySamps - stationLatencySamps - prepared->OutputPathLatencySamps : 0u;
		prepared->PrepareChildSends(pad);
	}
	return true;
}

void LoopTake::WriteBlock(const std::shared_ptr<MultiAudioSink> dest,
	const std::shared_ptr<base::BounceWriter> bounceWriter,
	int indexOffset,
	unsigned int numSamps, const audio::DacRenderContext* dac, const RenderState* prepared, bool parentPrinted, audio::ChildSend::Buffer* parentSend, bool independent)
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
	// EndMultiPlay advances all source clocks. An idle covered take must not
	// advance its fader through a Station mute or inject a second copy.
	if (parentPrinted && prepared && !(prepared->Chain && prepared->Chain->LivePath())
		&& std::ranges::none_of(prepared->MidiStreamLanes, [](const auto& lane) { return lane.Chain->LivePath(); })
		&& std::ranges::none_of(prepared->LoopChains, [](const auto& lane) { return lane && lane->LivePath(); })) return;
	const bool separate = !parentPrinted && !bounceWriter && prepared && prepared->Chain
		&& prepared->Chain->Freeze().Layout().SeparateInput;
	const bool covered = parentPrinted || (!separate && !bounceWriter && prepared && prepared->Chain && prepared->Chain->Freeze().Frozen());
	const auto& mix = state->Mix->Read();
	auto* fx = parentSend && !bounceWriter && !parentPrinted && !provisional ? parentSend->Fx : nullptr;
	const bool hidden = prepared && prepared->Chain && prepared->Chain->Freeze().Active() && !separate;
	auto children = prepared && fx && !hidden && prepared->IndependentLoops ? prepared->Sends.Begin(fx, numSamps,
		prepared->Chain ? static_cast<unsigned>(std::max(0, prepared->Chain->GetLatencySamples())) : 0u) : audio::ChildSend::Lease{};
    for (auto i = 0u; i < state->Loops.size(); ++i)
        if (const auto& loop = state->Loops[i])
            loop->WriteBlock(loopDest, bounceWriter, indexOffset, numSamps, provisional ? dac : nullptr,
                _triggerCaptureTiming.TriggerSample.value_or(0u), _triggerCaptureTiming.DelaySamps,
                provisional ? state->RecordInputChannels[i] : 0u,
				prepared ? prepared->LoopChains[i].get() : nullptr, prepared != nullptr, nullptr,
				prepared && prepared->LoopOutputDelays[i] && !prepared->LoopOutputDelays[i]->empty()
					? prepared->LoopOutputDelays[i]->front().get() : nullptr, covered, mix.Target(i), &state->LoopRoutes[i], children.get());
	if (IsMuted())
		for (const auto& loop : state->Loops)
			if (loop) loop->ClearRecordedPlaybackDelay();

	if (nullptr != bounceWriter)
		return;

	auto sampsToRead = (numSamps <= constants::MaxBlockSize) ? numSamps : constants::MaxBlockSize;
	// Generated audio can persist without a material leaf. Apply Take-local mute
	// and replacement/source intent to its existing master fade at this boundary.
	// Recorded leaves and MIDI bindings still honour the punch mute. Keep
	// the monitored instrument audible through the same take output.
	const bool monitoring = prepared && prepared->OverdubChannel < 16 && IsPunchMuted();
	const bool muted = Tweakable::IsMuted() || IsReplacementMuted() || (IsPunchMuted() && !monitoring);
	const bool mixerMuted = (_masterMixer->GetTweakState() & TWEAKSTATE_MUTED) != 0;
	if (muted != mixerMuted)
	{
		if (muted) _masterMixer->Mute();
		else _masterMixer->UnMute();
	}
	auto masterLevel = static_cast<float>(_masterMixer->Level());
	auto masterPeak = 0.0f;
	base::PublishedAudioSnapshot<vst::VstChain>::Lease chainLease;
	if (!prepared) chainLease = _vstRack.BorrowChain();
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

	const auto process = [&](vst::VstChain& rack, const auto& buffers, const auto& instruments,
		const midi::MidiLoop* source) {
		const auto width = static_cast<unsigned int>(buffers.size());
		auto& freeze = rack.Freeze();
		if (parentPrinted)
		{
			if (rack.LivePath()) rack.ProcessRack(buffers.data(), instruments.data(), width, sampsToRead);
			return;
		}
		if (!freeze.Active())
		{
			const auto complete = rack.ProcessRack(buffers.data(), instruments.data(), width, sampsToRead);
			freeze.RememberPlayback(sampsToRead, complete && !IsMuted() && !indexOffset && HasSettledPlayback()
				&& PlaybackRateAligned() && _playbackRateBlock.IsConstant());
			return;
		}
		if (prepared && freeze.Layout().Bus)
		{
			const bool complete = (freeze.Frozen() && !rack.LivePath()) ||
				rack.ProcessRack(buffers.data(), instruments.data(), width, sampsToRead);
			ProcessPrintedBus(*prepared, rack, buffers, sampsToRead, !IsMuted() && !indexOffset, complete);
			return;
		}
		const auto length = source ? source->LoopLengthSamps() : 0u;
		const auto phase = MidiSourcePhaseAtFrame(0u, length);
		if (freeze.Frozen())
		{
			if (rack.LivePath()) rack.ProcessRack(buffers.data(), instruments.data(), width, sampsToRead);
			freeze.Read(buffers, sampsToRead, phase, _playbackRateBlock, 1.0, true);
			return;
		}
		const auto processed = rack.ProcessRack(buffers.data(), instruments.data(), width, sampsToRead);
		const auto revision = source ? source->PublishedStateAtAudioBoundary() : std::nullopt;
		freeze.Observe({length, width, revision ? revision->Revision : 0u, 0, rack.GetLatencySamples(), true},
			phase, revision && !IsMuted() && HasSettledPlayback() && PlaybackRateAligned() && _playbackRateBlock.IsConstant(),
			processed, buffers, sampsToRead, &_playbackRateBlock);
	};
	// Print additive instruments on silence, then sum the independent audio
	// and stream lanes. The instrument scratch is free again after processing.
	const auto processBus = [&] {
		if (chain && chain->IsActive() && state->VstBlockPtrs.size() >= channelCount
			&& state->InstrumentPtrs.size() >= channelCount)
			process(*chain, state->VstBlockPtrs, state->InstrumentPtrs,
				prepared && prepared->MidiSources.size() == 1u ? prepared->MidiSources.front().get() : nullptr);
	};
	if (separate)
	{
		for (auto* channel : state->VstBlockPtrs) std::fill_n(channel, sampsToRead, 0.f);
		processBus();
	}
	for (auto channel=channelCount;!separate && channel<state->VstBlockPtrs.size();++channel)
		std::fill_n(state->VstBlockPtrs[channel],sampsToRead,0.0f);
	for (auto i = 0u; i < channelCount; i++)
	{
		auto* scratch = (i < state->VstBlockPtrs.size()) ? state->VstBlockPtrs[i] : nullptr;
		if (!scratch)
			continue;

		if (i >= state->AudioBuffers.size())
		{
			if (!separate) std::fill_n(scratch, sampsToRead, 0.0f);
			continue;
		}
		auto& buf = state->AudioBuffers[i];
		buf->Delay(sampsToRead);
		auto srcPtr = buf->PlaybackRead(separate ? state->InstrumentPtrs[i] : scratch, sampsToRead);

		// When PlaybackRead returns a direct pointer into the ring buffer
		// (no wrap-around), we must copy into scratch before processing.
		if (separate)
			for (auto j = 0u; j < sampsToRead; ++j) scratch[j] += srcPtr[j];
		else if (srcPtr != scratch)
			std::copy(srcPtr, srcPtr + sampsToRead, scratch);
	}

	if (hasStreamLanes)
		for (const auto& lane : prepared->MidiStreamLanes)
		{
			if (covered && !lane.Chain->LivePath()) continue;
			for (auto* channel : lane.Channels) std::fill_n(channel, sampsToRead, 0.0f);
			if (covered) lane.Chain->ProcessRack(lane.Channels.data(), lane.InstrumentChannels.data(),
				static_cast<int>(lane.Channels.size()), sampsToRead);
			else process(*lane.Chain, lane.Channels, lane.InstrumentChannels, lane.Stream.get());
			// Fade after compensation, including buffered tails and frozen stream audio.
			const float target = lane.Stream->AuditionExcludedAudio ? 0.0f : 1.0f;
			const float start = lane.Stream->AuditionGainAudio;
			const auto ramp = start == target ? 0u : std::min(64u, sampsToRead);
			const float step = ramp ? (target - start) / ramp : 0.0f;
			for (std::size_t i = 0u; i < std::min(channelCount, lane.Channels.size()); ++i)
			{
				if (lane.OutputDelay && i < lane.OutputDelay->size()) (*lane.OutputDelay)[i]->Process(lane.Channels[i], sampsToRead);
				for (auto sample = 0u; sample < ramp; ++sample)
					state->VstBlockPtrs[i][sample] += lane.Channels[i][sample] * (start + step * (sample + 1u));
				if (target != 0.0f)
					for (auto sample = ramp; sample < sampsToRead; ++sample)
						state->VstBlockPtrs[i][sample] += lane.Channels[i][sample];
			}
			lane.Stream->AuditionGainAudio = target;
		}

	if (!separate) processBus();

	const bool ownSend = fx && independent && fx->BeginSource(FxSend);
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

		const auto outputs = std::span<const unsigned>{(*mix.Outputs)[i]};
		const audio::SendTap tap{fx, parentSend, children ? children->Output(i) : nullptr, masterLevel, ownSend};
		state->OutputMixers[i]->WriteBlock(dest, scratch, sampsToRead, &outputs, nullptr,
			AuditionExcludedAudio ? &audio::AudioMixer::Silence : nullptr, nullptr,
			ownSend || tap.Children ? &tap : nullptr);
	}

	_masterMixer->UpdateVu(masterPeak, sampsToRead);
	_masterMixer->Offset(sampsToRead);
}

void LoopTake::ProcessPrintedBus(const RenderState& prepared, vst::VstChain& rack,
	std::span<float* const> buffers, unsigned int frames, bool stable, bool complete) const noexcept
{
	auto& freeze = rack.Freeze();
	auto layout = freeze.Layout();
	const auto* loop = prepared.Audio && layout.LoopIndex < prepared.Audio->Loops.size()
		? prepared.Audio->Loops[layout.LoopIndex].get() : nullptr;
	const auto phase = loop ? loop->FractionalBodyPlayIndex() : MidiSourcePhaseAtFrame(0u, layout.Length);
	if (freeze.Read(buffers, frames, phase, _playbackRateBlock, 1.0, true)) return;
	layout.Channels = static_cast<unsigned int>(buffers.size());
	if (!layout.Grouped) layout.Latency = rack.GetLatencySamples();
	if (loop) layout.Length = loop->LoopLength();
	freeze.Observe(layout, phase, stable && HasSettledPlayback() && PlaybackRateAligned()
		&& _playbackRateBlock.IsConstant(),
		complete, buffers, frames, &_playbackRateBlock);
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
	if (!destinationState || !sourceState || destinationState->Loops.empty() || sourceState->Loops.empty()) return;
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
					nullptr, false, &trajectory, nullptr, false, nullptr, &sourceState->LoopRoutes[i]);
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
		const auto cursor = _playbackRateBlock.CursorAfter(numSamps);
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
		const auto advance = _MidiSourceProgressAtFrame(numSamps);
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

ActionResult LoopTake::OnAction(GuiAction action)
{
	auto res = GuiElement::OnAction(action);

	if (!_isEnabled || !_isVisible)
		return res;

	if (res.IsEaten)
		return res;

	if (auto chans = std::get_if<GuiAction::GuiConnections>(&action.Data))
	{
		StereoRows candidate(_backAudioMixers.size());
		for (const auto& [input, output] : chans->Connections)
		{
			if (input >= candidate.size()) return res;
			candidate[input].push_back(output);
		}
		RestoreAudioRoutes(candidate);
	}
	else if (auto d = std::get_if<GuiAction::GuiDouble>(&action.Data))
	{
		if (0 == action.Index)
		{
			SetMasterGain(d->Value, false);
		}
		else if ((action.Index > 0) && ((action.Index - 1) < _loops.size()))
		{
			SetChannelControl(action.Index - 1, d->Value);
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
	case JobAction::JOB_UNLOADVST:
		if (_vstRack.OnAction(std::move(action), _VstRackFormat(), Id()))
		{
			_changesMade = true;
			ActionResult result;
			result.IsEaten = true;
			result.ResultType = actions::ACTIONRESULT_DEFAULT;
			return result;
		}
		return ActionResult::NoAction();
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
			_RequestMidiQuantisationUpdate();
			return {};
		}
		if (!_ApplyMidiQuantisation(action.MidiLoops))
			_RequestMidiQuantisationUpdate();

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
	const auto source = _replacementSource.lock();
	return source ? source->Id() : std::string{};
}

bool LoopTake::Replaces(const LoopTake& source, const std::vector<std::shared_ptr<LoopTake>>& members) const noexcept
{
	auto prior = _replacementSource.lock();
	for (std::size_t i = 0; prior && i < members.size(); ++i)
	{
		if (std::ranges::find(members, prior) == members.end()) return false;
		if (prior.get() == &source) return true;
		prior = prior->_replacementSource.lock();
	}
	return false;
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
	_RequestMidiQuantisationUpdate();
	_promotionTopologyGate.store(0u, std::memory_order_seq_cst);
}

bool LoopTake::PrepareLocalMasterQuantisation(unsigned int grainSamps,
	std::uint64_t rebasedTransportStartSamps,
	unsigned int masterTapLengthSamps, unsigned int masterTapDivisions, std::string* failure)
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
			_ForcedMidiQuantisationEnabled()))
		{
			if (failure && loop->PreparationFailed())
				*failure = std::string(loop->AllocationFailed() ? "MIDI preparation out of memory" : "ARP too dense")
					+ " on take " + std::to_string(_index + 1);
			return false;
		}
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
	for (const auto& loop : _midiLoops)
	{
		if (!loop) continue;
		if (loop->EventCount() > 0u) return true;
		for (std::size_t laneIdx = 0u; laneIdx < midi::MidiLoop::MaxAutomationLanes; ++laneIdx)
		{
			const auto& lane = loop->GetLane(laneIdx);
			if (!lane.Mapping.IsActive()) continue;
			const auto points = lane.PublishedPoints.load();
			if (points && points->PointCount > 0u) return true;
		}
	}
	return false;
}

graphics::CameraBounds LoopTake::CameraBoundsInParent(float parentVisualScale) const
{
	return _takeVisuals.CameraBoundsInParent(_PresentationMaterial(), parentVisualScale,
		ModelPosition(), static_cast<float>(ModelScale()));
}

float LoopTake::VisualRadius() const noexcept
{
	return static_cast<float>(Loop::CalcDrawRadius(VisualLoopLengthSamps()));
}

std::optional<engine::QuantisationLoopTakeVisual> LoopTake::QuantisationVisual() const noexcept
{
	const auto midiSnapshot = _MidiLoopSnapshotState();
	const auto midiLengthSamps = _midiVisualLoopLength.load(std::memory_order_relaxed);
	const auto containsMidi = midiSnapshot && !midiSnapshot->empty();
	const auto hasMidiPhase = containsMidi && midiLengthSamps > 0ul;
	const auto loopLength = hasMidiPhase ? midiLengthSamps : VisualLoopLengthSamps();
	if (loopLength == 0ul) return std::nullopt;
	const auto phase = hasMidiPhase ? _MidiLoopIndexFrac() : LoopIndexFrac();
	const auto settings = ResolvedMidiQuantisation();
	return graphics::TakePresentation::FillQuantisationVisual({
		.LoopLengthSamps = loopLength,
		.LoopIndexFrac = phase,
		.YCenter = ModelPosition().Y,
		.Radius = VisualRadius(),
		.Fraction = MidiQuantisation().Fraction,
		.TransportStartSamps = MidiQuantisationTransportStartSamps(),
		.UseAbsoluteLocalGrid = true,
		.ContainsMidiLoops = containsMidi
	}, settings, GetSize().Height);
}

std::vector<engine::QuantisationLoopTakeVisual> LoopTake::QuantisationVisualsFor(
	const std::vector<std::shared_ptr<LoopTake>>& takes)
{
	return graphics::TakePresentation::QuantisationVisualsFor(takes);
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
	StereoRows routes(_backAudioMixers.size());
	for (const auto& [input, output] : _guiRack->Routes())
		if (input < routes.size()) routes[input].push_back(output);
	StereoLayout::Trim(routes, _stereoLinks, chans);
	_masterMixer->SetMaxChannels(chans);
	_guiRack->SetNumOutputChannels(chans);
	RestoreAudioRoutes(routes);
	if (_loops.empty() && _backLoops.empty()) _PublishAudioState();
}

void LoopTake::_ResetCaptureForRecording(std::optional<std::uint32_t> startSample,
	std::uint64_t transportStartSamps, bool hasMidi)
{
	_capturePairs.clear();
	_stereoLinks.clear();
	if (!_backLoops.empty())
	{
		_backLoops.clear();
		_backAudioBuffers.clear();
		_backAudioMixers.clear();
		_guiRack->ClearRoutes();
		_guiRack->SetNumInputChannels(0u);
		// A zero-channel replacement also needs to publish the new audio state.
		_flipLoopBuffer = true;
	}

	_midiRecordStartSample = startSample;
	_midiCaptureCloseRequested = false;
	_arpClose = 0;
	_arpAttacks.clear();
	_midiTriggerCapturePending.store(_triggerCaptureConfigured && hasMidi, std::memory_order_release);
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
	_midiRecordSeeds.clear();
}

void LoopTake::_CreateMidiCaptureLoops(const std::vector<unsigned int>& midiChannels,
	std::vector<std::string>& midiDevices)
{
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
			_arpAttacks.emplace_back().reserve(midi::MidiLoop::DefaultCapacity);
			_midiLoopChannels.push_back(midiChan);
			_midiLoopDevices.push_back(midiDevice);
			midiModel->SetParent(GuiElement::shared_from_this());
			_children.push_back(midiModel);
		}
	}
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
	_ResetCaptureForRecording(midiRecordStartSample, transportStartSamps, !midiChannels.empty());
	_recordInputChannels = channels;
    _ordinaryAudioCapture = midiChannels.empty();
	_RemoveMidiModelChildren();
	_midiOverdubSession.Reset();

	for (auto chan : channels)
	{
		auto loop = AddLoop(chan, stationName);
		loop->Record();
		if (_triggerCaptureConfigured)
			loop->ConfigureTriggerCapture(static_cast<std::int64_t>(constants::MaxLoopFadeSamps)
				+ _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps, true, false);
	}

	_CreateMidiCaptureLoops(midiChannels, midiDevices);
	_midiRecordSeeds.assign(_midiLoops.size(), {});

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
				&& _RecordMidiEventUnlocked(midi::MidiEvent::MakeNoteOn(_triggerCaptureConfigured && _midiRecordStartSample ? *_midiRecordStartSample - _triggerCaptureTiming.SeamSamps : 0u, midiChan, note, snap.Velocity[slot]), dev, 0u, true))
				_midiRecordSeeds[i].Notes.set(note);
		}
	}
	_PublishMidiLoopSnapshot();

	if (!midiChannels.empty())
	{
		Init();
		_ArrangeChildren();
	}

	_loopsNeedUpdating = true;
	_changesMade = true;
	_SetPresentationMode(PresentationMode::Record);
	_state.store(STATE_RECORDING, std::memory_order_release);
}

void LoopTake::SeedMidiPedal(std::size_t index, std::uint8_t value)
{
	std::scoped_lock lock(_midiCaptureMutex);
	if (index >= _midiLoops.size()) return;
	midi::MidiEvent pedal{0u, static_cast<std::uint8_t>(0xb0u | _midiLoopChannels[index]), 64u, value};
	if (_midiOverdubSession.Active()) _midiOverdubSession.SeedPedal(index, pedal);
	else if (value == 0u && index < _midiRecordSeeds.size()) _midiRecordSeeds[index].PedalUp = true;
	else if (!_midiLoops[index]->RecordEvent(pedal)) CancelCapture(true);
}

bool LoopTake::RecordMidiEvent(const midi::MidiEvent& ev, std::uint32_t globalSampleNow) noexcept
{
	return RecordMidiEvent(ev, "", globalSampleNow);
}

bool LoopTake::RecordMidiEvent(const midi::MidiEvent& ev,
	const std::string& device,
	std::uint32_t globalSampleNow, bool seed) noexcept
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	return _RecordMidiEventUnlocked(ev, device, globalSampleNow, seed);
}

bool LoopTake::_RecordMidiEventUnlocked(const midi::MidiEvent& ev,
	const std::string& device,
	std::uint32_t globalSampleNow, bool seed) noexcept
{
	if (_midiLoops.empty()) return false;
	// Discard unrelated and pre-window messages before querying rate history.
	// An old timestamp from a different input must not cancel this capture.
	const auto midiChan = ev.Channel();
	auto matches = [&](std::size_t i) {
		return _midiLoopChannels[i] == midiChan &&
			(_midiLoopDevices[i].empty() || _midiLoopDevices[i] == device) &&
			_midiLoops[i]->State() == midi::MidiLoopState::Recording;
	};
	std::size_t first = 0;
	while (first < _midiLoops.size() && !matches(first)) ++first;
	if (first == _midiLoops.size()) return false;
	const bool hasTrigger = _triggerCaptureConfigured && _midiRecordStartSample.has_value();
	const auto physical = hasTrigger
		? midi::MidiSampleDelta(ev.sampleOffset, *_midiRecordStartSample - _triggerCaptureTiming.SeamSamps)
		: 0;
	if (physical < 0) return false;
	if (!_MapPendingMidiCaptureRate()) { CancelCapture(true); return false; }
	auto stamped = ev;
	const auto recordedNow = static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
	if (hasTrigger)
	{
		if (_midiCaptureRateMapped)
		{
			const auto mapped = _MappedMidiCaptureOffset(ev.sampleOffset);
			if (!mapped) { CancelCapture(true); return false; }
			stamped.sampleOffset = *mapped;
		}
		else stamped.sampleOffset = static_cast<std::uint32_t>(physical);
		if (_midiCaptureCloseRequested && stamped.sampleOffset >= _midiCaptureFinalLength) return false;
	}
	else if (_midiRecordStartSample && !_midiOverdubSession.Active())
		stamped.sampleOffset = ResolveMidiRecordSampleFromTrigger(ev.sampleOffset, *_midiRecordStartSample);
	else
		stamped.sampleOffset = ResolveMidiRecordSample(ev.sampleOffset, globalSampleNow, recordedNow);

	bool recorded = false;
	const auto isOverdubCapture = _midiOverdubSession.Active();
	const auto punchActive = _isMidiPunchInActive.load(std::memory_order_relaxed);

	for (auto i = first; i < _midiLoops.size(); ++i)
	{
		if (!matches(i)) continue;

		if (isOverdubCapture)
		{
			_midiOverdubSession.TrackLiveNote(i, ev);
			if (punchActive || ev.IsControlChange())
			{
				const bool appended = _midiOverdubSession.AppendLiveEvent(i, stamped, _triggerCaptureConfigured,
					seed ? std::nullopt : std::optional{ev.sampleOffset});
				recorded |= punchActive && appended;
				if (_midiOverdubSession.Overflowed()) CancelCapture(true);
			}
			continue;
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

		if (ev.IsControlChange()) { recorded = true; continue; }
		if (!seed && ev.IsNoteOn() && i < _arpAttacks.size())
			_arpAttacks[i].push_back(ev.sampleOffset);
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

std::vector<midi::MidiEvent> LoopTake::BuildMidiPunchOutLiveReleases(std::uint32_t deviceSample) const
{
	return _midiOverdubSession.BuildPunchOutLiveReleases(deviceSample);
}

unsigned int LoopTake::ReadMidiBlock(std::uint32_t globalSample,
	std::uint32_t numSamples, midi::IMidiOutputSink& sink, unsigned int firstOutputIndex) noexcept
{
	auto sources = _BorrowMidiLoopSnapshot();
	if (!sources) return 0u;
	PinMidiDelivery(*sources);
	const auto count = ReadPreparedMidiBlock(*sources, globalSample, numSamples, sink, firstOutputIndex, false);
	for (const auto& source : *sources)
		if (source) source->EndDeliveryBlock();
	return count;
}

void LoopTake::PinMidiDelivery(std::span<const std::shared_ptr<midi::MidiLoop>> sources) const noexcept
{
	using Grid = midi::MidiLoop::GridRead;
	// An odd version commits every prepared sibling, even if the owner is
	// preempted halfway through moving the pointers. Never wait for it.
	for (unsigned attempt = 0; attempt < 3; ++attempt)
	{
		const auto version = _gridHandoff.load();
		for (const auto& source : sources)
			if (source) source->BeginDeliveryBlock(version & 1 ? Grid::Committing : Grid::Active);
		if (version == _gridHandoff.load()) return;
		for (const auto& source : sources)
			if (source) source->EndDeliveryBlock();
	}
	// Repeated concurrent edits may defer attacks but never releases.
	for (const auto& source : sources)
		if (source) source->BeginDeliveryBlock(Grid::ReleaseOnly);
}

unsigned int LoopTake::ReadPreparedMidiBlock(std::span<const std::shared_ptr<midi::MidiLoop>> sources,
	std::uint32_t globalSample,
	std::uint32_t numSamples,
	midi::IMidiOutputSink& sink,
	unsigned int firstOutputIndex, bool rawVelocity, const AudioState* preparedAudio) noexcept
{

	const bool cancelled = _captureCancelled.load(std::memory_order_acquire);
	const bool flushOnly = cancelled || IsMuted();
	const bool directOutput = !sink.HandlesAudition();

	const auto midiBlockStart = static_cast<std::uint32_t>(
		_midiVisualPlayIndex.load(std::memory_order_relaxed));
	// Readiness gates new playback, never the release of an excluded stream.
	const bool deferPlayback = !flushOnly && (MidiTriggerCapturePending() ||
		(_triggerCaptureConfigured && !_capturePlaybackPrepared.load(std::memory_order_acquire)) ||
		!AudioCaptureReady(numSamples, 0, preparedAudio) || FirstMasterActivationPending());

	for (auto i = 0u; i < sources.size(); ++i)
	{
		const auto& midiLoop = sources[i];
		if (!midiLoop) continue;
		const bool flushStream = flushOnly || (directOutput && midiLoop->AuditionExcludedAudio);
		if (deferPlayback && !flushStream) continue;

		const auto masterVelocityScale = rawVelocity ? 1.0f : RecordedMidiVelocityScale();
		const auto length = midiLoop->DeliveryLength();
		const auto streamStart = length
			? static_cast<std::uint32_t>(ninjam::PositiveModulo(_hasPlaybackRateBlock ? _midiSourceWhole
				: static_cast<std::int64_t>(midiBlockStart) - ResolvedMidiQuantisation().PhaseOffsetSamps, length)) : midiBlockStart;
		midi::MidiIndexedOutputSink indexedSink(sink,
			firstOutputIndex + i,
			streamStart,
			globalSample,
			masterVelocityScale);
		if (flushStream)
			midiLoop->FlushPlaybackHeldNotes(streamStart, indexedSink);
		else if (_hasPlaybackRateBlock)
		{
			indexedSink.SetPlaybackRate(_playbackRateBlock, 1.0, _midiSourceFraction);
			const auto first = static_cast<std::uint32_t>(std::ceil(_midiSourceFraction));
			const auto end = static_cast<std::uint32_t>(std::ceil(_midiSourceFraction
				+ _MidiSourceProgressAtFrame(numSamples)));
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
	int midiQuantisationErrorSamps, bool deferFirstMasterActivation, unsigned int outputAdvanceSamps,
	std::optional<std::uint32_t> closeSample)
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
        // Device time preserves close order across independently delayed finalisers.
		const auto anchor = _captureRateDeviceAnchor.load();
		const auto edge = closeSample.value_or(CaptureBoundarySample());
		_arpClose = 1 + (anchor ? anchor + midi::MidiSampleDelta(edge, static_cast<std::uint32_t>(anchor)) : edge);
		_midiCaptureCloseRequested = true;
        _midiCaptureFinalLength = loopLength;
        _midiCaptureFinalIndex = index;
        _midiCaptureFinalState = state;
    }
    else
	{
		_arpClose = 1ull + _midiRecordStartSample.value_or(0) + loopLength;
		_midiCaptureFinalLength = loopLength;
		_FinalizeMidiCapture(loopLength, index, state);
		if (IsCaptureCancelled()) return;
	}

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
	if (!_midiOverdubSession.MapCaptureOffsets([&](std::uint32_t& offset)
	{
		const auto mapped = _MappedMidiCaptureOffset(static_cast<std::uint32_t>(_captureMidiPhysicalOrigin) + offset);
		if (!mapped) return false;
		offset = *mapped;
		return true;
	})) return false;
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

std::int64_t LoopTake::_MidiCaptureRotation() const noexcept
{
	return _midiCaptureRateMapped
		? static_cast<std::int64_t>(std::llround(_captureMidiRateOrigin.Difference(_captureRateOrigin)))
		: _triggerCaptureTiming.DelaySamps - _triggerCaptureTiming.SeamSamps;
}

void LoopTake::_FinalizeMidiCapture(unsigned long loopLength, unsigned long index, LoopTakeState& state)
{
	const auto midiLoopLength = static_cast<std::uint32_t>(loopLength);
	// Resolve while rate history is still pinned. Retain one accepted attack
	// per stream, independent of later editor and playback changes.
	for (auto& attacks : _arpAttacks)
	{
		std::optional<std::uint32_t> last;
		for (auto sample : attacks)
			if ((!_midiRecordStartSample || _MidiPhysicalCaptureOffset(sample) < loopLength)
				&& (!last || midi::MidiSampleDelta(sample, *last) > 0)) last = sample;
		attacks.clear();
		if (last) attacks.push_back(*last);
	}
	if (_midiOverdubSession.Active())
	{
		if (_isMidiPunchInActive.load(std::memory_order_relaxed))
		{
			_midiOverdubSession.ClosePunch(midiLoopLength);
			_isMidiPunchInActive.store(false, std::memory_order_relaxed);
			if (STATE_PUNCHEDIN == state)
				state = STATE_OVERDUBBING;
		}

		for (std::size_t i = 0u; i < _midiLoops.size(); ++i)
		{
			_FinalizeMidiOverdubLoop(i, midiLoopLength);
			if (IsCaptureCancelled()) return;
		}

		_midiOverdubSession.Reset();
	}

	// Release the temporary per-attack capture budget on the job owner.
	for (auto& attacks : _arpAttacks) attacks.shrink_to_fit();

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

	std::optional<std::int64_t> rotation;
	if (_triggerCaptureConfigured)
		rotation = _MidiCaptureRotation();
	for (std::size_t i = 0u; i < _midiLoops.size(); ++i)
	{
		auto& midiLoop = _midiLoops[i];
		if (midiLoop->State() == midi::MidiLoopState::Recording)
		{
			if (i < _midiRecordSeeds.size())
			{
				const auto channel = static_cast<std::uint8_t>(
					i < _midiLoopChannels.size() ? _midiLoopChannels[i] & midi::MidiEvent::ChannelMask : 0u);
				midiLoop->PrepareRecordedCapture(midiLoopLength, channel, _midiRecordSeeds[i],
					rotation, !rotation && _midiRecordStartSample.has_value());
			}
			else if (rotation)
				midiLoop->NormalizeTriggerCapture(midiLoopLength, *rotation);
			if (_triggerCaptureConfigured && midiLoop->DroppedEventCount()) { CancelCapture(true); return; }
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

	_midiRecordSeeds.clear();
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
	_replacementSource = source;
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
		_replacementSource.reset();
	}
}

void LoopTake::RestoreMuteAfterClaims(const io::JamFile::LoopTake& saved)
{
	// Acquiring another claim re-arms suppression, including individual leaf auditions.
	if (IsReplacementMuted() && !saved.ReplacementMuted) AllowReplacementPlayback();
	if (IsUserOrSourceMuted())
	{
		_masterMixer->Mute();
		_masterMixer->InitialiseMuteBeforePlayback();
	}
	if (!IsReplacementMuted()) return;
	for (const auto& leaf : saved.Loops)
		if (const auto loop = FindStagedAudioLoopById(leaf.Id))
		{
			if (leaf.ReplacementAuditioned) loop->AllowReplacementPlayback();
			loop->Mixer()->InitialiseMuteBeforePlayback();
		}
}

void LoopTake::_CancelCaptureState() noexcept
{
	_captureCancelled.store(true, std::memory_order_release);
	_state.store(STATE_INACTIVE, std::memory_order_release);
	_isPunchInActive.store(false, std::memory_order_release);
	_isMidiPunchInActive.store(false, std::memory_order_release);
	_InvalidateRecordingCompletion();
	_loopsNeedUpdating.store(false, std::memory_order_release);
}

void LoopTake::_RequestCancelledHeldFlush() noexcept
{
	const auto midiSnapshot = _BorrowMidiLoopSnapshot();
	if (midiSnapshot)
		for (const auto& loop : *midiSnapshot)
			if (loop) loop->RequestHeldFlush();
}

void LoopTake::AdoptCancellationAtAudioBoundary() noexcept
{
	_CancelCaptureState();
	if (_replacementSourceMuteControl) _replacementSourceMuteControl->ReleaseReplacement();
	_RequestCancelledHeldFlush();
}

void LoopTake::FinishAdoptedCancellation() noexcept
{
	_replacementSourceMuteControl.reset();
	_replacementSource.reset();
	_SetPresentationMode(PresentationMode::Inactive);
}

void LoopTake::CancelCapture(bool sourceLoss) noexcept
{
	if (sourceLoss) _sourceLossCancelled.store(true, std::memory_order_release);
	_CancelCaptureState();
	_ReleaseReplacementSourceMute();
	const auto midiSnapshot = _MidiLoopSnapshotState();
	if (midiSnapshot)
		for (const auto& loop : *midiSnapshot)
			if (loop) loop->RequestHeldFlush();
	_SetPresentationMode(PresentationMode::Inactive);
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
	_midiRecordSeeds.clear();
	_midiTransportStartSamps.store(0u, std::memory_order_release);
	_midiOverdubSession.Reset();
	for (auto& loop : _loops)
	{
		loop->Ditch();
		RemoveChild(loop);
		loop->DetachGuiOwnershipForRetirement();
	}

	Zero(_lastBufSize, Audible::AUDIOSOURCE_LOOPS);

	_loops.clear();

	for (auto& midiLoop : _midiLoops)
		midiLoop->Reset();
	_RemoveMidiModelChildren();
	_midiLoops.clear();
	_midiLoopChannels.clear();
	_midiLoopDevices.clear();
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
	_ResetCaptureForRecording(_triggerCaptureConfigured ? _triggerCaptureTiming.TriggerSample : std::nullopt,
		transportStartSamps, !midiChannels.empty());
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

	if (sourceTake && !sourceTake->_stereoLinks.empty())
	{
		auto routes = AudioMixer::SaveOutputRoutes(_backAudioMixers);
		const auto inherited = AudioMixer::SaveOutputRoutes(sourceTake->_backAudioMixers);
		for (size_t slot = 0; slot < sourceLoopCount; ++slot)
		{
			const auto& sourceMixer = sourceTake->_backLoops[slot]->Mixer();
			_backLoops[slot]->Mixer()->SetBehaviour(std::visit(audio::MixerBehaviourFactory{}, sourceMixer->GetBehaviourParams()));
			_backLoops[slot]->SetMixerLevel(sourceMixer->UnmutedLevel());
			routes[slot] = inherited[slot];
		}
		RestoreMixerLevels(sourceTake->MasterLevelForExport(), AudioMixer::SaveBusLevels(sourceTake->_backAudioMixers));
		RestoreAudioRoutes(routes);
		RestoreStereoLinks(sourceTake->_stereoLinks);
	}

	_CreateMidiCaptureLoops(midiChannels, midiDevices);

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
	const auto canPunchMidi = applyMidi && _midiOverdubSession.Active();
	if (!canPunchAudio && !canPunchMidi)
		return;

	if (applyMidi && canPunchMidi && !_isMidiPunchInActive.load(std::memory_order_relaxed))
	{
		_isMidiPunchInActive.store(true, std::memory_order_release);
		const auto punchSample = _triggerCaptureConfigured && _midiRecordStartSample
            ? _MidiPhysicalCaptureOffset(edgeSample.value_or(CaptureBoundarySample()))
            : static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
		_midiOverdubSession.OpenPunch(punchSample);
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
		if (_midiOverdubSession.Active())
		{
		const auto punchSample = _triggerCaptureConfigured && _midiRecordStartSample
            ? _MidiPhysicalCaptureOffset(edgeSample.value_or(CaptureBoundarySample()))
            : static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
		_midiOverdubSession.ClosePunch(punchSample);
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
	int totalGap = (numLoops + 1) * static_cast<int>(graphics::TakePresentation::LoopGap.Width);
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
	_takeVisuals.InitResources(resourceLib, forceInit);
}

void LoopTake::_ReleaseResources()
{
	GuiElement::_ReleaseResources();
	_takeVisuals.ReleaseResources();
}

void LoopTake::_InitResources(ResourceLib& resourceLib, bool forceInit)
{
	GuiElement::_InitResources(resourceLib, forceInit);
	
	_ArrangeChildren();
}

void LoopTake::_CommitChanges(std::vector<JobAction>& jobs)
{
	if (_triggerCaptureConfigured && !_audioCaptureAdmitted.load(std::memory_order_acquire)
		&& !_captureCancelled.load(std::memory_order_acquire))
	{
		std::cout << "[TriggerCapture] Audio capture rejected: unavailable source history or missing input block\n";
		CancelCapture();
	}

	// Plugin latency/controller notifications must be pumped with closed editors.
	if (const auto chain = _vstRack.ActiveChain())
		chain->PollPendingChanges();

	// Callbacks release their leases independently; periodic collection reclaims
	// the retired snapshots once the last callback has left them.
	{
		std::scoped_lock midiLock(_midiCaptureMutex);
		_midiLoopSnapshot.collect();
	}
	_audioState.collect();
	if (_mix) _mix->Collect();
	_vstRack.Collect();

	bool audioStateChanged = false;
	if (_flipLoopBuffer)
	{
		_flipLoopBuffer = false;
		audioStateChanged = true;

		_CommitStagedChildren(_loops, _backLoops);
		_audioBuffers = _backAudioBuffers;
		_audioMixers = _backAudioMixers;
		_mix.reset();

		_guiRack->SetNumInputChannels((unsigned int)_loops.size());

		_WireVuSliders();
	}
	if (audioStateChanged)
		_PublishAudioState();

	if (_vstRack.CommitChain()) _PublishAudioState();

	const auto appendJob = [this, &jobs](JobAction::JobType type) -> JobAction&
	{
		auto& job = jobs.emplace_back();
		job.JobActionType = type;
		job.SourceId = Id();
		job.Receiver = ActionReceiver::shared_from_this();
		return job;
	};
	if (_loopsNeedUpdating.exchange(false, std::memory_order_acq_rel))
	{
		const auto generation = _captureGeneration.load(std::memory_order_acquire);
		appendJob(JobAction::JOB_UPDATELOOPS).CaptureGeneration = generation;
	}

	const auto completionGeneration = _pendingCompletionGeneration.exchange(0u, std::memory_order_acq_rel);
	if (completionGeneration != 0u)
		appendJob(JobAction::JOB_ENDRECORDING).CaptureGeneration = completionGeneration;

	if (_midiQuantisationUpdatePending.exchange(false, std::memory_order_acq_rel))
		appendJob(JobAction::JOB_UPDATEMIDIQUANTISATION).MidiLoops = _midiLoops;

	_vstRack.AppendPendingJobs(jobs, Id(), *this);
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
	return AudioMixer::SaveOutputRoutes(_audioMixers);
}

audio::StereoRows LoopTake::PlaybackRoutesForExport() const
{
	// JAM route rows are indexed by recorded Loops. A MIDI-only take has
	// no such rows, but its instrument still renders through output mixers.
	const auto state = _AudioStateSnapshot();
	return AudioMixer::SaveOutputRoutes(state ? state->OutputMixers : _audioMixers);
}

void LoopTake::SetMasterGain(double value, bool reflect)
{
	_masterMixer->SetUnmutedLevel(value);
	if (reflect) _guiRack->GetMasterSlider()->SetValue(value, true);
}

double LoopTake::MasterLevelForExport() const
{
	return _masterMixer ? _masterMixer->UnmutedLevel() : AudioMixer::DefaultLevel;
}

std::vector<double> LoopTake::BusLevelsForExport() const
{
	const auto state = _AudioStateSnapshot();
	const auto& mixers = _audioMixers.empty() && state ? state->OutputMixers : _audioMixers;
	return AudioMixer::SaveBusLevels(mixers);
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
	auto candidate = routes;
	if (candidate.size() < _backAudioMixers.size()) candidate.resize(_backAudioMixers.size());
	if (!_CanRoute(_stereoLinks, candidate) ||
		!RackAudioRoutes::Restore(*_guiRack, _audioMixers, _backAudioMixers, routes, _guiRack->NumOutputChannels())) return false;
	if (!_backAudioMixers.empty()) _RefreshMix(true);
	if (!_stereoLinks.empty())
		if (auto owner = _routingStation.lock()) owner->RefreshStereoAvailability();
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
		stream.Arp = _midiLoops[i]->Arp();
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
		if (!loop->RestoreFromExport(stream.Loop) || (stream.Arp && !loop->SetArp(stream.Arp)))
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
	_arpClose = 0;
	_arpAttacks.clear();
	_midiLoops = std::move(restoredLoops);
	for (const auto& rack : _midiStreamRacks) vst::RackState::RetireChain(rack.Chain);
	_midiStreamRacks = std::move(restoredRacks);
	_midiLoopChannels = std::move(restoredChannels);
	_midiLoopDevices = std::move(restoredDevices);
	_midiRecordSeeds.clear();
	_midiOverdubSession.Reset();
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
		loop->SetQuantisation(ResolvedMidiQuantisation(), state.QuantisationTransportStartSamps,
			_ForcedMidiQuantisationEnabled(), midi::MidiLoop::GridUpdate::Restore);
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

bool LoopTake::FinishMidiRestore()
{
	// The loading owner has exclusive access. Publish before Station captures print inputs.
	return !_midiQuantisationUpdatePending.exchange(false, std::memory_order_acq_rel)
		|| _ApplyMidiQuantisation(_midiLoops, midi::MidiLoop::GridUpdate::Restore);
}

bool LoopTake::_ApplyMidiQuantisation(const MidiLoopSnapshot& loops, midi::MidiLoop::GridUpdate update)
{
	std::scoped_lock midiLock(_midiCaptureMutex);
	const auto settings = ResolvedMidiQuantisation();
	const auto displayLength = static_cast<std::uint32_t>(_recordedSampCount.load(std::memory_order_relaxed));
	bool applied = true;
	for (const auto& loop : loops)
	{
		if (!loop) continue;
		if (!loop->SetQuantisation(settings, MidiQuantisationTransportStartSamps(), _ForcedMidiQuantisationEnabled(), update)
			&& !loop->PreparationFailed()) applied = false;
		loop->QueueModelUpdateFromEvents(displayLength, true);
	}
	return applied;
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
				_ForcedMidiQuantisationEnabled()) && !loop->PreparationFailed())
				std::this_thread::yield();
	_midiLoopSnapshot.store(std::move(state), std::memory_order_release);
	_promotionTopologyGate.store(0u, std::memory_order_seq_cst);
	if (_automationTopologyChanged) _automationTopologyChanged();
}

void LoopTake::_PublishAudioState()
{
	auto state = std::make_shared<AudioState>();
	state->Loops.assign(_loops.begin(), _loops.end());
	state->LoopRoutes.reserve(state->Loops.size());
	const auto leafCount = static_cast<unsigned>(state->Loops.size());
	for (const auto& loop : state->Loops)
		state->LoopRoutes.push_back(loop ? Loop::RenderRoute{loop->LoopChannel(), loop->Mixer()->CopyBehaviour(leafCount)}
			: Loop::RenderRoute{});
	state->RecordInputChannels = _recordInputChannels;
    state->OrdinaryAudioCapture = _ordinaryAudioCapture && _triggerCaptureConfigured && _midiLoops.empty();
	state->AudioBuffers = _audioBuffers;
	const auto width = state->AudioBuffers.empty() ? std::max(2u, NumBusChannels())
		: static_cast<unsigned int>(state->AudioBuffers.size());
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
	else state->OutputMixers = _audioMixers;
	if (!_mix || state->AudioBuffers.empty())
	{
		_mix = std::make_shared<audio::RackMix>();
		const auto rows = AudioMixer::SaveOutputRoutes(state->OutputMixers);
		_mix->Publish(_stereoLinks.empty() ? std::vector<double>{} : _ChannelLevels(), &rows);
		_guiRack->SetStereoLinks(_stereoLinks, _ChannelLevels());
	}
	state->Mix = _mix;
	_PrepareScratch(*state, width);
	_audioState.store(state, std::memory_order_release);
	if (_automationTopologyChanged) _automationTopologyChanged();
}

void LoopTake::_PrepareScratch(AudioState& state, unsigned width) const
{
	auto renderWidth = width;
	if (const auto chain = _vstRack.ActiveChain())
		for (std::size_t index=0u;index<chain->NumPlugins();++index)
			if (const auto plugin=chain->GetPlugin(index)) renderWidth=std::max(renderWidth,plugin->HostedChannelCount());
	vst::PreparePlanarScratch(state.VstBlockScratch, state.VstBlockPtrs, renderWidth);
	vst::PreparePlanarScratch(state.InstrumentScratch, state.InstrumentPtrs, renderWidth);
}

void LoopTake::_ArrangeChildren()
{
	_takeVisuals.Arrange(_backLoops, _midiLoops, _sizeParams.Size, GetSize().Height);
}

GuiRackParams LoopTake::_GetRackParams(utils::Size2d size)
{
	GuiRackParams rackParams;
	rackParams.EnableVstControl = true;
	rackParams.FxSends = GuiRackParams::Sends::TakeAndLoops;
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
	if (_midiOverdubSession.Active())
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

void LoopTake::_RequestMidiQuantisationUpdate() noexcept
{
	// A grid receipt can arrive after this take's commit. Publish the work
	// before marking the take dirty so the next commit will collect it.
	_midiQuantisationUpdatePending.store(true, std::memory_order_release);
	_changesMade.store(true, std::memory_order_release);
}

void LoopTake::SetMidiQuantisation(const midi::MidiQuantisationSettings& settings) noexcept
{
	const auto previous = MidiQuantisation();
	_midiQuantisationPacked.store(settings.Pack(), std::memory_order_release);
	_ApplyAudioPhaseOffset();

	if (previous != settings)
		_RequestMidiQuantisationUpdate();
}

bool LoopTake::TryEditMidiGrid(const midi::MidiQuantisationSettings& settings,
	const midi::MidiLoop* target, std::string* refusal)
{
	std::scoped_lock lock(_midiCaptureMutex);
	if (_localMasterQuantisationPrepared.load() || (target && (!HasSettledPlayback()
		|| !std::ranges::any_of(_midiLoops, [target](const auto& loop) { return loop.get() == target; }))))
		return false;

	// Grid work driven by the clock still uses SetMidiQuantisation. Only an
	// interactive edit may be vetoed by an individual stream.
	if (!std::ranges::any_of(_midiLoops, [](const auto& loop) { return loop && loop->Arp(); }))
	{
		SetMidiQuantisation(settings);
		return true;
	}
	const auto resolved = _ResolvedMidiQuantisation(settings);
	const auto start = MidiQuantisationTransportStartSamps();
	const auto forced = _ForcedMidiQuantisationEnabled();
	for (std::size_t i = 0; i < _midiLoops.size(); ++i)
	{
		const auto& loop = _midiLoops[i];
		if (!loop) continue;
		if (!ArpFrozen(*loop) && loop->PrepareQuantisation(resolved, start, forced)) continue;
		for (const auto& sibling : _midiLoops)
			if (sibling) sibling->CancelPreparedQuantisationOnOwner();
		if (refusal) *refusal = "Take DIV unchanged (stream " + std::to_string(i + 1) + "): " +
			(loop->AllocationFailed() ? "out of memory" : loop->LastPreparationTooDense()
				? "try a coarser DIV" : "busy or frozen");
		return false;
	}
	// No fallible work after admission. The capture mutex also serializes
	// save, source replacement, and preparation of a new master.
	_gridHandoff.fetch_add(1);
	for (const auto& loop : _midiLoops)
		if (loop)
		{
			loop->ActivatePreparedQuantisationAtAudioBoundary();
			loop->CompletePreparedQuantisationOnOwner();
		}
	_gridHandoff.fetch_add(1);
	SetMidiQuantisation(settings);
	return true;
}

void LoopTake::SetMidiQuantisationFromUserEdit(const midi::MidiQuantisationSettings& settings) noexcept
{
	if (!TryEditMidiGrid(settings)) return;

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
        _RequestMidiQuantisationUpdate();
}

void LoopTake::SetMidiQuantisationInheritedPhaseOffset(std::int32_t offsetSamps) noexcept
{
	const auto previous = ResolvedMidiQuantisation();
	_midiInheritedPhaseOffsetSamps.store(offsetSamps, std::memory_order_release);
	_ApplyAudioPhaseOffset();
	const auto updated = ResolvedMidiQuantisation();

	if (previous != updated)
		_RequestMidiQuantisationUpdate();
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

bool LoopTake::IsCompletedRecordingAtAudioBoundary(const RenderState& render) const noexcept
{
	// Owner-side deletion can be reconciling _loops after audio has adopted the new render.
	if (_state.load(std::memory_order_acquire) != STATE_PLAYING || IsCaptureCancelled()) return false;
	return MidiLoopLengthSamps() || (render.Audio && std::ranges::any_of(render.Audio->Loops,
		[](const auto& loop) { return loop && loop->LoopLength(); }));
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
        _RequestMidiQuantisationUpdate();
}

void LoopTake::SetTransportMidiBaseGrid(std::uint32_t interval, std::uint32_t divisions, double masterRecordingRate) noexcept
{
	SetMidiBaseGrid(interval, divisions);
	_midiBaseGridRecordingRate.store(masterRecordingRate, std::memory_order_release);
	_RequestMidiQuantisationUpdate();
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
	_RequestMidiQuantisationUpdate();
}

void LoopTake::_InitMidiOverdubSession(std::shared_ptr<LoopTake> sourceTake)
{
	_midiOverdubSession.Begin(_midiLoops.size());
	if (!_midiOverdubSession.Active() || !sourceTake)
		return;

	const auto& sourceLoops = sourceTake->GetMidiLoops();
	const auto& sourceChannels = sourceTake->MidiLoopChannels();
	const auto& sourceDevices = sourceTake->MidiLoopDevices();
	std::vector<bool> inherited(sourceLoops.size());

	for (std::size_t targetIndex = 0u; targetIndex < _midiLoops.size(); ++targetIndex)
	{
		const auto targetChannel = (targetIndex < _midiLoopChannels.size()) ? _midiLoopChannels[targetIndex] : 0u;
		const auto targetDevice = (targetIndex < _midiLoopDevices.size()) ? _midiLoopDevices[targetIndex] : std::string();

		std::optional<std::size_t> sourceIndex;
		std::optional<std::size_t> nameless;
		std::optional<std::size_t> sameChannel;
		for (std::size_t index = 0; index < sourceLoops.size(); ++index)
		{
			if (index >= sourceChannels.size() || sourceChannels[index] != targetChannel) continue;
			if (!sameChannel) sameChannel = index;
			if (index >= sourceDevices.size()) continue;
			if (sourceDevices[index] == targetDevice)
			{
				sourceIndex = index;
				break;
			}
			if (!nameless && sourceDevices[index].empty()) nameless = index;
		}
		if (!sourceIndex) sourceIndex = nameless ? nameless : sameChannel;

		if (!sourceIndex.has_value())
			continue;

		auto sourceLoop = sourceLoops[sourceIndex.value()];
		if (!sourceLoop)
			continue;

		auto length = sourceLoop->LoopLengthSamps();
		if (length == 0u) length = static_cast<std::uint32_t>(sourceTake->VisualLoopLengthSamps());
		const auto playIndex = static_cast<std::uint32_t>(sourceTake->_midiVisualPlayIndex.load(std::memory_order_relaxed));
		const auto start = _triggerCaptureConfigured && _midiRecordStartSample
			? sourceTake->_MidiPhaseAtDeviceSample(*_midiRecordStartSample - _triggerCaptureTiming.SeamSamps, length)
			: std::optional<unsigned long>{ length ? playIndex % length : 0u };
		if (!start) { CancelCapture(true); return; }
		// Legacy channel fallback can copy raw notes to multiple devices.
		// Only an exact pairing or a unique fallback may inherit the phrase.
		const bool exact = *sourceIndex < sourceDevices.size() && sourceDevices[*sourceIndex] == targetDevice;
		const bool unique = std::ranges::count(_midiLoopChannels, targetChannel) == 1
			&& std::ranges::count(sourceChannels, targetChannel) == 1;
		const bool inherit = !inherited[*sourceIndex] && (exact || unique);
		if (inherit) inherited[*sourceIndex] = true;
		if (inherit && !sourceLoop->Id().empty() && sourceLoop->Id() == sourceTake->CapturedMidiStreamId()
			&& sourceTake->PreparedVstChain() && sourceTake->_rackOverdubTarget.expired())
		{
			_rackOverdubSource = sourceTake;
			_rackOriginalStream = sourceLoop;
			_rackOverdubStream = _midiLoops[targetIndex];
			sourceTake->_rackOverdubChannel = targetChannel;
			sourceTake->_rackOverdubTarget = std::dynamic_pointer_cast<LoopTake>(Sharable::shared_from_this());
		}
		_midiOverdubSession.SetSource(targetIndex, *sourceLoop, length, static_cast<std::uint32_t>(*start), inherit);
		if (_midiOverdubSession.SourceArp(targetIndex))
		{
			// Carry the musical subdivision only. The replacement owns its anchors.
			auto grid = MidiQuantisation();
			grid.Fraction = sourceTake->MidiQuantisation().Fraction;
			SetMidiQuantisation(grid);
		}
	}
}

std::span<const midi::MidiEvent> LoopTake::_MergeMidiOverdub(std::size_t loopIndex,
	std::uint32_t targetLoopLength, bool includeOpenPunchWindow) noexcept
{
	if (_loggingConfig.Ui != "verbose" || !_midiOverdubSession.HasLoop(loopIndex) || !targetLoopLength)
		return _midiOverdubSession.Merge(loopIndex, targetLoopLength, includeOpenPunchWindow);

	midi::MidiOverdubSession::MergeDiagnostics diagnostics;
	const auto events = _midiOverdubSession.Merge(loopIndex, targetLoopLength, includeOpenPunchWindow, &diagnostics);
	std::cout << "MIDI overdub merge: take=" << _id
		<< " loopIndex=" << loopIndex
		<< " sourceStart=" << diagnostics.SourceStart
		<< " sourceEvents=" << diagnostics.SourceCount
		<< " rebasedSourceEvents=" << diagnostics.RebasedSourceCount
		<< " liveEvents=" << diagnostics.LiveCount
		<< " merged=" << events.size();
	if (diagnostics.SourceSample)
		std::cout << " sourceSample=" << diagnostics.SourceSample->first << "->" << diagnostics.SourceSample->second;
	if (diagnostics.LiveSample)
		std::cout << " liveSample=" << *diagnostics.LiveSample;
	std::cout << '\n';
	return events;
}

void LoopTake::_RefreshMidiOverdubPreview(std::uint32_t displayLength) noexcept
{
	if (!_midiOverdubSession.Active())
		return;

	for (std::size_t loopIndex = 0u; loopIndex < _midiLoops.size(); ++loopIndex)
	{
		auto midiLoop = _midiLoops[loopIndex];
		if (!midiLoop)
			continue;

		midiLoop->StartRecord();
		for (const auto& event : _MergeMidiOverdub(loopIndex, displayLength, true))
			midiLoop->AppendEventForBuild(event);
	}
}

void LoopTake::_FinalizeMidiOverdubLoop(std::size_t loopIndex, std::uint32_t targetLoopLength)
{
	if (!_midiOverdubSession.HasLoop(loopIndex) || loopIndex >= _midiLoops.size())
		return;

	auto midiLoop = _midiLoops[loopIndex];
	if (!midiLoop)
		return;

	const auto events = _MergeMidiOverdub(loopIndex, targetLoopLength, false);
	if (_midiOverdubSession.Overflowed()) { CancelCapture(true); return; }
	if (loopIndex < _arpAttacks.size())
		if (const auto hit = _midiOverdubSession.LastAttack(loopIndex))
			_arpAttacks[loopIndex].push_back(*hit);
	if (_triggerCaptureConfigured)
    {
        midiLoop->StartRecord();
        for (const auto& event : events) midiLoop->AppendEventForBuild(event);
        midiLoop->NormalizeTriggerCapture(targetLoopLength, _MidiCaptureRotation());
        midiLoop->InheritArp(_midiOverdubSession.SourceArp(loopIndex));
        midiLoop->EndRecord(targetLoopLength, _midiRecordStartSample.value_or(0u));
    }
    else
	{
		midiLoop->InheritArp(_midiOverdubSession.SourceArp(loopIndex));
		midiLoop->ReplaceRecordedEvents(events.data(), events.size(), targetLoopLength);
	}
	midiLoop->QueueModelUpdateFromEvents(targetLoopLength, true);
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

vst::ChildRackState::Format LoopTake::_VstRackFormat() const
{
	auto hostChannels = NumInputChannels(Audible::AUDIOSOURCE_LOOPS);
	if (hostChannels == 0u) hostChannels = std::max(2u, NumBusChannels());
	return { _sampleRate, _lastBufSize, hostChannels, vst::HostedLayoutMode::Exact };
}

bool LoopTake::ReconfigureVstFormat(float sampleRate, unsigned int blockSize)
{
	if (!_vstRack.ReconfigureVstFormat(sampleRate, blockSize)) return false;
	for (const auto& rack : _midiStreamRacks)
		if (rack.Chain && !rack.Chain->ReconfigureAudioFormat(sampleRate, blockSize)) return false;
	return _ReconfigureChildVstFormats(_loops, _backLoops, sampleRate, blockSize);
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
	_takeVisuals.SetParentScale(_loops, scale);
}

void LoopTake::ForceUnloadAllVstPlugins()
{
	_vstRack.UnloadAll();
	for (auto& rack : _midiStreamRacks) vst::RackState::RetireChain(std::move(rack.Chain));
	_midiStreamRacks.clear();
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

std::string LoopTake::LoadVstPlugin(std::wstring path, std::vector<std::uint8_t> initialState)
{
	const auto id = _vstRack.LoadVstPlugin(std::move(path), std::move(initialState));
	if (!id.empty()) _changesMade = true;
	return id;
}

vst::VstRackSlot LoopTake::GetVstRackSlot() const
{
	return _vstRack.GetVstRackSlot();
}

bool LoopTake::LoadManagedVstPlugin(std::wstring path, const std::string& identity)
{
	const bool accepted = _vstRack.LoadManagedVstPlugin(std::move(path), identity);
	if (accepted) _changesMade = true;
	return accepted;
}

bool LoopTake::UnloadManagedVstPlugin(const std::string& identity)
{
	const bool accepted = _vstRack.UnloadManagedVstPlugin(identity);
	if (accepted) _changesMade = true;
	return accepted;
}

bool LoopTake::LoadVstPluginSynchronously(io::JamFile::VstEntry saved, bool retainUnavailable)
{
	return _vstRack.LoadVstPluginSynchronously(std::move(saved), _VstRackFormat(), Id(), retainUnavailable);
}

void LoopTake::UnloadVstPlugin(std::size_t index)
{
	_vstRack.UnloadVstPlugin(index);
	_changesMade = true;
}

void LoopTake::SetAutomationTopologyChangedCallback(std::function<void()> changed)
{
	_automationTopologyChanged = std::move(changed);
	for (const auto& loop : _loops) if (loop) loop->SetAutomationTopologyChangedCallback(_automationTopologyChanged);
	for (const auto& loop : _backLoops) if (loop) loop->SetAutomationTopologyChangedCallback(_automationTopologyChanged);
}

std::shared_ptr<vst::IVstPlugin> LoopTake::GetVstPlugin(std::size_t index) const
{
	return _vstRack.GetVstPlugin(index);
}

std::vector<io::JamFile::VstEntry> LoopTake::VstEntries(const vst::SavedStateLookup* savedState) const
{
	return _vstRack.VstEntries(savedState);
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
	return _vstRack.GetVstRackSlots(offset);
}

bool LoopTake::MoveVstSlot(const vst::RackMove& move)
{
	const bool accepted = _vstRack.MoveSlot(move, vst::RackMove::Scope::Take, Id());
	if (accepted) _changesMade = true;
	return accepted;
}

std::string_view LoopTake::PendingProjectChangeAfterReadersStopped() const noexcept
{
	if (!PlaybackRateAligned()) return "playback rate alignment";
	if (FirstMasterActivationPending()) return "master activation";
	if (_flipLoopBuffer || _loopsNeedUpdating.load()) return "loop edits";
	if (_pendingCompletionGeneration.load() || _recordingPlaybackRatePending.load()) return "recording completion";
	if (_midiQuantisationUpdatePending.load()) return "MIDI quantisation";
	if (_desiredLocalTransportOffsetSamps.load() != _appliedLocalTransportOffsetSamps) return "transport offset";
	if (_pendingTimingCorrectionSamps.load() != 0) return "timing correction";
	if (_sharedPlaybackTrajectoryActive.load() && _desiredSharedPlaybackOffset.load() != _appliedSharedPlaybackOffset)
		return "phase offset";
	return {};
}

double LoopTake::MidiPhaseAfterReadersStopped(unsigned long length) const noexcept
{
	// The active trajectory already absorbed the shared phase. Before its
	// first block, mirror the integer branch of ReadPreparedMidiBlock.
	if (_hasPlaybackRateBlock)
		return ninjam::PositiveModulo(_midiSourceWhole, length) + _midiSourceFraction;
	return static_cast<double>(_midiVisualPlayIndex.load()) - ResolvedMidiQuantisation().PhaseOffsetSamps;
}

bool engine::LoopTake::HasCompletedTimingMaterial() const
{
	return HasSettledPlayback() && TimingMaterialForRestore().second > 0ul;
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
	const bool accepted = _vstRack.InstallCapturedRack(rack, channel, std::move(streamId), chain, publish);
	if (accepted) _changesMade = true;
	return accepted;
}

void LoopTake::ReleaseReturnedRack(const std::shared_ptr<vst::VstChain>& chain)
{
	_vstRack.ReleaseReturnedRack(chain);
}

bool LoopTake::_MidiRoutingChanged(bool accepted)
{
	if (!accepted) return false;
	_changesMade = true;
	if (_automationTopologyChanged) _automationTopologyChanged();
	return true;
}

void LoopTake::SetAllowedMidiChannels(const std::vector<int>& channels)
{
	_vstRack.SetAllowedMidiChannels(channels);
	_MidiRoutingChanged();
}

bool LoopTake::SetMidiChannelRoutes(std::array<midi::MidiChannelRoute,16> routes, std::uint64_t revision)
{
	return _MidiRoutingChanged(_vstRack.SetMidiChannelRoutes(std::move(routes), revision));
}

bool LoopTake::RestoreMidiRouting(const std::vector<int>& channels, std::array<midi::MidiChannelRoute,16> routes)
{
	return _MidiRoutingChanged(_vstRack.RestoreMidiRouting(channels, std::move(routes)));
}

std::shared_ptr<const LoopTake::RenderState> LoopTake::PrepareRenderState(std::span<const RackOutputDelay> outputDelays, const ChildEdit* edit) const
{
	auto state = std::make_shared<RenderState>();
	state->Audio = edit ? edit->Audio : _AudioStateSnapshot();
	state->Chain = _vstRack.ActiveChain();
	if (!_rackOverdubTarget.expired()) state->OverdubChannel = _rackOverdubChannel;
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
	// Wire replaces earlier material on a bus. A repeated wire or a wire
	// following a mixed source cannot be isolated by an additive child sum.
	std::set<unsigned> written;
	if (state->Audio)
		for (const auto& loop : state->Audio->Loops)
		{
			if (const auto& wiring = state->Audio->LoopRoutes[state->LoopChains.size()].Wiring)
			{
				const auto mix = wiring->GetParams();
				if (const auto* pan = std::get_if<audio::PanMixBehaviourParams>(&mix))
				{
					for (unsigned i = 0; i < pan->ChannelLevels.size(); ++i)
						if (pan->ChannelLevels[i]) written.insert(i);
				}
				else if (const auto* wire = std::get_if<audio::WireMixBehaviourParams>(&mix))
					for (auto bus : wire->Channels)
						if (!written.insert(bus).second) state->IndependentLoops = false;
			}
			state->LoopChains.push_back(loop ? loop->PreparedVstChain() : nullptr);
			const auto leafDelay = delayFor(state->LoopChains.back());
			state->LoopOutputDelays.push_back(leafDelay ? leafDelay->Compensation : nullptr);
			state->LoopOutputPathLatencySamps.push_back(outputPath(leafDelay));
			if (takeDelay && state->LoopChains.back()) includeChildPath(*state->LoopChains.back());
		}
	state->MidiSources = edit ? edit->Streams : GetMidiLoopSnapshot();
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
			vst::PreparePlanarScratch(lane.Samples, lane.Channels, width);
			vst::PreparePlanarScratch(lane.InstrumentSamples, lane.InstrumentChannels, width);
		}
	return state;
}


std::vector<double> LoopTake::_ChannelLevels() const
{
	std::vector<double> levels;
	for (const auto& loop : _backLoops) levels.push_back(loop->Mixer()->UnmutedLevel());
	return levels;
}

bool LoopTake::_CanRoute(const StereoLinks& links, const StereoRows& rows) const
{
	if (!StereoLayout::Compatible(links, rows, _guiRack->NumOutputChannels())) return false;
	const auto station = _routingStation.lock();
	return !station || station->AcceptsStereoSends(this, links, rows);
}

std::string LoopTake::_LinkError(unsigned left) const
{
	if (std::ranges::find(_stereoLinks, left, &StereoLink::Left) != _stereoLinks.end()) return {};
	auto candidate = _stereoLinks;
	if (!RackAudioRoutes::Propose(candidate, left, _ChannelLevels()))
		return "Adjacent link or unsupported channel gain";
	for (auto i : {left, left + 1})
	{
		const auto mix = _backLoops[i]->Mixer()->GetBehaviourParams();
		if (const auto* pan = std::get_if<audio::PanMixBehaviourParams>(&mix))
		{
			if (i < pan->ChannelLevels.size() && pan->ChannelLevels[i] != 0 &&
				std::ranges::count_if(pan->ChannelLevels, [](float level) { return level != 0; }) == 1) continue;
		}
		else if (const auto* wire = std::get_if<WireMixBehaviourParams>(&mix);
			wire && wire->Channels.size() == 1 && wire->Channels.front() == i) continue;
		return "Loop " + std::to_string(i + 1) + " must feed only its own lane";
	}
	const auto rows = AudioMixer::SaveOutputRoutes(_backAudioMixers);
	if (!StereoLayout::Compatible(candidate, rows, _guiRack->NumOutputChannels()))
		return "Route both channels to consecutive buses in L/R order";
	if (const auto station = _routingStation.lock(); station && !station->AcceptsStereoSends(this, candidate, rows))
		return "Bus pair overlaps a Station or take link";
	return {};
}

bool LoopTake::ToggleStereoLink(unsigned left)
{
	if (!_LinkError(left).empty()) return false;
	auto existing = std::ranges::find(_stereoLinks, left, &StereoLink::Left);
	if (existing != _stereoLinks.end())
	{
		_stereoLinks.erase(existing);
		std::erase(_capturePairs, left);
	}
	else
	{
		RackAudioRoutes::Propose(_stereoLinks, left, _ChannelLevels());
	}
	_RefreshMix(false);
	if (auto owner = _routingStation.lock()) owner->RefreshStereoAvailability();
	return true;
}

bool LoopTake::RestoreStereoLinks(StereoLinks links)
{
	if (!StereoLayout::ValidLevels(links, _ChannelLevels()) ||
		!_CanRoute(links, AudioMixer::SaveOutputRoutes(_backAudioMixers))) return false;
	_stereoLinks = std::move(links);
	_RefreshMix(false);
	if (auto owner = _routingStation.lock()) owner->RefreshStereoAvailability();
	return true;
}

void LoopTake::RestoreStereoGain(unsigned left, double l, double r)
{
	// A newly linked pair can have more precision than its float balance.
	if (PendingChildMembership() || left >= _loops.size() || left + 1 >= _loops.size() ||
		std::ranges::find(_stereoLinks, left, &StereoLink::Left) == _stereoLinks.end()) return;
	_loops[left]->Mixer()->SetUnmutedLevel(l);
	_loops[left + 1]->Mixer()->SetUnmutedLevel(r);
	_guiRack->GetChannelSlider(left)->SynchronizeValueFromOwner((std::max)(l, r));
	if (_mix) _mix->Publish(_ChannelLevels());
}

bool LoopTake::SetChannelControl(unsigned channel, double value)
{
	std::vector<std::shared_ptr<AudioMixer>> bank;
	bank.reserve(_backLoops.size());
	for (const auto& loop : _backLoops) bank.push_back(loop->Mixer());
	if (!RackAudioRoutes::Adjust(*_guiRack, _stereoLinks, bank, channel, value)) return false;
	if (!_stereoLinks.empty() && !_flipLoopBuffer && _mix) _mix->Publish(_ChannelLevels());
	return true;
}

void LoopTake::_RefreshMix(bool routesChanged)
{
	const auto levels = _ChannelLevels();
	_guiRack->SetStereoLinks(_stereoLinks, levels);
	if (_flipLoopBuffer || !_mix) return;
	const auto rows = routesChanged ? AudioMixer::SaveOutputRoutes(_backAudioMixers) : StereoRows{};
	_mix->Publish(_stereoLinks.empty() ? std::vector<double>{} : levels, routesChanged ? &rows : nullptr);
}

bool LoopTake::ReserveStereoBuses(std::vector<unsigned>& gaps) const
{
	return _stereoLinks.empty() || IsCaptureCancelled() ||
		StereoLayout::ReserveDestinations(gaps, _stereoLinks, AudioMixer::SaveOutputRoutes(_backAudioMixers));
}

std::vector<unsigned> LoopTake::ConsumeRecordedStereoBuses()
{
	// Only fresh recordings stage pairs. Wait for the capture tail and child
	// publication, then use the committed sends once, even if a bus is opted out.
	if (_capturePairs.empty()) return {};
	if (IsCaptureCancelled())
	{
		_capturePairs.clear();
		return {};
	}
	if (!IsCompletedRecording() || HasPendingTriggerCapture()) return {};
	std::vector<unsigned> buses;
	for (auto left : _capturePairs)
		if (left < _audioMixers.size() && _audioMixers[left])
			for (auto bus : _audioMixers[left]->RoutedOutputs()) buses.push_back(bus);
	_capturePairs.clear();
	return buses;
}

void LoopTake::StageCaptureLinks(const std::vector<unsigned>& slots)
{
	if (slots.empty()) return;
	StereoLinks links;
	for (auto left : slots) links.push_back({left, 0.f});
	if (!StereoLayout::Valid(links, _backLoops.size())) return;
	auto rows = AudioMixer::SaveOutputRoutes(_backAudioMixers);
	for (auto left : slots)
	{
		rows[left].clear();
		rows[left + 1].clear();
	}
	auto assign = [&](unsigned left, unsigned bus) {
		if (bus >= NumBusChannels() || NumBusChannels() - bus < 2) return false;
		rows[left] = {bus};
		rows[left + 1] = {bus + 1};
		if (_CanRoute(links, rows)) return true;
		rows[left].clear();
		rows[left + 1].clear();
		return false;
	};
	for (auto left : slots) assign(left, left);
	for (auto left : slots)
	{
		if (!rows[left].empty()) continue;
		// Only a 2/3 reservation can overlap the 1/2 fallback. Sharing that
		// exact pair is legal, even if the Station controls were split later.
		if (!assign(left, 0u) && !assign(left, 1u))
			std::cout << "[Audio] No compatible stereo buses for Loop pair " << left + 1 << "/" << left + 2 << '\n';
	}
	if (RestoreAudioRoutes(rows) && RestoreStereoLinks(links)) _capturePairs = slots;
}

std::vector<LoopTake::ArpStream> LoopTake::ArpStreams() const
{
	std::scoped_lock lock(_midiCaptureMutex);
	std::vector<ArpStream> result;
	if (IsCaptureCancelled()) return result;
	for (std::size_t i = 0; i < _midiLoops.size(); ++i)
	{
		const auto& stream = _midiLoops[i];
		if (!stream || i >= _midiLoopChannels.size() || i >= _midiLoopDevices.size()) continue;
		auto last = _midiOverdubSession.LastAttack(i);
		if (i < _arpAttacks.size() && !_arpAttacks[i].empty()) last = _arpAttacks[i].back();
		result.push_back({stream, _midiLoopDevices[i], _midiLoopChannels[i], _arpClose,
			last, _arpClose && !HasSettledPlayback()});
	}
	return result;
}

bool LoopTake::ArpFrozen(const midi::MidiLoop& stream) const
{
	if (auto station = _routingStation.lock(); station && (station->HasFrozenRack() || station->FrozenMidiInput(stream)))
		return true;
	if (const auto chain = PreparedVstChain(); chain && chain->Freeze().Frozen()) return true;
	for (const auto& rack : _midiStreamRacks)
		if (rack.Stream.get() == &stream && rack.Chain && rack.Chain->Freeze().Frozen()) return true;
	return false;
}

bool LoopTake::PublishArp(const std::shared_ptr<midi::MidiLoop>& loop, const std::optional<midi::ArpPattern>& pattern)
{
	std::scoped_lock lock(_midiCaptureMutex);
	if (!HasSettledPlayback() || !loop || ArpFrozen(*loop) || !std::ranges::count(_midiLoops, loop) || !loop->SetArp(pattern))
		return false;
	_changesMade = true;
	return true;
}
