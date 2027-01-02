#pragma once
#include "MidiQueue.h"
#include "../engine/SendSelection.h"
#include "../io/RigFile.h"
#include "../audio/ProgramFx.h"
#include <string_view>
#include <chrono>
#include <functional>
#include <bitset>

namespace engine { struct GroupTargetId; class Station; class SourceLossIntegrationTestAccess; }

namespace midi
{
	// Single backend producer, single job consumer, one pipe per physical port.
	struct KnobPort
	{
		struct Tick
		{
			MidiEvent Event;
			std::uint64_t Sequence = 0;
			bool Insert = false;
			std::uint64_t Revision = 0;
			bool Recovered = false;
		};
		struct Routes
		{
			std::bitset<16 * 128> Reserved, Absolute;
			// Mailboxes belong to the published revision. A retired producer can
			// never overwrite a position for a new assignment.
			mutable std::array<std::atomic<std::uint64_t>, 16 * 128> Latest{};
			mutable std::atomic<bool> Overflow{false};
			std::bitset<16 * 128> Eligible;
			std::shared_ptr<std::atomic<unsigned>> Capture;
			unsigned Port;
			unsigned Suppressed = 16 * 128;
			std::uint64_t Revision;
		};
		base::PublishedAudioSnapshot<const Routes> Lookup;
		MidiQueue<256, Tick> Events;
		std::uint64_t Revision = 0;
		void Configure(const KnobProfile& profile, std::string_view device,
			const io::RigFile* rig = nullptr, std::shared_ptr<std::atomic<unsigned>> capture = {}, unsigned port = 0,
			const KnobInput* suppressed = nullptr);
		bool Route(const MidiEvent& event, std::atomic<std::uint64_t>& sequence, bool insert) noexcept;
		void BeginPump(std::uint32_t now);
		bool Peek(Tick& next) const noexcept;
		void Consume(const Tick& next) noexcept;
	private:
		std::size_t _remaining = 0;
		std::vector<Tick> _recovered;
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
			std::vector<std::string> StationIds;
			bool MonitorFallback = false;
		};
		struct Position
		{
			int Raw = -1;
			bool Picked = false;
			float Expected = 0;
		};
		using Stations = std::vector<std::shared_ptr<engine::Station>>;
		void Bind(audio::ProgramFx& fx, const Stations* stations = nullptr, audio::ProgramFx* master = nullptr)
		{ _fx = &fx; _stations = stations; _master = master; }
		void RestoreProfile(const KnobProfile& profile, std::uint64_t rigRevision = 0);
		void BeginSession();
		void ResetSessionAfterDrain(bool removeVsts);
		std::uint64_t Session() const { return _session; }
		void Saved(std::uint64_t session, io::JamFile::Bindings bindings);
		void RestoreJobs();
		void TouchSend(const engine::SendSource& source, std::uint64_t gesture);
		void Wire(const vst::IVstPlugin* editor = nullptr);
		void Poll();
		bool Wiring() const { return _pending.has_value(); }
		bool TriggerLearning = false;
		void Insert(bool held);
		void Drain();
		bool ClearLane(MidiLoop& loop, std::size_t index);
		bool HasPendingSends() const;
		void RestartSendsAfterDrain();
		void RestartClockAfterDrain()
		{
			RestartSendsAfterDrain();
			for (auto& movement : _movements) if (movement.To)
			{
				if (_fx) _fx->Automation.Receipts.Release(movement.Ticket);
				movement = {};
			}
			_destinations.assign(_jobs.size(), {});
			_strip.reset();
			++_generation;
			_fence = Fence();
			_now = 0;
		}
		std::uint32_t ClockSample() const noexcept { return _now; }
		void ClockAt(std::uint32_t sample, unsigned rate) { _now = sample; if (rate) _rate = rate; }
		unsigned Depth = 0;
		void SelectSources(const std::vector<engine::SendSource>& sources, bool routed);
		void Receive(std::string_view id, const KnobPort::Tick& tick, const io::RigFile* rig);
		void MoveSend(const engine::SendSource& source, float value, bool insert);
		void Move(unsigned int knob, float travel, bool relative, std::uint32_t sample, bool insert);
		void RackChanged();
		void RelocateChildren(const std::function<void(engine::GroupTargetId&, const std::string&)>& relocate);
		void ChangedPorts();
		const auto& Registration() const noexcept { return _registration; }
		bool RegistrationSubmitted() const noexcept { return _registrationRevision != 0; }
		void SubmitRegistration(std::uint64_t rigRevision);
		void RejectRegistration(std::uint64_t rigRevision = 0);
		std::uint64_t Fence() const noexcept { return _sequence->load(); }
		auto Sequence() const { return _sequence; }
		const auto& Profile() const noexcept { return _profile; }
		const auto& Jobs() const noexcept { return _jobs; }
		std::string Status;
		std::uint64_t Drops = 0, FeedbackRevision = 0;
	private:
		friend class engine::SourceLossIntegrationTestAccess;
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
		std::uint64_t _Record(std::shared_ptr<Destination>& destination, const Assignment& job, float value, bool insert, const engine::SendSource* direct = nullptr);
		std::shared_ptr<Destination> _Destination(const Assignment& job, const engine::SendSource* direct);
		static bool _Matches(const Destination& destination, const AutomationLane& lane);
		void _Commit(const Movement& movement, double frame);
		void _CommitGroup(const Movement& movement, double frame, MidiLoop& loop);
		void _RefreshAutomation();
		std::vector<std::vector<std::shared_ptr<Destination>>> _destinations;
		std::shared_ptr<Destination> _strip;
		std::vector<Movement> _movements = std::vector<Movement>(PerformanceReceipts::capacity);
		std::uint64_t _ticket = 0, _generation = 1, _revision = 0, _mapRevision = PerformanceAutomation::MapRevision.load(), _pressFence = 0;
		std::uint32_t _now = 0, _rate = 48000;
		bool _held = false, _recordBlocked = false;
		std::vector<const engine::Station*> _owners;
		using Clock = std::chrono::steady_clock;
		const Stations* _stations = nullptr;
		std::optional<Assignment> _pending;
		Clock::time_point _deadline{};
		std::optional<Assignment> _Find(const Assignment* saved = nullptr) const;
		bool _Valid(const Assignment& job) const;
		void ResetPickup();
		std::optional<float> Value(unsigned int knob) const;
		void _ResolveJobs();
		std::vector<engine::SendSource> _Fixed(const Assignment& job) const;
		engine::SendSelection _ResolveSend(const engine::SendSource& source) const;
		void _Assign(size_t index);
		void _CancelWire();
		io::JamFile::Bindings _saved;
		std::uint64_t _session = 0, _stripGesture = 0, _sessionStart = 0;
		Assignment _touched;
		audio::ProgramFx* _fx = nullptr;
		audio::ProgramFx* _master = nullptr;
		std::vector<engine::SendSource> _sources;
		bool _selectionAvailable = true;
		std::vector<Assignment> _jobs;
		std::vector<Position> _positions;
		const std::shared_ptr<std::atomic<std::uint64_t>> _sequence = std::make_shared<std::atomic<std::uint64_t>>(0);
		std::uint64_t _fence = 0, _selectionFence = 0;
		KnobProfile _profile;
		std::optional<KnobInput> _registration;
		std::uint64_t _registrationRevision = 0;
	};
}
