#include "Quantiser.h"
#include "../audio/PlaybackRate.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include "../engine/Loop.h"
#include "../engine/LoopTake.h"
#include "../engine/Station.h"
#include "../io/UserConfig.h"
#include "../midi/MidiQuantisation.h"
#include "../base/GuiElement.h"
#include "../base/Jammable.h"

using namespace base;
using namespace engine;
using namespace utils;

namespace engine
{



unsigned int Quantiser::_ClampToUInt(unsigned long value)
{
	return value > std::numeric_limits<unsigned int>::max() ?
		std::numeric_limits<unsigned int>::max() :
		static_cast<unsigned int>(value);
}

unsigned int Quantiser::_RoundedToUInt(double value)
{
	if (value <= 0.0)
		return 0u;

	if (value >= static_cast<double>(std::numeric_limits<unsigned int>::max()))
		return std::numeric_limits<unsigned int>::max();

	return static_cast<unsigned int>(value + 0.5);
}

std::int32_t Quantiser::_ClampPhaseOffset(std::int64_t offsetSamps) noexcept
{
	if (offsetSamps > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()))
		return std::numeric_limits<std::int32_t>::max();
	if (offsetSamps < static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()))
		return std::numeric_limits<std::int32_t>::min();
	return static_cast<std::int32_t>(offsetSamps);
}

std::optional<QuantisationTiming> Quantiser::_TimingFromSeed(unsigned int seedSamps,
	unsigned long masterLoopSamps,
	unsigned int sampleRate)
{
	if ((seedSamps == 0u) || (sampleRate == 0u))
		return std::nullopt;

	if (masterLoopSamps == 0ul)
		masterLoopSamps = seedSamps;

	const auto seedCount = std::max(1ul, masterLoopSamps / seedSamps);
	if (seedCount > std::numeric_limits<unsigned int>::max())
		return std::nullopt;

	QuantisationTiming timing;
	timing.SeedSamps = seedSamps;
	// Preserve the recording buffer separately from this logical source interval.
	// Normalising downward makes every committed local loop grain-clean.
	timing.MasterLoopSamps = _ClampToUInt(seedCount * static_cast<unsigned long>(seedSamps));
	timing.SeedCount = static_cast<unsigned int>(seedCount);
	timing.Bpm = (60.0f * static_cast<float>(sampleRate)) / static_cast<float>(seedSamps);
	timing.Bpi = timing.SeedCount;
	return timing;
}

void Quantiser::SetClock(std::shared_ptr<Timer> clock)
{
	_clock = std::move(clock);
}

void Quantiser::SetSeedUsesPowers(bool seedUsesPowers) noexcept
{
	_seedUsesPowers = seedUsesPowers;
}

void Quantiser::Set(unsigned int samps, utils::Timer::QuantisationType type)
{
	if (_clock)
		_clock->SetQuantisation(samps, type);
	_effectiveQuantiseSamps.store(samps, std::memory_order_release);
}

void Quantiser::Clear(bool clearTapTempo, bool preserveTiming)
{
	if (!preserveTiming)
	{
		if (_clock)
			_clock->Clear();
		_masterLoopLengthSamps.store(0ul, std::memory_order_release);
		_masterOriginalBufferLengthSamps.store(0ul, std::memory_order_release);
		_effectiveQuantiseSamps.store(0u, std::memory_order_release);
		_activeGridDivisions.store(0u, std::memory_order_release);
	}

	_masterLoop.reset();
    _suspendedMaster.reset();
    _acceptedMasterIdentity.reset(); _pendingMasterIdentity.reset(); _masterStatus.clear();
	if (!preserveTiming)
	{
		_acceptedRemoteGrid = {};
		_recordingRemoteGrid = {};
		_acceptedRemoteGridOriginSamps = 0;
		_gridSource.store(QuantisationGridSource::Default, std::memory_order_release);
	}
	_armReclock.store(false, std::memory_order_release);
	_preReclockTakeIds.clear();
    _restoredMasterCandidates.clear();

	if (clearTapTempo)
	{
		std::scoped_lock tapTempoLock(_tapTempoMutex);
		_tapTempo.Clear();
	}
}

void Quantiser::ArmReclock()
{
	ArmReclock({});
}

void Quantiser::ArmReclock(const std::vector<std::shared_ptr<engine::Station>>& stations)
{
    _suspendedMaster.reset();
    _acceptedMasterIdentity.reset(); _pendingMasterIdentity.reset(); _masterStatus.clear();
	_pendingLocalMasterTimingVersion = 0u;
	_reclockGeneration.fetch_add(1u, std::memory_order_acq_rel);
	_acceptedRemoteGrid = {};
	_acceptedRemoteGridOriginSamps = 0;
	_gridSource.store(QuantisationGridSource::Default, std::memory_order_release);
	if (_clock)
		_clock->Clear();
	_masterLoop.reset();
	_masterLoopLengthSamps.store(0ul, std::memory_order_release);
	_masterOriginalBufferLengthSamps.store(0ul, std::memory_order_release);
	{
		std::scoped_lock tapTempoLock(_tapTempoMutex);
		_tapTempo.Clear();
	}
	_armReclock.store(true, std::memory_order_release);
	_effectiveQuantiseSamps.store(0u, std::memory_order_release);
	_activeGridDivisions.store(0u, std::memory_order_release);
	_preReclockTakeIds.clear();
	for (const auto& station : stations)
		if (station && !station->IsRemote())
			for (const auto& take : station->GetLoopTakes())
				if (take)
					_preReclockTakeIds.push_back(take->Id());
}

bool Quantiser::ResetReclockIfEmpty(const std::vector<std::shared_ptr<Station>>& stations)
{
	if (_preReclockTakeIds.empty() || LocalMasterTimingPending()
		|| !_clock || !_clock->SeedSourceLength()) return false;
	for (const auto& station : stations)
		if (station && !station->IsRemote())
			for (const auto& take : station->GetLoopTakes())
				if (take && std::find(_preReclockTakeIds.begin(), _preReclockTakeIds.end(), take->Id())
					== _preReclockTakeIds.end()) return false;
	// Surviving takes from before reclock cannot keep the new clock alive.
	// Preserve their exclusion when the next recording establishes a master.
	ArmReclock(stations);
	SetMidiGrain(0u, "reclock content removed", stations);
	for (const auto& station : stations)
		if (station && !station->IsRemote())
			for (const auto& take : station->GetLoopTakes())
				if (take) take->SetMidiBaseGrid(0u, 0u);
	return true;
}

void Quantiser::ApplyTiming(const QuantisationTiming& timing, const char* source)
{
	if (!_clock || (timing.SeedSamps == 0u))
		return;

	_clock->SetQuantisation(timing.SeedSamps,
		_seedUsesPowers ? utils::Timer::QUANTISE_POWER : utils::Timer::QUANTISE_MULTIPLE);
	_clock->SetSeedSourceLength(timing.MasterLoopSamps);

	_effectiveQuantiseSamps.store(timing.SeedSamps, std::memory_order_release);
	_activeGridDivisions.store(timing.Bpi, std::memory_order_release);
	_gridSource.store(QuantisationGridSource::Default, std::memory_order_release);
	_armReclock.store(false, std::memory_order_release);

	std::cout << "Quantisation " << source
		<< ": seed=" << timing.SeedSamps
		<< " master=" << timing.MasterLoopSamps
		<< " seeds=" << timing.SeedCount
		<< " bpm=" << timing.Bpm
		<< " bpi=" << timing.Bpi << std::endl;
}

void Quantiser::SetMidiGrain(unsigned int grainSamps,
	const char* source,
	const std::vector<std::shared_ptr<Station>>& stations)
{
	AdoptRecordedMaster(stations);
	_effectiveQuantiseSamps.store(grainSamps, std::memory_order_release);
	unsigned int takeCount = 0u;
	for (const auto& station : stations)
	{
		if (!station || station->IsRemote())
			continue;

		for (const auto& take : station->GetLoopTakes())
		{
			if (!take)
				continue;
			// Grain publication never changes remote timing authority.

			midi::MidiQuantisationSettings settings = take->MidiQuantisation();
			if (settings.GrainSamps != grainSamps)
			{
				settings.GrainSamps = grainSamps;
				take->SetMidiQuantisation(settings);
			}
			++takeCount;
		}
	}

	(void)source;
	(void)takeCount;
}

