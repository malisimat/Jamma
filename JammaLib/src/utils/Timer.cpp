// Timer advances local master transport only; remote policy belongs to NINJAM and
// per-entity phase remains below AudioHost in the engine hierarchy.
#include "Timer.h"
#include <algorithm>
#include <cmath>
#include <limits>

using namespace utils;

Timer::Timer() :
	_loopCount(0u),
	_sampOffset(0u),
	_quantiseSamps(0u),
	_seedSourceLengthSamps(0ul),
	_quantisation(QUANTISE_OFF)
{
}

Timer::~Timer()
{
}

Time Timer::GetTime()
{
	return std::chrono::steady_clock::now();
}

Time Timer::GetZero()
{
	Time time;
	return time.min();
}

bool Timer::IsZero(Time t)
{
	Time time;
	return time.min() == t;
}

double Timer::GetElapsedSeconds(Time t1, Time t2)
{
	return std::chrono::duration_cast<std::chrono::duration<double>>(t2 - t1).count();
}

std::shared_ptr<const Timer::RecordingSeed> Timer::PendingRecordingSeedOnOwner() const
{
	const auto seed = _recordingSeed.load();
	return seed && seed->Version > _recordingSeedConsumedVersion.load(std::memory_order_acquire)
		&& seed->Version > _recordingSeedCancelledVersion.load(std::memory_order_acquire) ? seed : nullptr;
}

std::shared_ptr<const Timer::RecordingSeed> Timer::ReserveRecordingSeedOnOwner(RecordingSeed seed)
{
	_recordingSeed.collect();
	if (SeedSourceLength() > 0ul || PendingRecordingSeedOnOwner()
		|| seed.GrainSamps == 0u || seed.LengthSamps == 0ul) return nullptr;
	seed.Version = ++_recordingSeedOwnerVersion;
	auto publication = std::make_shared<const RecordingSeed>(seed);
	_recordingSeed.store(publication);
	_recordingSeedPublishedVersion.store(seed.Version, std::memory_order_release);
	return publication;
}

void Timer::CancelRecordingSeedOnOwner(std::uint64_t version) noexcept
{
	_recordingSeedCancelledVersion.store((std::max)(version,
		_recordingSeedCancelledVersion.load(std::memory_order_relaxed)), std::memory_order_release);
}

bool Timer::RecordingSeedReadyAtAudioBoundary(std::uint64_t version) const noexcept
{
	return version == _recordingSeedPublishedVersion.load(std::memory_order_acquire)
		&& version > _recordingSeedConsumedVersion.load(std::memory_order_acquire)
		&& version > _recordingSeedCancelledVersion.load(std::memory_order_acquire);
}

void Timer::ConsumeRecordingSeedAtAudioBoundary(std::uint64_t version,
	std::optional<std::uint64_t> acceptedDeviceSample) noexcept
{
	if (version > _recordingSeedConsumedVersion.load(std::memory_order_relaxed))
	{
		if (acceptedDeviceSample)
		{
			// Scene time counts physical frames independently of transport phase.
			const auto scene = SceneSamplePos();
			const auto epoch = _recordingSeedEpochSceneSample.load(std::memory_order_acquire);
			const auto age = scene >= epoch ? scene - epoch : 0u;
			_recordingSeedAnchor = { *acceptedDeviceSample, *acceptedDeviceSample - (std::min)(age, *acceptedDeviceSample) };
			_recordingSeedAnchorEpochSceneSample = epoch;
			_recordingSeedAcceptedVersion.store(version, std::memory_order_relaxed);
		}
		_recordingSeedConsumedVersion.store(version, std::memory_order_release);
	}
}

std::optional<Timer::AcceptedRecordingSeedAnchor> Timer::RecordingSeedAnchorAtAudioBoundary() const noexcept
{
	const auto version = _recordingSeedAcceptedVersion.load(std::memory_order_relaxed);
	if (version != _recordingSeedPublishedVersion.load(std::memory_order_acquire)
		|| version <= _recordingSeedCancelledVersion.load(std::memory_order_acquire)
		|| _recordingSeedAnchorEpochSceneSample != _recordingSeedEpochSceneSample.load(std::memory_order_acquire))
		return std::nullopt;
	return _recordingSeedAnchor;
}

void Timer::_InvalidateRecordingSeedAnchor() noexcept
{
	_recordingSeedAcceptedVersion.store(0u, std::memory_order_relaxed);
}

