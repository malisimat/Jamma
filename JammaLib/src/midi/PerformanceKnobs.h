#pragma once
#include "MidiQueue.h"
#include "../io/RigFile.h"
#include "../audio/ProgramFx.h"
#include <string_view>

namespace engine { class Station; }

namespace midi
{
	struct KnobInput
	{
		std::string Device;
		unsigned int Channel = 0, CC = 0;
		enum class Mode { Absolute, TwosComplement, Offset64 };
		Mode Encoding = Mode::Absolute;
		bool Invert = false;
		float Sensitivity = 1.f;
		bool operator==(const KnobInput&) const = default;
		bool Matches(std::string_view device, const MidiEvent& event) const noexcept;
	};
	using KnobProfile = std::array<KnobInput, 4>;

	// Single backend producer, single job consumer, one pipe per physical port.
	// All four reservations change together. Zero is an unassigned key.
	struct KnobPort
	{
		struct Tick
		{
			MidiEvent Event;
			std::uint64_t Sequence = 0;
			bool Insert = false;
		};
		std::atomic<std::uint64_t> Lookup{0};
		MidiQueue<256, Tick> Events;
		std::array<std::atomic<std::uint64_t>, 4> Overflow{};
		static std::uint64_t Compile(const KnobProfile& profile, std::string_view device, bool learn);
		bool Route(const MidiEvent& event, std::atomic<std::uint64_t>& sequence, bool insert) noexcept;
	};

	// UI and MIDI pump are serialized by Scene. Never called by audio.
	class PerformanceKnobs
	{
	public:
		enum class Job { Off, Send, Trim, Parameter };
		struct Assignment
		{
			Job Kind = Job::Off;
			float Low = 0, High = 1;
			std::weak_ptr<vst::IVstPlugin> Plugin;
			unsigned int Index = 0;
			std::string Name, Class, PluginId;
		};
		struct Position
		{
			int Raw = -1;
			bool Picked = false, Connected = false;
			float Expected = 0;
		};
		void Bind(audio::ProgramFx& fx) { _fx = &fx; }
		void Select(const std::vector<std::weak_ptr<engine::Station>>& sources, bool routed);
		void Receive(std::string_view id, const KnobPort::Tick& tick, const io::RigFile* rig);
		void Move(unsigned int knob, float travel, bool relative, std::uint32_t sample, bool insert, bool hardware = false);
		void RackChanged();
		void ResetPickup();
		void ChangedPorts();
		void UseLastTouch(unsigned int knob, bool low, bool high);
		void SetJob(unsigned int knob, Assignment job);
		void Command(unsigned int action, const io::RigFile* rig);
		std::string Description(unsigned int knob) const;
		std::string DeviceLabel(unsigned int knob) const;
		std::optional<float> Value(unsigned int knob) const;
		bool Setup() const noexcept { return _setup; }
		bool Learning() const noexcept { return _setup && _learn < 4; }
		std::uint64_t Fence() const noexcept { return _sequence->load(); }
		auto Sequence() const { return _sequence; }
		const auto& Profile() const noexcept { return _profile; }
		const auto& Jobs() const noexcept { return _jobs; }
		auto& Positions() noexcept { return _positions; }
		std::string Status;
		std::uint64_t Drops = 0;
		static bool Conflict(const KnobInput& input, const io::RigFile& rig);
	private:
		audio::ProgramFx* _fx = nullptr;
		std::vector<std::weak_ptr<engine::Station>> _sources;
		bool _routed = true;
		std::array<Assignment, 4> _jobs{{{Job::Send}}};
		std::array<Position, 4> _positions{};
		const std::shared_ptr<std::atomic<std::uint64_t>> _sequence = std::make_shared<std::atomic<std::uint64_t>>(0);
		std::uint64_t _fence = 0;
		KnobProfile _profile{}, _draft{};
		unsigned int _learn = 4;
		bool _setup = false;
		std::optional<unsigned int> _moveTo;
	};
}
