#pragma once

#include "MidiQueue.h"
#include "../base/PublishedAudioSnapshot.h"
#include <vector>
#include <memory>

namespace audio { class SendGain; class ProgramFx; }
namespace engine { class Station; class LoopTake; }
namespace vst { class IVstPlugin; class VstChain; }

namespace midi
{
	class MidiLoop;
	struct AutomationLane;

	// The callback acknowledges only delivered controls. Tickets are opaque to
	// audio. All timeline, lane and gesture ownership stays on the Scene writer.
	struct PerformanceReceipt
	{
		std::uint64_t Ticket;
		double Frame;
	};
	class PerformanceReceipts : public MidiQueue<2048, PerformanceReceipt>
	{
	public:
		struct Timing
		{
			std::shared_ptr<engine::LoopTake> Take;
			unsigned Origin, Length;
			std::uint64_t Ticket;
		};
		void Pin(std::uint64_t ticket, std::shared_ptr<engine::LoopTake> take, unsigned origin, unsigned length);
		void Release(std::uint64_t ticket);
		bool Pinned(std::uint64_t ticket) const
		{
			const auto timing = _timing[ticket % capacity].load();
			return timing && timing->Ticket == ticket;
		}
		void Applied(std::uint64_t ticket, unsigned start, unsigned frame) noexcept;
		void Collect();
		void Prune(const std::vector<std::shared_ptr<engine::Station>>& stations);
		void Clear();
		std::atomic<std::uint64_t> Missed{0};
	private:
		using Slot = base::PublishedAudioSnapshot<const Timing>;
		std::vector<Slot> _timing = std::vector<Slot>(capacity);
		std::vector<size_t> _retired;
	};
	class ControlBlock
	{
	public:
		ControlBlock(PerformanceReceipts& queue, std::uint32_t start, unsigned frames) noexcept :
			_queue(queue), _start(start), _frames(frames), _prior(_current) { _current = this; }
		~ControlBlock() { _current = _prior; }
		static void Applied(std::uint64_t ticket, int frame = -1) noexcept
		{
			if (ticket && _current) _current->_queue.Applied(ticket, _current->_start,
				frame < 0 ? _current->_frames - 1 : static_cast<unsigned>(frame));
		}
	private:
		PerformanceReceipts& _queue;
		std::uint32_t _start, _frames;
		ControlBlock* _prior;
		inline static thread_local ControlBlock* _current = nullptr;
	};

	class PerformanceAutomation
	{
	public:
		struct Route
		{
			std::shared_ptr<engine::Station> Owner;
			std::shared_ptr<engine::LoopTake> Take;
			std::shared_ptr<MidiLoop> Timeline;
			std::shared_ptr<vst::IVstPlugin> Plugin;
			audio::SendGain* Send = nullptr;
			const AutomationLane* Lane = nullptr;
			unsigned int NativeId = 0, Origin = 0, Length = 0;
			std::uint64_t Generation = 0, Binding = 0;
			std::shared_ptr<audio::SendGain> PinnedSend;
			double Phase(std::uint32_t start, unsigned frame) const noexcept;
		};
		using Routes = std::vector<Route>;
		static constexpr unsigned MaxRoutes = 64;
		inline static std::atomic<std::uint64_t> Revision{1}, MapRevision{1};
		void Rebuild(const std::vector<std::shared_ptr<engine::Station>>& stations, audio::ProgramFx& fx, audio::ProgramFx* master = nullptr);
		void Begin() noexcept
		{
			auto next = _routes.borrow();
			if (next.ReadSucceeded()) _current = std::move(next);
		}
		// Owner-side recording lookup. For() reads the callback's lease instead.
		Route RecordingRoute(const audio::SendGain& send) const;
		const Route* For(const audio::SendGain& send) const noexcept;
		void Parameters(const vst::VstChain& chain, std::uint32_t start, unsigned frames) const noexcept;
		void Collect() { _routes.collect(); Receipts.Collect(); }
		bool Conflict = false;
		void Reset();
		PerformanceReceipts Receipts;
	private:
		base::PublishedAudioSnapshot<const Routes> _routes;
		base::PublishedAudioSnapshot<const Routes>::Lease _current;
	};
}