void Timer::BeginRecordingSeedEpoch() noexcept
{
	_recordingSeedEpochSceneSample.store(SceneSamplePos(), std::memory_order_release);
	_InvalidateRecordingSeedAnchor();
}

void Timer::Tick(unsigned int sampsIncrement, unsigned int loopCountIncrement)
{
	(void)loopCountIncrement;
	_sceneSamplePos.fetch_add(sampsIncrement, std::memory_order_relaxed);
	const auto progress = _blockMusicalAdvance >= 0.0 ? _blockMusicalAdvance : static_cast<double>(sampsIncrement);
	_blockMusicalAdvance = -1.0;
	const auto fractionalProgress = _musicalFraction.load(std::memory_order_relaxed) + progress;
	const auto wholeProgress = static_cast<std::uint64_t>(fractionalProgress);
	_musicalFraction = fractionalProgress - static_cast<double>(wholeProgress);

	const auto loopLength = _seedSourceLengthSamps.load(std::memory_order_acquire);
	if (0ul == loopLength)
		return;

	const auto sampleOffset = static_cast<std::uint64_t>(_sampOffset.load(std::memory_order_relaxed));
	const auto wideLoopLength = static_cast<std::uint64_t>(loopLength);
	const auto totalSamps = sampleOffset + wholeProgress;
	const auto wraps = totalSamps / wideLoopLength;
	const auto next = totalSamps % wideLoopLength;

	if (wraps > 0u)
		_loopCount.fetch_add(wraps, std::memory_order_relaxed);

	_sampOffset.store(static_cast<unsigned int>(next), std::memory_order_relaxed);
}

void Timer::SetBlockMusicalAdvance(double sourceSamples, double appliedRate) noexcept
{
	if (std::isfinite(sourceSamples) && sourceSamples >= 0.0
		&& sourceSamples <= static_cast<double>((std::numeric_limits<unsigned int>::max)()))
		_blockMusicalAdvance = sourceSamples;
	if (std::isfinite(appliedRate) && appliedRate > 0.0)
		_appliedPlaybackRate.store(appliedRate, std::memory_order_relaxed);
}

void Timer::SetMasterRecordingPlaybackRate(double rate) noexcept
{
	_masterRecordingPlaybackRate.store(std::isfinite(rate) && rate >= 0.5 && rate <= 2.0 ? rate : 1.0,
		std::memory_order_relaxed);
}

void Timer::SetMasterBeatsPerInterval(unsigned int beats) noexcept
{
    _masterBeatsExplicit.store(beats != 0u, std::memory_order_relaxed);
    _masterBeatsPerInterval.store(beats <= static_cast<unsigned int>((std::numeric_limits<std::int32_t>::max)()) ? beats : 0u,
        std::memory_order_relaxed);
}

void Timer::Clear()
{
	BeginRecordingSeedEpoch();
	_masterBeatsExplicit.store(false, std::memory_order_relaxed);
	_masterBeatsPerInterval.store(0u, std::memory_order_relaxed);
	_musicalFraction = 0.0;
	_blockMusicalAdvance = -1.0;
	CancelRecordingSeedOnOwner(_recordingSeedPublishedVersion.load(std::memory_order_acquire));
	_quantiseSamps.store(0u, std::memory_order_release);
	_seedSourceLengthSamps.store(0ul, std::memory_order_release);
	_sampOffset.store(0u, std::memory_order_release);
	_loopCount.store(0u, std::memory_order_release);
}

bool Timer::IsQuantisable() const
{
	return 0u != _quantiseSamps.load(std::memory_order_acquire);
}

void Timer::SetQuantisation(unsigned int quantiseSamps,
	QuantisationType quantisation)
{
	_InvalidateRecordingSeedAnchor();
	_masterBeatsExplicit.store(false, std::memory_order_relaxed);
	_masterBeatsPerInterval.store(0u, std::memory_order_relaxed);
	_musicalFraction.store(0.0, std::memory_order_relaxed);
	_quantiseSamps.store(quantiseSamps, std::memory_order_release);
	_seedSourceLengthSamps.store(0ul, std::memory_order_release);
	_sampOffset.store(0u, std::memory_order_release);
	_loopCount.store(0u, std::memory_order_release);
	_quantisation.store(quantisation, std::memory_order_release);
}