void Quantiser::SetRemoteMidiGrid(const RemoteTransportGeometry& geometry,
	std::int64_t originSamps,
	const std::vector<std::shared_ptr<Station>>& stations, bool preserveRecordedMaster, unsigned long legacySourceLength)
{
	if (geometry.IntervalLengthSamps > 0ul && geometry.Bpi > 0u)
	{
		const bool newBaseline = _recordingRemoteGrid.IntervalLengthSamps > 0ul
			&& (_recordingRemoteGrid.IntervalLengthSamps != geometry.IntervalLengthSamps
				|| _recordingRemoteGrid.Bpi != geometry.Bpi || _recordingRemoteGrid.Bpm != geometry.Bpm);
		_recordingRemoteGrid = geometry;
		if (newBaseline && !preserveRecordedMaster)
		{
            _suspendedMaster.reset();
            _acceptedMasterIdentity.reset(); _masterStatus.clear();
			_masterLoop.reset();
			_masterLoopLengthSamps.store(0ul, std::memory_order_release);
			_masterOriginalBufferLengthSamps.store(0ul, std::memory_order_release);
			_preReclockTakeIds.clear();
			for (const auto& station : stations)
				if (station && !station->IsRemote())
					for (const auto& take : station->GetLoopTakes())
						if (take) _preReclockTakeIds.push_back(take->Id());
			std::scoped_lock tapTempoLock(_tapTempoMutex);
			_tapTempo.Clear();
		}
	}
	const auto changed = _acceptedRemoteGrid.IntervalLengthSamps != geometry.IntervalLengthSamps
		|| _acceptedRemoteGrid.Bpi != geometry.Bpi;
	_acceptedRemoteGrid = geometry;
	_acceptedRemoteSourceLength = legacySourceLength;
	_acceptedRemoteGridOriginSamps = originSamps;
	_gridSource = geometry.IntervalLengthSamps && geometry.Bpi ? QuantisationGridSource::Remote : QuantisationGridSource::Default;
	for (const auto& station : stations)
	{
		if (!station)
			continue;
		station->SetRemoteMidiQuantisationGrid(geometry, originSamps, changed, legacySourceLength);
	}
}

void Quantiser::InitialiseStationMidiGrid(const std::shared_ptr<Station>& station) const
{
	if (station && !station->IsRemote())
	{
		station->SetDefaultMidiQuantisationFraction(_defaultMidiQuantisationFraction);
		station->SetMasterAudioReferenceOffsetSamps(_MasterAudioReferenceOffsetSamps());
		station->SetRemoteMidiQuantisationGrid(_acceptedRemoteGrid, _acceptedRemoteGridOriginSamps, false, _acceptedRemoteSourceLength);
	}
}

void Quantiser::SetGlobalPhaseOffsetSamps(std::int32_t offsetSamps,
	const std::vector<std::shared_ptr<Station>>& stations)
{
	if (_globalPhaseOffsetSamps == offsetSamps)
		return;

	_globalPhaseOffsetSamps = offsetSamps;
	for (const auto& station : stations)
	{
		if (station)
			station->SetGlobalPhaseOffsetSamps(offsetSamps);
	}
}

std::int32_t Quantiser::ResolvePhaseOffsetDrag(std::int32_t startOffsetSamps,
	int deltaX,
	unsigned int sampleRate) noexcept
{
	if (0u == sampleRate)
		return startOffsetSamps;

	const auto dragMs = static_cast<std::int64_t>(deltaX) / PhaseOffsetDragPixelsPerMillisecond;
	const auto dragSamps = dragMs * static_cast<std::int64_t>(sampleRate) / 1000LL;
	return _ClampPhaseOffset(static_cast<std::int64_t>(startOffsetSamps) + dragSamps);
}


bool Quantiser::CanEditMasterTempo(const std::vector<std::shared_ptr<Station>>& stations) const
{
	unsigned int eligible = 0u;
	for (const auto& station : stations)
		if (station && !station->IsRemote())
			for (const auto& take : station->GetLoopTakes())
				if (take && take->IsCompletedRecording()
                    && (_recordingRemoteGrid.IntervalLengthSamps == 0ul || take->IsIndependentRecording())
					&& std::find(_preReclockTakeIds.begin(), _preReclockTakeIds.end(), take->Id()) == _preReclockTakeIds.end())
					++eligible;
	return eligible == 1u;
}

bool Quantiser::HasActivatedLocalMaster(const std::vector<std::shared_ptr<Station>>& stations) const
{
	if (_localMasterTimingPending || !_clock || !_clock->SeedSourceLength()) return false;
	for (const auto& station : stations)
		if (station && !station->IsRemote())
		{
			const auto master = station->RecordedMasterTakeOnOwner();
			if (master && master->IsCompletedRecording() && !master->FirstMasterActivationPending()
				&& std::find(_preReclockTakeIds.begin(), _preReclockTakeIds.end(), master->Id()) == _preReclockTakeIds.end())
				return true;
		}
	// A tap promotion uses the explicit local-master activation handshake.
	return _pendingLocalMasterTimingVersion != 0u && !_localMasterTimingPending;
}

