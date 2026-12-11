#pragma once

// Audio-thread shared musical clock: owns master interval state plus a separate
// continuity sample counter, never an individual loop or MIDI cursor.

#include <atomic>
#include <chrono>
#include <optional>
#include <tuple>
#include "MusicalTransport.h"
#include "../base/PublishedAudioSnapshot.h"

typedef std::chrono::time_point<std::chrono::steady_clock> Time;

namespace utils
{
	class Timer
	{
	public:
		struct TransportObservation
		{
			std::uint64_t MasterLengthSamps = 0u;
			std::uint64_t MasterPhaseSamps = 0u;
			std::uint64_t LoopCount = 0u;
			std::uint64_t AbsoluteSamplePos = 0u;
			std::uint64_t SceneSamplePos = 0u;
		};

		enum QuantisationType
		{
			QUANTISE_OFF,
			QUANTISE_MULTIPLE,
			QUANTISE_POWER
		};

		// Owner-side reservation; live geometry/phase are installed by AudioHost.
		struct RecordingSeed
		{
			std::uint64_t Version = 0u;
			unsigned int GrainSamps = 0u;
			unsigned long LengthSamps = 0ul;
			QuantisationType Type = QUANTISE_OFF;
			// Device sample at compensated content zero (T-D), also master zero.
			std::uint32_t RecordOrigin = 0u;
			double RecordingPlaybackRate = 1.0;
		};
		std::shared_ptr<const RecordingSeed> PendingRecordingSeedOnOwner() const;
		std::shared_ptr<const RecordingSeed> ReserveRecordingSeedOnOwner(RecordingSeed seed);
		void CancelRecordingSeedOnOwner(std::uint64_t version) noexcept;
		bool RecordingSeedReadyAtAudioBoundary(std::uint64_t version) const noexcept;
		struct AcceptedRecordingSeedAnchor
		{
			std::uint64_t DeviceSample = 0u;
			std::uint64_t EpochStartDeviceSample = 0u;
		};
		void ConsumeRecordingSeedAtAudioBoundary(std::uint64_t version,
			std::optional<std::uint64_t> acceptedDeviceSample = std::nullopt) noexcept;
		std::optional<AcceptedRecordingSeedAnchor> RecordingSeedAnchorAtAudioBoundary() const noexcept;
		void BeginRecordingSeedEpoch() noexcept;

		enum class CommandType : std::uint8_t
		{
			ReplaceTiming,
			PhaseCorrection,
			Invalidate
		};

		struct Command
		{
			CommandType Type = CommandType::Invalidate;
			std::uint64_t Generation = 0u;
			unsigned long SeedLengthSamps = 0ul;
			unsigned int QuantiseSamps = 0u;
			QuantisationType Quantisation = QUANTISE_OFF;
			long long PhaseDeltaSamps = 0;
		};

	public:
		Timer();
		~Timer();

	public:
		static Time GetTime();
		static Time GetZero();
		static bool IsZero(Time t);
		static double GetElapsedSeconds(Time t1, Time t2);

		void Tick(unsigned int sampsIncrement, unsigned int loopCountIncrement);
		// Audio boundary supplies source progress separately from physical callback size.
		void SetBlockMusicalAdvance(double sourceSamples, double appliedRate) noexcept;
		void SetMasterRecordingPlaybackRate(double rate) noexcept;
		void SetMasterBeatsPerInterval(unsigned int beats) noexcept;
		unsigned int MasterBeatsPerInterval() const noexcept { return _masterBeatsPerInterval.load(std::memory_order_relaxed); }
		double MusicalFractionAtAudioBoundary() const noexcept { return _musicalFraction.load(std::memory_order_relaxed); }
		double MasterRecordingPlaybackRate() const noexcept { return _masterRecordingPlaybackRate.load(std::memory_order_relaxed); }
		double AppliedPlaybackRate() const noexcept { return _appliedPlaybackRate.load(std::memory_order_relaxed); }
		void Clear();
		bool IsQuantisable() const;
		void SetQuantisation(unsigned int quantiseSamps, QuantisationType quantisation);
		void SetSeedSourceLength(unsigned long loopLengthSamps);
		// Non-real-time construction helper for restoring a local session.  This
		// writes the complete absolute coordinate in one operation; callers must
		// invoke it before the Timer is handed to the audio callback.
		bool InitialiseAbsoluteSamplePos(std::uint64_t absoluteSamplePos) noexcept;
		void SetMasterLoopIndexFrac(double loopIndexFrac) noexcept;
		// Sets the current phase using an exact sample index, wrapped to the seed length.
		void SetMasterLoopSampleOffset(unsigned long sampleOffsetSamps) noexcept;
		void PublishCommand(const Command& command) noexcept;
		bool ConsumePendingCommand() noexcept;
		// Applies a command directly on the audio thread (no mailbox handoff).
		// Used by the unified audio-boundary transport fan-out so the Timer and
		// every active local take consume one coherent command in the same block.
		// Returns true when the command was observed (even if superseded by an
		// older generation); generation filtering matches ConsumePendingCommand.
		bool ApplyCommand(const Command& command) noexcept;
		unsigned int QuantiseSamps() const;
		QuantisationType Quantisation() const;
		unsigned long SeedSourceLength() const;
		double MasterLoopIndexFrac() const noexcept;
		std::tuple<unsigned long, int> QuantiseLength(unsigned long length);

