#include "TriggerInputQueue.h"

using namespace engine;

void TriggerInputQueue::PushWithFallback(const TriggerInputEdge& edge) noexcept
{
	if (_queue.Push(edge)) return;

	const auto bindingIndex = edge.BindingIndex == DirectBindingIndex ?
		MaxBindingCount : static_cast<std::size_t>(edge.BindingIndex);
	if (bindingIndex >= BindingsPerControl) return;

	const auto controlOffset = edge.Control == TRIGGER_CONTROL_ACTIVATE ? 0u : BindingsPerControl;
	_fallbacks[controlOffset + bindingIndex].Publish(edge);
	_publicationCount.fetch_add(1u, std::memory_order_release);
}

void TriggerInputQueue::ReadFallbacks(const TriggerInputQueue& first, FallbackBatch& firstBatch,
	const TriggerInputQueue& second, FallbackBatch& secondBatch) noexcept
{
	for (std::size_t index = 0u; index < FallbackCount; ++index)
	{
		first._ReadFallback(index, firstBatch[index]);
		second._ReadFallback(index, secondBatch[index]);
	}
}

void TriggerInputQueue::_ReadFallback(std::size_t index, FallbackEdge& candidate) const noexcept
{
	if (!_fallbacks[index].ReadLatest(_consumedSequences[index], candidate.Edge, candidate.Sequence))
		candidate.Sequence = 0u;
}

void TriggerInputQueue::ConsumeFallback(FallbackBatch& batch, std::size_t index, TriggerInputEdge& edge) noexcept
{
	auto& candidate = batch[index];
	edge = candidate.Edge;
	_consumedSequences[index] = candidate.Sequence;
	candidate.Sequence = 0u;
}

void TriggerInputQueue::FinishFallbackRead(std::uint64_t observedCount) noexcept
{
	for (std::size_t index = 0u; index < _fallbacks.size(); ++index)
		if (_fallbacks[index].Sequence.load(std::memory_order_acquire) != _consumedSequences[index]) return;

	// A newer publication during the merge must remain pending for the next read.
	_consumedPublicationCount = observedCount;
}

void TriggerInputQueue::DiscardAtControlFence() noexcept
{
	TriggerInputEdge discarded;
	for (std::size_t i = 0u; i < Capacity && _queue.Pop(discarded); ++i) {}
	for (std::size_t i = 0u; i < _fallbacks.size(); ++i)
		_consumedSequences[i] = _fallbacks[i].Sequence.load(std::memory_order_acquire);
	_consumedPublicationCount = _publicationCount.load(std::memory_order_acquire);
}

void TriggerInputQueue::ClearAfterReadersStopped() noexcept
{
	_queue.Clear();
	for (auto& fallback : _fallbacks)
		fallback.Sequence.store(0u, std::memory_order_release);
	_publicationCount.store(0u, std::memory_order_release);
	_consumedSequences.fill(0u);
	_consumedPublicationCount = 0u;
}

void TriggerInputQueue::Fallback::Publish(const TriggerInputEdge& edge) noexcept
{
	Sequence.fetch_add(1u, std::memory_order_acq_rel);
	RigRevision.store(edge.RigRevision, std::memory_order_relaxed);
	InputGeneration.store(edge.InputGeneration, std::memory_order_relaxed);
	BindingIndex.store(edge.BindingIndex, std::memory_order_relaxed);
	Control.store(static_cast<std::uint8_t>(edge.Control), std::memory_order_relaxed);
	Edge.store(static_cast<std::uint8_t>(edge.Edge), std::memory_order_relaxed);
	EventTimeUsec.store(edge.EventTimeUsec, std::memory_order_relaxed);
	MidiSample.store(edge.MidiSample.value_or(0u), std::memory_order_relaxed);
	HasMidiSample.store(edge.MidiSample.has_value(), std::memory_order_relaxed);
	CaptureMidiChannel.store(edge.CaptureMidiSource ? edge.CaptureMidiSource->EffectiveChannel : 16u, std::memory_order_relaxed);
	const auto device = edge.CaptureMidiSource ? edge.CaptureMidiSource->DeviceIndex : std::nullopt;
	CaptureMidiDeviceIndex.store(device ? *device : 65536u, std::memory_order_relaxed);
	Sequence.fetch_add(1u, std::memory_order_release);
}

bool TriggerInputQueue::Fallback::ReadLatest(std::uint64_t consumedSequence,
	TriggerInputEdge& edge,
	std::uint64_t& observedSequence) const noexcept
{
	const auto before = Sequence.load(std::memory_order_acquire);
	if (before == 0u || before == consumedSequence || (before & 1u) != 0u)
		return false;
	edge.RigRevision = RigRevision.load(std::memory_order_relaxed);
	edge.InputGeneration = InputGeneration.load(std::memory_order_relaxed);
	edge.BindingIndex = BindingIndex.load(std::memory_order_relaxed);
	edge.Control = static_cast<TriggerControl>(Control.load(std::memory_order_relaxed));
	edge.Edge = static_cast<TriggerEdge>(Edge.load(std::memory_order_relaxed));
	edge.EventTimeUsec = EventTimeUsec.load(std::memory_order_relaxed);
	edge.MidiSample = HasMidiSample.load(std::memory_order_relaxed)
		? std::optional<std::uint32_t>(MidiSample.load(std::memory_order_relaxed))
		: std::nullopt;
	const auto captureChannel = CaptureMidiChannel.load(std::memory_order_relaxed);
	edge.CaptureMidiSource.reset();
	if (captureChannel < 16u)
	{
		const auto device = CaptureMidiDeviceIndex.load(std::memory_order_relaxed);
		edge.CaptureMidiSource = actions::TriggerAction::MidiCaptureSource{captureChannel,
			device < 65536u ? std::optional(static_cast<std::uint16_t>(device)) : std::nullopt};
	}
	const auto after = Sequence.load(std::memory_order_acquire);
	if (before != after || (after & 1u) != 0u)
		return false;
	observedSequence = after;
	return true;
}