bool Quantiser::HandleTapTempo(std::uint64_t estimatedSampleAt,
    unsigned int sampleRate,
    const std::vector<std::shared_ptr<Station>>& stations,
    const io::UserConfig& cfg, bool editRemoteMaster, const audio::PlaybackRateHistory* rateHistory)
{
    if (_localMasterTimingPending) { _masterStatus="Master change is applying"; return false; }

    PulseOverlay();
    unsigned int eligible = 0u;
    std::shared_ptr<LoopTake> soleTake;
    for (const auto& station : stations)
        if (station && !station->IsRemote())
            for (const auto& take : station->GetLoopTakes())
                if (take && take->IsCompletedRecording()
                    && (_recordingRemoteGrid.IntervalLengthSamps == 0ul || take->IsIndependentRecording())
                    && std::find(_preReclockTakeIds.begin(), _preReclockTakeIds.end(), take->Id()) == _preReclockTakeIds.end())
                {
                    ++eligible;
                    soleTake = take;
                }
    const bool remote = _acceptedRemoteGrid.IntervalLengthSamps > 0ul && _acceptedRemoteGrid.Bpi > 0u;
    if (eligible == 1u && !_masterLoopLengthSamps.load(std::memory_order_acquire))
    {
        _masterLoop = soleTake->GetLoops().empty() ? nullptr : soleTake->GetLoops().front();
        const auto length = soleTake->VisualLoopLengthSamps();
        _masterLoopLengthSamps.store(length, std::memory_order_release);
        _masterOriginalBufferLengthSamps.store(_masterLoop ? _masterLoop->PhysicalLoopLength() : length, std::memory_order_release);
    }
    const auto original = _masterOriginalBufferLengthSamps.load(std::memory_order_acquire);
    const auto interval = remote && !(editRemoteMaster && eligible == 1u) ? _acceptedRemoteGrid.IntervalLengthSamps :
        (eligible == 1u && original ? original : (_clock ? _clock->SeedSourceLength() : 0ul));
    std::optional<QuantisationTiming> timing;
    double requestedDivisions = 0.0;
    double smoothedGap = 0.0;
    {
        std::scoped_lock tapTempoLock(_tapTempoMutex);
        std::optional<double> sourceGap;
        if (rateHistory && (eligible || interval) && (!remote || (editRemoteMaster && eligible == 1u)))
        {
            const auto last = _tapTempo.LastTapSample();
            if (last && estimatedSampleAt > *last)
            {
                const auto reference = eligible == 1u ? soleTake->RecordingPlaybackRate()
                    : (_clock ? _clock->MasterRecordingPlaybackRate() : 1.0);
                sourceGap = eligible == 1u ? soleTake->SourceProgressBetweenDeviceSamples(*last, estimatedSampleAt)
                    : rateHistory->QueryDifference(*last, estimatedSampleAt, reference);
                if (!sourceGap) _tapTempo.Clear(); // Missing history starts a new tap pair, never guesses.
            }
        }
        timing = _tapTempo.TapAtSample(estimatedSampleAt, sampleRate, interval, Policy(cfg), sourceGap);
        smoothedGap = _tapTempo.EstimatedGapSamps();
        if (smoothedGap > 0.0) requestedDivisions = interval / smoothedGap;
    }
    if (!timing) return false;
    if (!eligible && !interval && !remote && smoothedGap >= 1)
    {
        bool preview = false;
        for (const auto& station : stations)
            if (station && !station->IsRemote())
                if (auto arp = station->LiveArpeggiator().Settings(); arp && arp->Playing())
                {
                    station->LiveArpeggiator().Tap(static_cast<std::uint32_t>(estimatedSampleAt),
                        static_cast<unsigned>(std::round(smoothedGap)));
                    preview = true;
                }
        if (preview) return true;
    }
    if (eligible != 1u || (remote && !editRemoteMaster))
    {
        const auto grain = _clock ? _clock->QuantiseSamps() : 0u;
        const auto base = remote ? _acceptedRemoteGrid.Bpi :
            (_clock ? _clock->MasterBeatsPerInterval() : 0u);
        if (!base || !interval)
        {
            std::cout << "[Quantisation] tap rejected: no valid base geometry generation=" << ReclockGeneration()
                << " eligible=" << eligible << " sr=" << sampleRate << " interval=" << interval << " grain=" << grain << std::endl;
            return false;
        }
        const auto previous = ActiveGridDivisions();
        const auto selected = NearestPermittedDivision(base, requestedDivisions);
        for (const auto& station : stations)
            if (station && !station->IsRemote())
                for (const auto& take : station->GetLoopTakes())
                    if (take && (static_cast<std::uint64_t>(take->VisualLoopLengthSamps()) * selected + interval - 1u) / interval > 8192u)
                    {
                        std::cout << "[Quantisation] tap rejected: effective grid exceeds 8192 cells take=" << take->Id() << std::endl;
                        return false;
                    }
        _activeGridDivisions.store(selected, std::memory_order_release);
        _gridSource = remote ? QuantisationGridSource::Remote : QuantisationGridSource::Tap;
        for (const auto& station : stations)
            if (station && !station->IsRemote())
                for (const auto& take : station->GetLoopTakes())
                    if (take)
                    {
                        // A frozen master keeps its grain/beat grid; tapping selects
                        // the subdivision itself, also shown by the fraction radio.
                        if (remote) take->SetMidiBaseGrid(take->RecordingMasterLengthSamps() ? take->RecordingMasterLengthSamps()
                            : static_cast<std::uint32_t>(interval), base);
                        else take->SetTransportMidiBaseGrid(static_cast<std::uint32_t>(interval), base,
                            _clock ? _clock->MasterRecordingPlaybackRate() : 1.0);
                        auto settings = take->MidiQuantisation();
                        for (const auto fraction : midi::MidiQuantisation::FractionDisplayOrder)
                            if (midi::MidiQuantisation::Divisor(fraction) == selected / base)
                                settings.Fraction = fraction;
                        take->SetMidiQuantisation(settings);
                        _defaultMidiQuantisationFraction = settings.Fraction;
                    }
        SetDefaultMidiQuantisationFraction(_defaultMidiQuantisationFraction, stations, false);
        unsigned int minimumDivisor = 32u;
        unsigned int maximumDivisor = 1u;
        for (const auto& station : stations)
            if (station && !station->IsRemote())
                for (const auto& take : station->GetLoopTakes())
                    if (take)
                    {
                        const auto divisor = midi::MidiQuantisation::Divisor(take->ResolvedMidiQuantisation().Fraction);
                        minimumDivisor = (std::min)(minimumDivisor, divisor);
                        maximumDivisor = (std::max)(maximumDivisor, divisor);
                    }
        std::cout << "[Quantisation] tap subdivisions " << (previous == selected ? "unchanged" : "accepted")
            << ": generation=" << ReclockGeneration() << " sr=" << sampleRate << " eligible=" << eligible
            << " authority=" << (remote ? "remote" : "local") << " interval=" << interval
            << " grain=" << grain << " base=" << base << " requested=" << timing->Bpi
            << " before=" << previous << " gap=" << smoothedGap << " gapMs=" << (1000.0 * smoothedGap / sampleRate)
            << " bpm=" << (60.0 * sampleRate / smoothedGap) << " fractionDivisors=" << minimumDivisor << ".." << maximumDivisor
            << " effectiveCells=" << base * minimumDivisor << ".." << base * maximumDivisor
            << " requestedRatio=" << requestedDivisions << " selected=" << selected << " tie=smaller geometry=preserved" << std::endl;
        return true;
    }
    if (!LocalAudioGeometry::Create(original, timing->MasterLoopSamps, timing->SeedSamps, timing->Bpi))
    {
        std::cout << "[Quantisation] tap geometry rejected: generation=" << ReclockGeneration()
            << " physical=" << original << " logical=" << timing->MasterLoopSamps << " grain=" << timing->SeedSamps
            << " grains=" << timing->Bpi << std::endl;
        return false;
    }
    if (_localMasterTimingPublisher && editRemoteMaster)
    {
        // Pending tap/master requests are rejected before tap sampling above.
        // Retain the accepted geometry until this one request activates or cancels.
        if (!_localMasterTimingPending)
        {
            _previousMasterLoop = _masterLoop;
            _previousGridSource = _gridSource.load(std::memory_order_acquire);
            _previousMasterLoopLengthSamps = _masterLoopLengthSamps.load(std::memory_order_acquire);
            _previousMasterOriginalBufferLengthSamps = _masterOriginalBufferLengthSamps.load(std::memory_order_acquire);
            _previousActiveGridDivisions = _activeGridDivisions.load(std::memory_order_acquire);
            _previousEffectiveQuantiseSamps = _effectiveQuantiseSamps.load(std::memory_order_acquire);
            _previousSeedUsesPowers = _seedUsesPowers;
        }
        if (remote) SetRemoteMidiGrid({}, 0, stations);
        _pendingMasterTake = soleTake;
        _pendingMasterIdentity=MasterIdentity{soleTake,{},false,
            {timing->MasterLoopSamps,original,soleTake->RecordingMasterLengthSamps(),timing->SeedSamps,timing->Bpi,sampleRate,cfg.Loop.SeedUsesPowers,static_cast<unsigned int>(soleTake->GetSampleRate()),soleTake->RecordingGeometry().Bpi,soleTake->VisualLoopLengthSamps()},
            _MasterTargetLabel(soleTake,{},stations)};
        _pendingMasterStartedAt=std::chrono::steady_clock::now();
        SetSeedUsesPowers(cfg.Loop.SeedUsesPowers);
        _pendingMasterTapEdit = true;
        _localMasterTimingPending = true;
        _pendingLocalMasterTimingVersion = _localMasterTimingPublisher(*timing,
            cfg.Loop.SeedUsesPowers ? Timer::QUANTISE_POWER : Timer::QUANTISE_MULTIPLE,
            soleTake.get(), _masterLoop.get());
        if(!_pendingLocalMasterTimingVersion) { CancelLocalMasterTiming(0u); _masterStatus="Master change unavailable"; return false; }
        _masterLoopLengthSamps.store(timing->MasterLoopSamps, std::memory_order_release);
        _effectiveQuantiseSamps.store(timing->SeedSamps, std::memory_order_release);
        _activeGridDivisions.store(timing->Bpi, std::memory_order_release);
        _gridSource.store(QuantisationGridSource::Tap, std::memory_order_release);
        _armReclock.store(false, std::memory_order_release);
        return true;
    }
    // The recording's physical storage remains intact; Loop::Play only changes
    // its logical boundary and retains the recorded tail for a later resolution.
    for (const auto& loop : soleTake->GetLoops())
        if (loop) loop->Play(loop->PlayIndex(), timing->MasterLoopSamps, false);
    soleTake->SetMidiBaseGrid(timing->MasterLoopSamps, timing->Bpi);
    SetSeedUsesPowers(cfg.Loop.SeedUsesPowers);
    ApplyTiming(*timing, "tap tempo");
    _gridSource.store(QuantisationGridSource::Tap, std::memory_order_release);
    _masterLoopLengthSamps.store(timing->MasterLoopSamps, std::memory_order_release);
    SetMidiGrain(timing->SeedSamps, "tap tempo", stations);
    _RememberRecordedMaster(soleTake,{},stations,sampleRate);
    std::cout << "[Quantisation] tap geometry accepted: take=" << soleTake->Id()
        << " generation=" << ReclockGeneration() << " sr=" << sampleRate << " eligible=" << eligible
        << " authority=local source=tap physical=" << original << " logical=" << timing->MasterLoopSamps
        << " grain=" << timing->SeedSamps << " grains=" << timing->Bpi << " bpm=" << timing->Bpm
        << " gap=" << smoothedGap << " fraction=" << midi::MidiQuantisation::FractionLabel(soleTake->ResolvedMidiQuantisation().Fraction)
        << " effectiveCells=" << soleTake->ResolvedMidiQuantisation().GridDivisions()
        << " tail=" << original - timing->MasterLoopSamps << " rounding=nearest-beats/up-ties,floor-grain" << std::endl;
    return true;
}

unsigned int Quantiser::NearestPermittedDivision(unsigned int base, double requested) noexcept
{
    if (!base || !std::isfinite(requested) || requested <= 0.0) return base;
    unsigned int best = base;
    // Use the same supported straight/triplet subdivisions as the radio.
    for (const auto fraction : midi::MidiQuantisation::FractionDisplayOrder)
    {
        const auto candidate = static_cast<std::uint64_t>(base) * midi::MidiQuantisation::Divisor(fraction);
        if (candidate > std::numeric_limits<unsigned int>::max()) continue;
        const auto distance = std::abs(static_cast<double>(candidate) - requested);
        const auto previous = std::abs(static_cast<double>(best) - requested);
        if (distance < previous || (distance == previous && candidate < best))
            best = static_cast<unsigned int>(candidate);
    }
    return best;
}

void Quantiser::PulseOverlay()
{
	_overlayState.store(utils::Timer::GetTime().time_since_epoch().count(), std::memory_order_release);
}

void Quantiser::SetOverlayHeld(bool held)
{
	if (_spaceOverlayHeld.exchange(held, std::memory_order_acq_rel) == held)
		return;

	// Releasing Space starts a fresh grace period after the visible hold.
	PulseOverlay();
}

void Quantiser::SetGestureOverlayHeld(bool held)
{
	if (_gestureOverlayHeld.exchange(held, std::memory_order_acq_rel) == held)
		return;
	if (!_spaceOverlayHeld.load(std::memory_order_acquire))
		PulseOverlay();
}

void Quantiser::ClearOverlay() noexcept
{
	_spaceOverlayHeld = false;
	_gestureOverlayHeld = false;
	_overlayState.store(StateInactive, std::memory_order_release);
}

float Quantiser::OverlayAlpha(Time now) const
{
	const auto state = _overlayState.load(std::memory_order_acquire);
	if (_spaceOverlayHeld.load(std::memory_order_acquire) || _gestureOverlayHeld.load(std::memory_order_acquire))
		return 1.0f;
	if (state == StateInactive)
		return 0.0f;

	const auto lastActive = Time(Time::duration(state));
	const auto elapsed = utils::Timer::GetElapsedSeconds(lastActive, now) - TapTempoTracker::GracePeriodSeconds;
	if (elapsed <= 0.0)
		return 1.0f;
	if (elapsed >= OverlayFadeSeconds)
		return 0.0f;

	return static_cast<float>(1.0 - (elapsed / OverlayFadeSeconds));
}

void Quantiser::ApplyOverlayAlpha(float alpha,
	const std::vector<std::shared_ptr<Station>>& stations)
{
	for (const auto& station : stations)
	{
		if (station)
			station->SetQuantisationOverlayAlpha(alpha);
	}
}

