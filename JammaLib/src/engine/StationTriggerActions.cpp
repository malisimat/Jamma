#include "Station.h"
#include "Quantiser.h"
#include "FreezeOperation.h"
#include "TriggerCaptureTiming.h"
#include "../midi/MidiBlockTiming.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <numeric>
#include <tuple>
#include <utility>

using namespace engine;
using actions::ActionResult;
using actions::TriggerAction;

class Station::TriggerOperation
{
public:
	TriggerOperation(Station& station, const TriggerAction& action);
	ActionResult Run();

private:
	ActionResult StartCapture();
	ActionResult FinishCapture();
	ActionResult Punch();
	ActionResult Ditch(TakeRemoval reason);
	void PublishAccepted(const ActionResult& result) const;
	void LogAccepted(const ActionResult& result) const;
	void LogRecordingEnd(const utils::Timer::TransportObservation& clockBefore, unsigned int grainBefore,
		unsigned long length, unsigned long midiBefore, int midiError, unsigned int endTail) const;

	std::uint32_t CaptureDeviceSample() const noexcept;
	std::uint64_t CaptureTransportStart() const noexcept;
	std::optional<TriggerCaptureTiming> ResolveCaptureTiming(bool returningAudio) const;
	bool AdmitCaptureLength(unsigned long length);
	utils::Timer::RecordingSeed InferRecordingSeed(unsigned long length,
		const std::optional<io::UserConfig>& config, const std::optional<audio::AudioStreamParams>& params) const;
	std::tuple<unsigned long, int> QuantiseCaptureLength(unsigned long length, utils::Timer& clock, bool overdub) const;

	static ActionResult Handled(actions::ActionResultType type = actions::ACTIONRESULT_DEFAULT);
	static const char* ActionLabel(TriggerAction::TriggerActionType type) noexcept;
	static const char* StateLabel(StationVisualState state) noexcept;

	Station& _station;
	const TriggerAction& _action;
	std::shared_ptr<LoopTake> _target;
	const std::size_t _priorAudioLoops;
	const std::size_t _priorMidiLoops;
	const std::shared_ptr<const utils::Timer::RecordingSeed> _pendingSeed;
	unsigned long _completedLength = 0ul;
	long long _completedErrorSamps = 0;
};

ActionResult Station::OnAction(TriggerAction action)
{
	if (MembershipRemoving()) return ActionResult::NoAction();
	// Allow completion and punch actions to finish after a station is hidden or disabled.
	const bool starting = action.ActionType == TriggerAction::TRIGGER_REC_START ||
		action.ActionType == TriggerAction::TRIGGER_OVERDUB_START;
	if (starting && (!_isEnabled || !_isVisible)) return ActionResult::NoAction();

	return TriggerOperation(*this, action).Run();
}

Station::TriggerOperation::TriggerOperation(Station& station, const TriggerAction& action)
	: _station(station),
	_action(action),
	_target(station._TryGetTake(action.TargetId).value_or(nullptr)),
	_priorAudioLoops(_target ? _target->GetLoops().size() : 0u),
	_priorMidiLoops(_target ? _target->GetMidiLoops().size() : 0u),
	_pendingSeed(station._clock ? station._clock->PendingRecordingSeedOnOwner() : nullptr)
{
}

ActionResult Station::TriggerOperation::Run()
{
	auto result = ActionResult::NoAction();
	switch (_action.ActionType)
	{
	case TriggerAction::TRIGGER_REC_START:
	case TriggerAction::TRIGGER_OVERDUB_START:
		result = StartCapture();
		break;
	case TriggerAction::TRIGGER_REC_END:
	case TriggerAction::TRIGGER_OVERDUB_END:
		result = FinishCapture();
		break;
	case TriggerAction::TRIGGER_PUNCHIN_START:
		[[fallthrough]];
	case TriggerAction::TRIGGER_PUNCHIN_END:
		result = Punch();
		break;
	case TriggerAction::TRIGGER_DITCH:
		result = Ditch(_action.IsSourceLossCancellation ? TakeRemoval::SourceLoss : TakeRemoval::PerformanceDitch);
		break;
	case TriggerAction::TRIGGER_DITCH_UNMUTE:
		if (_target) _target->UnMute();
		result = Handled();
		break;
	}
	if (result.IsEaten) PublishAccepted(result);
	return result;
}

