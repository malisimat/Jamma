#pragma once

#include "../midi/MidiEvent.h"
#include <array>
#include <cstddef>

namespace vst
{
	// Shared by both adapters and the destination that feeds them. Panic
	// remains outside this quota. A pedal-up needs the same reserve as a key-up.
	struct MidiBlockCapacity
	{
		static constexpr unsigned Total = 256, ReleaseReserve = 64;
		static constexpr unsigned Ordinary = Total - ReleaseReserve;
		static bool Accepts(std::size_t used, const midi::MidiEvent& event) noexcept
		{
			return used < Ordinary || (used < Total && (event.IsNoteOff()
				|| (event.MessageType() == 0xb0 && event.data1 == 64 && event.data2 < 64)));
		}
	};

	// Callback-owned fixed storage: panic always has 16 dedicated slots,
	// even when ordinary MIDI filled its quota. No existing event is erased.
	template<class Event, std::size_t NormalCapacity>
	class ReservedMidiEvents
	{
	public:
		static constexpr std::size_t PanicCapacity = 16;
		void Clear() noexcept { _normalCount = 0; _panicCount = 0; }
		bool Append(const Event& event, bool panic = false) noexcept
		{
			if (panic)
			{
				if (_panicCount >= PanicCapacity) return false;
				_events[NormalCapacity + _panicCount++] = event;
			}
			else
			{
				if (_normalCount >= NormalCapacity) return false;
				_events[_normalCount++] = event;
			}
			return true;
		}
		template<class SampleOffset>
		void SortByOffset(SampleOffset offset) noexcept
		{
			// The queues are bounded and typically already chronological. Keep
			// equal-offset events stable and recovery's dedicated entries first.
			for (std::size_t index = 1; index < _normalCount; ++index)
			{
				auto position = index;
				const auto event = _events[index];
				while (position > 0 && offset(event) < offset(_events[position - 1]))
				{
					_events[position] = _events[position - 1];
					--position;
				}
				if (position != index) _events[position] = event;
			}
		}
		std::size_t NormalCount() const noexcept { return _normalCount; }
		std::size_t Count() const noexcept { return _normalCount + _panicCount; }
		// Expose panic first without moving/copying any buffered normal events.
		const Event& At(std::size_t index) const noexcept
		{
			return index < _panicCount ? _events[NormalCapacity + index] : _events[index - _panicCount];
		}

		Event& At(std::size_t index) noexcept
		{
			return index < _panicCount ? _events[NormalCapacity + index] : _events[index - _panicCount];
		}
	private:
		std::array<Event, NormalCapacity + PanicCapacity> _events{};
		std::size_t _normalCount = 0;
		std::size_t _panicCount = 0;
	};
}