std::string Quantiser::_MasterTargetLabel(const std::shared_ptr<LoopTake>& take,const std::shared_ptr<Loop>& explicitLoop,
    const std::vector<std::shared_ptr<Station>>& stations, bool display) const
{
    for(const auto& station:stations) if(station)
    {
        const auto& takes=display ? station->GetLoopTakesInDisplayOrder() : station->GetLoopTakes();
        const auto found=std::find(takes.begin(),takes.end(),take);
        if(found!=takes.end()) return station->Name()+" / take "+std::to_string(std::distance(takes.begin(),found)+1)+
            (explicitLoop ? " / audio "+std::to_string(explicitLoop->LoopChannel()+1u) : "");
    }
    return {};
}

void Quantiser::RefreshMasterLabels(const std::vector<std::shared_ptr<Station>>& stations)
{
    // Keep the original tempo description. Moving a take never re-deduces timing.
    for (auto* identity : {&_pendingMasterIdentity, &_acceptedMasterIdentity})
    {
        if (!*identity) continue;
        auto& master = **identity;
        const auto label = _MasterTargetLabel(master.Take.lock(), master.ExplicitLoop.lock(), stations, true);
        if (label.empty()) continue;
        auto next = label + master.Timing;
        if (master.Name == next) continue;
        if ((identity == &_pendingMasterIdentity || !_pendingMasterIdentity) &&
            !master.Name.empty() && _masterStatus.ends_with(master.Name))
            _masterStatus.replace(_masterStatus.size() - master.Name.size(), master.Name.size(), next);
        master.Name = std::move(next);
    }
}

void Quantiser::_RememberRecordedMaster(const std::shared_ptr<LoopTake>& take,const std::shared_ptr<Loop>& explicitLoop,
    const std::vector<std::shared_ptr<Station>>& stations,unsigned int sampleRate)
{
    if(!take) return;
    if(!sampleRate) sampleRate=static_cast<unsigned int>(take->GetSampleRate());
    const auto length=_masterLoopLengthSamps.load();
    const auto seed=EffectiveSamps() ? EffectiveSamps() : _clock ? _clock->QuantiseSamps() : 0u;
    const auto bpi=ActiveGridDivisions() ? ActiveGridDivisions() : seed ? static_cast<unsigned int>(length/seed) : 0u;
    auto label=_MasterTargetLabel(take,explicitLoop,stations);
    std::string suffix;
    if(auto timing=TimingFromSeedAndMaster(seed,length,sampleRate)) suffix=" - "+std::to_string(static_cast<int>(std::lround(timing->Bpm)))+" BPM / "+std::to_string(bpi)+" BPI";
    _acceptedMasterIdentity=MasterIdentity{take,explicitLoop,static_cast<bool>(explicitLoop),
        {length,_masterOriginalBufferLengthSamps.load(),take->RecordingMasterLengthSamps(),seed,bpi,sampleRate,_clock ? _clock->Quantisation()==Timer::QUANTISE_POWER : _seedUsesPowers,static_cast<unsigned int>(take->GetSampleRate()),take->RecordingGeometry().Bpi,explicitLoop ? explicitLoop->LoopLength() : take->VisualLoopLengthSamps()},label+suffix,suffix};
    _masterStatus="Current master - "+_acceptedMasterIdentity->Name;
}

bool Quantiser::TrySetMasterFromHover(const std::shared_ptr<base::GuiElement>& hovering,unsigned int depth,
    const std::vector<std::shared_ptr<Station>>& stations,unsigned int sampleRate,const io::UserConfig& cfg,bool confirm)
{
    return SetMasterFromTarget(hovering,depth,stations,sampleRate,cfg,confirm).Outcome != MasterOutcome::Rejected;
}

bool Quantiser::CanUseMasterTarget(const std::shared_ptr<base::GuiElement>& candidate,unsigned int depth,
    const std::vector<std::shared_ptr<Station>>& stations) const
{
    const auto target=_ResolveInteractionTarget(candidate,depth,stations);
    if (!target || !target->StationRef || !target->TakeRef || !target->MasterLengthSamps ||
        target->StationRef->IsRemote() || target->StationRef->MembershipRemoving() || target->TakeRef->IsCaptureCancelled() ||
        !target->TakeRef->HasCompletedTimingMaterial() || target->TakeRef->HasPendingTriggerCapture()) return false;
    if(target->RepresentativeLoopRef) return target->RepresentativeLoopRef->CanUseAsTimingReference();
    return std::any_of(target->TakeRef->GetMidiLoops().begin(),target->TakeRef->GetMidiLoops().end(),
        [](const auto& stream){return stream && stream->LoopLengthSamps()>0u;});
}

std::string Quantiser::DescribeMasterTarget(const std::shared_ptr<base::GuiElement>& candidate,unsigned int depth,
    const std::vector<std::shared_ptr<Station>>& stations,unsigned int sampleRate,const io::UserConfig& cfg) const
{
    if(!CanUseMasterTarget(candidate,depth,stations)) return {};
    const auto target=_ResolveInteractionTarget(candidate,depth,stations);
    const auto loop=depth==base::DEPTH_LOOP ? target->LoopRef : nullptr;
    if(_acceptedMasterIdentity && _acceptedMasterIdentity->Take.lock()==target->TakeRef &&
        _acceptedMasterIdentity->HasExplicitLoop==static_cast<bool>(loop) && (!loop || _acceptedMasterIdentity->ExplicitLoop.lock()==loop) &&
        _acceptedMasterIdentity->Geometry.Length==target->MasterLengthSamps && _acceptedMasterIdentity->Geometry.Rate==sampleRate)
        return _MasterTargetLabel(target->TakeRef,loop,stations,true)+_acceptedMasterIdentity->Timing;
    auto text=_MasterTargetLabel(target->TakeRef,loop,stations,true);
    if(const auto timing=DeduceSeedTiming(target->MasterLengthSamps,sampleRate,Policy(cfg)))
        text+=" - "+std::to_string(static_cast<int>(std::lround(timing->Bpm)))+" BPM / "+std::to_string(timing->Bpi)+" BPI";
    return text;
}