void Timer::SetSeedSourceLength(unsigned long loopLengthSamps)
{
    _InvalidateRecordingSeedAnchor();
    const auto grain = QuantiseSamps();
    SetMasterBeatsPerInterval(grain && loopLengthSamps
        ? static_cast<unsigned int>((static_cast<std::uint64_t>(loopLengthSamps) + grain / 2u) / grain) : 0u);
    _masterBeatsExplicit.store(false, std::memory_order_relaxed);
	_seedSourceLengthSamps.store(loopLengthSamps, std::memory_order_release);
	if (0ul == loopLengthSamps)
	{
		_sampOffset.store(0u, std::memory_order_release);
		return;
	}

	auto sampleOffset = static_cast<unsigned long>(_sampOffset.load(std::memory_order_acquire));
	if (sampleOffset >= loopLengthSamps)
		sampleOffset %= loopLengthSamps;
	_sampOffset.store(static_cast<unsigned int>(sampleOffset), std::memory_order_release);
}

bool Timer::InitialiseAbsoluteSamplePos(std::uint64_t absoluteSamplePos) noexcept
{
	const auto loopLength = _seedSourceLengthSamps.load(std::memory_order_acquire);
	if (loopLength == 0ul)
		return false;

	_musicalFraction.store(0.0, std::memory_order_relaxed);
	const auto wideLoopLength = static_cast<std::uint64_t>(loopLength);
	_loopCount.store(absoluteSamplePos / wideLoopLength, std::memory_order_release);
	_sampOffset.store(static_cast<unsigned int>(absoluteSamplePos % wideLoopLength),
		std::memory_order_release);
	return true;
}

void Timer::SetMasterLoopIndexFrac(double loopIndexFrac) noexcept
{
	auto clampedFrac = loopIndexFrac;
	if (clampedFrac < 0.0)
		clampedFrac = 0.0;
	else if (clampedFrac > 1.0)
		clampedFrac = 1.0;

	const auto loopLength = _seedSourceLengthSamps.load(std::memory_order_acquire);
	if (0ul == loopLength)
	{
		_sampOffset.store(0u, std::memory_order_release);
		return;
	}

	unsigned long sampleOffset = 0ul;
	if (clampedFrac <= 0.0)
		sampleOffset = loopLength - 1ul;
	else if (clampedFrac < 1.0)
		sampleOffset = static_cast<unsigned long>((1.0 - clampedFrac) * static_cast<double>(loopLength));

	if (sampleOffset >= loopLength)
		sampleOffset = loopLength - 1ul;

	_sampOffset.store(static_cast<unsigned int>(sampleOffset), std::memory_order_release);
}

void Timer::SetMasterLoopSampleOffset(unsigned long sampleOffsetSamps) noexcept
{
	const auto loopLength = _seedSourceLengthSamps.load(std::memory_order_acquire);
	const auto sampleOffset = loopLength > 0ul ? sampleOffsetSamps % loopLength : 0ul;
	_sampOffset.store(static_cast<unsigned int>(sampleOffset), std::memory_order_release);
}

MusicalPosition Timer::LocalMusicalPosition(unsigned int sampleRate) const noexcept
{
    const auto masterLength = SeedSourceLength();
    const auto beats = MasterBeatsPerInterval();
    if (masterLength == 0ul || beats == 0u || sampleRate == 0u) return {};
    const auto grain = QuantiseSamps();
    if (!_masterBeatsExplicit.load(std::memory_order_relaxed) && (!grain || masterLength % grain != 0u)) return {};
    const auto phase = static_cast<double>(SampOffset() % masterLength)
        + _musicalFraction.load(std::memory_order_relaxed);
    return {true, false, static_cast<double>(LoopCount()) * beats + phase * beats / masterLength,
        60.0 * sampleRate * beats / masterLength * AppliedPlaybackRate() / MasterRecordingPlaybackRate(),
        static_cast<std::int32_t>(beats)};
}

MusicalPosition Timer::CurrentMusicalPosition(unsigned int sampleRate) const noexcept
{
	return _musicalTransport.PositionAt(SceneSamplePos(), LocalMusicalPosition(sampleRate));
}

void Timer::ReanchorMusicalTransport(std::uint64_t sceneCoordinateSamps,
	std::uint64_t remotePhaseSamps, std::uint64_t intervalLengthSamps,
	unsigned int beatsPerInterval, double tempo, unsigned int sampleRate) noexcept
{
	_musicalTransport.QueueExternal(sceneCoordinateSamps, remotePhaseSamps, intervalLengthSamps,
		beatsPerInterval, tempo, CurrentMusicalPosition(sampleRate), QuantiseSamps());
}

