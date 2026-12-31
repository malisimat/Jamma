#pragma once

#include "MidiArp.h"
#include "../audio/PlaybackRate.h"
#include "../../include/Constants.h"
#include "../base/PublishedAudioSnapshot.h"
#include <atomic>
#include <algorithm>
#include <string>

namespace midi
{
	class IMidiOutputSink;

	struct LiveArpSettings
	{
		std::vector<std::string> Devices;
		unsigned Channel = 0; // Zero selects all channels, each played separately.
		ArpPattern Pattern;
		MidiQuantisationFraction Fraction = MidiQuantisationFraction::Quarter;
		std::uint64_t Revision = 0, InputRevision = 0, TimingRevision = 0;
		bool Playing() const noexcept { return Pattern.Enabled && Pattern.Count; }
		ArpPattern ResolvedPattern() const noexcept;
		void ReplacePattern(const ArpPattern& pattern)
		{
			Pattern = pattern;
			_fresh = false;
			_starter.reset();
		}
		static LiveArpSettings Rising(const std::string& device);
		bool Matches(std::string_view device, unsigned channel) const noexcept
		{
			return Playing() && std::ranges::find(Devices, device) != Devices.end() && (!Channel || Channel == channel + 1);
		}
	private:
		friend class LiveArp;
		// Prepared off the callback. Only the audio reader mutates voice state.
		struct Keyboard;
		struct Starter;
		bool _fresh = false;
		std::shared_ptr<Starter> _starter;
		std::vector<std::shared_ptr<Keyboard>> _keyboards;
	};

	// Live and recorded phrases both rank notes per keyboard and channel. The input thread
	// tags events with their slot in the published routing revision.
	class LiveArp
	{
	public:
		struct Clock
		{
			double Beats = 0;
			double SamplesPerBeat = 0;
			const audio::PlaybackRateBlock* Rate = nullptr;
		};
		void Set(LiveArpSettings settings);
		void Clear();
		auto Settings() const { return _settings.load(); }
		auto BorrowSettings() const noexcept { return _settings.borrow(); }
		void Collect() { _settings.collect(); }
		std::uint64_t InputRevision(std::string_view device, unsigned channel, unsigned* source = nullptr) const noexcept;
		void LoseDevice(std::string_view device) noexcept;
		bool ConsumeOverload() const noexcept { return _overloaded.exchange(false, std::memory_order_relaxed); }
		void Silence() const noexcept { _epoch.fetch_add(1, std::memory_order_release); }
		ArpPattern Capture(const LiveArpSettings& settings, unsigned channel, std::uint32_t start,
			std::string_view device = {}) const noexcept;

		void Tap(std::uint32_t sample, unsigned beat) noexcept;
		Clock Preview(std::uint32_t sample, unsigned rate) const noexcept;
		void Begin(Clock clock, std::uint32_t start, std::uint16_t enabled, IMidiOutputSink& sink,
			IMidiOutputSink* direct = nullptr) noexcept;
		bool Accept(const MidiEvent& event, std::uint64_t revision, IMidiOutputSink& sink, unsigned source = 0) noexcept;
		void Advance(std::uint32_t until, IMidiOutputSink& sink) noexcept;
		void End(std::uint32_t until, IMidiOutputSink& sink) noexcept;

	private:
		double DeviceFrame(double progress) const noexcept;
		std::array<double, constants::MaxBlockSize + 1> _progress{};
		unsigned _frames = 0;
		void ScheduleGates(std::uint32_t start) noexcept;
		void ReleaseGate(unsigned gate, std::uint32_t sample, IMidiOutputSink& sink) noexcept;
		void Release(unsigned channel, std::uint32_t sample, IMidiOutputSink& sink, bool all) noexcept;
		base::PublishedAudioSnapshot<const LiveArpSettings> _settings;
		decltype(_settings)::Lease _block;
		std::uint64_t _revision = 0;
		unsigned _nextSource = 0;
		mutable std::atomic<unsigned> _epoch{0};
		mutable std::atomic<bool> _overloaded{false};
		std::atomic<std::uint64_t> _tap{0};
		// Single callback writer. A reader uses a phase only if the revision
		// still matches after loading both the clock and channel position.
		std::atomic<std::uint64_t> _phaseRevision{0};
		std::atomic<double> _cellSamples{0};
		std::atomic<unsigned> _sequence{0};
		std::array<std::bitset<128>, 16> _playing{};
		ArpPattern _pattern;
		std::uint64_t _active = 0, _playingRevision = 0;
		bool _running = false, _exhausted = false;
		double _next = 0, _period = 0;
		std::uint32_t _start = 0, _cellStart = 0, _cellLength = 0;
		std::array<std::optional<std::uint32_t>, 4> _offs{};
		unsigned _budget = 0, _attacks = 0;
	};
}