Quantiser::MasterResult Quantiser::SetMasterFromTarget(const std::shared_ptr<base::GuiElement>& hovering,unsigned int depth,
    const std::vector<std::shared_ptr<Station>>& stations,unsigned int sampleRate,const io::UserConfig& cfg,bool confirm,
    std::chrono::steady_clock::time_point now,bool sessionAllowed)
{
    const auto reject=[&](const std::string& message) { _masterStatus=message; return MasterResult{MasterOutcome::Rejected,message}; };
    auto target=_ResolveInteractionTarget(hovering,depth,stations);
    if (!target || !target->StationRef || !target->TakeRef) return reject("Choose a completed local take or loop");
    if (target->StationRef->IsRemote() || target->StationRef->MembershipRemoving() || target->TakeRef->IsCaptureCancelled() ||
        !target->TakeRef->HasCompletedTimingMaterial() || target->TakeRef->HasPendingTriggerCapture())
        return reject("Master requires completed local playback");
    const auto masterLength=target->MasterLengthSamps;
    const bool playableMidi=std::any_of(target->TakeRef->GetMidiLoops().begin(),target->TakeRef->GetMidiLoops().end(),
        [](const auto& stream){return stream && stream->LoopLengthSamps()>0u;});
    if (!masterLength || (!target->RepresentativeLoopRef && !playableMidi) ||
        (target->RepresentativeLoopRef && !target->RepresentativeLoopRef->CanUseAsTimingReference()))
        return reject("Master material is not playable");
    const auto timing=DeduceSeedTiming(masterLength,sampleRate,Policy(cfg));
    if (!timing) return reject("Master timing is unavailable");
    const MasterGeometry geometry{masterLength,target->RepresentativeLoopRef ? target->RepresentativeLoopRef->PhysicalLoopLength() : masterLength,
        target->TakeRef->RecordingMasterLengthSamps(),timing->SeedSamps,timing->Bpi,sampleRate,cfg.Loop.SeedUsesPowers,
        static_cast<unsigned int>(target->TakeRef->GetSampleRate()),target->TakeRef->RecordingGeometry().Bpi,
        depth==base::DEPTH_LOOP && target->LoopRef ? target->LoopRef->LoopLength() : target->TakeRef->VisualLoopLengthSamps()};
    const auto explicitLoop=depth==base::DEPTH_LOOP ? target->LoopRef : nullptr;
    const auto matches=[&](const MasterIdentity& identity) {
        return identity.Take.lock()==target->TakeRef && identity.HasExplicitLoop==static_cast<bool>(explicitLoop) &&
            (!explicitLoop || identity.ExplicitLoop.lock()==explicitLoop) && identity.Geometry==geometry;
    };
    if (_localMasterTimingPending)
    {
        if (_pendingMasterIdentity && matches(*_pendingMasterIdentity)) { _masterStatus="Applying - "+_pendingMasterIdentity->Name; return {MasterOutcome::Unchanged,"Already applying this master"}; }
        return reject("Master change is already applying"+(_pendingMasterIdentity ? " - "+_pendingMasterIdentity->Name : ""));
    }
    if (_acceptedMasterIdentity)
    {
        const auto& accepted=*_acceptedMasterIdentity; const auto& source=accepted.Geometry;
        // Remote authority and subdivision grids are not source geometry.
        const bool same=accepted.Take.lock()==target->TakeRef && accepted.HasExplicitLoop==static_cast<bool>(explicitLoop) &&
            (!explicitLoop || accepted.ExplicitLoop.lock()==explicitLoop) && source.Length==geometry.Length && source.Physical==geometry.Physical &&
            source.Baseline==geometry.Baseline && source.SourceBpi==geometry.SourceBpi && source.SourceRate==geometry.SourceRate &&
            (!source.Rate || source.Rate==geometry.Rate);
        if(same) { if(!_acceptedMasterIdentity->Geometry.Rate) _acceptedMasterIdentity->Geometry.Rate=sampleRate;
            _masterStatus="Already master - "+accepted.Name; return {MasterOutcome::Unchanged,_masterStatus}; }
    }
    if (!sessionAllowed) return reject("Master change unavailable while session is busy");
    const auto name=_MasterTargetLabel(target->TakeRef,explicitLoop,stations);
    const auto suffix=" - "+std::to_string(static_cast<int>(std::lround(timing->Bpm)))+" BPM / "+std::to_string(timing->Bpi)+" BPI";
    MasterIdentity identity{target->TakeRef,explicitLoop,static_cast<bool>(explicitLoop),geometry,name+suffix,suffix};

	if (_localMasterTimingPublisher && !_localMasterTimingPending)
	{
		_previousMasterLoop = _masterLoop;
		_previousGridSource = _gridSource.load(std::memory_order_acquire);
		_previousMasterLoopLengthSamps = _masterLoopLengthSamps.load(std::memory_order_acquire);
		_previousMasterOriginalBufferLengthSamps = _masterOriginalBufferLengthSamps.load(std::memory_order_acquire);
		_previousActiveGridDivisions = _activeGridDivisions.load(std::memory_order_acquire);
		_previousEffectiveQuantiseSamps = _effectiveQuantiseSamps.load(std::memory_order_acquire);
		_previousSeedUsesPowers = _seedUsesPowers;
	}
	_masterLoop = target->RepresentativeLoopRef;
	{
		std::scoped_lock tapTempoLock(_tapTempoMutex);
		_masterLoopLengthSamps.store(masterLength, std::memory_order_release);
		_masterOriginalBufferLengthSamps.store(_masterLoop ? _masterLoop->PhysicalLoopLength() : masterLength,
			std::memory_order_release);
		_tapTempo.Clear();
	}

	SetSeedUsesPowers(cfg.Loop.SeedUsesPowers);
	if (_localMasterTimingPublisher)
	{
		// The target cursor is sampled from retained audio snapshots at the block
		// boundary, then installed together with the new geometry.
		_localMasterTimingPending = true;
        _pendingMasterIdentity=identity; _pendingMasterStartedAt=now;
		_pendingMasterTake = target->TakeRef;
		_pendingLocalMasterTimingVersion = _localMasterTimingPublisher(*timing,
			_seedUsesPowers ? Timer::QUANTISE_POWER : Timer::QUANTISE_MULTIPLE,
			target->TakeRef.get(), _masterLoop.get());
        if(!_pendingLocalMasterTimingVersion) { CancelLocalMasterTiming(0u); return reject("Master change unavailable"); }
		_effectiveQuantiseSamps.store(timing->SeedSamps, std::memory_order_release);
		_activeGridDivisions.store(timing->Bpi, std::memory_order_release);
		_gridSource.store(QuantisationGridSource::Default, std::memory_order_release);
		_armReclock.store(false, std::memory_order_release);
	}
	else
	{
		ApplyTiming(*timing, "master loop");
		if (_clock && target->TakeRef)
			_clock->SetMasterLoopIndexFrac(target->RepresentativeLoopRef && target->RepresentativeLoopRef->LoopLength()
				? 1.0 - static_cast<double>(target->RepresentativeLoopRef->PlaybackBodyIndex()) / target->RepresentativeLoopRef->LoopLength()
				: target->TakeRef->LoopIndexFrac());
	}
	if (!_localMasterTimingPublisher)
    {
        _acceptedMasterIdentity=identity;
		SetMidiGrain(timing->SeedSamps, "master loop", stations);
    }
	UpdateStationHints(hovering, depth, confirm, stations);

    if (_localMasterTimingPublisher)
        _masterStatus="Applying - "+identity.Name;
    else { _acceptedMasterIdentity=identity; _masterStatus="Current master - "+identity.Name; }
    return {_localMasterTimingPublisher ? MasterOutcome::Applying : MasterOutcome::Accepted,_masterStatus};
}

bool Quantiser::PendingMasterTargetValid(const std::vector<std::shared_ptr<Station>>& stations) const
{
    if (!_pendingMasterTake) return false;
    for (const auto& station:stations)
        if(station && !station->IsRemote() && !station->MembershipRemoving())
            for(const auto& take:station->GetLoopTakes()) if(take==_pendingMasterTake && !take->IsCaptureCancelled())
            {
                if(!take->HasCompletedTimingMaterial() || take->HasPendingTriggerCapture()) return false;
                if (_masterLoop && (std::find(take->GetLoops().begin(),take->GetLoops().end(),_masterLoop)==take->GetLoops().end() ||
                    !_masterLoop->CanUseAsTimingReference())) return false;
                if (!_pendingMasterIdentity) return true; // Existing tap promotion uses the same bounded handshake.
                const auto& geometry=_pendingMasterIdentity->Geometry;
                if(take->RecordingMasterLengthSamps()!=geometry.Baseline || take->RecordingGeometry().Bpi!=geometry.SourceBpi ||
                    static_cast<unsigned int>(take->GetSampleRate())!=geometry.SourceRate ||
                    (_masterLoop && _masterLoop->PhysicalLoopLength()!=geometry.Physical)) return false;
                if (_pendingMasterIdentity->HasExplicitLoop)
                {
                    const auto loop=_pendingMasterIdentity->ExplicitLoop.lock();
                    return loop && std::find(take->GetLoops().begin(),take->GetLoops().end(),loop)!=take->GetLoops().end() &&
                        loop->CanUseAsTimingReference() && loop->LoopLength()==_pendingMasterIdentity->Geometry.SourceLength &&
                        loop->PhysicalLoopLength()==_pendingMasterIdentity->Geometry.Physical;
                }
                return take->VisualLoopLengthSamps()==_pendingMasterIdentity->Geometry.SourceLength;
            }
    return false;
}

void Quantiser::CompleteLocalMasterTiming()
{
    if (_pendingMasterIdentity) { _acceptedMasterIdentity=std::move(_pendingMasterIdentity); _masterStatus="Current master - "+_acceptedMasterIdentity->Name; }
    if(_acceptedMasterIdentity)
        if(const auto take=_acceptedMasterIdentity->Take.lock())
        {
            auto& geometry=_acceptedMasterIdentity->Geometry;
            geometry.Baseline=take->RecordingMasterLengthSamps(); geometry.SourceBpi=take->RecordingGeometry().Bpi;
            geometry.SourceLength=_acceptedMasterIdentity->HasExplicitLoop && _masterLoop ? _masterLoop->LoopLength() : take->VisualLoopLengthSamps();
        }
    _pendingMasterIdentity.reset(); _pendingMasterTapEdit=false; _localMasterTimingPending=false;
    _pendingMasterTake.reset(); _previousMasterLoop.reset();
}

void Quantiser::CancelLocalMasterTiming(std::uint64_t version) noexcept
{
	if (!_localMasterTimingPending || _pendingLocalMasterTimingVersion != version) return;
	_masterLoop = std::move(_previousMasterLoop);
	_gridSource.store(_previousGridSource, std::memory_order_release);
	_masterLoopLengthSamps.store(_previousMasterLoopLengthSamps, std::memory_order_release);
	_masterOriginalBufferLengthSamps.store(_previousMasterOriginalBufferLengthSamps, std::memory_order_release);
	_activeGridDivisions.store(_previousActiveGridDivisions, std::memory_order_release);
	_effectiveQuantiseSamps.store(_previousEffectiveQuantiseSamps, std::memory_order_release);
	_seedUsesPowers = _previousSeedUsesPowers;
	_pendingMasterIdentity.reset();
	_pendingMasterTake.reset();
	_pendingMasterTapEdit = false;
	_pendingLocalMasterTimingVersion = 0u;
	_localMasterTimingPending = false;
}

void Quantiser::UpdateStationHints(const std::shared_ptr<base::GuiElement>& candidate,
	unsigned int depth,
	bool confirmCandidate,
	const std::vector<std::shared_ptr<Station>>& stations)
{
	ClearStationHints(stations);
	AdoptRecordedMaster(stations);

	for (const auto& station : stations)
		if (station) station->SetMasterAudioReferenceOffsetSamps(_MasterAudioReferenceOffsetSamps());
	const auto seed = EffectiveSamps();
	if (!_clock || seed == 0u)
		return;
	const auto masterLengthSamps = _masterLoopLengthSamps.load(std::memory_order_acquire);
	const auto master = masterLengthSamps > 0ul ? static_cast<unsigned int>(masterLengthSamps) : seed;
	if (_masterLoop)
	{
		auto masterTarget = _ResolveInteractionTarget(_masterLoop, base::DEPTH_LOOP, stations);
		if (masterTarget && masterTarget->StationRef)
		{
			masterTarget->StationRef->SetQuantisationParams(QuantisationParams{
				seed,
				master
			}, false);
		}
	}

	if (!candidate)
		return;

	const auto candidateTarget = _ResolveInteractionTarget(candidate, depth, stations);
	if (!candidateTarget || candidateTarget->MasterLengthSamps == 0ul)
		return;

	if (candidateTarget->StationRef)
	{
		candidateTarget->StationRef->SetQuantisationParams(QuantisationParams{
			seed,
			static_cast<unsigned int>(candidateTarget->MasterLengthSamps)
		}, confirmCandidate);
	}
}