std::uint32_t Station::TriggerOperation::CaptureDeviceSample() const noexcept
{
	return _station._captureDeviceBoundary.load(std::memory_order_acquire);
}

std::uint64_t Station::TriggerOperation::CaptureTransportStart() const noexcept
{
	const auto pendingElapsed = _pendingSeed ? static_cast<std::int32_t>(
		CaptureDeviceSample() - _pendingSeed->RecordOrigin) : 0;
	const auto absoluteSample = _pendingSeed ? static_cast<std::uint64_t>((std::max)(0, pendingElapsed)) :
		(_station._clock ? _station._clock->AbsoluteSamplePos() : 0ul);
	const auto start = static_cast<std::int64_t>(absoluteSample) + _station.TransportOffsetSamps();
	return start < 0 ? 0ull : static_cast<std::uint64_t>(start);
}

std::optional<TriggerCaptureTiming> Station::TriggerOperation::ResolveCaptureTiming(bool returningAudio) const
{
	const auto config = _action.GetUserConfig();
	const auto params = _action.GetAudioParams();
	const auto rate = _ResolveSampleRate(config, params);
	const auto delay = io::UserConfig::TriggerPreDelaySamples(_action.PreDelayMs, rate);
	const auto capacity = io::UserConfig::TriggerHistorySamples(rate);
	if (!delay || !capacity) return std::nullopt;

	TriggerCaptureTiming timing;
	timing.TriggerSample = _action.MidiSample.value_or(CaptureDeviceSample());
	timing.DelaySamps = *delay;
	if (_pendingSeed) timing.PendingMasterDeviceOrigin = _pendingSeed->RecordOrigin;
	if (_station._midiFormatEpochKnown.load(std::memory_order_acquire) &&
		!_station._captureMusicalHistory.load(std::memory_order_acquire))
	{
		// Sample the device/transport pair together when there is no musical history.
		for (unsigned int attempt = 0u; attempt < 4u; ++attempt)
		{
			const auto before = _station._captureBoundaryRevision.load(std::memory_order_seq_cst);
			if (before & 1u) continue;
			const auto device = _station._captureDeviceBoundary.load(std::memory_order_seq_cst);
			const auto absolute = _station._captureAbsoluteBoundary.load(std::memory_order_seq_cst);
			const auto after = _station._captureBoundaryRevision.load(std::memory_order_seq_cst);
			if (before != after) continue;
			const auto transportAbsolute = _pendingSeed
				? midi::MidiSampleDelta(device, _pendingSeed->RecordOrigin) : static_cast<std::int64_t>(absolute);
			timing.ContentTransportOrigin = transportAbsolute
				- midi::MidiSampleDelta(device, *timing.TriggerSample) - timing.DelaySamps;
			break;
		}
		if (!timing.ContentTransportOrigin) return std::nullopt;
	}
	timing.CapacitySamps = *capacity;
	const auto inputLatency = params ? params->InputLatency : 0u;
	timing.SourceAgeSamps = (std::max)(inputLatency, constants::MaxLoopFadeSamps + *capacity);
	if (timing.SourceAgeSamps > static_cast<unsigned int>((std::numeric_limits<std::int32_t>::max)()))
		return std::nullopt;
	const auto guard = static_cast<std::uint32_t>((static_cast<std::uint64_t>(rate) * 10u + 999u) / 1000u);
	timing.SeamSamps = *delay > 0 ? (std::min)(*capacity, static_cast<unsigned int>(*delay) + guard) : 0u;
	const auto sourceHistoryWindow = static_cast<std::uint64_t>(rate) * 2u + constants::MaxLoopFadeSamps + 128u;
	const auto program = params ? params->ProgramDelay : 0u;
	if (returningAudio && program &&
		static_cast<std::uint64_t>(timing.SourceAgeSamps) + params->OutputLatency + program + 128u >
		(std::min)(sourceHistoryWindow, static_cast<std::uint64_t>((std::numeric_limits<long>::max)())))
	{
		std::cout << "[Audio] Overdub rejected: heard output exceeds available source history\n";
		return std::nullopt;
	}
	if (static_cast<std::uint64_t>(timing.SourceAgeSamps) + timing.SeamSamps + 128u > sourceHistoryWindow)
		return std::nullopt; // Reject before creating material; the callback cannot grow history.

	const auto earliest = *timing.TriggerSample - timing.SeamSamps;
	if (!_action.InputChannels.empty() && _station._captureHistoryEpochKnown.load(std::memory_order_acquire) &&
		midi::MidiSampleDelta(earliest, _station._captureEarliestPhysicalSample.load(std::memory_order_relaxed)) < 0)
	{
		std::cout << "[Audio] Capture rejected: requested trigger history predates the active stream\n";
		return std::nullopt;
	}
	if (!_action.MidiInputDevices.empty() && _station._midiFormatEpochKnown.load(std::memory_order_acquire) &&
		midi::MidiSampleDelta(earliest, _station._midiFormatEpochSample.load(std::memory_order_relaxed)) < 0)
	{
		std::cout << "[MIDI] Capture rejected: requested history predates the active format\n";
		return std::nullopt;
	}
	if (!_action.MidiInputDevices.empty() && _station._midiFormatEpochKnown.load(std::memory_order_acquire) &&
		midi::MidiSampleDelta(CaptureDeviceSample(), *timing.TriggerSample) > static_cast<std::int64_t>(rate))
	{
		std::cout << "[MIDI] Capture rejected: trigger activation exceeded one-second grace\n";
		return std::nullopt;
	}
	return timing;
}