void Timer::ReanchorMusicalTransportCurrentGeometry(std::uint64_t sceneCoordinateSamps,
	std::uint64_t remotePhaseSamps, unsigned int sampleRate) noexcept
{
	const auto current = CurrentMusicalPosition(sampleRate);
	_musicalTransport.QueueExternal(sceneCoordinateSamps, remotePhaseSamps, SeedSourceLength(),
		static_cast<unsigned int>(current.BeatsPerInterval), current.Tempo, current, QuantiseSamps());
}

void Timer::AdvanceMusicalTransport() noexcept
{
	_musicalTransport.Advance(SceneSamplePos());
}

void Timer::ResetMusicalTransport() noexcept
{
	_musicalTransport.Reset();
}

void Timer::PublishCommand(const Command& command) noexcept
{
	const auto writingSequence = _commandSequence.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	_commandType.store(command.Type, std::memory_order_relaxed);
	_commandGeneration.store(command.Generation, std::memory_order_relaxed);
	_commandSeedLengthSamps.store(command.SeedLengthSamps, std::memory_order_relaxed);
	_commandQuantiseSamps.store(command.QuantiseSamps, std::memory_order_relaxed);
	_commandQuantisation.store(command.Quantisation, std::memory_order_relaxed);
	_commandPhaseDeltaSamps.store(command.PhaseDeltaSamps, std::memory_order_relaxed);
	_commandSequence.store(writingSequence + 1u, std::memory_order_release);
}

bool Timer::ConsumePendingCommand() noexcept
{
	const auto before = _commandSequence.load(std::memory_order_acquire);
	if ((before & 1u) != 0u || before == _commandConsumedSequence.load(std::memory_order_relaxed))
		return false;

	const Command command{
		_commandType.load(std::memory_order_relaxed),
		_commandGeneration.load(std::memory_order_relaxed),
		_commandSeedLengthSamps.load(std::memory_order_relaxed),
		_commandQuantiseSamps.load(std::memory_order_relaxed),
		_commandQuantisation.load(std::memory_order_relaxed),
		_commandPhaseDeltaSamps.load(std::memory_order_relaxed)
	};
	const auto after = _commandSequence.load(std::memory_order_acquire);
	if (before != after || (after & 1u) != 0u)
		return false;

	_commandConsumedSequence.store(after, std::memory_order_relaxed);
	return ApplyCommand(command);
}

bool Timer::ApplyCommand(const Command& command) noexcept
{
	if (command.Type == CommandType::Invalidate)
	{
		_audioGeneration = 0u;
		return true;
	}

	if (command.Generation == 0u || command.Generation <= _audioGeneration)
		return true;

	_audioGeneration = command.Generation;
	BeginRecordingSeedEpoch();
	if (command.Type == CommandType::ReplaceTiming)
	{
        _musicalFraction.store(0.0, std::memory_order_relaxed);
        SetMasterBeatsPerInterval(command.QuantiseSamps && command.SeedLengthSamps
            ? static_cast<unsigned int>((static_cast<std::uint64_t>(command.SeedLengthSamps) + command.QuantiseSamps / 2u) / command.QuantiseSamps) : 0u);
        _masterBeatsExplicit.store(false, std::memory_order_relaxed);
		_quantiseSamps.store(command.QuantiseSamps, std::memory_order_relaxed);
		_quantisation.store(command.Quantisation, std::memory_order_relaxed);
		_seedSourceLengthSamps.store(command.SeedLengthSamps, std::memory_order_relaxed);
		const auto offset = command.SeedLengthSamps == 0ul ? 0ul :
			static_cast<unsigned long>(command.PhaseDeltaSamps) % command.SeedLengthSamps;
		_sampOffset.store(static_cast<unsigned int>(offset), std::memory_order_relaxed);
		_loopCount.store(0u, std::memory_order_relaxed);
		return true;
	}

	const auto length = _seedSourceLengthSamps.load(std::memory_order_relaxed);
	if (length == 0ul)
		return true;
	const auto current = static_cast<long long>(_sampOffset.load(std::memory_order_relaxed));
	auto corrected = (current + (command.PhaseDeltaSamps % static_cast<long long>(length))) % static_cast<long long>(length);
	if (corrected < 0)
		corrected += static_cast<long long>(length);
	_sampOffset.store(static_cast<unsigned int>(corrected), std::memory_order_relaxed);
	return true;
}