void Quantiser::ClearStationHints(const std::vector<std::shared_ptr<Station>>& stations)
{
	for (const auto& station : stations)
		station->ClearQuantisationParams();
}

std::optional<Quantiser::InteractionTarget> Quantiser::_ResolveInteractionTarget(
	const std::shared_ptr<base::GuiElement>& target,
	unsigned int depth,
	const std::vector<std::shared_ptr<Station>>& stations) const
{
	if (!target)
		return std::nullopt;

	InteractionTarget resolved;
	resolved.StationRef = std::dynamic_pointer_cast<Station>(target);
	resolved.TakeRef = std::dynamic_pointer_cast<LoopTake>(target);
	resolved.LoopRef = std::dynamic_pointer_cast<Loop>(target);

	switch (depth)
	{
	case base::DEPTH_STATION:
		if (!resolved.StationRef)
			return std::nullopt;
		return resolved;
	case base::DEPTH_LOOPTAKE:
		if (!resolved.TakeRef)
			return std::nullopt;

		for (const auto& station : stations)
		{
            if (!station) continue;
			const auto& takes = station->GetLoopTakes();
			if (std::find(takes.begin(), takes.end(), resolved.TakeRef) != takes.end())
			{
				resolved.StationRef = station;
				break;
			}
		}

		resolved.MasterLengthSamps = resolved.TakeRef->VisualLoopLengthSamps();

		for (const auto& loop : resolved.TakeRef->GetLoops())
		{
			if (!loop)
				continue;

			if (!resolved.RepresentativeLoopRef || (loop->LoopLength() > resolved.RepresentativeLoopRef->LoopLength()))
				resolved.RepresentativeLoopRef = loop;
			resolved.MasterLengthSamps = std::max(resolved.MasterLengthSamps, loop->LoopLength());
		}

		return resolved;
	case base::DEPTH_LOOP:
        if (!resolved.LoopRef)
            for(const auto& station:stations) if(station)
                for(const auto& take:station->GetLoopTakes()) if(take)
                    for(const auto& stream:take->GetMidiLoops()) if(stream && stream->Model()==target)
                    {
                        resolved.StationRef=station; resolved.TakeRef=take;
                        resolved.MasterLengthSamps=take->VisualLoopLengthSamps(); return resolved;
                    }
		if (!resolved.LoopRef)
			return std::nullopt;

		for (const auto& station : stations)
		{
            if (!station) continue;
			for (const auto& take : station->GetLoopTakes())
			{
				const auto& loops = take->GetLoops();
				if (std::find(loops.begin(), loops.end(), resolved.LoopRef) != loops.end())
				{
					resolved.StationRef = station;
					resolved.TakeRef = take;
					resolved.RepresentativeLoopRef = resolved.LoopRef;
					resolved.MasterLengthSamps = resolved.LoopRef->LoopLength();
					return resolved;
				}
			}
		}

		return std::nullopt;
	default:
		return std::nullopt;
	}
}

unsigned int Quantiser::EffectiveSamps() const noexcept
{
	return _effectiveQuantiseSamps.load(std::memory_order_acquire);
}

unsigned int Quantiser::ActiveGridDivisions() const noexcept
{
	return _activeGridDivisions.load(std::memory_order_acquire);
}

QuantisationGrid Quantiser::ActiveGrid() const noexcept
{
	return { ActiveGridDivisions(), _gridSource.load(std::memory_order_acquire) };
}

std::int32_t Quantiser::GlobalPhaseOffsetSamps() const noexcept
{
	return _globalPhaseOffsetSamps;
}

bool Quantiser::IsArmedForReclock() const noexcept
{
	return _armReclock.load(std::memory_order_acquire);
}

std::shared_ptr<Timer> Quantiser::Clock() const noexcept
{
	return _clock;
}

std::optional<QuantisationTiming> Quantiser::CurrentTempoTiming(unsigned int sampleRate) const
{
	if (_acceptedRemoteGrid.IntervalLengthSamps > 0ul && _acceptedRemoteGrid.Bpi > 0u)
	{
		const auto& remote = _acceptedRemoteGrid;
		const auto seed = static_cast<unsigned int>((static_cast<std::uint64_t>(remote.IntervalLengthSamps)
			+ remote.Bpi / 2u) / remote.Bpi);
		return QuantisationTiming{ seed, static_cast<unsigned int>(remote.IntervalLengthSamps),
			remote.Bpi, remote.Bpm, remote.Bpi };
	}
	auto seedSamps = _effectiveQuantiseSamps.load(std::memory_order_acquire);
	auto masterLoopSamps = _masterLoopLengthSamps.load(std::memory_order_acquire);
	if (_clock && (seedSamps == 0u || masterLoopSamps == 0ul))
	{
		seedSamps = _clock->QuantiseSamps();
		masterLoopSamps = _clock->SeedSourceLength();
	}
	auto timing = TimingFromSeedAndMaster(seedSamps, masterLoopSamps, sampleRate);
    if (_clock && _clock->SeedSourceLength() && _clock->MasterBeatsPerInterval())
    {
        const auto length = _clock->SeedSourceLength();
        const auto beats = _clock->MasterBeatsPerInterval();
        timing = QuantisationTiming{_clock->QuantiseSamps(), static_cast<unsigned int>(length), beats,
            static_cast<float>(60.0 * sampleRate * beats / length), beats};
    }
    if (timing && _clock) timing->Bpm *= static_cast<float>(_clock->AppliedPlaybackRate() / _clock->MasterRecordingPlaybackRate());
    return timing;
}

std::optional<Quantiser::TempoStatus> Quantiser::CurrentTempoStatus(unsigned int sampleRate) const
{
	if (_acceptedRemoteGrid.IntervalLengthSamps > 0ul && _acceptedRemoteGrid.Bpi > 0u)
		return TempoStatus{ _acceptedRemoteGrid.Bpm, _acceptedRemoteGrid.Bpi };
	if (const auto timing = CurrentTempoTiming(sampleRate))
		return TempoStatus{ timing->Bpm, timing->Bpi };
	return std::nullopt;
}

QuantisationPolicy Quantiser::Policy(const io::UserConfig& cfg)
{
	QuantisationPolicy policy;
	policy.SeedGrainMinMs = cfg.Loop.SeedGrainMinMs;
	policy.SeedGrainTargetMaxMs = cfg.Loop.SeedGrainTargetMaxMs;
	policy.SeedBpmMin = cfg.Loop.SeedBpmMin;
	policy.SeedUsesPowers = cfg.Loop.SeedUsesPowers;
	return policy;
}

unsigned int Quantiser::MinSeedSamps(unsigned int sampleRate, const QuantisationPolicy& policy)
{
	if (sampleRate == 0u)
		return 0u;

	const auto minMs = std::max(1u, policy.SeedGrainMinMs);
	return _RoundedToUInt((static_cast<double>(sampleRate) * static_cast<double>(minMs)) / 1000.0);
}

std::optional<QuantisationTiming> Quantiser::TimingFromSeedAndMaster(unsigned int seedSamps,
	unsigned long masterSamps,
	unsigned int sampleRate)
{
	if ((seedSamps == 0u) || (masterSamps == 0ul) || (sampleRate == 0u))
		return std::nullopt;

	return _TimingFromSeed(seedSamps, masterSamps, sampleRate);
}

std::optional<QuantisationTiming> Quantiser::DeduceSeedTiming(unsigned long masterLoopSamps,
	unsigned int sampleRate,
	const QuantisationPolicy& policy)
{
	if ((masterLoopSamps == 0ul) || (sampleRate == 0u))
		return std::nullopt;

	auto seedSamps = masterLoopSamps;
	auto minSeed = static_cast<unsigned long>(MinSeedSamps(sampleRate, policy));
	if (minSeed == 0ul)
		return std::nullopt;

	const auto targetMaxMs = std::max(std::max(1u, policy.SeedGrainMinMs), policy.SeedGrainTargetMaxMs);
	const auto targetMaxSeed = static_cast<unsigned long>(_RoundedToUInt(std::max(static_cast<double>(minSeed),
		(static_cast<double>(sampleRate) * static_cast<double>(targetMaxMs)) / 1000.0)));

	while ((seedSamps >= targetMaxSeed) && ((seedSamps / 2ul) >= minSeed))
		seedSamps /= 2ul;

	const auto minBpm = static_cast<float>(std::max(1u, policy.SeedBpmMin));
	while (((60.0f * static_cast<float>(sampleRate)) / static_cast<float>(seedSamps)) < minBpm
		&& ((seedSamps / 2ul) >= minSeed))
	{
		seedSamps /= 2ul;
	}

	if (seedSamps > std::numeric_limits<unsigned int>::max())
		return std::nullopt;

	return _TimingFromSeed(static_cast<unsigned int>(seedSamps), masterLoopSamps, sampleRate);
}