ActionResult Station::TriggerOperation::StartCapture()
{
	const auto transportStart = CaptureTransportStart();
	const bool overdub = _action.ActionType == TriggerAction::TRIGGER_OVERDUB_START;
	const bool captureMidi = !_action.MidiInputDevices.empty();
	// A trigger with no capture cables records time for the note editor.
	// Never treat its unnamed lanes as a subscription to every keyboard.
	const bool drawMidi = !captureMidi && _action.InputChannels.empty() && !_station.IsRemote();
	const bool hasMidi = captureMidi || drawMidi;
	std::vector<unsigned int> midiChannels(hasMidi ? 16u : 0u);
	std::iota(midiChannels.begin(), midiChannels.end(), 0u);

	std::shared_ptr<LoopTake> source;
	if (overdub)
	{
		if (_action.SourceId.empty())
		{
			if (!_station._loopTakes.empty()) source = _station._loopTakes.back();
		}
		else
		{
			const auto& members = _station.GetLoopTakes();
			const auto found = std::find_if(members.begin(), members.end(), [&](const auto& member)
				{ return member && member->Id() == _action.SourceId; });
			if (found != members.end()) source = *found;
			if (!_station.OverdubSourceRejection(source).empty()) return ActionResult::NoAction();
		}
		if (source && hasMidi && !source->GetMidiLoops().empty() && !source->HasMidiDevicePhaseObservation())
		{
			std::cout << "[MIDI] Overdub rejected: source has no coherent device phase observation\n";
			return ActionResult::NoAction();
		}
	}
	const auto sourceId = source ? source->Id() : "";
	auto timing = ResolveCaptureTiming(source && !source->GetLoops().empty() && _action.OverdubWriter);
	if (!timing) return ActionResult::NoAction();

	auto arp = _station.LiveArpeggiator().Settings();
	if (overdub || !captureMidi || !arp || !arp->Playing() ||
		std::ranges::none_of(_action.MidiInputDevices, [&](const auto& device) {
			return std::ranges::count(arp->Devices, device);
		})) arp.reset();
	if (arp)
		timing->LiveArpBeatSamps = static_cast<unsigned>(_station.LiveArpeggiator().Preview(
			*timing->TriggerSample, static_cast<unsigned>(_station._sampleRate)).SamplesPerBeat);
	midi::CaptureHistory::Replay replay;
	if (captureMidi)
	{
		auto history = _station._captureHistory.PrepareReplay(*timing->TriggerSample - timing->SeamSamps, arp.get());
		if (!history)
		{
			std::cout << "[MIDI] Capture rejected: physical history overflow\n";
			return ActionResult::NoAction();
		}
		replay = std::move(*history);
	}

	// All rejection paths above have finished. Playback rejoins on the
	// next render boundary, independently of trigger delays or quantisation.
	if (captureMidi)
		if (auto lesson = _station._arpReservation.lock()) lesson->Recording(_action.MidiInputDevices);
	FreezeOperation::WakeForRecording(_station, source.get());
	auto take = _station.AddTake();
	take->ConfigureTriggerCapture(*timing);
	if (overdub)
	{
		take->Overdub(_action.InputChannels, _station.Name(), midiChannels, _action.MidiInputDevices,
			source, transportStart);
		take->SetActiveBounce(source, _action.OverdubWriter);
	}
	else
	{
		take->Record(_action.InputChannels, _station.Name(), midiChannels, _action.MidiInputDevices,
			std::move(replay.Held), transportStart, timing->TriggerSample);
		if (arp)
		{
			auto grid = take->MidiQuantisation();
			grid.Fraction = arp->Fraction;
			take->SetMidiQuantisation(grid);
			const auto origin = *timing->TriggerSample - static_cast<std::uint32_t>(timing->DelaySamps);
			for (std::size_t i = 0; i < take->GetMidiLoops().size(); ++i)
			{
				const auto channel = take->MidiLoopChannels()[i];
				if (arp->Matches(take->MidiLoopDevices()[i], channel))
					take->GetMidiLoops()[i]->InheritArp(_station.LiveArpeggiator().Capture(*arp, channel, origin, take->MidiLoopDevices()[i]));
			}
		}
		take->StageCaptureLinks(_action.StereoLinks);
	}
	if (captureMidi)
	{
		// An unseen pedal starts up in a new recording. Overdub retains the source state.
		const auto unseen = overdub ? std::nullopt : std::optional<std::uint8_t>{0u};
		for (std::size_t i = 0; i < take->MidiLoopDevices().size(); ++i)
			if (const auto value = replay.PedalFor(take->MidiLoopDevices()[i],
				static_cast<std::uint8_t>(take->MidiLoopChannels()[i]), unseen))
				take->SeedMidiPedal(i, *value);
		for (const auto& entry : replay.Events)
			if (!overdub || entry.Event.IsControlChange())
				take->RecordMidiEvent(entry.Event, entry.Device, *timing->TriggerSample, entry.Seed);
	}
	if (hasMidi)
	{
		_station._captureHistory.TrackTarget(take, captureMidi);
		if (take->_rackOverdubSource.expired())
			_station._AdmitCapturedRack(_action, take, timing->TriggerSample);
	}
	if (!overdub && _pendingSeed && !_station.IsRemote())
		take->SetTransportMidiBaseGrid(static_cast<std::uint32_t>(_pendingSeed->LengthSamps),
			static_cast<std::uint32_t>(_pendingSeed->LengthSamps / _pendingSeed->GrainSamps),
			_pendingSeed->RecordingPlaybackRate);

	auto result = Handled(actions::ACTIONRESULT_ACTIVATE);
	result.SourceId = sourceId;
	result.TargetId = take->Id();
	result.TriggerSourceTake = source;
	result.TriggerTargetTake = take;
	_station._SetTakePresentation(*take,
		overdub ? LoopTake::PresentationMode::Overdub : LoopTake::PresentationMode::Record);
	take->PublishCameraLayerStart();
	return result;
}