unsigned int Timer::QuantiseSamps() const
{
	return _quantiseSamps.load(std::memory_order_acquire);
}

Timer::QuantisationType Timer::Quantisation() const
{
	return _quantisation.load(std::memory_order_acquire);
}

unsigned long Timer::SeedSourceLength() const
{
	return _seedSourceLengthSamps.load(std::memory_order_acquire);
}

double Timer::MasterLoopIndexFrac() const noexcept
{
	const auto loopLength = _seedSourceLengthSamps.load(std::memory_order_acquire);
	if (0ul == loopLength)
		return 0.0;

	const auto sampleOffset = static_cast<unsigned long>(_sampOffset.load(std::memory_order_acquire)) % loopLength;
	const auto frac = 1.0 - (static_cast<double>(sampleOffset) / static_cast<double>(loopLength));
	if (frac < 0.0)
		return 0.0;
	if (frac > 1.0)
		return 1.0;
	return frac;
}

std::tuple<unsigned long, int> utils::Timer::QuantiseLength(unsigned long length)
{
	const auto quantiseSamps = _quantiseSamps.load(std::memory_order_acquire);
	const auto quantisation = _quantisation.load(std::memory_order_acquire);
	if (0u == quantiseSamps)
		return std::make_tuple(length, 0);

    const auto fullBeats = MasterBeatsPerInterval();
    const auto interval = SeedSourceLength();
    if (_masterBeatsExplicit.load(std::memory_order_relaxed) && fullBeats && interval && quantisation != QUANTISE_OFF)
    {
        const auto boundary = [interval, fullBeats](std::uint64_t beat) noexcept {
            return (beat * interval + fullBeats / 2u) / fullBeats;
        };
        std::uint64_t nearest = 0u;
        const auto distance = [length](std::uint64_t value) noexcept {
            return value > length ? value - length : length - value;
        };
        const auto consider = [&](std::uint64_t value) noexcept {
            if (value <= (std::numeric_limits<unsigned long>::max)()
                && (distance(value) < distance(nearest)
                    || (distance(value) == distance(nearest) && value > nearest))) nearest = value;
        };
        if (quantisation == QUANTISE_MULTIPLE)
        {
            const auto beat = static_cast<std::uint64_t>(length) * fullBeats / interval;
            consider(boundary(beat));
            consider(boundary(beat + 1u));
        }
        else
        {
            for (std::uint64_t multiple = 1u; multiple <= 128u; multiple *= 2u)
            {
                consider(boundary(multiple));
                consider(multiple * interval); // An odd full interval remains a valid boundary.
            }
        }
        const auto error = static_cast<std::int64_t>(length) - static_cast<std::int64_t>(nearest);
        return {static_cast<unsigned long>(nearest), static_cast<int>(std::clamp<std::int64_t>(error,
            (std::numeric_limits<int>::min)(), (std::numeric_limits<int>::max)()))};
    }

	switch (quantisation)
	{
	case QUANTISE_MULTIPLE:
	{
		auto nLow = length / quantiseSamps;
		auto nHigh = nLow + 1;
		auto lenLow = nLow * quantiseSamps;
		auto lenHigh = nHigh * quantiseSamps;
		auto dLow = length - lenLow;
		auto dHigh = lenHigh - length;
		if (dLow < dHigh)
			return std::make_tuple(lenLow, (int)dLow);
		else
			return std::make_tuple(lenHigh, -1 * (int)dHigh);
	}
	case QUANTISE_POWER:
	{
		unsigned long lenCur = 0;
		unsigned long lenLast = 0;
		auto currentMultiplier = 1u;

		while (currentMultiplier <= 128)
		{
			lenCur = currentMultiplier * quantiseSamps;

			if (lenCur >= length)
			{
				auto dLast = length - lenLast;
				auto dCur = lenCur - length;

				if (dLast < dCur)
					return std::make_tuple(lenLast, (int)dLast);
				else
					return std::make_tuple(lenCur, -1 * ((int)dCur));
			}

			lenLast = lenCur;
			currentMultiplier *= 2;
		}
	}
	}

	return std::make_tuple(length, 0);
}