std::optional<QuantisationTiming> Quantiser::DeduceTapSeedTiming(unsigned long requestedSeedSamps,
	unsigned int sampleRate,
	const QuantisationPolicy& policy)
{
	if ((requestedSeedSamps == 0ul) || (sampleRate == 0u))
		return std::nullopt;

	const auto minSeed = MinSeedSamps(sampleRate, policy);
	if (minSeed == 0u)
		return std::nullopt;

	const auto seedSamps = _ClampToUInt(std::max<unsigned long>(requestedSeedSamps, minSeed));
	return _TimingFromSeed(seedSamps, seedSamps, sampleRate);
}

void TapTempoTracker::Clear() noexcept
{
	_lastTapSample.reset();
	_estimatedGapSamps.reset();
}

std::optional<QuantisationTiming> TapTempoTracker::TapAtSample(std::uint64_t samplePosition,
	unsigned int sampleRate,
	unsigned long masterLoopSamps,
	const QuantisationPolicy& policy, std::optional<double> sourceGap)
{
	if (!sampleRate || (sourceGap && (!std::isfinite(*sourceGap) || *sourceGap <= 0.0)))
	{
		Clear();
		return std::nullopt;
	}
	if (!_lastTapSample.has_value())
	{
		_lastTapSample = samplePosition;
		return std::nullopt;
	}

	if (samplePosition <= _lastTapSample.value())
	{
		Clear();
		_lastTapSample = samplePosition;
		return std::nullopt;
	}

	const auto gap = static_cast<double>(samplePosition - _lastTapSample.value());

	// Reset if the inter-tap gap reaches the timeout; treat this tap as a fresh first tap.
	if (sampleRate > 0u && gap >= GracePeriodSeconds * static_cast<double>(sampleRate))
	{
		Clear();
		_lastTapSample = samplePosition;
		return std::nullopt;
	}

	_lastTapSample = samplePosition;
	_estimatedGapSamps = _estimatedGapSamps.has_value() ?
		((_estimatedGapSamps.value() * 0.5) + (sourceGap.value_or(gap) * 0.5)) :
		sourceGap.value_or(gap);

	return CurrentTiming(masterLoopSamps, sampleRate, policy);
}

std::optional<QuantisationTiming> TapTempoTracker::CurrentTiming(unsigned long masterLoopSamps,
	unsigned int sampleRate,
	const QuantisationPolicy& policy) const
{
	if (!_estimatedGapSamps.has_value())
		return std::nullopt;

	const auto requestedSeedSamps = static_cast<unsigned long>(_estimatedGapSamps.value() + 0.5);
	if (masterLoopSamps > 0ul)
		return Quantiser::DeduceTapSeedTimingFromMaster(requestedSeedSamps, masterLoopSamps, sampleRate);

	return Quantiser::DeduceTapSeedTiming(requestedSeedSamps, sampleRate, policy);
}

bool TapTempoTracker::HasEstimate() const noexcept
{
	return _estimatedGapSamps.has_value();
}

std::optional<QuantisationTiming> Quantiser::DeduceTapSeedTimingFromMaster(unsigned long tapGapSamps,
	unsigned long masterLoopSamps,
	unsigned int sampleRate)
{
	if ((tapGapSamps == 0ul) || (masterLoopSamps == 0ul) || (sampleRate == 0u))
		return std::nullopt;

	// Taps express musical divisions, not a sample divisor search. Rebuild the
	// exact local geometry from the immutable recording length so repeated meter
	// changes never compound a previous trim.
	const auto requestedBpi = static_cast<unsigned long>((masterLoopSamps + (tapGapSamps / 2ul)) / tapGapSamps);
	if (requestedBpi == 0ul || requestedBpi > std::numeric_limits<unsigned int>::max())
		return std::nullopt;
	const auto grain = masterLoopSamps / requestedBpi;
	if (grain == 0ul || grain > std::numeric_limits<unsigned int>::max())
		return std::nullopt;
	auto timing = _TimingFromSeed(static_cast<unsigned int>(grain), grain * requestedBpi, sampleRate);
    if (timing)
    {
        timing->SeedCount = static_cast<unsigned int>(requestedBpi);
        timing->Bpi = static_cast<unsigned int>(requestedBpi);
    }
    return timing;
}

void Quantiser::DetachTakeMaster(const std::shared_ptr<LoopTake>& take)
{
    if(!take) return;
    if(_acceptedMasterIdentity && _acceptedMasterIdentity->Take.lock()==take)
    { _acceptedMasterIdentity.reset(); _masterStatus=_pendingMasterIdentity ? "Applying - "+_pendingMasterIdentity->Name : "Master removed; timing preserved"; }
    for(const auto& loop:take->GetLoops())
    {
        if(loop==_masterLoop) _masterLoop.reset();
        if(loop==_previousMasterLoop) _previousMasterLoop.reset();
    }
}

void Quantiser::ReconcileMasterMembership(const std::vector<std::shared_ptr<Station>>& stations)
{
    const auto present=[&](const std::shared_ptr<LoopTake>& target) {
        for(const auto& station:stations) if(station && !station->IsRemote() && !station->MembershipRemoving())
            for(const auto& take:station->GetLoopTakeSnapshot()) if(take==target && !take->IsCaptureCancelled()) return true;
        return false;
    };
    if(_acceptedMasterIdentity)
    {
        const auto take=_acceptedMasterIdentity->Take.lock();
        if(!take || !present(take)) { DetachTakeMaster(take); _acceptedMasterIdentity.reset(); _masterStatus=_pendingMasterIdentity ? "Applying - "+_pendingMasterIdentity->Name : "Master removed; timing preserved"; }
    }
    const auto loopPresent=[&](const std::shared_ptr<Loop>& loop) {
        if(!loop) return true;
        for(const auto& station:stations) if(station && !station->IsRemote() && !station->MembershipRemoving())
            for(const auto& take:station->GetLoopTakeSnapshot()) if(take && !take->IsCaptureCancelled())
                if(take->FindStagedAudioLoopById(loop->Id())==loop) return true;
        return false;
    };
    if(!loopPresent(_previousMasterLoop)) _previousMasterLoop.reset();
    // A take-level choice survives loss of its representative audio lane.
    if (!loopPresent(_masterLoop) && _acceptedMasterIdentity && !_acceptedMasterIdentity->HasExplicitLoop)
        if (const auto take = _acceptedMasterIdentity->Take.lock())
            _masterLoop = take->TimingMaterialForRestore().first;
    if(!loopPresent(_masterLoop)) { _masterLoop.reset(); if(!_localMasterTimingPending) { _acceptedMasterIdentity.reset(); _masterStatus=_pendingMasterIdentity ? "Applying - "+_pendingMasterIdentity->Name : "Master removed; timing preserved"; } }
}

void Quantiser::SuspendStationMasters(const std::vector<std::shared_ptr<Station>>& outgoing)
{
    // The accepted timing stays in force through the receiver handshake.
    // Preserve the exact choice, including a restored MIDI-only master.
    SuspendedMaster prior{_acceptedMasterIdentity, _masterLoop, _masterStatus};
    for (const auto& station : outgoing) DetachStationMaster(station);
    if ((prior.Identity && !_acceptedMasterIdentity) || (prior.Master && !_masterLoop))
        _suspendedMaster = std::move(prior);
}

void Quantiser::FinishStationRemoval(bool accepted)
{
    if (!_suspendedMaster) return;
    if (!accepted && !_localMasterTimingPending && !_acceptedMasterIdentity && !_masterLoop)
    {
        _acceptedMasterIdentity = std::move(_suspendedMaster->Identity);
        _masterLoop = std::move(_suspendedMaster->Master);
        _masterStatus = std::move(_suspendedMaster->Status);
    }
    _suspendedMaster.reset();
}

void Quantiser::DetachStationMaster(const std::shared_ptr<Station>& station)
{
    if(station) for(const auto& take:station->GetLoopTakeSnapshot()) DetachTakeMaster(take);
}

void engine::Quantiser::SetDefaultMidiQuantisationFraction(midi::MidiQuantisationFraction fraction,
	const std::vector<std::shared_ptr<Station>>& stations, bool updateExisting)
{
	_defaultMidiQuantisationFraction = fraction;
	for (const auto& station : stations)
	{
		if (!station || station->IsRemote()) continue;
		station->SetDefaultMidiQuantisationFraction(fraction);
		if (updateExisting) for (const auto& take : station->GetLoopTakes())
		{
			auto settings = take->MidiQuantisation();
			settings.Fraction = fraction;
			take->TryEditMidiGrid(settings);
		}
	}
}