bool Station::TriggerOperation::AdmitCaptureLength(unsigned long length)
{
	if (!_target || _target->AdmitTriggerCaptureLength(length)) return true;
	_station._DitchLoopTake(_target);
	return false;
}

utils::Timer::RecordingSeed Station::TriggerOperation::InferRecordingSeed(unsigned long length,
	const std::optional<io::UserConfig>& config, const std::optional<audio::AudioStreamParams>& params) const
{
	const auto policy = config.value_or(io::UserConfig());
	const auto rate = _ResolveSampleRate(config, params);
	if (_target && _target->CaptureTiming().LiveArpBeatSamps)
		if (const auto tapped = Quantiser::DeduceTapSeedTimingFromMaster(
			_target->CaptureTiming().LiveArpBeatSamps, length, rate))
		{
			utils::Timer::RecordingSeed seed;
			seed.GrainSamps = tapped->SeedSamps;
			seed.LengthSamps = tapped->MasterLoopSamps;
			seed.Type = utils::Timer::QUANTISE_MULTIPLE;
			return seed;
		}
	const auto timing = policy.DeduceLoopTiming(length, rate);
	if (!timing) return {};

	utils::Timer::RecordingSeed seed;
	seed.GrainSamps = timing->GrainSamps;
	seed.LengthSamps = static_cast<unsigned long>(timing->GrainSamps) * timing->LoopGrains;
	seed.Type = policy.Loop.SeedUsesPowers ? utils::Timer::QUANTISE_POWER : utils::Timer::QUANTISE_MULTIPLE;
	if (_station._loggingConfig.Event == "verbose")
		std::cout << "[Quantisation] recording master established: take=" << (_target ? _target->Id() : "none")
			<< " authority=local source=default physical=" << length
			<< " logical=" << seed.LengthSamps << " sr=" << rate
			<< " grain=" << timing->GrainSamps << " grains=" << timing->LoopGrains
			<< " bpm=" << 60.0 * rate / timing->GrainSamps
			<< " policyMinMs=" << policy.Loop.SeedGrainMinMs
			<< " policyMaxMs=" << policy.Loop.SeedGrainTargetMaxMs
			<< " rounding=floor-grain,exact-product" << std::endl;
	return seed;
}