		unsigned int SampOffset() const noexcept { return _sampOffset.load(std::memory_order_relaxed); }
		std::uint64_t LoopCount() const noexcept { return _loopCount.load(std::memory_order_relaxed); }

		// Returns (LoopCount * SeedSourceLength) + SampOffset, the absolute timeline
		// position in samples since the clock was seeded.  Returns `fallback` when
		// the clock has not yet been seeded (SeedSourceLength == 0).
		std::uint64_t AbsoluteSamplePos(std::uint64_t fallback = 0u) const noexcept
		{
			const auto loopLength = _seedSourceLengthSamps.load(std::memory_order_acquire);
			if (loopLength == 0ul)
				return fallback;
			return _loopCount.load(std::memory_order_relaxed) * static_cast<std::uint64_t>(loopLength)
				+ static_cast<std::uint64_t>(_sampOffset.load(std::memory_order_relaxed));
		}
		TransportObservation ObserveTransport() const noexcept
		{
			const auto masterLength = static_cast<std::uint64_t>(
				_seedSourceLengthSamps.load(std::memory_order_acquire));
			const auto loopCount = _loopCount.load(std::memory_order_relaxed);
			const auto masterPhase = static_cast<std::uint64_t>(
				_sampOffset.load(std::memory_order_relaxed));
			return { masterLength, masterPhase, loopCount,
				masterLength == 0u ? 0u : loopCount * masterLength + masterPhase,
				_sceneSamplePos.load(std::memory_order_relaxed) };
		}
		std::uint64_t SceneSamplePos() const noexcept
		{
			return _sceneSamplePos.load(std::memory_order_relaxed);
		}
		void ReanchorMusicalTransport(std::uint64_t sceneCoordinateSamps,
			std::uint64_t remotePhaseSamps, std::uint64_t intervalLengthSamps,
			unsigned int beatsPerInterval, double tempo, unsigned int sampleRate) noexcept;
		void AdvanceMusicalTransport() noexcept;
		void ReanchorMusicalTransportCurrentGeometry(std::uint64_t sceneCoordinateSamps,
			std::uint64_t remotePhaseSamps, unsigned int sampleRate) noexcept;
		void ResetMusicalTransport() noexcept;
		MusicalPosition LocalMusicalPosition(unsigned int sampleRate) const noexcept;
		MusicalPosition CurrentMusicalPosition(unsigned int sampleRate) const noexcept;

	private:
		void _InvalidateRecordingSeedAnchor() noexcept;
		base::PublishedAudioSnapshot<const RecordingSeed> _recordingSeed;
		std::uint64_t _recordingSeedOwnerVersion = 0u; // Serialized job owner.
		std::atomic<std::uint64_t> _recordingSeedPublishedVersion{ 0u };
		std::atomic<std::uint64_t> _recordingSeedConsumedVersion{ 0u }; // Callback writes.
		std::atomic<std::uint64_t> _recordingSeedCancelledVersion{ 0u }; // Clear cancels pending work.
		std::atomic<std::uint64_t> _recordingSeedAcceptedVersion{ 0u };
		std::atomic<std::uint64_t> _recordingSeedEpochSceneSample{ 0u };
		AcceptedRecordingSeedAnchor _recordingSeedAnchor; // Callback owner.
		std::uint64_t _recordingSeedAnchorEpochSceneSample = 0u; // Callback owner.
		std::atomic<std::uint64_t> _loopCount;
		std::atomic<std::uint64_t> _sceneSamplePos{ 0u };
		std::atomic_uint _sampOffset;
		std::atomic_uint _quantiseSamps;
		std::atomic_ulong _seedSourceLengthSamps;
		std::atomic<QuantisationType> _quantisation;
		std::atomic<std::uint64_t> _commandSequence{ 0u };
		std::atomic<std::uint64_t> _commandConsumedSequence{ 0u };
		std::atomic<std::uint64_t> _commandGeneration{ 0u };
		std::atomic<unsigned long> _commandSeedLengthSamps{ 0ul };
		std::atomic<unsigned int> _commandQuantiseSamps{ 0u };
		std::atomic<QuantisationType> _commandQuantisation{ QUANTISE_OFF };
		std::atomic<long long> _commandPhaseDeltaSamps{ 0 };
		std::atomic<CommandType> _commandType{ CommandType::Invalidate };
		std::uint64_t _audioGeneration = 0u;
		// Audio-thread-owned, scene-time-based external musical transport.
		MusicalTransport _musicalTransport;
		std::atomic<double> _masterRecordingPlaybackRate{ 1.0 };
		std::atomic<double> _appliedPlaybackRate{ 1.0 };
		std::atomic<unsigned int> _masterBeatsPerInterval{ 0u };
		std::atomic<bool> _masterBeatsExplicit{ false };
		std::atomic<double> _musicalFraction{ 0.0 }; // Audio-owned residual, always less than one source sample.
		double _blockMusicalAdvance = -1.0;
	};
}