std::string engine::Quantiser::MasterAudioLoopId() const
{
	return _masterLoop ? _masterLoop->Id() : std::string{};
}
void engine::Quantiser::RestoreMasterAudioLoopId(const std::string& id,
	const std::vector<std::shared_ptr<Station>>& stations)
{
	if (id.empty()) return;
	for (const auto& station : stations)
		if (station && !station->IsRemote()) for (const auto& take : station->GetLoopTakes())
			if (const auto loop = take ? take->FindStagedAudioLoopById(id) : nullptr)
			{
				_masterLoop = loop;
				_masterLoopLengthSamps.store(_clock && _clock->SeedSourceLength() ? _clock->SeedSourceLength() : loop->LoopLength(), std::memory_order_release);
				_masterOriginalBufferLengthSamps.store(loop->PhysicalLoopLength(), std::memory_order_release);
                _RememberRecordedMaster(take,loop,stations);
				for (const auto& member : stations)
					if (member) member->SetMasterAudioReferenceOffsetSamps(_MasterAudioReferenceOffsetSamps());
				return;
			}
}
std::optional<engine::ChosenMasterReference> engine::Quantiser::ExportChosenMasterReference(
    const std::vector<std::shared_ptr<Station>>& stations) const
{
    if(!_acceptedMasterIdentity || _localMasterTimingPending) return {};
    const auto take=_acceptedMasterIdentity->Take.lock();
    const auto loop=_acceptedMasterIdentity->ExplicitLoop.lock();
    if(!take || take->IsCaptureCancelled() || (take->TakeState()!=LoopTake::STATE_PLAYING && (take->TakeState()!=LoopTake::STATE_INACTIVE || std::none_of(_restoredMasterCandidates.begin(),_restoredMasterCandidates.end(),[&](const auto& loaded) { return loaded.lock()==take; }))) || take->HasPendingTriggerCapture() || !take->TimingMaterialForRestore().second || (_acceptedMasterIdentity->HasExplicitLoop && (!loop || !loop->CanUseAsTimingReference()))) return {};
    std::optional<ChosenMasterReference> result;
    for(const auto& station:stations)
        if(station && !station->IsRemote() && !station->MembershipRemoving())
            for(const auto& member:station->GetLoopTakeSnapshot()) if(member==take)
            {
                if(result || station->Id().empty() || take->Id().empty()) return {};
                if(loop && (loop->Id().empty() || take->FindStagedAudioLoopById(loop->Id())!=loop)) return {};
                result=ChosenMasterReference{station->Id(),take->Id(),loop ? std::optional<std::string>{loop->Id()} : std::nullopt};
            }
    if(result)
    {
        unsigned int matches=0u;
        for(const auto& station:stations) if(station && station->Id()==result->StationId)
            for(const auto& member:station->GetLoopTakeSnapshot()) if(member && member->Id()==result->TakeId) ++matches;
        if(matches!=1u) return {};
    }
    return result;
}

void engine::Quantiser::RestoreChosenMasterReference(const std::optional<ChosenMasterReference>& reference,
    const std::string& legacyAudioId,const std::vector<std::shared_ptr<Station>>& stations,unsigned int sampleRate)
{
    _suspendedMaster.reset();
    _acceptedMasterIdentity.reset(); _masterLoop.reset(); _masterStatus.clear();
    _restoredMasterCandidates.clear();
    std::shared_ptr<LoopTake> chosen;
    std::shared_ptr<Loop> explicitLoop;
    bool ambiguous=false;
    for(const auto& station:stations)
    {
        if(!station || station->IsRemote() || station->MembershipRemoving()) continue;
        for(const auto& take:station->GetLoopTakeSnapshot())
        {
            if(!take) continue;
            _restoredMasterCandidates.push_back(take);
            if(take->IsCaptureCancelled() || (take->TakeState()!=LoopTake::STATE_PLAYING && take->TakeState()!=LoopTake::STATE_INACTIVE) || take->HasPendingTriggerCapture() || !take->TimingMaterialForRestore().second) continue;
            std::shared_ptr<Loop> leaf;
            if(reference)
            {
                if(reference->StationId.empty() || reference->TakeId.empty() || station->Id()!=reference->StationId || take->Id()!=reference->TakeId) continue;
                if(reference->AudioLoopId)
                {
                    if(reference->AudioLoopId->empty()) continue;
                    leaf=take->FindStagedAudioLoopById(*reference->AudioLoopId);
                    if(!leaf || !leaf->CanUseAsTimingReference()) continue;
                }
            }
            else
            {
                if(legacyAudioId.empty()) continue;
                leaf=take->FindStagedAudioLoopById(legacyAudioId);
                if(!leaf || !leaf->CanUseAsTimingReference()) continue;
            }
            if(chosen) { ambiguous=true; continue; }
            chosen=take; explicitLoop=leaf;
        }
    }
    if(!chosen || ambiguous) return; // Saved transport remains authoritative even without a chosen source.
    const auto material=chosen->TimingMaterialForRestore();
    _masterLoop=explicitLoop;
    // Legacy phase reference is valid only inside the explicitly chosen take.
    if(!_masterLoop && !legacyAudioId.empty()) _masterLoop=chosen->FindStagedAudioLoopById(legacyAudioId);
    if(!_masterLoop || !_masterLoop->CanUseAsTimingReference()) _masterLoop=material.first;
    const auto sourceLength=explicitLoop ? explicitLoop->LoopLength() : material.second;
    if(!sourceLength) { _masterLoop.reset(); return; }
    _masterLoopLengthSamps.store(sourceLength);
    _masterOriginalBufferLengthSamps.store(_masterLoop ? _masterLoop->PhysicalLoopLength() : sourceLength);
    _RememberRecordedMaster(chosen,explicitLoop,stations,sampleRate);
    _acceptedMasterIdentity->Geometry.SourceLength=sourceLength;
    for(const auto& station:stations) if(station) station->SetMasterAudioReferenceOffsetSamps(_MasterAudioReferenceOffsetSamps());
}

void engine::Quantiser::AdoptRecordedMaster(const std::vector<std::shared_ptr<Station>>& stations)
{
	if (_suspendedMaster || _masterLoop || (_acceptedMasterIdentity && !_acceptedMasterIdentity->Take.expired()) || _localMasterTimingPending) return;
	const auto wasPresentBeforeReset = [&](const auto& take) {
		return std::any_of(_restoredMasterCandidates.begin(), _restoredMasterCandidates.end(),
			[&](const auto& loaded) { return loaded.lock() == take; }) ||
			std::find(_preReclockTakeIds.begin(), _preReclockTakeIds.end(), take->Id()) != _preReclockTakeIds.end();
	};
	const Station* chosenStation = nullptr;
	std::shared_ptr<LoopTake> chosenTake;
	const auto hasPriority = [&](const auto& station) {
		return station && !station->IsRemote() && !station->MembershipRemoving() &&
			(!chosenStation || Station::RecordedMasterCandidatePrecedes(station.get(), chosenStation));
	};

	if (_acceptedRemoteGrid.IntervalLengthSamps > 0ul
		&& _masterLoopLengthSamps.load(std::memory_order_acquire) == 0ul)
	{
		for (const auto& station : stations)
			if (hasPriority(station))
				for (const auto& take : station->GetLoopTakes())
					if (take && take->IsIndependentRecording() && !take->IsCaptureCancelled() &&
						take->IsCompletedRecording() && !wasPresentBeforeReset(take))
					{
						chosenStation = station.get();
						chosenTake = take;
						break;
					}
		if (chosenTake)
		{
			const auto& loops = chosenTake->GetLoops();
			_masterLoop = loops.empty() ? nullptr : loops.front();
			const auto length = chosenTake->VisualLoopLengthSamps();
			_masterLoopLengthSamps.store(length, std::memory_order_release);
			_masterOriginalBufferLengthSamps.store(_masterLoop ? _masterLoop->PhysicalLoopLength() : length,
				std::memory_order_release);
			_RememberRecordedMaster(chosenTake, {}, stations);
			return;
		}
	}

	std::shared_ptr<Loop> chosenLoop;
	for (const auto& station : stations)
	{
		if (!hasPriority(station)) continue;
		const auto take = station->RecordedMasterTakeOnOwner();
		if (!take || wasPresentBeforeReset(take)) continue;
		const auto& takes = station->GetLoopTakes();
		if (std::find(takes.begin(), takes.end(), take) == takes.end()) continue;
		const auto& loops = take->GetLoops();
		const auto audio = std::find_if(loops.begin(), loops.end(),
			[](const auto& loop) { return loop && loop->LoopLength(); });
		if (audio != loops.end() || (take->VisualLoopLengthSamps() > 0ul && !take->GetMidiLoops().empty()))
		{
			chosenStation = station.get();
			chosenTake = take;
			chosenLoop = audio != loops.end() ? *audio : nullptr;
		}
	}
	if (!chosenTake) return;
	if (chosenLoop)
	{
		_masterLoop = chosenLoop;
		_masterLoopLengthSamps.store(chosenLoop->LoopLength(), std::memory_order_release);
		_masterOriginalBufferLengthSamps.store(chosenLoop->PhysicalLoopLength(), std::memory_order_release);
	}
	else
	{
		const auto length = chosenTake->VisualLoopLengthSamps();
		_masterLoopLengthSamps.store(length);
		_masterOriginalBufferLengthSamps.store(length);
	}
	_RememberRecordedMaster(chosenTake, {}, stations);
}

std::int32_t engine::Quantiser::_MasterAudioReferenceOffsetSamps() const noexcept
{
	if (!_masterLoop || !_masterLoop->LoopLength()) return 0;
	auto offset = static_cast<long long>(std::llround(_masterLoop->AppliedPlaybackOffsetSamps()))
		% static_cast<long long>(_masterLoop->LoopLength());
	if (offset > std::numeric_limits<std::int32_t>::max()) offset -= _masterLoop->LoopLength();
	if (offset < std::numeric_limits<std::int32_t>::min()) offset += _masterLoop->LoopLength();
	return static_cast<std::int32_t>(offset);
}

void engine::Quantiser::RefreshMasterAudioReference(const std::shared_ptr<Station>& station) const
{
    if (station) station->SetMasterAudioReferenceOffsetSamps(_MasterAudioReferenceOffsetSamps());
}

} // namespace engine
