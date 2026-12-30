#pragma once

#include "MidiArp.h"
#include "../base/PublishedAudioSnapshot.h"
#include <atomic>
#include <string>

namespace midi
{
	class IMidiOutputSink;

	struct LiveArpSettings
	{
		std::string Device;
		unsigned Channel = 0; // Zero selects all channels, each played separately.
		ArpPattern Pattern;
		MidiQuantisationFraction Fraction = MidiQuantisationFraction::Quarter;
		std::uint64_t Revision = 0;
		static LiveArpSettings Rising(const std::string& device);
		bool Matches(std::string_view device, unsigned channel) const noexcept
		{
			return Pattern.Enabled && Device == device && (!Channel || Channel == channel + 1);
		}
	};

	// One keyboard per Station. Only the callback mutates the player. The input
	// thread tags events with the armed revision before dropping device identity.
	class LiveArp
	{
	public:
		struct Clock
		{
			double Beats = 0;
			double SamplesPerBeat = 0;
		};
		void Set(LiveArpSettings settings);
		void Clear();
		auto Settings() const { return _settings.load(); }
		void Collect() { _settings.collect(); }
		std::uint64_t InputRevision(std::string_view device, unsigned channel) const noexcept;
		void Silence() noexcept { _epoch.fetch_add(1, std::memory_order_release); }
		ArpPattern Capture(const LiveArpSettings& settings, unsigned channel, std::uint32_t start) const noexcept;

		void Tap(std::uint32_t sample, unsigned beat) noexcept;
		Clock Preview(std::uint32_t sample, unsigned rate) const noexcept;
		void Begin(Clock clock, std::uint32_t start, std::uint16_t enabled, IMidiOutputSink& sink) noexcept;
		bool Accept(const MidiEvent& event, std::uint64_t revision, IMidiOutputSink& sink) noexcept;
		void Advance(std::uint32_t until, IMidiOutputSink& sink) noexcept;
		void End(std::uint32_t until, IMidiOutputSink& sink) noexcept;

	private:
		struct Channel
		{
			std::bitset<128> Held, Sounding, Playing;
			bool Pedal = false;
			unsigned Step = 0;
			std::uint32_t FirstAttack = 0;
			void Release(unsigned channel, std::uint32_t sample, IMidiOutputSink& sink, bool all) noexcept;
		};
		base::PublishedAudioSnapshot<const LiveArpSettings> _settings;
		std::uint64_t _revision = 0;
		std::atomic<unsigned> _epoch{0};
		std::atomic<std::uint64_t> _tap{0};
		// Single callback writer. A reader uses a phase only if the revision
		// still matches after loading both the clock and channel position.
		std::atomic<std::uint64_t> _phaseRevision{0};
		std::atomic<double> _cellSamples{0};
		std::array<std::atomic<std::uint32_t>, 16> _attack{};
		std::atomic<unsigned> _sequence{0};
		std::array<std::atomic<std::uint64_t>, 16> _phase{};
		std::array<Channel, 16> _channels{};
		ArpPattern _pattern;
		std::uint64_t _active = 0;
		double _next = 0, _period = 0;
		std::uint32_t _start = 0;
		std::optional<std::uint32_t> _off;
		unsigned _budget = 0;
	};
}