std::tuple<unsigned long, int> Station::TriggerOperation::QuantiseCaptureLength(
	unsigned long length, utils::Timer& clock, bool overdub) const
{
	const auto ruler = _target ? _target->RecordingPlaybackRate() / clock.MasterRecordingPlaybackRate() : 1.0;
	const auto quantised = clock.QuantiseLength(static_cast<unsigned long>(std::llround(length * ruler)));
	const auto sourceLength = static_cast<unsigned long>(std::llround(std::get<0>(quantised) / ruler));
	// Ordinary recording may quantise against its captured remote geometry.
	if (!overdub && _target && clock.Quantisation() != utils::Timer::QUANTISE_OFF)
	{
		const auto grid = _target->ResolvedMidiQuantisation();
		auto geometry = _target->RecordingGeometry();
		if (geometry.IntervalLengthSamps == 0ul) geometry = {grid.RemoteIntervalSamps, grid.RemoteBpi};
		if (geometry.IntervalLengthSamps > 0ul && geometry.Bpi > 0u)
			return geometry.QuantiseLength(length, clock.Quantisation() == utils::Timer::QUANTISE_POWER);
	}
	return {sourceLength, static_cast<int>(static_cast<std::int64_t>(length) - sourceLength)};
}

ActionResult Station::TriggerOperation::FinishCapture()
{
	const bool overdub = _action.ActionType == TriggerAction::TRIGGER_OVERDUB_END;
	const auto activeClock = _station._clock;
	// Treat a reserved seed as the ruler until the audio owner installs it.
	std::optional<utils::Timer> pendingClock;
	if (_pendingSeed)
	{
		pendingClock.emplace();
		pendingClock->SetQuantisation(_pendingSeed->GrainSamps, _pendingSeed->Type);
		pendingClock->SetSeedSourceLength(_pendingSeed->LengthSamps);
		pendingClock->SetMasterRecordingPlaybackRate(_pendingSeed->RecordingPlaybackRate);
	}
	auto* recordingClock = pendingClock ? &*pendingClock : activeClock.get();
	const bool clockWasSeeded = !overdub && recordingClock && recordingClock->SeedSourceLength() > 0ul;
	auto length = _action.SampleCount;
	bool hasMasterEdges = false;
	// A first local recording uses trigger edges, excluding START handoff delay.
	if (!overdub && !clockWasSeeded && !_station.IsRemote() && _target && activeClock &&
		_target->MidiRecordStartSample() && _action.MidiSample)
	{
		const auto elapsed = midi::MidiSampleDelta(*_action.MidiSample, *_target->MidiRecordStartSample());
		if (elapsed > 0)
		{
			length = static_cast<unsigned long>(elapsed);
			hasMasterEdges = true;
		}
	}
	if (_target && _target->HasCaptureRateMapping())
	{
		const auto mapped = _target->CaptureSourceLengthAtDeviceSample(_action.MidiSample.value_or(CaptureDeviceSample()));
		if (!mapped)
		{
			_target->CancelCapture(true);
			return ActionResult::NoAction();
		}
		length = *mapped;
	}
	if (length == 0ul) return Ditch(TakeRemoval::Ordinary);

	const auto requestedLength = length;
	const auto clockBefore = !overdub && activeClock ? activeClock->ObserveTransport() : utils::Timer::TransportObservation{};
	const auto grainBefore = !overdub && activeClock ? activeClock->QuantiseSamps() : 0u;
	const auto config = _action.GetUserConfig();
	const auto params = _action.GetAudioParams();
	int errorSamps = 0;
	std::shared_ptr<const utils::Timer::RecordingSeed> firstSeed;
	std::optional<std::uint32_t> midiInitialPhase;
	if (activeClock)
	{
		if (overdub ? recordingClock->IsQuantisable() : clockWasSeeded)
			std::tie(length, errorSamps) = QuantiseCaptureLength(length, *recordingClock, overdub);
		else
		{
			auto seed = InferRecordingSeed(length, config, params);
			length = seed.LengthSamps;
			if (!AdmitCaptureLength(length)) return ActionResult::NoAction();
			if (_target && !overdub)
			{
				const auto origin = hasMasterEdges ? *_target->MidiRecordStartSample()
					: _target->CaptureTiming().TriggerSample.value_or(CaptureDeviceSample());
				seed.RecordOrigin = origin - static_cast<std::uint32_t>(_target->CaptureTiming().DelaySamps);
				seed.RecordingPlaybackRate = _target->RecordingPlaybackRate();
				firstSeed = activeClock->ReserveRecordingSeedOnOwner(seed);
				if (firstSeed && !_station.IsRemote())
					_target->SetMidiBaseGrid(static_cast<std::uint32_t>(length),
						static_cast<std::uint32_t>(length / firstSeed->GrainSamps));
				if (hasMasterEdges)
				{
					errorSamps = static_cast<int>(static_cast<std::int64_t>(requestedLength) - length);
					if (length > 0ul)
					{
						const auto elapsed = static_cast<std::int32_t>(CaptureDeviceSample() - *_target->MidiRecordStartSample());
						auto phase = static_cast<std::int64_t>(elapsed) % length;
						if (phase < 0) phase += length;
						midiInitialPhase = static_cast<std::uint32_t>(phase);
					}
				}
			}
			else
			{
				activeClock->SetQuantisation(seed.GrainSamps, seed.Type);
				activeClock->SetSeedSourceLength(length);
			}
		}
	}

	const auto outputLatency = overdub && params ? params->HeardOutputLatency() : 0u;
	// Keep the overdub capture cursor in hardware time. Playback plugin latency is
	// compensated at rendering.
	const auto playPos = !config ? 0ul : overdub ? config->LoopPlayPos(errorSamps, length, outputLatency)
		: config->OverdubPlayPos(errorSamps, length);
	const auto endTail = config ? config->EndRecordingSamps(errorSamps) : 0u;
	if (!AdmitCaptureLength(length)) return ActionResult::NoAction();
	if (_target)
	{
		const auto midiBefore = overdub ? 0ul : _target->MidiPlayIndex();
		const auto midiError = midiInitialPhase ? static_cast<int>(*midiInitialPhase) : errorSamps;
		if (!_target->GetMidiLoops().empty())
			if (auto lesson = _station._arpReservation.lock()) lesson->Closing();
		_target->Play(playPos, length, endTail, midiError, static_cast<bool>(firstSeed), outputLatency, _action.MidiSample);
		if (firstSeed)
			_station._firstMasterRecording.store(std::make_shared<const FirstMasterRecording>(
				FirstMasterRecording{*firstSeed, _target, activeClock}));
		if (!overdub && _station._loggingConfig.Event == "verbose")
			LogRecordingEnd(clockBefore, grainBefore, length, midiBefore, midiError, endTail);
	}
	_completedLength = length;
	_completedErrorSamps = static_cast<long long>(requestedLength) - static_cast<long long>(length);
	if (overdub)
	{
		const auto source = _station._TryGetTake(_action.SourceId);
		if (_target) _station._FinishRackOverdub(_target, false);
		if (source && _target) _target->AcquireReplacementSourceMute(*source);
	}
	return Handled(actions::ACTIONRESULT_ACTIVATE);
}

