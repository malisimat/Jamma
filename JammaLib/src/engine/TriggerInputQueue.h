#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include "../actions/TriggerAction.h"
#include "../io/RigFile.h"
#include "../midi/MidiQueue.h"

namespace engine
{
	enum TriggerInputDomain : std::uint8_t { TRIGGER_INPUT_UI, TRIGGER_INPUT_JOB };
	enum TriggerControl : std::uint8_t { TRIGGER_CONTROL_ACTIVATE, TRIGGER_CONTROL_DITCH };
	enum TriggerEdge : std::uint8_t { TRIGGER_EDGE_DOWN, TRIGGER_EDGE_UP, TRIGGER_EDGE_CANCEL };

	// Prepared by the input owner. Audio alone writes gesture state until it
	// publishes completion; a control fence can retire the remaining records.
	struct ManualTriggerGesture
	{
		std::uint64_t Id = 0u;
		std::uint64_t DitchEpoch = 0u;
		std::uint64_t DitchToken = 0u;
		std::int64_t PressTimeUsec = 0;
		std::optional<std::int64_t> PreviousReleaseUsec;
		std::uint64_t InputGeneration = 0u;
		bool IsHeld = false;
		std::atomic<bool> Finished{false};
	};

	struct TriggerInputEdge
	{
		std::uint64_t RigRevision = 0u;
		std::uint16_t BindingIndex = 0u;
		TriggerControl Control = TRIGGER_CONTROL_ACTIVATE;
		TriggerEdge Edge = TRIGGER_EDGE_UP;
		std::int64_t EventTimeUsec = 0;
		std::optional<std::uint32_t> MidiSample;
		std::uint64_t InputGeneration = 0u;
		std::optional<actions::TriggerAction::MidiCaptureSource> CaptureMidiSource;
		std::uint64_t ManualSequence = 0u;
		std::uint64_t ManualGeneration = 0u;
		ManualTriggerGesture* Gesture = nullptr;
		const std::atomic<std::uint64_t>* CommittedSequence = nullptr;
	};

	// A single serialized producer (UI or job) feeds the audio owner.
	// Fallbacks retain the latest legacy edge per control/binding on ring overflow.
	class TriggerInputQueue
	{
	public:
		static constexpr std::size_t Capacity = 64u;
		static constexpr std::size_t MaxBindingCount = io::RigFile::MaxControlBindings;
		static constexpr std::uint16_t DirectBindingIndex = (std::numeric_limits<std::uint16_t>::max)();
		static constexpr std::size_t FallbackCount = (MaxBindingCount + 1u) * 2u;

		// Manual batches preflight the ring and do not publish as fallback edges.
		bool CanPush() const noexcept { return _queue.CanPush(); }
		bool Push(const TriggerInputEdge& edge) noexcept { return _queue.Push(edge); }
		void PushWithFallback(const TriggerInputEdge& edge) noexcept;
		bool Peek(TriggerInputEdge& edge) const noexcept { return _queue.Peek(edge); }
		bool Pop(TriggerInputEdge& edge) noexcept { return _queue.Pop(edge); }
		bool RingEmpty() const noexcept { return _queue.Empty(); }
		std::uint64_t DroppedCount() const noexcept { return _queue.DroppedCount(); }

		struct FallbackPublication
		{
			std::uint64_t Count;
			bool Pending;
		};

		struct FallbackEdge
		{
			TriggerInputEdge Edge;
			std::uint64_t Sequence = 0u; // Zero means absent or already consumed.
		};
		using FallbackBatch = std::array<FallbackEdge, FallbackCount>;

		// Audio consumer only. Keep the initial count through a bounded batch merge.
		FallbackPublication ObserveFallbackPublication() const noexcept
		{
			const auto count = _publicationCount.load(std::memory_order_acquire);
			return { count, count != _consumedPublicationCount };
		}
		bool HasPendingFallbacks() const noexcept { return ObserveFallbackPublication().Pending; }
		static void ReadFallbacks(const TriggerInputQueue& first, FallbackBatch& firstBatch,
			const TriggerInputQueue& second, FallbackBatch& secondBatch) noexcept;
		void ConsumeFallback(FallbackBatch& batch, std::size_t index, TriggerInputEdge& edge) noexcept;
		void FinishFallbackRead(std::uint64_t observedCount) noexcept;
		void DiscardAtControlFence() noexcept;
		void ClearAfterReadersStopped() noexcept;

	private:
		static constexpr std::size_t BindingsPerControl = MaxBindingCount + 1u;
		void _ReadFallback(std::size_t index, FallbackEdge& candidate) const noexcept;

		struct Fallback
		{
			void Publish(const TriggerInputEdge& edge) noexcept;
			bool ReadLatest(std::uint64_t consumedSequence,
				TriggerInputEdge& edge,
				std::uint64_t& observedSequence) const noexcept;
			std::atomic<std::uint64_t> Sequence{ 0u };
			std::atomic<std::uint64_t> RigRevision{ 0u };
			std::atomic<std::uint64_t> InputGeneration{ 0u };
			std::atomic<std::uint16_t> BindingIndex{ 0u };
			std::atomic<std::uint8_t> Control{ 0u };
			std::atomic<std::uint8_t> Edge{ 0u };
			std::atomic<std::int64_t> EventTimeUsec{ 0 };
			std::atomic<std::uint32_t> MidiSample{ 0u };
			std::atomic<bool> HasMidiSample{ false };
			std::atomic<std::uint8_t> CaptureMidiChannel{16u};
			std::atomic<std::uint32_t> CaptureMidiDeviceIndex{65536u};
		};
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free &&
			std::atomic<std::int64_t>::is_always_lock_free &&
			std::atomic<std::uint32_t>::is_always_lock_free &&
			std::atomic<bool>::is_always_lock_free &&
			std::atomic<std::uint16_t>::is_always_lock_free &&
			std::atomic<std::uint8_t>::is_always_lock_free,
			"Trigger ingress fallback must remain lock-free on the audio path");

		midi::MidiQueue<Capacity, TriggerInputEdge> _queue;
		std::array<Fallback, FallbackCount> _fallbacks{};
		std::atomic<std::uint64_t> _publicationCount{ 0u };
		std::array<std::uint64_t, FallbackCount> _consumedSequences{};
		std::uint64_t _consumedPublicationCount = 0u;
	};
}
