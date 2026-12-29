#pragma once
#include "MidiQueue.h"
#include "../engine/SendSelection.h"
#include "../io/RigFile.h"
#include "../audio/ProgramFx.h"
#include <string_view>
#include <chrono>

namespace engine { class Station; }

namespace midi
{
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
		using Job = io::JamFile::KnobJob::Kind;
		struct Assignment
		{
			Job Kind = Job::Off;
			float Low = 0, High = 1;
			std::weak_ptr<vst::IVstPlugin> Plugin;
			unsigned int Index = 0;
			std::string Name, Class, PluginId, Scope, StationId, TakeId, LoopId;
		};
		struct Position
		{
			int Raw = -1;
			bool Picked = false, Connected = false;
			float Expected = 0;
		};
		using Stations = std::vector<std::shared_ptr<engine::Station>>;
		void Bind(audio::ProgramFx& fx, const Stations* stations = nullptr, audio::ProgramFx* master = nullptr)
		{ _fx = &fx; _stations = stations; _master = master; }
		void RestoreProfile(const KnobProfile& profile) { _profile = profile; _setup = false; ChangedPorts(); Status.clear(); }
		void RestoreJobs();
		void Wire();
		void Back();
		void Poll();
		void SaveDefault(unsigned i);
		bool Temporary() const { return _temporary; }
		bool Wiring() const { return _pending.has_value(); }
		bool TriggerLearning = false;
		void Insert(bool held);
		void Drain();
		void ClockAt(std::uint32_t sample, unsigned rate) { _now = sample; if (rate) _rate = rate; }
		unsigned Depth = 0;
		void SelectSources(const std::vector<engine::SendSource>& sources, bool routed);
		void Select(const std::vector<std::weak_ptr<engine::Station>>& sources, bool routed);
		void Receive(std::string_view id, const KnobPort::Tick& tick, const io::RigFile* rig);
		void MoveFader(bool trim, float value, bool insert);
		void MoveSend(const engine::SendSource& source, float value, bool insert);
		void Move(unsigned int knob, float travel, bool relative, std::uint32_t sample, bool insert, bool hardware = false);
		void RackChanged();
		void ResetPickup();
		std::uint64_t AssignmentRevision() const { return _assignmentRevision; }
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
		const auto& Draft() const noexcept { return _draft; }
		const auto& Profile() const noexcept { return _profile; }
		const auto& Jobs() const noexcept { return _jobs; }
		auto& Positions() noexcept { return _positions; }
		std::string Status;
		std::uint64_t Drops = 0;
	private:
		struct Destination
		{
			std::weak_ptr<engine::Station> Owner;
			std::weak_ptr<engine::LoopTake> Take;
			std::weak_ptr<MidiLoop> Loop;
			Assignment Target;
			std::vector<engine::SendSource> Group;
			unsigned HostIndex = 0, Length = 0;
			std::uint64_t Generation = 0;
		};
		struct Movement
		{
			std::shared_ptr<Destination> To;
			std::uint64_t Ticket = 0;
			float Value = 0;
			std::array<float, 8> Values{};
			unsigned Received = 0;
			double Frame = 0;
		};
		std::uint64_t _Record(unsigned knob, float value, bool insert, const engine::SendSource* direct = nullptr);
		std::shared_ptr<Destination> _Destination(unsigned knob, const engine::SendSource* direct);
		void _Commit(const Movement& movement, double frame);
		void _CommitGroup(const Movement& movement, double frame, MidiLoop& loop);
		void _CancelMovement(unsigned knob);
		void _RefreshAutomation();
		std::array<std::shared_ptr<Destination>, 6> _destinations{};
		std::vector<Movement> _movements = std::vector<Movement>(2048);
		std::uint64_t _ticket = 0, _generation = 1, _revision = 0, _mapRevision = PerformanceAutomation::MapRevision.load(), _pressFence = 0;
		std::uint32_t _now = 0, _rate = 48000;
		bool _held = false, _parked = false;
		std::vector<const engine::Station*> _owners;
		using Clock = std::chrono::steady_clock;
		const Stations* _stations = nullptr;
		std::optional<Assignment> _pending;
		std::array<int, 4> _baseline{};
		Clock::time_point _deadline{};
		bool _temporary = false;
		std::optional<Assignment> _Find(const Assignment* saved = nullptr) const;
		bool _Valid(const Assignment& job) const;
		audio::ProgramFx* _fx = nullptr;
		audio::ProgramFx* _master = nullptr;
		std::vector<engine::SendSource> _sources;
		bool _routed = true;
		std::array<Assignment, 4> _jobs{{{Job::Send}}};
		std::array<Position, 4> _positions{};
		const std::shared_ptr<std::atomic<std::uint64_t>> _sequence = std::make_shared<std::atomic<std::uint64_t>>(0);
		std::uint64_t _fence = 0, _assignmentRevision = 0;
		KnobProfile _profile{}, _draft{};
		unsigned int _learn = 4;
		bool _setup = false;
		std::optional<unsigned int> _moveTo;
	};
}