ActionResult Station::TriggerOperation::Punch()
{
	const bool entering = _action.ActionType == TriggerAction::TRIGGER_PUNCHIN_START;
	if (entering)
	{
		if (_action.ApplyToTargetMidi && _target)
			if (auto lesson = _station._arpReservation.lock())
				for (const auto& row : _target->ArpStreams()) lesson->Recording({row.Device});
		FreezeOperation::WakeForRecording(_station, _target.get());
		if (const auto source = _station._TryGetTake(_action.SourceId))
			FreezeOperation::WakeForRecording(_station, source->get());
	}
	if (_action.ApplyToTargetTake && _target)
	{
		if (!entering && _action.ApplyToTargetMidi)
		{
			const auto sample = _action.MidiSample.value_or(static_cast<std::uint32_t>(_action.SampleCount));
			for (const auto& event : _target->BuildMidiPunchOutLiveReleases(sample))
				_station.TryEnqueueSyntheticLiveMidi(event);
		}
		if (entering) _target->PunchIn(_action.ApplyToTargetAudio, _action.ApplyToTargetMidi, _action.MidiSample);
		else _target->PunchOut(_action.ApplyToTargetAudio, _action.ApplyToTargetMidi, _action.MidiSample);
	}
	if (_action.ApplyToSourceTake)
	{
		if (const auto source = _station._TryGetTake(_action.SourceId))
		{
			if (entering) (*source)->Mute();
			else (*source)->UnMute();
		}
	}

	const auto from = entering ? LoopTake::PresentationMode::Overdub : LoopTake::PresentationMode::Punch;
	const auto to = entering ? LoopTake::PresentationMode::Punch : LoopTake::PresentationMode::Overdub;
	if (_target && _target->GetPresentation().Mode == from) _station._SetTakePresentation(*_target, to);
	return Handled();
}

