#pragma once

#include "../midi/MidiQueue.h"
#include <bit>
#include <cmath>

namespace vst
{
	// Single editor producer. All editor points have sample offset zero.
	// Reserve a queue position per distinct native parameter, even while
	// paused. An exchange transfers ownership of the last complete value.
	class ControllerEdits
	{
	public:
		bool Push(std::uint32_t id, float value) noexcept
		{
			if (!std::isfinite(value)) return false;
			const auto word = (std::uint64_t{id} << 32) | std::bit_cast<std::uint32_t>(value) | 0x80000000u;
			unsigned free = Capacity;
			for (unsigned i = 0; i < Capacity; ++i)
			{
				auto prior = _words[i].load();
				if (prior && (prior >> 32) == id)
				{
					if (_words[i].compare_exchange_strong(prior, word)) return true;
					// Only the reader could have claimed this slot.
				}
				if (!prior && free == Capacity) free = i;
			}
			if (free == Capacity) return false;
			_words[free].store(word);
			// At most Capacity entries can be queued. The consumer pops
			// the index before releasing its corresponding value.
			return _pending.Push(free);
		}
		bool Empty() const noexcept { return _pending.Empty() && !_staged.load(); }
		void Clear() noexcept
		{
			_pending.Clear();
			Complete();
			for (auto& word : _words) word.store(0);
		}
		// Callback only. If process() fails, retain the batch without
		// writing back into the editor's ring. Newer values supersede it.
		bool Stage(const auto& apply) noexcept
		{
			const auto retained = _count;
			bool complete = true;
			_staged.store(true);
			unsigned slot = 0;
			for (auto n = _pending.Size(); n && _pending.Pop(slot); --n)
			{
				const auto word = _words[slot].exchange(0);
				unsigned i = 0;
				while (i < retained && (_batch[i] >> 32) != (word >> 32)) ++i;
				if (i == retained)
				{
					if (_count == Capacity) { complete = false; continue; }
					i = _count++;
				}
				_batch[i] = word;
			}
			for (unsigned i = 0; i < _count; ++i)
			{
				const auto word = _batch[i];
				apply(static_cast<std::uint32_t>(word >> 32),
					std::bit_cast<float>(static_cast<std::uint32_t>(word) & 0x7fffffffu));
			}
			if (!_count) _staged.store(false);
			return complete;
		}
		void Complete() noexcept
		{
			_count = 0;
			_staged.store(false);
		}
	private:
		static constexpr unsigned Capacity = 256;
		unsigned _count = 0;
		std::atomic<bool> _staged{false};
		std::array<std::uint64_t, Capacity> _batch{};
		std::array<std::atomic<std::uint64_t>, Capacity> _words{};
		midi::MidiQueue<2 * Capacity, unsigned> _pending;
	};
}
