#pragma once
#include <bitset>
#include <memory>
#include <string>
#include <vector>
#include "MidiQueue.h"
#include "../base/PublishedAudioSnapshot.h"

namespace midi
{
	// One producer per physical input. The queue and release ownership live
	// with the endpoint, even after the scene drops its lesson.
	class ArpInput
	{
	public:
		enum Phase : unsigned { Idle, Ready, Learning, Finished, Failed, Busy, Choose };
		struct Item { std::uint64_t Lesson; MidiEvent Event; };
		// The router publishes the reservation before stamping this Rig on
		// either queue. Cancelling a draft never unbinds the physical switch.
		void Bind(std::uint64_t rig, unsigned cc) noexcept
		{
			if (_bindingRig.exchange(rig) != rig) Cancel();
			_controller.store(cc);
		}
		MidiQueue<256, Item> Notes;
		Phase State() const noexcept { return static_cast<Phase>(_state.load() & 7); }
		bool Overflowed(std::uint64_t id) const noexcept { return _overflow.load() == id; }
		bool Settled() const noexcept { return !_writing.load(); }
		void Prepare(std::uint64_t id, std::uint64_t rig) noexcept
		{
			Item stale;
			for (unsigned n = 0; n < Notes.capacity && Notes.Pop(stale); ++n) {}
			_lessonRig.store(rig);
			_state.store(id * 8 + Ready);
		}
		void Cancel() noexcept { _state.store(Idle); }
		// Only after the backend writer has drained and live ownership is
		// being flushed. Releases during a suspended session are discarded.
		void ResetAfterSuspend() noexcept
		{
			Cancel();
			_switches.reset();
			_owned.reset();
			_ordinary.reset();
			_live.store(false);
		}
		void RetireReady() noexcept
		{
			auto value = _state.load();
			if ((value & 7) == Ready) _state.compare_exchange_strong(value, Idle);
		}
		// Only the switch endpoint borrows this link. Its owner retires old
		// links off ingress. A late edge cannot toggle a different lesson.
		void LinkSwitch(const std::shared_ptr<ArpInput>& target, std::uint64_t id)
		{
			if (_controller.load() < 128 && target && target.get() != this)
				_link.store(std::make_shared<const Link>(Link{target, id}));
			else if (_link.has_value()) _link.store(nullptr);
		}
		void Toggle(std::uint64_t expectedLesson = 0) noexcept
		{
			auto value = _state.load();
			if (expectedLesson && (value >> 3) != expectedLesson) return;
			const auto phase = value & 7;
			const auto next = phase == Learning ? Finished : phase == Ready ?
				(_live.load() ? Busy : Learning) : phase == Idle ? Choose : Idle;
			if (next != Idle) _state.compare_exchange_strong(value, (value & ~7ull) | next);
		}

		// Called before either ingress push. _writing brackets the state
		// sample and enqueue, so Finished + Settled is the final watermark.
		bool Divert(MidiEvent event, std::uint64_t rig) noexcept
		{
			const bool cc = event.MessageType() == 0xb0;
			if (cc && event.data1 < 128 && (event.data1 == _controller.load() || _switches[event.data1]))
			{
				const bool down = event.data2 >= 64;
				if (down && !_switches[event.data1] && rig && _bindingRig.load() == rig
					&& (State() == Idle || _lessonRig.load() == rig))
				{
					const auto link = _link.borrow();
					if (link && link->Target->_lessonRig.load() == rig)
						link->Target->Toggle(link->Lesson);
					else if (link.ReadSucceeded()) Toggle();
				}
				_switches[event.data1] = down;
				return true;
			}
			const bool pedal = cc && event.data1 == 64;
			if (!pedal && !event.IsNoteOn() && !event.IsNoteOff()) return false;
			const auto slot = pedal ? 2048u + event.Channel() : 128u * event.Channel() + (event.data1 & 127u);
			const bool down = pedal ? event.data2 >= 64 : event.IsNoteOn();
			_writing.store(true);
			auto value = _state.load();
			const bool active = (value & 7) == Learning && _lessonRig.load() == rig;
			const bool owned = _owned[slot];
			const bool capture = active && !_ordinary[slot] && (down || owned);
			if (capture || (owned && !down))
			{
				_owned[slot] = down;
				if (capture && !pedal && !Notes.Push({value >> 3, event}))
				{
					_overflow.store(value >> 3);
					_state.compare_exchange_strong(value, (value & ~7ull) | Failed);
				}
				_live.store(_owned.any() || _ordinary.any());
			}
			else
			{
				_owned.reset(slot);
				_ordinary[slot] = down;
				_live.store(_owned.any() || _ordinary.any());
				// A UI arm racing an already classified physical attack must
				// never steal its eventual release.
				if (down && !active)
				{
					auto current = _state.load();
					if ((current & 7) == Learning)
						_state.compare_exchange_strong(current, (current & ~7ull) | Busy);
				}
			}
			_writing.store(false);
			return capture || (owned && !down);
		}
	private:
		struct Link { std::shared_ptr<ArpInput> Target; std::uint64_t Lesson; };
		base::PublishedAudioSnapshot<const Link> _link;
		std::bitset<2064> _owned, _ordinary;
		std::bitset<128> _switches;
		std::atomic<unsigned> _controller{128};
		std::atomic<std::uint64_t> _bindingRig{0}, _lessonRig{0};
		std::atomic<bool> _live{false}, _writing{false};
		std::atomic<std::uint64_t> _state{Idle}, _overflow{0};
	};

	// Scene-serialized admission. The endpoint owns any trailing physical
	// releases even when a recording takes priority between two job pumps.
	struct ArpReservation
	{
		std::weak_ptr<ArpInput> Port;
		std::string Device;
		std::vector<std::pair<std::string, std::weak_ptr<ArpInput>>> Others;
		bool Uses(const std::string& name) const
		{
			if (name.empty() || name == Device) return true;
			for (const auto& pair : Others) if (pair.first == name) return true;
			return false;
		}
		void Recording(const std::vector<std::string>& inputs) const
		{
			for (const auto& name : inputs)
				if (Uses(name))
				{
					if (auto input = Port.lock()) input->Cancel();
					for (const auto& pair : Others) if (auto other = pair.second.lock()) other->Cancel();
					return;
				}
		}
		void Closing() const
		{
			if (auto input = Port.lock()) input->RetireReady();
		}
	};
}