ActionResult Station::TriggerOperation::Ditch(TakeRemoval reason)
{
	auto result = Handled(actions::ACTIONRESULT_DITCH);
	if (_target)
	{
		_station._DitchLoopTake(_target, reason);
		result.DitchResult = actions::DitchDisposition::Removed;
	}
	else result.DitchResult = actions::DitchDisposition::AlreadyAbsent;
	return result;
}

ActionResult Station::TriggerOperation::Handled(actions::ActionResultType type)
{
	auto result = ActionResult::NoAction();
	result.IsEaten = true;
	result.ResultType = type;
	return result;
}

void Station::TriggerOperation::PublishAccepted(const ActionResult& result) const
{
	// Applied structural outcome: publish on the serialized owner.
	if (result.ResultType == actions::ACTIONRESULT_DITCH && !_action.IsSourceLossCancellation)
		if (auto publisher = _station._cameraRecordingPublisher.lock())
			publisher->ObserveDitch(std::dynamic_pointer_cast<Station>(static_cast<base::Sharable&>(_station).shared_from_this()),
				utils::Timer::GetTime());
	if (_target) _target->PublishCameraCaptureObservation();
	if (_station._loggingConfig.Event == "verbose") LogAccepted(result);
}

void Station::TriggerOperation::LogRecordingEnd(const utils::Timer::TransportObservation& clockBefore,
	unsigned int grainBefore, unsigned long length, unsigned long midiBefore, int midiError, unsigned int endTail) const
{
	const auto clockAfter = _station._clock ? _station._clock->ObserveTransport() : utils::Timer::TransportObservation{};
	const auto grid = _target->ResolvedMidiQuantisation();
	std::cout << "[NINJAM][RecordEnd] station=\"" << _station.Name() << "\" take=" << _target->Id()
		<< " requested=" << _action.SampleCount << " length=" << length
		<< " recorded=" << _target->NumRecordedSamps()
		<< " clockBefore=" << clockBefore.MasterPhaseSamps << '/' << clockBefore.MasterLengthSamps
		<< " clockAfter=" << clockAfter.MasterPhaseSamps << '/' << clockAfter.MasterLengthSamps
		<< " grainBefore=" << grainBefore << " grainAfter=" << (_station._clock ? _station._clock->QuantiseSamps() : 0u)
		<< " scene=" << clockAfter.SceneSamplePos << " midiBefore=" << midiBefore
		<< " midiAfter=" << _target->MidiPlayIndex() << " midiError=" << midiError
		<< " endTail=" << endTail
		<< " gridEnabled=" << grid.Enabled << " gridInterval=" << grid.GridInterval()
		<< " gridDivisions=" << grid.GridDivisions() << " remoteGrid=" << grid.HasRemoteGrid()
		<< " gridOrigin=" << grid.RemoteOriginSamps
		<< " captureTransportStart=" << _target->MidiQuantisationTransportStartSamps()
		<< " gridOffset=" << grid.PhaseOffsetSamps << '\n';
}

void Station::TriggerOperation::LogAccepted(const ActionResult& result) const
{
	const auto actionLabel = ActionLabel(_action.ActionType);
	if (!actionLabel) return;
	auto target = _target;
	if (!target && !result.TargetId.empty()) target = _station._TryGetTake(result.TargetId).value_or(nullptr);

	const auto stateLabel = StateLabel(_station.GetVisualState());
	const bool playing = _completedLength > 0ul && _target;
	std::cout << (playing ? "[Loop Play] station=\"" : "[Station] station=\"")
		<< _station.Name() << "\" action=" << actionLabel
		<< " state=" << stateLabel
		<< " take=" << (target ? target->Id() : _action.TargetId)
		<< " length=" << _completedLength;
	if (playing)
	{
		const auto grainSamps = _station._clock ? _station._clock->QuantiseSamps() : 0u;
		std::cout << " errorSamps=" << _completedErrorSamps << " grainSamps=" << grainSamps;
		if (grainSamps > 0u && _completedLength % grainSamps == 0ul)
			std::cout << " grains=" << _completedLength / grainSamps;
		if (_station._clock)
		{
			const auto bpm = _station._clock->CurrentMusicalPosition(
				_ResolveSampleRate(_action.GetUserConfig(), _action.GetAudioParams()));
			if (bpm.IsValid) std::cout << " bpm=" << bpm.Tempo;
		}
	}
	if (target)
	{
		const bool ditched = result.ResultType == actions::ACTIONRESULT_DITCH;
		std::cout << " audioLoops=" << (ditched ? _priorAudioLoops : target->GetLoops().size())
			<< " midiLoops=" << (ditched ? _priorMidiLoops : target->GetMidiLoops().size());
	}
	if (!result.SourceId.empty() || !_action.SourceId.empty())
		std::cout << " source=" << (result.SourceId.empty() ? _action.SourceId : result.SourceId);
	std::cout << '\n';
}

const char* Station::TriggerOperation::ActionLabel(TriggerAction::TriggerActionType type) noexcept
{
	switch (type)
	{
	case TriggerAction::TRIGGER_REC_START: return "record-start";
	case TriggerAction::TRIGGER_REC_END: return "record-end";
	case TriggerAction::TRIGGER_OVERDUB_START: return "overdub-start";
	case TriggerAction::TRIGGER_OVERDUB_END: return "overdub-end";
	case TriggerAction::TRIGGER_PUNCHIN_START: return "punch-in";
	case TriggerAction::TRIGGER_PUNCHIN_END: return "punch-out";
	case TriggerAction::TRIGGER_DITCH: return "ditch";
	default: return nullptr; // Internal ditch restoration is intentionally silent.
	}
}

const char* Station::TriggerOperation::StateLabel(StationVisualState state) noexcept
{
	switch (state)
	{
	case StationVisualState::STATIONSTATE_RECORDING: return "recording";
	case StationVisualState::STATIONSTATE_ENDRECORDING: return "ending-recording";
	case StationVisualState::STATIONSTATE_PLAYING: return "playing";
	case StationVisualState::STATIONSTATE_OVERDUBBING: return "overdubbing";
	case StationVisualState::STATIONSTATE_PUNCHIN: return "punch-in";
	default: return "idle";
	}
}
